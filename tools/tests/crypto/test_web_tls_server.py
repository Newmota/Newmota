"""The HTTPS server code of ESP, Beken and Bouffalo against Python's OpenSSL (no devices)."""

from __future__ import annotations

import os
import socket
import ssl
import subprocess
import threading
import time
import unittest
from collections.abc import Iterator

from newmota.model import ROOT

HOST = ROOT / "build" / "host"
CLOSE_REQUEST = b"\xff\xff\xff\xff"
RECORD = 16384
# How much faster than real time the clock of a test server can run.
FAST = 8
# 12 s on the device.
HANDSHAKE_LIMIT = 12 / FAST
# Seconds until a test that still waits for the server fails.
TEST_LIMIT = 60


class TlsServerTests:
    """What holds for every server. assert_ended() and assert_refused() check the last connection."""

    def start_fast(self) -> None:
        """Makes sure that the server's clock is FAST."""

    def start(self, *command) -> None:
        server = subprocess.Popen(command, stdout=subprocess.PIPE, text=True)
        self.addCleanup(server.stdout.close)
        self.addCleanup(server.wait)
        self.addCleanup(server.kill)
        self.server = server
        # The end of the server ends every wait for its output or its sockets.
        limit = threading.Timer(TEST_LIMIT, server.kill)
        limit.start()
        self.addCleanup(limit.cancel)
        line = self.result()
        self.assertRegex(line, "^port ")
        self.address = ("127.0.0.1", int(line.split()[1]))

    def result(self) -> str:
        return self.server.stdout.readline().strip()

    def connect(self, context: ssl.SSLContext | None = None, **options) -> ssl.SSLSocket:
        if context is None:
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
        raw = socket.create_connection(self.address, timeout=10)
        self.addCleanup(raw.close)
        client = context.wrap_socket(raw, suppress_ragged_eofs=False, **options)
        self.addCleanup(client.close)
        return client

    def test_selects_tls12_with_forward_secrecy(self):
        client = self.connect()
        self.assertEqual(client.version(), "TLSv1.2")
        self.assertEqual(client.cipher()[0], "ECDHE-ECDSA-AES128-GCM-SHA256")
        client.unwrap()
        self.assert_ended()

    def test_certificate_is_valid_for_its_names(self):
        client = self.connect()
        certificate = client.getpeercert(binary_form=True)
        client.unwrap()
        self.assert_ended()
        context = ssl.create_default_context(cadata=certificate)
        for name in ("newmota-test", "newmota-test.local", "127.0.0.1"):
            with self.subTest(name=name):
                self.connect(context, server_hostname=name).unwrap()
                self.assert_ended()

    def test_refuses_tls11(self):
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        context.set_ciphers("ALL:@SECLEVEL=0")
        with self.assertWarns(DeprecationWarning):
            context.minimum_version = ssl.TLSVersion.TLSv1
            context.maximum_version = ssl.TLSVersion.TLSv1_1
        hello = ssl.MemoryBIO()
        with self.assertRaises(ssl.SSLWantReadError):
            context.wrap_bio(ssl.MemoryBIO(), hello).do_handshake()
        answer = b""
        with socket.create_connection(self.address, timeout=10) as client:
            client.sendall(hello.read())
            while data := client.recv(1024):
                answer += data
        # One alert record: fatal, protocol_version.
        self.assertEqual((answer[0], answer[3:]), (0x15, b"\x00\x02\x02\x46"))
        self.assert_refused()

    def assert_dropped_at_limit(self, client: socket.socket, send_bytes: bool) -> None:
        started = time.monotonic()
        client.settimeout(0.02)
        while True:
            self.assertLess(time.monotonic() - started, 2 * HANDSHAKE_LIMIT)
            try:
                if send_bytes:
                    client.sendall(b"\x00")
                if client.recv(1) == b"":
                    break
            except TimeoutError:
                continue
            except (BrokenPipeError, ConnectionResetError):
                break
        self.assertGreater(time.monotonic() - started, 0.8 * HANDSHAKE_LIMIT)
        self.assert_refused()

    def test_stalled_handshake_ends_at_the_limit(self):
        self.start_fast()
        with socket.create_connection(self.address) as client:
            self.assert_dropped_at_limit(client, send_bytes=False)

    def test_trickled_handshake_ends_at_the_limit(self):
        self.start_fast()
        with socket.create_connection(self.address) as client:
            # A ClientHello that fills a record with its padding extension, which arrives byte
            # by byte.
            hello = b"\x03\x03" + bytes(33) + b"\x00\x02\xc0\x2b\x01\x00"
            padding = RECORD - 4 - len(hello) - 6
            hello += (padding + 4).to_bytes(2, "big") + b"\x00\x15" + padding.to_bytes(2, "big")
            client.sendall(b"\x16\x03\x01\x40\x00\x01\x00\x3f\xfc" + hello)
            self.assert_dropped_at_limit(client, send_bytes=True)


