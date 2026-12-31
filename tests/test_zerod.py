"""End-to-end tests of zerod against the contract in docs/design.md.

Run after `make`:  /usr/bin/python3 -m unittest discover -s tests -v
"""
import json
import os
import signal
import socket
import stat
import tempfile
import time
import unittest

from common import (MEMSERVER, MIB, PYTHON, RUN_SH, ZEROD, Conn, Daemon,
                    alive, fetch, free_port, frozen_flag, read_file, wait_for)

TEST_TIMEOUT = 90
IDLE = ("--idle-ms", 500)
MANUAL = ("--idle-ms", 0)


def has_swap():
    for line in read_file("/proc/meminfo").splitlines():
        if line.startswith("SwapTotal:"):
            return int(line.split()[1]) > 0
    return False


def setUpModule():
    missing = [p for p in (ZEROD, MEMSERVER, RUN_SH) if not os.path.exists(p)]
    if missing:
        raise RuntimeError("run `make` first, missing: " + ", ".join(missing))


class Timeout(Exception):
    pass


def on_alarm(signum, frame):
    raise Timeout("test exceeded %d s" % TEST_TIMEOUT)


class ZerodCase(unittest.TestCase):
    def setUp(self):
        previous = signal.signal(signal.SIGALRM, on_alarm)
        self.addCleanup(signal.signal, signal.SIGALRM, previous)
        signal.alarm(TEST_TIMEOUT)
        self.addCleanup(signal.alarm, 0)
        tmp = tempfile.TemporaryDirectory(prefix="zerod-test-")
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name

    def start(self, *options, ready=True, **kwargs):
        daemon = Daemon(self.tmp, *options, **kwargs)
        # Every test therefore also checks SIGTERM leaves nothing behind.
        self.addCleanup(daemon.close)
        if ready:
            daemon.wait_ready()
        return daemon

    def connect(self, daemon):
        conn = Conn(daemon.port)
        self.addCleanup(conn.close)
        return conn

    def assert_frozen(self, daemon):
        self.assertEqual(frozen_flag(daemon.workload), "1", daemon.log())
        self.assertEqual(daemon.status()["state"], "frozen")

    def assert_running(self, daemon):
        self.assertEqual(frozen_flag(daemon.workload), "0", daemon.log())
        self.assertEqual(daemon.status()["state"], "running")


class ManualTest(ZerodCase):
    def test_freeze_thaw_status(self):
        daemon = self.start(*MANUAL)
        status = daemon.status()
        self.assertEqual(status["state"], "running")
        self.assertEqual(status["freezes"], 0)
        self.assertGreater(status["mem_current"], 16 * MIB)
        self.assertTrue(daemon.workload.startswith(status["cgroup"]), status)
        self.assertEqual(fetch(daemon.port)[1], b"ok\n")

        daemon.command("freeze")
        self.assert_frozen(daemon)
        self.assertEqual(daemon.status()["freezes"], 1)
        self.assertIn("freeze_us", daemon.wait_event("frozen"))

        daemon.command("thaw")
        self.assert_running(daemon)
        self.assertIn("thaw_us", daemon.wait_event("thawed"))
        self.assertEqual(daemon.wait_event("wake")["reason"], "control")
        self.assertEqual(fetch(daemon.port)[1], b"ok\n")

    def test_no_idle_freeze_when_idle_ms_is_zero(self):
        daemon = self.start(*MANUAL)
        time.sleep(1.5)
        self.assertEqual(daemon.seen("frozen"), [])
        self.assert_running(daemon)

    def test_max_freeze_thaws(self):
        daemon = self.start(*MANUAL, "--max-freeze-ms", 500)
        daemon.command("freeze")
        wake = daemon.wait_event("wake", timeout=5)
        self.assertEqual(wake["reason"], "max_freeze")
        daemon.wait_event("thawed")
        self.assert_running(daemon)


