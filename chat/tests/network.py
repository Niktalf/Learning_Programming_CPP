"""Тесты настоящего процесса на loopback. Один сценарий для Asio и POSIX."""
import socket
import subprocess
import sys
import time
import unittest
from contextlib import contextmanager

CLIENT = sys.argv.pop(1)
DEFAULT = ['alice']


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

    def login(self, peer):
        self.expect(peer, b"NICK alice\r\nUSER alice 0 * alice\r\n")

    def test_slow_and_coalesced(self):
        with self.session() as (proc, peer):
            self.login(peer)
            self.slow(peer, b":server 001 alice :Hello alice\r\n")
            proc.stdin.write(b"JOIN #lab\n")
            proc.stdin.flush()
            self.expect(peer, b"JOIN #lab\r\n")
            # В stdin пока ничего нет. Получение PONG доказывает, что
            # приём не ждёт ввода, а оба сообщения уже обработаны.
            peer.sendall(b":bob PRIVMSG #lab :one\r\n:bob PRIVMSG #lab :two\r\nPING abc\r\n")
            self.expect(peer, b"PONG abc\r\n")
            proc.stdin.write(b"QUIT\n")
            proc.stdin.flush()
            self.expect(peer, b"QUIT\r\n")
            self.assertEqual(proc.wait(timeout=3), 0)
            self.assertIn(b":one\n:bob PRIVMSG #lab :two\n", proc.stdout.read())

    def test_truncated_while_input_idle(self):
        with self.session() as (proc, peer):
            self.login(peer)
            peer.sendall(b":server 001 alice :Hello\r\n:bob PRIVMSG #lab :partial\r")
            peer.shutdown(socket.SHUT_WR)
            self.failed(proc, b"truncated frame")

    def test_registration_timeout(self):
        with self.session(timeout=200) as (proc, peer):
            self.login(peer)
            self.failed(proc, b"read: timeout")


if __name__ == "__main__":
    unittest.main()
