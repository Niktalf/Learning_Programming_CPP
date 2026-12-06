"""Тесты настоящего процесса на loopback. Один сценарий для Asio и POSIX."""
import socket
import subprocess
import sys
import time
import unittest
from contextlib import contextmanager

CLIENT = sys.argv.pop(1)
DEFAULT = ['producer']


class Network(unittest.TestCase):
    def setUp(self):
        self.server = socket.socket()
        self.addCleanup(self.server.close)
        self.server.bind(("127.0.0.1", 0))
        self.server.settimeout(5)
        self.port = str(self.server.getsockname()[1])

    def command(self, args, timeout):
        return [CLIENT, f"--timeout-ms={timeout}", "127.0.0.1", self.port, *args]

    @contextmanager
    def session(self, args=DEFAULT, timeout=1500):
        self.server.listen()
        with subprocess.Popen(self.command(args, timeout), stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            try:
                peer, _ = self.server.accept()
                with peer:
                    peer.settimeout(4)
                    yield proc, peer
            finally:
                if proc.poll() is None:
                    proc.kill()

    def expect(self, peer, data):
        received = bytearray()
        while len(received) < len(data):
            chunk = peer.recv(len(data) - len(received))
            self.assertTrue(chunk, "unexpected EOF in request")
            received.extend(chunk)
        self.assertEqual(received, data)

    def slow(self, peer, data):
        for byte in data:
            peer.sendall(bytes([byte]))
            time.sleep(0.003)

    def failed(self, proc, reason):
        proc.wait(timeout=4)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(reason, proc.stderr.read())

    def test_refused(self):
        # Порт занят, но listen ещё не вызван.
        result = subprocess.run(self.command(DEFAULT, 500), capture_output=True, timeout=4)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"connect", result.stderr)

    def test_connect_timeout(self):
        # Linux допускает одно соединение в очереди listen(0). Оставляем
        # его без accept: SYN следующего клиента не получит ответа в срок.
        self.server.listen(0)
        with socket.create_connection(self.server.getsockname(), timeout=2):
            result = subprocess.run(self.command(DEFAULT, 200), capture_output=True, timeout=4)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"connect: timeout", result.stderr)

    def test_producer(self):
        with self.session() as (proc, peer):
            proc.stdin.write(b"A\x00\r\nB")
            proc.stdin.close()
            self.expect(peer, b"put 0 0 60 5\r\nA\x00\r\nB\r\n")
            peer.sendall(b"INSERTED 7\r\n")
            self.assertEqual(proc.wait(timeout=3), 0)
            self.assertEqual(proc.stdout.read(), b"INSERTED 7\n")

    def test_producer_timeout(self):
        with self.session(timeout=200) as (proc, peer):
            proc.stdin.close()
            self.expect(peer, b"put 0 0 60 0\r\n\r\n")
            self.failed(proc, b"read: timeout")

    def test_slow_worker(self):
        with self.session(["worker"], timeout=400) as (proc, peer):
            self.expect(peer, b"reserve\r\n")
            time.sleep(0.8)
            self.assertIsNone(proc.poll())
            self.slow(peer, b"RESERVED 7 5\r\nA\x00\r\nB\r\n")
            self.expect(peer, b"delete 7\r\n")
            peer.sendall(b"DELETED\r\n")
            self.assertEqual(proc.wait(timeout=3), 0)
            self.assertEqual(proc.stdout.read(), b"A\x00\r\nB")

    def test_header_without_body(self):
        with self.session(["worker"]) as (proc, peer):
            self.expect(peer, b"reserve\r\n")
            peer.sendall(b"RESERVED 7 5\r\n")
            peer.shutdown(socket.SHUT_WR)
            self.failed(proc, b"truncated frame")
            self.assertEqual(peer.recv(100), b"")

    def test_stalled_body(self):
        with self.session(["worker"], timeout=200) as (proc, peer):
            self.expect(peer, b"reserve\r\n")
            peer.sendall(b"RESERVED 7 5\r\nA")
            self.failed(proc, b"read: timeout")


if __name__ == "__main__":
    unittest.main()