class IdleTest(ZerodCase):
    def wake_by_new_connection(self, **kwargs):
        daemon = self.start(*IDLE, **kwargs)
        since = 0
        for _ in range(2):
            daemon.wait_event("frozen", since)
            self.assert_frozen(daemon)
            mark = daemon.mark()
            self.assertEqual(fetch(daemon.port), (200, b"ok\n"))
            self.assertEqual(
                daemon.wait_event("wake", mark)["reason"], "listener")
            since = mark
        self.assertGreaterEqual(daemon.status()["wakes"], 2)

    def test_wake_by_new_connection(self):
        self.wake_by_new_connection()

    def test_wake_by_new_connection_pyserver(self):
        self.wake_by_new_connection(app="pyserver")

    def wake_by_open_connection(self, **kwargs):
        daemon = self.start(*IDLE, **kwargs)
        conn = self.connect(daemon)
        self.assertEqual(conn.get("/")[1], b"ok\n")
        mark = 0
        for _ in range(3):
            daemon.wait_event("frozen", mark)
            self.assert_frozen(daemon)
            mark = daemon.mark()
            self.assertEqual(conn.get("/"), (200, b"ok\n"))
            self.assertEqual(
                daemon.wait_event("wake", mark)["reason"], "conn")

    def test_wake_by_data_on_open_connection(self):
        self.wake_by_open_connection()

    def test_wake_by_data_on_open_connection_pyserver(self):
        self.wake_by_open_connection(app="pyserver")

    def test_wake_when_client_closes_open_connection(self):
        daemon = self.start(*IDLE)
        conn = self.connect(daemon)
        conn.get("/")
        daemon.wait_event("frozen")
        mark = daemon.mark()
        conn.close()
        self.assertEqual(daemon.wait_event("wake", mark)["reason"], "conn")

    def test_half_closed_socket_does_not_wake_forever(self):
        # An app that never closes what it accepted.
        port = free_port()
        app = ("import socket\n"
               "s = socket.create_server(('127.0.0.1', %d))\n"
               "print('ready', flush=True)\n"
               "held = []\n"
               "while True:\n"
               "    held.append(s.accept()[0])\n" % port)
        daemon = self.start(*IDLE, port=port, command=[PYTHON, "-c", app])
        client = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.addCleanup(client.close)
        client.shutdown(socket.SHUT_WR)
        mark = daemon.mark()
        daemon.wait_event("frozen", mark)
        mark = daemon.mark()
        time.sleep(2)
        self.assertEqual(daemon.seen("wake", mark), [], daemon.log())
        self.assert_frozen(daemon)

    def server_close(self, **kwargs):
        daemon = self.start(*IDLE, **kwargs)
        # While running, with the idle sampler borrowing sockets.
        conn = self.connect(daemon)
        conn.get("/")
        time.sleep(0.3)
        self.assertEqual(conn.get("/close"), (200, b"bye\n"))
        conn.expect_eof()
        # Across a freeze: any duplicate the daemon kept would hold back FIN.
        conn = self.connect(daemon)
        conn.get("/")
        mark = daemon.mark()
        daemon.wait_event("frozen", mark)
        self.assertEqual(conn.get("/close"), (200, b"bye\n"))
        conn.expect_eof()

    def test_server_close_reaches_client(self):
        self.server_close()

    def test_server_close_reaches_client_pyserver(self):
        self.server_close(app="pyserver")

    def in_flight(self, **kwargs):
        daemon = self.start(*IDLE, **kwargs)
        conn = self.connect(daemon)
        conn.get("/")
        mark = daemon.mark()
        start = time.monotonic()
        self.assertEqual(conn.get("/slow?ms=3000"), (200, b"slow\n"))
        elapsed = time.monotonic() - start
        during = daemon.events[mark:]
        # Not even attempted: the sampler knows, not only the last check.
        self.assertEqual([e for e in during
                          if e["ev"] in ("frozen", "freeze_aborted")], [],
                         daemon.log())
        self.assertLess(elapsed, 4.5)
        daemon.wait_event("frozen", mark)

    def test_slow_request_is_not_frozen(self):
        self.in_flight()

    def test_slow_request_is_not_frozen_pyserver(self):
        self.in_flight(app="pyserver")


