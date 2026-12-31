#!/usr/bin/env python3
"""Threaded HTTP test workload with some heap. Same routes as memserver.

GET /                   "ok"
GET /touch?mb=K&rand=R  read one word of every page in K MiB, return the sum
GET /slow?ms=N          reply after N ms
GET /close              reply, then close the connection from this side
"""
import argparse
import mmap
import os
import random
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

MAX_SLOW_MS = 600000


def build_heap(mb):
    # Random bytes: zero pages never go to swap, which would fake the numbers.
    # 1 MiB pieces stop one huge temporary doubling the peak memory.
    heap = bytearray(mb << 20)
    for off in range(0, len(heap), 1 << 20):
        heap[off:off + (1 << 20)] = os.urandom(1 << 20)
    return heap


def query_int(query, name, fallback):
    try:
        value = int(query[name][0])
    except (KeyError, ValueError):
        return fallback
    return value if value >= 0 else fallback


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    # One write per reply, without Nagle holding it back.
    wbufsize = 65536
    disable_nagle_algorithm = True

    def log_message(self, fmt, *args):
        pass

    def reply(self, body, status=200, close=False):
        data = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(data)))
        if close:
            self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        url = urlsplit(self.path)
        query = parse_qs(url.query)
        if url.path == "/":
            self.reply("ok\n")
        elif url.path == "/touch":
            self.reply("%d\n" % self.server.touch(
                query_int(query, "mb", None), query_int(query, "rand", 0)))
        elif url.path == "/slow":
            time.sleep(min(query_int(query, "ms", 1000), MAX_SLOW_MS) / 1000)
            self.reply("slow\n")
        elif url.path == "/close":
            self.reply("bye\n", close=True)
        else:
            self.reply("not found\n", status=404)


class Server(ThreadingHTTPServer):
    request_queue_size = 128

    def __init__(self, address, heap):
        super().__init__(address, Handler)
        self.words = memoryview(heap).cast("Q")

    def touch(self, mb, rand_order):
        step = mmap.PAGESIZE // 8
        end = len(self.words)
        if mb is not None:
            end = min(end, (mb << 20) // 8)
        # The sum is independent of order, so rand does not change the answer.
        if rand_order:
            offsets = list(range(0, end, step))
            random.shuffle(offsets)
            total = sum(map(self.words.__getitem__, offsets))
        else:
            total = sum(self.words[:end:step])
        return total & (2 ** 64 - 1)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--mem", type=int, default=32, help="heap in MiB")
    args = parser.parse_args()
    server = Server(("127.0.0.1", args.port), build_heap(args.mem))
    print("ready", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
