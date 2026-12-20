"""The TLS client with pins and CA validation against Python's OpenSSL (no devices)."""

from __future__ import annotations

import hashlib
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

from newmota.model import ROOT

CLIENT = ROOT / "build" / "host" / "tls-client-test"
ANCHORS = ROOT / "build" / "host" / "tls-trust-anchors-test"
OPENSSL = shutil.which("openssl")
LIMIT = 30

# The firmware table in its order, with the SHA-256 of each certificate as published in the
# Common CA Database (https://www.ccadb.org/resources, AllCertificateRecordsCSVFormatv4). The
# certificates are those of https://letsencrypt.org/certificates/.
BUILT_IN_ROOTS = {
    "isrg-root-x1": "96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6",
    "isrg-root-x2": "69729B8E15A86EFC177A57AFB7171DFC64ADD28C2FCA8CF1507E34453CCB1470",
    "root-yr": "E57B7E6F150C419102E8D5C055729FF967B9D1A829BF00CEC89CA604EBF4A86F",
    "root-ye": "E14FFCAD5B0025731006CAA43A121A22D8E9700F4FB9CF852F02A708AA5D5666",
}

# BearSSL's BR_ERR_X509_* values.
EXPIRED, BAD_SERVER_NAME, NOT_TRUSTED = 54, 56, 62


def openssl(*arguments: str, data: bytes | None = None) -> bytes:
    return subprocess.run(
        [OPENSSL, *arguments], input=data, capture_output=True, check=True, timeout=LIMIT
    ).stdout


def certificate(
    directory: Path,
    name: str,
    key_arguments: tuple[str, ...],
    subject: str = "localhost",
    *extensions: str,
) -> tuple[Path, Path]:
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
        f"/CN={subject}",
        *(argument for extension in extensions for argument in ("-addext", extension)),
    )
    return key, cert


def signed_chain(directory: Path, name: str, key_arguments: tuple[str, ...], digest: str):
    """Signs a leaf through an intermediate with an RSA-4096 or P-384 test root."""

    root_key, root_cert = directory / f"{name}.key", directory / f"{name}.crt"
    openssl(
        "req",
        "-x509",
        "-nodes",
        "-newkey",
        *key_arguments,
        "-keyout",
        str(root_key),
        "-out",
        str(root_cert),
        "-days",
        "2",
        "-subj",
        f"/CN={name}",
    )
    root_der = directory / f"{name}.der"
    root_der.write_bytes(openssl("x509", "-in", str(root_cert), "-outform", "der"))
    issuer_key, issuer_cert = root_key, root_cert
    for part in ("intermediate", "leaf"):
        key = directory / f"{name}-{part}.key"
        csr = directory / f"{name}-{part}.csr"
        cert = directory / f"{name}-{part}.crt"
        ext = directory / f"{name}-{part}.ext"
        ext.write_text(
            "basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\n"
            if part == "intermediate"
            else "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
            "extendedKeyUsage=serverAuth\nsubjectAltName=DNS:localhost\n"
        )
        openssl(
            "req",
            "-new",
            "-nodes",
            "-newkey",
            "ec",
            "-pkeyopt",
            "ec_paramgen_curve:P-256",
            "-keyout",
            str(key),
            "-out",
            str(csr),
            "-subj",
            f"/CN={name}-{part}",
        )
        openssl(
            "x509",
            "-req",
            "-in",
            str(csr),
            "-CA",
            str(issuer_cert),
            "-CAkey",
            str(issuer_key),
            "-CAcreateserial",
            "-out",
            str(cert),
            "-days",
            "1",
            f"-{digest}",
            "-extfile",
            str(ext),
        )
        if part == "intermediate":
            issuer_key, issuer_cert = key, cert
        else:
            chain = directory / f"{name}-chain.crt"
            chain.write_bytes(cert.read_bytes() + issuer_cert.read_bytes())
    return (key, chain), root_der


