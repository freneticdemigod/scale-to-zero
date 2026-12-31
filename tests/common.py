"""Harness: run build/zerod through scripts/run.sh and observe it from outside.

Every wait here is bounded, and only processes inside the daemon's own systemd
scope (which we started) are ever signalled.
"""
import json
import os
import signal
import socket
import subprocess
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUN_SH = os.path.join(ROOT, "scripts", "run.sh")
ZEROD = os.path.join(ROOT, "build", "zerod")
MEMSERVER = os.path.join(ROOT, "build", "memserver")
PYSERVER = os.path.join(ROOT, "workloads", "pyserver.py")
PYTHON = "/usr/bin/python3"
MIB = 1 << 20


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_for(predicate, timeout, what):
    deadline = time.monotonic() + timeout
    while True:
        value = predicate()
        if value:
            return value
        if time.monotonic() > deadline:
            raise AssertionError("timed out after %ss: %s" % (timeout, what))
        time.sleep(0.02)


def alive(pid):
    try:
        with open("/proc/%d/stat" % pid) as f:
            return f.read().rsplit(")", 1)[1].split()[0] not in ("Z", "X")
    except (FileNotFoundError, ProcessLookupError):
        return False


def read_file(path):
    with open(path) as f:
        return f.read()


def frozen_flag(cgroup):
    return dict(line.split() for line in
                read_file(cgroup + "/cgroup.events").splitlines())["frozen"]


class Conn:
    """A raw HTTP/1.1 client, so that EOF is observable."""

    def __init__(self, port, timeout=15):
        self.sock = socket.create_connection(("127.0.0.1", port),
                                             timeout=timeout)
        self.buf = b""

    def send(self, path):
        self.sock.sendall(
            b"GET %s HTTP/1.1\r\nHost: t\r\n\r\n" % path.encode())

    def _fill(self):
        chunk = self.sock.recv(65536)
        if not chunk:
            raise AssertionError("unexpected EOF, had %r" % self.buf)
        self.buf += chunk

    def response(self):
        while b"\r\n\r\n" not in self.buf:
            self._fill()
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        lines = head.decode("latin-1").split("\r\n")
        headers = dict(line.lower().split(": ", 1) for line in lines[1:])
        length = int(headers["content-length"])
        while len(self.buf) < length:
            self._fill()
        body, self.buf = self.buf[:length], self.buf[length:]
        return int(lines[0].split()[1]), body

    def get(self, path):
        self.send(path)
        return self.response()

    def expect_eof(self, timeout=5):
        self.sock.settimeout(timeout)
        data = self.sock.recv(65536)
        if self.buf or data:
            raise AssertionError("expected EOF, got %r" % (self.buf + data))

    def close(self):
        self.sock.close()


def fetch(port, path="/", timeout=15):
    conn = Conn(port, timeout)
    try:
        return conn.get(path)
    finally:
        conn.close()