class SocketServerTest(TlsServerTests, unittest.TestCase):
    """web_tls_socket.cpp alone, which serves one client after another like Beken and Bouffalo."""

    def setUp(self):
        self.start(HOST / "web-tls-server")

    def assert_ended(self) -> None:
        self.assertEqual(self.result(), "ended 0")

    def assert_refused(self) -> None:
        self.assertEqual(self.result(), "refused")

    def exchange(self, client: ssl.SSLSocket, body: bytes, pause: float = 0) -> None:
        client.sendall(len(body).to_bytes(4, "big") + body)
        time.sleep(pause)
        answer = bytearray()
        while len(answer) < len(body):
            data = client.recv(65536)
            self.assertNotEqual(data, b"", "the server closed the connection")
            answer += data
        self.assertEqual(answer, body)

    def test_data_in_both_directions(self):
        client = self.connect()
        # The size field and the body go out together, so RECORD - 4 fills one 16 KiB record.
        for size in (1, 2048, 2049, RECORD - 4, RECORD, 100_000):
            with self.subTest(size=size):
                self.exchange(client, os.urandom(size))
        client.unwrap()
        self.assertEqual(self.result(), "ended 0")

    def test_slow_reader(self):
        client = self.connect()
        self.exchange(client, os.urandom(2_000_000), pause=1)
        client.unwrap()
        self.assertEqual(self.result(), "ended 0")

    def test_server_sends_close_notify(self):
        client = self.connect()
        client.sendall(CLOSE_REQUEST)
        # Without close-notify this raises, because suppress_ragged_eofs is off.
        self.assertEqual(client.recv(1), b"")
        self.assertEqual(self.result(), "ended 1")

    def test_connection_lost_without_close_notify(self):
        client = self.connect()
        client.sendall(b"\x00")
        client.close()
        self.assertEqual(self.result(), "ended -1")


def request(path: str, body: bytes = b"", *headers: str) -> bytes:
    lines = [f"{'POST' if body else 'GET'} {path} HTTP/1.1", "Host: newmota-test", *headers]
    if body:
        lines.append(f"Content-Length: {len(body)}")
    return "\r\n".join((*lines, "", "")).encode() + body