def der_file(cert: Path) -> Path:
    path = cert.with_suffix(".der")
    path.write_bytes(openssl("x509", "-in", str(cert), "-outform", "der"))
    return path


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
        cls.ca_chains = [
            signed_chain(path, "rsa-ca", ("rsa:4096",), "sha256"),
            signed_chain(path, "ec-ca", ("ec", "-pkeyopt", "ec_paramgen_curve:P-384"), "sha384"),
        ]

    @classmethod
    def tearDownClass(cls) -> None:
        cls.directory.cleanup()

    def run_client(self, pair: tuple[Path, Path], *arguments: str) -> tuple[list[str], str]:
        """Serves one connection with pair and returns the client's lines and the server's end.

        server_names keeps the SNI received, or None.
        """
        self.server_names = []

        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(str(pair[1]), str(pair[0]))
        context.sni_callback = lambda _socket, name, _context: self.server_names.append(name)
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
            [str(CLIENT), str(listener.getsockname()[1]), *arguments],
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
        self.assertEqual(self.server_names, [None])  # 127.0.0.1 is no SNI host name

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

    def ca_client(self, pair, root: Path, host="localhost", date=None, user_ca="missing"):
        return self.run_client(
            pair, "ca", str(root), host, str(int(time.time()) if date is None else date), user_ca
        )

    def ca_start(self, root: Path, host: str, date: int, user_ca="missing") -> list[str]:
        """Runs a client that must refuse to start, so nothing listens."""

        result = subprocess.run(
            [str(CLIENT), "0", "ca", str(root), host, str(date), str(user_ca)],
            capture_output=True,
            text=True,
            timeout=LIMIT,
            check=True,
        )
        return result.stdout.splitlines()

    def assert_accepted(self, pair, *arguments, **options) -> None:
        lines, server = self.ca_client(pair, *arguments, **options)
        self.assertEqual(lines[:2], [f"key {key_pin(pair[1])}", "connected"])
        self.assertEqual(lines[2:5], ["pending 1", "pending 0", "exchanged"])
        self.assertEqual(server, "clean")

    def assert_refused(self, error: int, pair, *arguments, **options) -> None:
        """The leaf's key is reported for pinning whatever the reason was."""

        lines, server = self.ca_client(pair, *arguments, **options)
        self.assertEqual(lines[:2], [f"key {key_pin(pair[1])}", f"failed {error}"])
        self.assertTrue(server.startswith("error"), server)

    def test_ca_chains(self):
        for pair, root in self.ca_chains:
            with self.subTest(root=root):
                self.assert_accepted(pair, root)
                self.assertEqual(self.server_names, ["localhost"])

    def test_ca_refuses_untrusted_chains(self):
        (rsa_pair, rsa_root), (ec_pair, ec_root) = self.ca_chains
        self.assert_refused(NOT_TRUSTED, self.rsa, rsa_root)
        self.assert_refused(NOT_TRUSTED, rsa_pair, ec_root)
        self.assert_refused(NOT_TRUSTED, ec_pair, rsa_root)
        leaf_only = rsa_pair[1].with_name("rsa-ca-leaf.crt")
        self.assert_refused(NOT_TRUSTED, (rsa_pair[0], leaf_only), rsa_root)

    def test_ca_refuses_other_host_and_dates(self):
        pair, root = self.ca_chains[0]
        now = int(time.time())
        self.assert_refused(BAD_SERVER_NAME, pair, root, "wrong.example")
        self.assert_refused(EXPIRED, pair, root, date=now + 3 * 86400)
        self.assert_refused(EXPIRED, pair, root, date=now - 3 * 86400)

    def test_ca_matches_an_ip_host_as_text(self):
        key = ("ec", "-pkeyopt", "ec_paramgen_curve:P-256")
        address = "127.0.0.1"
        path = Path(self.directory.name)
        for name, subject, extensions, accepted in (
            ("ip-dns", "broker", ("subjectAltName=DNS:127.0.0.1",), True),
            ("ip-cn", address, (), True),
            ("ip-san", "broker", ("subjectAltName=IP:127.0.0.1",), False),
            ("ip-none", "broker", ("subjectAltName=DNS:broker",), False),
        ):
            with self.subTest(name=name):
                pair = certificate(path, name, key, subject, *extensions)
                root = der_file(pair[1])
                if accepted:
                    self.assert_accepted(pair, root, address)
                else:
                    self.assert_refused(BAD_SERVER_NAME, pair, root, address)
                self.assertEqual(self.server_names, [None])

    def test_ca_needs_time_and_a_host(self):
        root = self.ca_chains[0][1]
        self.assertEqual(self.ca_start(root, "localhost", 0), ["start failed 3"])
        self.assertEqual(self.ca_start(root, "", int(time.time())), ["start failed 2"])

    def test_user_ca_extends_the_built_in_roots(self):
        (rsa_pair, rsa_root), (ec_pair, ec_root) = self.ca_chains
        path = Path(self.directory.name)
        rsa_pem, ec_pem = path / "rsa-ca.crt", path / "ec-ca.crt"
        self.assert_accepted(ec_pair, rsa_root, user_ca=str(ec_pem))
        self.assert_accepted(rsa_pair, rsa_root, user_ca=str(ec_pem))
        self.assert_accepted(rsa_pair, ec_root, user_ca=str(rsa_pem))
        # No final newline, CRLF lines and text before the certificate, as openssl -text writes.
        loose = path / "loose.pem"
        loose.write_bytes(b"Root\r\n" + ec_pem.read_bytes().strip().replace(b"\n", b"\r\n"))
        self.assert_accepted(ec_pair, rsa_root, user_ca=str(loose))
        self.assert_refused(NOT_TRUSTED, self.rsa, rsa_root, user_ca=str(ec_pem))
        self.assert_refused(BAD_SERVER_NAME, ec_pair, rsa_root, "other", user_ca=str(ec_pem))

    def test_user_ca_may_be_the_broker_certificate(self):
        root = self.ca_chains[0][1]
        key = ("ec", "-pkeyopt", "ec_paramgen_curve:P-256")
        for authority in ("TRUE", "FALSE"):
            with self.subTest(authority=authority):
                pair = certificate(
                    Path(self.directory.name),
                    f"broker-{authority}",
                    key,
                    "localhost",
                    f"basicConstraints=critical,CA:{authority}",
                )
                user_ca, later = str(pair[1]), int(time.time()) + 3 * 86400
                self.assert_accepted(pair, root, user_ca=user_ca)
                self.assert_refused(BAD_SERVER_NAME, pair, root, "other", user_ca=user_ca)
                self.assert_refused(EXPIRED, pair, root, date=later, user_ca=user_ca)

    def test_unusable_user_ca_fails_with_a_log_line(self):
        pair, root = self.ca_chains[0]
        text = (Path(self.directory.name) / "ec-ca.crt").read_bytes()
        body = text.splitlines(keepends=True)
        for name, content in (
            ("empty", b""),
            ("text", b"no certificate\n"),
            ("key", pair[0].read_bytes()),
            ("two", text + text),
            ("cut", b"".join(body[:-1])),
            ("damaged", b"".join(body[:2] + body[3:])),
            ("large", text + b"#" * 4096),
        ):
            with self.subTest(name=name):
                file = Path(self.directory.name) / "unusable.pem"
                file.write_bytes(content)
                lines = self.ca_start(root, "localhost", int(time.time()), file)
                self.assertEqual(
                    lines,
                    [
                        "log TLS: /ca.pem is not one readable PEM certificate of at most 4096 bytes",
                        "start failed 2",
                    ],
                )
        largest = Path(self.directory.name) / "largest.pem"
        largest.write_bytes(text + b"#" * (4096 - len(text)))
        self.assert_accepted(self.ca_chains[1][0], root, user_ca=str(largest))


@unittest.skipUnless(OPENSSL and ANCHORS.is_file(), "needs openssl and make test-crypto")
class TrustAnchorTests(unittest.TestCase):
    def test_built_in_roots_match_their_published_certificates(self):
        with tempfile.TemporaryDirectory() as directory:
            files = []
            for name, fingerprint in BUILT_IN_ROOTS.items():
                pem = Path(__file__).with_name("trust_anchors") / f"{name}.pem"
                der = ssl.PEM_cert_to_DER_cert(pem.read_text())
                self.assertEqual(hashlib.sha256(der).hexdigest().upper(), fingerprint, name)
                files.append(Path(directory) / f"{name}.der")
                files[-1].write_bytes(der)
            result = subprocess.run(
                [str(ANCHORS), *map(str, files)],
                capture_output=True,
                text=True,
                timeout=LIMIT,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
