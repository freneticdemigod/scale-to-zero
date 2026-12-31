#!/usr/bin/python3
"""Compare wake latency: warm, freeze only, cold, and prefetched.

Every trial uses a fresh daemon and server. Trial order is shuffled so drift
on the machine does not land on one mode. Latency is client time from
connect() to the last byte of the reply; a TCP handshake alone would succeed
against a frozen server and prove nothing.

This is "after memory.reclaim", not "after a disk-cold boot": without root
neither the page cache nor the swap cache can be dropped.
"""
import argparse
import csv
import os
import platform
import random
import statistics
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))

from common import MIB, Conn, Daemon  # noqa: E402

# name -> (freeze before the request, extra daemon options)
MODES = {
    "warm": (False, ()),
    "freeze": (True, ()),
    "cold": (True, ("--reclaim",)),
    "before": (True, ("--reclaim", "--prefetch", "before")),
    "during": (True, ("--reclaim", "--prefetch", "during")),
}


def requests_for(mem):
    """What the first request after wake has to touch."""
    return {
        "tiny": "/",
        "10% random": "/touch?mb=%d&rand=1" % max(1, mem // 10),
        "100% sequential": "/touch?mb=%d&rand=0" % mem,
    }


def timed_get(port, path):
    start = time.monotonic()
    conn = Conn(port, timeout=120)
    try:
        status, body = conn.get(path)
    finally:
        conn.close()
    elapsed = (time.monotonic() - start) * 1000
    if status != 200:
        raise RuntimeError("HTTP %d for %s" % (status, path))
    return elapsed, body


def trial(mode, path, mem):
    freeze, options = MODES[mode]
    with tempfile.TemporaryDirectory(prefix="zerod-bench-") as tmp:
        daemon = Daemon(tmp, "--idle-ms", 0, *options, mem=mem)
        try:
            daemon.wait_ready()
            # Same warm-up in every mode, and the expected checksum.
            _, expected = timed_get(daemon.port, path)
            if freeze:
                daemon.command("freeze", timeout=120)
            status = daemon.status()
            mark = daemon.mark()
            latency, body = timed_get(daemon.port, path)
            if body != expected:
                raise RuntimeError("data changed across %s" % mode)
            row = {
                "latency_ms": round(latency, 3),
                "resident_mib": round(status["mem_current"] / MIB, 1),
                "swap_mib": round(status["swap_current"] / MIB, 1),
                "prefetch_ms": "",
                "thaw_ms": "",
            }
            if freeze:
                thawed = daemon.wait_event("thawed", mark, timeout=60)
                row["thaw_ms"] = thawed["thaw_us"] / 1000
            if "--prefetch" in options:
                done = daemon.wait_event("prefetched", mark, timeout=120)
                row["prefetch_ms"] = done["us"] / 1000
            return row
        finally:
            daemon.close()


def percentile(values, q):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(q * len(ordered)))]


def summarize(rows, requests, mem, trials):
    lines = [
        "# Results",
        "",
        "kernel %s, %d MiB server, %d trials per cell, page-cluster %s, "
        "measured %s." % (
            platform.release(), mem, trials,
            open("/proc/sys/vm/page-cluster").read().strip(),
            time.strftime("%Y-%m-%d")),
        "",
    ]
    for request in requests:
        lines += [
            "## First request: %s" % request,
            "",
            "| mode | median ms | min | max | resident MiB before "
            "| swap MiB before | prefetch ms (median) |",
            "|---|---|---|---|---|---|---|",
        ]
        for mode in MODES:
            cell = [r for r in rows
                    if r["mode"] == mode and r["request"] == request]
            lat = [r["latency_ms"] for r in cell]
            pre = [r["prefetch_ms"] for r in cell if r["prefetch_ms"] != ""]
            lines.append("| %s | %.1f | %.1f | %.1f | %.0f | %.0f | %s |" % (
                mode, statistics.median(lat), min(lat), max(lat),
                statistics.median(r["resident_mib"] for r in cell),
                statistics.median(r["swap_mib"] for r in cell),
                "%.0f" % statistics.median(pre) if pre else "-"))
        lines.append("")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--mem", type=int, default=256, help="MiB")
    parser.add_argument("--trials", type=int, default=10)
    parser.add_argument("--out", default=os.path.join(ROOT, "bench/results"))
    args = parser.parse_args()

    requests = requests_for(args.mem)
    plan = [(m, r) for m in MODES for r in requests] * args.trials
    random.seed(1)
    random.shuffle(plan)
    os.makedirs(args.out, exist_ok=True)
    rows = []
    fields = ["mode", "request", "latency_ms", "resident_mib", "swap_mib",
              "prefetch_ms", "thaw_ms"]
    with open(os.path.join(args.out, "raw.csv"), "w", newline="") as f:
        writer = csv.DictWriter(f, fields)
        writer.writeheader()
        for i, (mode, request) in enumerate(plan, 1):
            row = trial(mode, requests[request], args.mem)
            row.update(mode=mode, request=request)
            writer.writerow(row)
            f.flush()
            rows.append(row)
            print("%d/%d %-7s %-16s %9.1f ms" % (
                i, len(plan), mode, request, row["latency_ms"]), flush=True)
    text = summarize(rows, requests, args.mem, args.trials)
    with open(os.path.join(args.out, "summary.md"), "w") as f:
        f.write(text)
    print(text)


if __name__ == "__main__":
    main()