class ControlTest(ZerodCase):
    def test_socket_is_private_whatever_the_umask(self):
        old = os.umask(0)
        try:
            daemon = self.start(*MANUAL)
        finally:
            os.umask(old)
        mode = stat.S_IMODE(os.stat(daemon.control_path).st_mode)
        self.assertEqual(mode, 0o600)

    def test_second_daemon_does_not_take_over_the_socket(self):
        first = self.start(*MANUAL)
        # Same directory, hence the same control path.
        second = Daemon(self.tmp, *MANUAL)
        self.addCleanup(second.close)
        self.assertEqual(second.wait_exit(), 1, second.log())
        self.assertEqual(first.status()["app_pid"], first.app_pid)


    def test_silent_clients_do_not_lock_others_out(self):
        daemon = self.start(*MANUAL)
        for _ in range(40):
            sock = socket.create_connection(
                ("127.0.0.1", daemon.health_port), timeout=5)
            self.addCleanup(sock.close)
        self.assertEqual(daemon.command("status", 2)["state"], "running")
        self.assertEqual(fetch(daemon.health_port, timeout=2)[0], 200)


class ActivityTest(ZerodCase):
    """What keeps a running app from being frozen."""

    def script(self, body, *options):
        port = free_port()
        app = ("import socket, time\n"
               "s = socket.create_server(('127.0.0.1', %d))\n"
               "print('ready', flush=True)\n" % port) + body
        return self.start(*options, port=port, command=[PYTHON, "-c", app])

    def refusal(self, daemon):
        try:
            daemon.command("freeze")
        except AssertionError as exc:
            return str(exc).split("'error': '")[1].split("'")[0]
        return None

    def assert_stays_running(self, daemon, request):
        request()
        mark = daemon.mark()
        end = time.monotonic() + 2
        while time.monotonic() < end:
            request()
            time.sleep(0.1)
        self.assertEqual(daemon.seen("frozen", mark), [], daemon.log())

    def test_traffic_on_an_open_connection(self):
        daemon = self.start(*IDLE)
        conn = self.connect(daemon)
        self.assert_stays_running(daemon, lambda: conn.get("/"))

    def test_short_lived_connections(self):
        daemon = self.start(*IDLE)
        self.assert_stays_running(daemon, lambda: fetch(daemon.port))

    def test_cpu_use_without_traffic(self):
        daemon = self.script("end = time.monotonic() + 2\n"
                             "while time.monotonic() < end:\n    pass\n"
                             "print('done', flush=True)\n"
                             "time.sleep(60)\n", *IDLE)
        wait_for(lambda: "done" in daemon.output, 10, "busy loop")
        self.assertEqual(daemon.seen("frozen"), [], daemon.log())
        daemon.wait_event("frozen")

    def test_manual_freeze_refuses_a_queued_connection(self):
        daemon = self.script("time.sleep(60)\n", *MANUAL)
        client = socket.create_connection(("127.0.0.1", daemon.port), 5)
        self.addCleanup(client.close)
        self.assertEqual(self.refusal(daemon), "queued_connection")
        self.assert_running(daemon)

    def test_manual_freeze_refuses_unread_data(self):
        daemon = self.script("c = s.accept()[0]\n"
                             "print('accepted', flush=True)\n"
                             "time.sleep(60)\n", *MANUAL)
        client = socket.create_connection(("127.0.0.1", daemon.port), 5)
        self.addCleanup(client.close)
        client.sendall(b"x")
        wait_for(lambda: "accepted" in daemon.output, 5, "accept")
        self.assertEqual(self.refusal(daemon), "unread_data")
        self.assert_running(daemon)

    def test_manual_freeze_refuses_a_request_in_flight(self):
        daemon = self.start(*MANUAL)
        conn = self.connect(daemon)
        conn.send("/slow?ms=1000")
        time.sleep(0.2)
        self.assertEqual(self.refusal(daemon), "in_flight")
        self.assertEqual(conn.response(), (200, b"slow\n"))

    def test_unsent_response_is_in_flight(self):
        daemon = self.script("c = s.accept()[0]\n"
                             "c.recv(1)\n"
                             "print('sending', flush=True)\n"
                             "c.sendall(bytes(64 << 20))\n", *MANUAL)
        client = socket.create_connection(("127.0.0.1", daemon.port), 5)
        self.addCleanup(client.close)
        client.sendall(b"x")    # and never read the answer
        wait_for(lambda: "sending" in daemon.output, 5, "send")
        time.sleep(0.3)
        self.assertEqual(self.refusal(daemon), "in_flight")

    def test_closed_listener_is_released(self):
        # Long enough for the daemon to have borrowed it first.
        daemon = self.script("time.sleep(0.5)\n"
                             "s.close()\n"
                             "print('closed', flush=True)\n"
                             "time.sleep(60)\n", "--idle-ms", 30000)
        wait_for(lambda: "closed" in daemon.output, 5, "close")
        time.sleep(0.5)
        with self.assertRaises(ConnectionRefusedError):
            socket.create_connection(("127.0.0.1", daemon.port), 5)