class Daemon:
    def __init__(self, tmpdir, *options, app="memserver", mem=16,
                 command=None, port=None):
        self.port = port or free_port()
        self.health_port = free_port()
        self.control_path = os.path.join(tmpdir, "ctl.sock")
        self.events = []
        self.output = []
        self.noise = []
        self.app_pid = None
        self.pid = None
        self.workload = None
        self.scope = None
        if command is None:
            command = ([MEMSERVER] if app == "memserver"
                       else [PYTHON, PYSERVER])
            command += ["--port", str(self.port), "--mem", str(mem)]
        argv = [RUN_SH, "run", "--port", str(self.port),
                "--control", self.control_path,
                "--health-port", str(self.health_port)]
        argv += [str(o) for o in options] + ["--"] + command
        self.proc = subprocess.Popen(
            argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, start_new_session=True)
        self.readers = [
            threading.Thread(target=self._read_stdout, daemon=True),
            threading.Thread(target=self._read_stderr, daemon=True)]
        for reader in self.readers:
            reader.start()

    def _read_stdout(self):
        for line in self.proc.stdout:
            self.output.append(line.decode(errors="replace").rstrip("\n"))

    def _read_stderr(self):
        for raw in self.proc.stderr:
            line = raw.decode(errors="replace").rstrip("\n")
            try:
                event = json.loads(line)
                event["ev"]
            except (ValueError, KeyError, TypeError):
                self.noise.append(line)
            else:
                self.events.append(event)

    def log(self):
        return "\nevents: %s\nstderr: %s\nstdout: %s\nexit: %s" % (
            self.events[-30:], self.noise[-20:], self.output[-10:],
            self.proc.poll())

    def wait_ready(self):
        """Wait for the app and the control socket, and locate the cgroups."""
        def ready():
            if self.proc.poll() is not None:
                raise AssertionError("daemon exited early" + self.log())
            return "ready" in self.output and os.path.exists(
                self.control_path)
        try:
            wait_for(ready, 15, "app ready and control socket")
            status = self.status()
        except (OSError, ValueError) as exc:
            raise AssertionError("no status: %r%s" % (exc, self.log()))
        self.app_pid = status["app_pid"]
        for line in read_file("/proc/%d/status" % self.app_pid).splitlines():
            if line.startswith("PPid:"):
                self.pid = int(line.split()[1])
        path = read_file("/proc/%d/cgroup" % self.app_pid).strip()
        self.workload = "/sys/fs/cgroup" + path.split("::", 1)[1]
        parent = os.path.dirname(self.workload)
        if not (os.path.basename(self.workload) == "workload"
                and parent.endswith(".scope")):
            raise AssertionError("app is not in <scope>/workload: " + path)
        self.scope = parent
        return self

    def command(self, name, timeout=30):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(timeout)
            sock.connect(self.control_path)
            sock.sendall(name.encode() + b"\n")
            data = b""
            while not data.endswith(b"\n"):
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        reply = json.loads(data)
        if not reply.get("ok"):
            raise AssertionError("%s failed: %s%s" % (name, reply, self.log()))
        return reply

    def status(self):
        return self.command("status")

    def mark(self):
        return len(self.events)

    def seen(self, name, since=0):
        return [e for e in self.events[since:] if e["ev"] == name]

    def wait_event(self, name, since=0, timeout=10):
        try:
            return wait_for(lambda: self.seen(name, since), timeout,
                            "event " + name)[0]
        except AssertionError as exc:
            raise AssertionError(str(exc) + self.log())

    def wait_exit(self, timeout=10):
        try:
            status = self.proc.wait(timeout)
        except subprocess.TimeoutExpired:
            raise AssertionError("daemon did not exit" + self.log())
        for reader in self.readers:
            reader.join(2)
        return status

    def kill_scope(self):
        """SIGKILL whatever is still in our own scope."""
        if not self.scope:
            return
        for name, value in (("workload/cgroup.freeze", "0"),
                            ("cgroup.kill", "1")):
            try:
                with open("%s/%s" % (self.scope, name), "w") as f:
                    f.write(value)
            except OSError:
                pass    # already gone, which is the goal

    def close(self):
        """Stop with SIGTERM and fail if anything is left behind."""
        problems = []
        if self.proc.poll() is None:
            try:
                os.kill(self.pid or self.proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                problems.append("daemon ignored SIGTERM for 10 s")
        if self.scope and not problems:
            try:
                wait_for(lambda: not os.path.exists(self.scope), 10, "scope")
            except AssertionError:
                problems.append("left behind: %s pids %s" % (
                    self.scope, self._scope_pids()))
        if problems:
            self.kill_scope()
        if self.proc.poll() is None:
            # Still our own session, created by start_new_session.
            os.killpg(self.proc.pid, signal.SIGKILL)
        try:
            self.proc.wait(5)
        except subprocess.TimeoutExpired:
            problems.append("daemon survived SIGKILL")
        for reader in self.readers:
            reader.join(2)
        for pipe, reader in zip((self.proc.stdout, self.proc.stderr),
                                self.readers):
            if not reader.is_alive():
                pipe.close()
        if problems:
            raise AssertionError("; ".join(problems) + self.log())