class EspServerTests(TlsServerTests):
    """The ESP web adapter with the HTTP server of an ESP-IDF version."""

    SERVER = None

    def setUp(self):
        if not self.SERVER.is_file():
            self.skipTest("the ESP-IDF sources are not installed")
        self.start(self.SERVER)

    def start_fast(self) -> None:
        self.start(self.SERVER, str(FAST))

    def assert_ended(self) -> None:
        with self.connect() as client:
            self.assert_echo(client)

    assert_refused = assert_ended

    def response(self, client: ssl.SSLSocket) -> tuple[int, bytes]:
        """Reads one response and nothing after it."""
        head = bytearray()
        while not head.endswith(b"\r\n\r\n"):
            data = client.recv(1)
            self.assertNotEqual(data, b"", "the server closed the connection")
            head += data
        lines = head.decode().split("\r\n")
        size = next(int(line[15:]) for line in lines if line.startswith("Content-Length:"))
        body = bytearray()
        while len(body) < size:
            data = client.recv(size - len(body))
            self.assertNotEqual(data, b"", "the server closed the connection")
            body += data
        return int(lines[0].split()[1]), bytes(body)

    def assert_echo(self, client: ssl.SSLSocket, body: bytes = b"hello") -> None:
        client.sendall(request("/echo", body))
        self.assertEqual(self.response(client), (200, body))

    def test_requests_of_different_sizes(self):
        client = self.connect()
        # The server reads headers in blocks of 128 bytes and accepts 2048 bytes of body.
        for size in (1, 127, 128, 1000, 2048):
            with self.subTest(size=size):
                self.assert_echo(client, os.urandom(size))
        client.sendall(request("/echo", bytes(2049)))
        self.assertEqual(self.response(client)[0], 413)
        self.assertEqual(client.recv(1), b"")

    def chunks(self, client: ssl.SSLSocket) -> Iterator[bytes]:
        """Reads a chunked response up to its end mark."""
        with client.makefile("rb") as stream:
            self.assertEqual(stream.readline(), b"HTTP/1.1 200 OK\r\n")
            headers = dict(line.rstrip().split(b": ", 1) for line in iter(stream.readline, b"\r\n"))
            self.assertEqual(headers[b"Transfer-Encoding"], b"chunked")
            self.assertEqual(headers[b"Content-Disposition"], b'attachment; filename="pieces"')
            self.assertNotIn(b"Content-Length", headers)
            while size := int(stream.readline() or self.fail("no end mark"), 16):
                yield stream.read(size)
                self.assertEqual(stream.readline(), b"\r\n")
            self.assertEqual(stream.readline(), b"\r\n")

    def assert_incomplete(self, client: ssl.SSLSocket, pieces: int) -> None:
        """The connection closes after whole pieces: no end mark and no error in the body."""
        body = []
        with self.assertRaisesRegex(AssertionError, "no end mark"):
            body.extend(self.chunks(client))
        self.assertEqual(body, [bytes([97 + piece]) * 4096 for piece in range(pieces)])

    def test_response_in_pieces(self):
        client = self.connect()
        for _ in range(2):
            client.sendall(request("/pieces"))
            expected = [bytes([97 + piece % 26]) * 4096 for piece in range(50)]
            self.assertEqual(list(self.chunks(client)), [*expected, b"yyy"])
        self.assert_echo(client)  # The connection stays usable.
        client.sendall(request("/pieces", b"", "Connection: close"))
        self.assertEqual(len(list(self.chunks(client))), 51)
        self.assertEqual(client.recv(1), b"")

    def test_broken_pieces_end_without_the_end_mark(self):
        client = self.connect()
        client.sendall(request("/broken"))
        started = time.monotonic()
        self.assert_incomplete(client, 2)
        self.assertLess(time.monotonic() - started, 2)
        self.assert_ended()

    def test_late_piece_ends_without_the_end_mark(self):
        self.start_fast()
        client = self.connect()
        client.sendall(request("/late"))
        self.assert_incomplete(client, 1)
        with self.connect() as other:  # The application still works on the piece.
            other.sendall(request("/echo", b"hello"))
            self.assertEqual(self.response(other), (503, b""))
        time.sleep(1.5)  # The late answer comes in and must not reach the next request.
        self.assert_ended()

    def test_client_lost_between_pieces(self):
        for _ in range(3):
            client = self.connect()
            client.sendall(request("/endless"))
            received = 0
            while received < 10000:
                received += len(client.recv(1000))
            client.close()
            started = time.monotonic()
            self.assert_ended()
            self.assertLess(time.monotonic() - started, 3)

    def test_two_requests_in_one_record(self):
        client = self.connect()
        # The second one is so short that httpd has read it together with the first one's end.
        client.sendall(request("/echo", b"first") + b"GET /none HTTP/1.1\r\nHost:a\r\n\r\n")
        self.assertEqual(self.response(client), (200, b"first"))
        self.assertEqual(self.response(client)[0], 404)
        bodies = [os.urandom(700), os.urandom(700)]
        client.sendall(b"".join(request("/echo", body) for body in bodies))
        self.assertEqual([self.response(client) for _ in bodies], [(200, body) for body in bodies])

    def test_full_record(self):
        client = self.connect()
        bodies = [os.urandom(900) for _ in range(16)]
        data = b"".join(request("/echo", body) for body in bodies)
        bodies.append(os.urandom(RECORD - len(data) - len(request("/echo", bytes(100))) + 100))
        data += request("/echo", bodies[-1])
        self.assertEqual(len(data), RECORD)
        client.sendall(data)
        for body in bodies:
            self.assertEqual(self.response(client), (200, body))

    def test_request_in_parts(self):
        client = self.connect()
        data = request("/echo", b"a body after the socket's receive timeout")
        client.sendall(data[:-30])
        time.sleep(1.5)
        client.sendall(data[-30:])
        self.assertEqual(self.response(client)[0], 200)
        # Headers do not get that time.
        client.sendall(data[:30])
        self.assertEqual(self.response(client)[0], 408)
        self.assertEqual(client.recv(1), b"")

    def test_two_connections_at_once(self):
        clients = [self.connect(), self.connect()]
        for client in clients:
            client.sendall(request("/echo", b"a")[:20])
            client.sendall(request("/echo", b"a")[20:])
        for client in reversed(clients):
            self.assertEqual(self.response(client), (200, b"a"))
        for client in (*clients, *clients):
            self.assert_echo(client, os.urandom(2000))
        # A third one replaces the one whose last request is the oldest.
        third = self.connect()
        self.assertEqual(clients[0].recv(1), b"")
        self.assert_echo(clients[1])
        self.assert_echo(third)

    def test_slow_reader(self):
        client = self.connect()
        client.sendall(request("/large"))
        time.sleep(2)
        status, body = self.response(client)
        self.assertEqual((status, len(body)), (200, 2_000_000))
        self.assertEqual(body, (bytes(range(251)) * (len(body) // 251 + 1))[: len(body)])
        self.assert_echo(client)

    def test_stopped_reader_does_not_hold_the_server(self):
        self.start_fast()
        client = self.connect()
        client.sendall(request("/large"))
        started = time.monotonic()
        with self.connect() as other:
            self.assert_echo(other)
        self.assertLess(time.monotonic() - started, 5)

    def test_server_sends_close_notify(self):
        client = self.connect()
        client.sendall(request("/echo", b"last", "Connection: close"))
        self.assertEqual(self.response(client), (200, b"last"))
        # Without close-notify this raises, because suppress_ragged_eofs is off.
        self.assertEqual(client.recv(1), b"")
        self.assert_ended()

    def test_connection_lost_without_close_notify(self):
        client = self.connect()
        client.sendall(b"GET")
        client.close()
        self.assert_ended()

    def test_allocation_failure_refuses_the_connection(self):
        client = self.connect()
        client.sendall(request("/out-of-memory"))
        self.assertEqual(self.response(client), (200, b""))
        with self.assertRaises(OSError):  # ssl.SSLError or a reset
            self.connect()
        self.assert_echo(client)
        self.assert_ended()


class Esp55ServerTest(EspServerTests, unittest.TestCase):
    SERVER = HOST / "web-esp-server-5.5"


class Esp61ServerTest(EspServerTests, unittest.TestCase):
    SERVER = HOST / "web-esp-server-6.1"


if __name__ == "__main__":
    unittest.main()