class HealthTest(ZerodCase):
    def health(self, daemon):
        conn = Conn(daemon.health_port, timeout=5)
        try:
            code, body = conn.get("/healthz")
        finally:
            conn.close()
        return code, json.loads(body)

    def test_answers_without_thawing(self):
        daemon = self.start(*IDLE)
        code, status = self.health(daemon)
        self.assertEqual((code, status["ok"]), (200, True))
        daemon.wait_event("frozen")
        mark = daemon.mark()
        for _ in range(10):
            code, status = self.health(daemon)
            self.assertEqual((code, status["state"]), (200, "frozen"))
            time.sleep(0.05)
        self.assert_frozen(daemon)
        self.assertEqual(daemon.seen("wake", mark), [], daemon.log())
        self.assertEqual(daemon.seen("thawed", mark), [], daemon.log())


@unittest.skipUnless(has_swap(), "reclaim of anonymous memory needs swap")
class ReclaimTest(ZerodCase):
    MEM = 64

    def reclaim(self, mode):
        daemon = self.start(*MANUAL, "--reclaim", "--prefetch", mode,
                            mem=self.MEM)
        path = "/touch?mb=%d" % self.MEM
        code, checksum = fetch(daemon.port, path)
        self.assertEqual(code, 200)

        # Twice: the second round starts from pages that have swap slots.
        for wake_by in ("control", "listener"):
            before = daemon.status()["mem_current"]
            self.assertGreater(before, self.MEM * MIB)
            mark = daemon.mark()
            daemon.command("freeze")
            status = daemon.status()
            self.assertLess(status["mem_current"], before - 48 * MIB, status)
            self.assertGreater(status["swap_current"], 48 * MIB, status)
            self.assertLess(
                int(read_file(daemon.workload + "/memory.current")),
                16 * MIB)
            event = daemon.wait_event("reclaimed", mark)
            self.assertLess(event["after"], event["before"], event)

            mark = daemon.mark()
            if wake_by == "control":
                daemon.command("thaw")
                if mode == "none":
                    time.sleep(0.3)
                    self.assertEqual(daemon.seen("prefetched", mark), [])
                    self.assertLess(daemon.status()["mem_current"],
                                    32 * MIB)
                else:
                    # Before any request: only prefetch can bring it back.
                    done = daemon.wait_event("prefetched", mark, timeout=30)
                    self.assertGreater(done["pages"], 48 * MIB // 4096, done)
                    self.assertGreater(daemon.status()["mem_current"],
                                       48 * MIB)
            self.assertEqual(fetch(daemon.port, path, 30), (200, checksum))
            self.assertEqual(
                fetch(daemon.port, path + "&rand=1", 30), (200, checksum))
            self.assertEqual(
                daemon.wait_event("wake", mark)["reason"], wake_by)

    def test_half_closed_control_client_gets_the_reply(self):
        # The reply is only due once reclaim has finished.
        daemon = self.start(*MANUAL, "--reclaim", mem=self.MEM)
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(30)
            sock.connect(daemon.control_path)
            sock.sendall(b"freeze\n")
            sock.shutdown(socket.SHUT_WR)
            reply = sock.makefile("rb").readline()
        self.assertEqual(json.loads(reply)["state"], "frozen")

    def test_prefetch_none(self):
        self.reclaim("none")

    def test_prefetch_before(self):
        self.reclaim("before")

    def test_prefetch_during(self):
        self.reclaim("during")


class LifecycleTest(ZerodCase):
    def test_exit_status_propagates(self):
        daemon = self.start(
            *MANUAL, ready=False,
            command=[PYTHON, "-c", "import time, sys; time.sleep(0.5); "
                     "sys.exit(7)"])
        self.assertEqual(daemon.wait_exit(), 7, daemon.log())
        self.assertEqual(daemon.wait_event("app_exit")["status"], 7)

    def rebind_on(self, signum):
        """An app that reopens its listener when signalled can do so."""
        port = free_port()
        app = ("import signal, socket\n"
               "sig = signal.%s\n"
               "signal.pthread_sigmask(signal.SIG_BLOCK, [sig])\n"
               "s = socket.create_server(('127.0.0.1', %d))\n"
               "print('ready', flush=True)\n"
               "signal.sigwait([sig])\n"
               "s.close()\n"
               "socket.create_server(('127.0.0.1', %d))\n"
               "print('rebound', flush=True)\n" % (signum.name, port, port))
        daemon = self.start("--idle-ms", 30000, port=port,
                            command=[PYTHON, "-c", app])
        time.sleep(0.5)     # the listener has been borrowed by now
        os.kill(daemon.pid, signum)
        self.assertEqual(daemon.wait_exit(), 0, daemon.log())
        self.assertIn("rebound", daemon.output, daemon.log())

    def test_app_can_rebind_on_sighup(self):
        self.rebind_on(signal.SIGHUP)

    def test_app_can_rebind_on_sigterm(self):
        self.rebind_on(signal.SIGTERM)

    def assert_all_gone(self, daemon):
        wait_for(lambda: not alive(daemon.app_pid), 10, "app to exit")
        wait_for(lambda: not os.path.exists(daemon.scope), 10,
                 "scope %s to vanish" % daemon.scope)

    def signal_while_frozen(self, signum, group=False):
        daemon = self.start(*MANUAL)
        daemon.command("freeze")
        self.assert_frozen(daemon)
        if group:
            os.killpg(daemon.proc.pid, signum)
        else:
            os.kill(daemon.pid, signum)
        daemon.wait_exit()
        self.assert_all_gone(daemon)

    def test_sigterm_while_frozen(self):
        self.signal_while_frozen(signal.SIGTERM)

    def test_sigint_to_process_group_while_frozen(self):
        self.signal_while_frozen(signal.SIGINT, group=True)

    def test_sigkill_while_frozen_leaves_app_thawed(self):
        daemon = self.start(*MANUAL)
        daemon.command("freeze")
        self.assert_frozen(daemon)
        os.kill(daemon.pid, signal.SIGKILL)
        wait_for(lambda: not alive(daemon.pid), 5, "daemon to die")
        wait_for(lambda: frozen_flag(daemon.workload) == "0", 5,
                 "watchdog to thaw the app")
        self.assertTrue(alive(daemon.app_pid))
        self.assertEqual(fetch(daemon.port), (200, b"ok\n"))
        # Nothing is left to manage the orphaned app; it is ours to stop.
        daemon.kill_scope()
        self.assert_all_gone(daemon)

    def test_sigkill_of_process_group_never_leaves_app_frozen(self):
        daemon = self.start(*MANUAL)
        daemon.command("freeze")
        os.killpg(daemon.proc.pid, signal.SIGKILL)
        wait_for(lambda: not alive(daemon.pid), 5, "daemon to die")

        def dead_or_thawed():
            try:
                return (not alive(daemon.app_pid)
                        or frozen_flag(daemon.workload) == "0")
            except FileNotFoundError:
                return True
        wait_for(dead_or_thawed, 5, "app left frozen")
        daemon.kill_scope()
        self.assert_all_gone(daemon)


if __name__ == "__main__":
    unittest.main()
