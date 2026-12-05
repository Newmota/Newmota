"""The TLS client with public-key pins against Python's OpenSSL (no devices)."""

from __future__ import annotations

import hashlib
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

from newmota.model import ROOT

CLIENT = ROOT / "build" / "host" / "tls-client-test"
OPENSSL = shutil.which("openssl")
LIMIT = 30


def openssl(*arguments: str, data: bytes | None = None) -> bytes:
    return subprocess.run(
        [OPENSSL, *arguments], input=data, capture_output=True, check=True, timeout=LIMIT
    ).stdout


def certificate(directory: Path, name: str, key_arguments: tuple[str, ...]) -> tuple[Path, Path]:
    """Creates a self-signed leaf, as a user would for a test broker."""

    key, cert = directory / f"{name}.key", directory / f"{name}.crt"
    openssl(
        "req",
        "-x509",
        "-nodes",
        "-newkey",
        *key_arguments,
        "-keyout",
        str(key),
        "-out",
        str(cert),
        "-days",
        "2",
        "-subj",
        "/CN=localhost",
    )
    return key, cert


def key_pin(cert: Path) -> str:
    """The value documented for MqttFingerprint: SHA-256 over the leaf's SPKI DER."""

    public = openssl("x509", "-pubkey", "-noout", "-in", str(cert))
    return hashlib.sha256(openssl("pkey", "-pubin", "-outform", "der", data=public)).hexdigest()


@unittest.skipUnless(OPENSSL and CLIENT.is_file(), "needs openssl and make test-crypto")
class TlsClientKeyPinTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.directory = tempfile.TemporaryDirectory()
        path = Path(cls.directory.name)
        cls.ec = certificate(path, "ec", ("ec", "-pkeyopt", "ec_paramgen_curve:P-256"))
        cls.rsa = certificate(path, "rsa", ("rsa:2048",))

    @classmethod
    def tearDownClass(cls) -> None:
        cls.directory.cleanup()

    def run_client(self, pair: tuple[Path, Path], pin1: str, pin2: str) -> tuple[list[str], str]:
        """Serves one connection with pair and returns the client's lines and the server's end."""

        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(str(pair[1]), str(pair[0]))
        listener = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(listener.close)
        listener.settimeout(LIMIT)
        outcome = []

        def serve() -> None:
            connection, _ = listener.accept()
            connection.settimeout(LIMIT)
            try:
                with context.wrap_socket(connection, server_side=True) as client:
                    client.sendall(b"A" * 1000)
                    received = b""
                    while len(received) < 4:
                        received += client.recv(4 - len(received))
                    client.sendall(b"ok" if received == b"done" else b"no")
                    client.unwrap()  # needs the client's close_notify
                    outcome.append("clean")
            except (ssl.SSLError, OSError) as error:
                outcome.append(f"error {error}")

        thread = threading.Thread(target=serve)
        thread.start()
        result = subprocess.run(
            [str(CLIENT), str(listener.getsockname()[1]), pin1, pin2],
            capture_output=True,
            text=True,
            timeout=LIMIT,
            check=False,
        )
        thread.join(LIMIT)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout.split("\n"), outcome[0] if outcome else ""

    def test_ecdsa_leaf_matches_slot_one(self):
        pin = key_pin(self.ec[1])
        lines, server = self.run_client(self.ec, pin, "-")
        self.assertEqual(
            lines[:6], [f"key {pin}", "connected", "pending 1", "pending 0", "exchanged", ""]
        )
        self.assertEqual(server, "clean")

    def test_rsa_leaf_matches_slot_two(self):
        pin = key_pin(self.rsa[1])
        lines, server = self.run_client(self.rsa, key_pin(self.ec[1]), pin)
        self.assertEqual(lines[:2], [f"key {pin}", "connected"])
        self.assertEqual(server, "clean")

    def test_other_key_is_refused_and_reported(self):
        lines, server = self.run_client(self.rsa, key_pin(self.ec[1]), "-")
        self.assertEqual(lines[0], f"key {key_pin(self.rsa[1])}")
        self.assertRegex(lines[1], "^failed [1-9]")
        self.assertTrue(server.startswith("error"), server)

    def test_certificate_pin_still_works(self):
        der = ssl.PEM_cert_to_DER_cert(self.rsa[1].read_text())
        lines, server = self.run_client(self.rsa, hashlib.sha256(der).hexdigest(), "cert")
        self.assertEqual(lines[0], "connected")
        self.assertEqual(server, "clean")
        lines, server = self.run_client(self.rsa, key_pin(self.rsa[1]), "cert")
        self.assertRegex(lines[0], "^failed [1-9]")

    def test_empty_slots_are_refused(self):
        lines, server = self.run_client(self.ec, "-", "-")
        self.assertEqual(lines[0], f"key {key_pin(self.ec[1])}")
        self.assertRegex(lines[1], "^failed [1-9]")
        self.assertTrue(server.startswith("error"), server)


if __name__ == "__main__":
    unittest.main()
