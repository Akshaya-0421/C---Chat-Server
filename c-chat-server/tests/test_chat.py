"""End-to-end tests: start the real C server and talk to it over TCP."""
import os
import select
import signal
import socket
import subprocess
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER_BIN = os.environ.get("SERVER_BIN", os.path.join(ROOT, "build", "chat_server"))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start_server(max_clients=None):
    port = free_port()
    args = [SERVER_BIN, str(port)] + ([str(max_clients)] if max_clients else [])
    proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    # Wait for the "listening" banner instead of probing with a connection,
    # because a probe would briefly occupy a client slot.
    ready, _, _ = select.select([proc.stdout], [], [], 5)
    if not ready or "listening" not in proc.stdout.readline():
        proc.kill()
        raise RuntimeError("server did not start")
    return proc, port


def stop_server(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGINT)
        try:
            proc.wait(timeout=6)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    for pipe in (proc.stdout, proc.stderr):
        if pipe:
            pipe.close()


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=3)
        self.buf = b""

    def send(self, text):
        self.sock.sendall(text.encode())

    def line(self, timeout=3):
        """Read one line, or return None on timeout/close."""
        deadline = time.time() + timeout
        while b"\n" not in self.buf:
            remaining = deadline - time.time()
            if remaining <= 0:
                return None
            self.sock.settimeout(remaining)
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                return None
            if not data:
                return None
            self.buf += data
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode()

    def expect(self, needle, timeout=3):
        """Read lines until one contains `needle`; return it."""
        deadline = time.time() + timeout
        seen = []
        while time.time() < deadline:
            line = self.line(timeout=max(0.05, deadline - time.time()))
            if line is None:
                break
            seen.append(line)
            if needle in line:
                return line
        raise AssertionError(f"did not receive {needle!r}; saw {seen}")

    def silent(self, timeout=0.4):
        """True if nothing arrives within `timeout` seconds."""
        return self.line(timeout=timeout) is None

    def close(self):
        self.sock.close()


class ChatTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.proc, cls.port = start_server()

    @classmethod
    def tearDownClass(cls):
        stop_server(cls.proc)

    def connect(self, nick):
        c = Client(self.port)
        self.addCleanup(c.close)
        c.expect("Welcome")
        c.send(f"/nick {nick}\n")
        c.expect(f"is now known as {nick}")
        return c

    def test_welcome_message(self):
        c = Client(self.port)
        self.addCleanup(c.close)
        self.assertIn("Welcome, guest", c.line())

    def test_broadcast_reaches_others_not_sender(self):
        a, b = self.connect("alice"), self.connect("bob")
        a.expect("is now known as bob")  # drain the join notices a received
        a.send("hello everyone\n")
        self.assertEqual(b.expect("hello"), "[alice] hello everyone")
        self.assertTrue(a.silent())

    def test_who_lists_users(self):
        a, b = self.connect("whoa"), self.connect("whob")
        a.send("/who\n")
        line = a.expect("Online")
        self.assertIn("whoa", line)
        self.assertIn("whob", line)

    def test_duplicate_and_invalid_nick_rejected(self):
        a = self.connect("dupe")
        b = Client(self.port)
        self.addCleanup(b.close)
        b.expect("Welcome")
        b.send("/nick dupe\n")
        b.expect("already taken")
        b.send("/nick bad name!\n")
        b.expect("Invalid nickname")
        b.send("/nick\n")  # no argument is an unknown command, not a crash
        b.expect("Unknown command")
        b.send("/nick fresh\n")  # server still healthy, a valid name works
        b.expect("is now known as fresh")
        a.expect("is now known as fresh")  # others are told about the change

    def test_private_message(self):
        a, b, c = self.connect("pa"), self.connect("pb"), self.connect("pc")
        a.send("/msg pb secret plan\n")
        self.assertEqual(b.expect("private"), "[private from pa] secret plan")
        self.assertEqual(a.expect("private"), "[private to pb] secret plan")
        self.assertTrue(c.silent())
        a.send("/msg nobody hi\n")
        a.expect("No such user")
        a.send("/msg pb\n")
        a.expect("Usage")

    def test_leave_notice_on_quit_and_on_disconnect(self):
        a, b, c = self.connect("la"), self.connect("lb"), self.connect("lc")
        b.send("/quit\n")
        a.expect("lb left")
        c.close()  # abrupt close, no /quit
        a.expect("lc left")

    def test_line_split_across_packets(self):
        a, b = self.connect("sa"), self.connect("sb")
        a.send("hel")
        time.sleep(0.2)
        a.send("lo wor")
        time.sleep(0.2)
        a.send("ld\r\n")  # also checks CRLF handling
        self.assertEqual(b.expect("hello"), "[sa] hello world")

    def test_multiple_lines_in_one_packet(self):
        a, b = self.connect("ma"), self.connect("mb")
        a.send("one\ntwo\nthree\n")
        self.assertEqual(b.expect("one"), "[ma] one")
        self.assertEqual(b.expect("two"), "[ma] two")
        self.assertEqual(b.expect("three"), "[ma] three")

    def test_overlong_line_is_discarded_and_server_survives(self):
        a, b = self.connect("xa"), self.connect("xb")
        a.send("x" * 2000)  # far longer than the line limit
        a.expect("too long")
        a.send("x" * 100 + "\n")  # the rest of the long line, ended by a newline
        a.send("after\n")
        # The first thing b sees is the next real message, not any part of the long line.
        self.assertEqual(b.line(), "[xa] after")

    def test_many_concurrent_clients(self):
        count = 25
        clients = [self.connect(f"c{i}") for i in range(count)]
        for i, c in enumerate(clients):
            c.send(f"msg-from-{i}\n")
        for i, c in enumerate(clients):
            # Messages from different senders may arrive in any order.
            wanted = {f"[c{j}] msg-from-{j}" for j in range(count) if j != i}
            got = set()
            deadline = time.time() + 8
            while wanted - got and time.time() < deadline:
                line = c.line(timeout=1)
                if line in wanted:
                    got.add(line)
            self.assertEqual(wanted - got, set(), f"client {i} missed messages")


class ServerFullTest(unittest.TestCase):
    def test_rejects_when_full_and_recovers(self):
        proc, port = start_server(max_clients=2)
        self.addCleanup(stop_server, proc)
        a, b = Client(port), Client(port)
        self.addCleanup(a.close)
        self.addCleanup(b.close)
        a.expect("Welcome")
        b.expect("Welcome")
        c = Client(port)
        self.addCleanup(c.close)
        c.expect("full")
        self.assertIsNone(c.line())  # server closed the connection
        a.send("/quit\n")
        b.expect("left")
        d = Client(port)  # a slot is free again
        self.addCleanup(d.close)
        d.expect("Welcome")


class ShutdownTest(unittest.TestCase):
    def test_sigint_shuts_down_cleanly(self):
        proc, port = start_server()
        self.addCleanup(stop_server, proc)
        a = Client(port)
        self.addCleanup(a.close)
        a.expect("Welcome")
        proc.send_signal(signal.SIGINT)
        a.expect("shutting down")
        self.assertEqual(proc.wait(timeout=6), 0)
        out = proc.stdout.read()
        self.assertIn("Server stopped", out)

    def test_bad_arguments(self):
        for args in (["0"], ["70000"], ["abc"], ["5000", "0"], ["5000", "9999"]):
            result = subprocess.run([SERVER_BIN] + args, capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 2, args)


if __name__ == "__main__":
    unittest.main()
