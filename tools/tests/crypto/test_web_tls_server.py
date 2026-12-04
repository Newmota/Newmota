"""The web TLS socket server of Beken and Bouffalo against Python's OpenSSL (no devices)."""

from __future__ import annotations

import os
import socket
import ssl
import subprocess
import threading
import time
import unittest

from newmota.model import ROOT

SERVER = ROOT / "build" / "host" / "web-tls-server"
CLOSE_REQUEST = b"\xff\xff\xff\xff"
RECORD = 16384
# 12 s on the device; the test server's clock runs eight times faster.
HANDSHAKE_LIMIT = 1.5
# Seconds until a test that still waits for the server fails.
TEST_LIMIT = 60


class WebTlsServerTest(unittest.TestCase):
    def setUp(self):
        self.server = subprocess.Popen([SERVER], stdout=subprocess.PIPE, text=True)
        self.addCleanup(self._stop)
        # The end of the server ends every wait for its output or its sockets.
        limit = threading.Timer(TEST_LIMIT, self.server.kill)
        limit.start()
        self.addCleanup(limit.cancel)
        line = self.result()
        self.assertRegex(line, "^port ")
        self.address = ("127.0.0.1", int(line.split()[1]))

    def _stop(self):
        self.server.kill()
        self.server.wait()
        self.server.stdout.close()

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

    def exchange(self, client: ssl.SSLSocket, body: bytes, pause: float = 0) -> None:
        client.sendall(len(body).to_bytes(4, "big") + body)
        time.sleep(pause)
        answer = bytearray()
        while len(answer) < len(body):
            data = client.recv(65536)
            self.assertNotEqual(data, b"", "the server closed the connection")
            answer += data
        self.assertEqual(answer, body)

    def test_selects_tls12_with_forward_secrecy(self):
        client = self.connect()
        self.assertEqual(client.version(), "TLSv1.2")
        self.assertEqual(client.cipher()[0], "ECDHE-ECDSA-AES128-GCM-SHA256")
        client.unwrap()
        self.assertEqual(self.result(), "ended 0")

    def test_certificate_is_valid_for_its_names(self):
        client = self.connect()
        certificate = client.getpeercert(binary_form=True)
        client.unwrap()
        self.assertEqual(self.result(), "ended 0")
        context = ssl.create_default_context(cadata=certificate)
        for name in ("newmota-test", "newmota-test.local", "127.0.0.1"):
            with self.subTest(name=name):
                self.connect(context, server_hostname=name).unwrap()
                self.assertEqual(self.result(), "ended 0")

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
        self.assertEqual(self.result(), "refused")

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
        self.assertEqual(self.result(), "refused")

    def test_stalled_handshake_ends_at_the_limit(self):
        with socket.create_connection(self.address) as client:
            self.assert_dropped_at_limit(client, send_bytes=False)

    def test_trickled_handshake_ends_at_the_limit(self):
        with socket.create_connection(self.address) as client:
            # A ClientHello that fills a record with its padding extension, which arrives byte
            # by byte.
            hello = b"\x03\x03" + bytes(33) + b"\x00\x02\xc0\x2b\x01\x00"
            padding = RECORD - 4 - len(hello) - 6
            hello += (padding + 4).to_bytes(2, "big") + b"\x00\x15" + padding.to_bytes(2, "big")
            client.sendall(b"\x16\x03\x01\x40\x00\x01\x00\x3f\xfc" + hello)
            self.assert_dropped_at_limit(client, send_bytes=True)


if __name__ == "__main__":
    unittest.main()
