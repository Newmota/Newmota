"""The camera's WebRTC session against an ICE, DTLS and SRTP peer of other code.

The peer is this script with OpenSSL's s_client behind it: the script sends the STUN requests,
relays the DTLS handshake, whose messages it can lose, repeat, reorder, split and join, and decrypts
SRTP and SRTCP with the keys that OpenSSL exports.
"""

from __future__ import annotations

import binascii
import hashlib
import hmac
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from collections.abc import Callable
from pathlib import Path

from newmota.model import ROOT

OPENSSL = shutil.which("openssl")
SERVER = ROOT / "build/host/camera-webrtc-test"
PORT = 5005
MAGIC = 0x2112A442
VIDEO = """m=video 9 UDP/TLS/RTP/SAVPF 96 102 103\r
a=rtpmap:96 VP8/90000\r
a=rtpmap:102 H264/90000\r
a=fmtp:102 profile-level-id=42001f;packetization-mode=0\r
a=rtpmap:103 H264/90000\r
a=fmtp:103 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r
a=recvonly\r
"""
AUDIO = "m=audio 9 UDP/TLS/RTP/SAVPF 109\r\na=rtpmap:109 opus/48000/2\r\n"
DATA = "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=sctp-port:5000\r\n"
CERTIFICATE, KEY_EXCHANGE, VERIFY, CHANGE, FINISHED = 11, 16, 15, "change", "finished"
Mangle = Callable[[bytes], list[bytes]]


def sdp(*sections: tuple[str, str], head: str = "", group: str | None = None) -> str:
    """Join media sections, each with its mid, below a session part."""

    mids = " ".join(mid for _, mid in sections) if group is None else group
    text = "v=0\r\n" + (f"a=group:BUNDLE {mids}\r\n" if mids else "") + head
    return text + "".join(f"{lines}a=mid:{mid}\r\n" for lines, mid in sections)


def outline(text: str) -> list[str]:
    """The lines of an SDP that tell its structure."""

    return re.findall(r"^(?:m=|a=mid|a=group|a=inactive|a=sendonly)[^\r]*", text, re.MULTILINE)


def records(datagram: bytes) -> list[bytes]:
    """Split a datagram into its DTLS records."""

    found = []
    while datagram:
        size = 13 + int.from_bytes(datagram[11:13], "big")
        found.append(datagram[:size])
        datagram = datagram[size:]
    return found


def content(record: bytes) -> int | str:
    """The handshake message in a record, or what else it is."""

    if record[0] == 20:
        return CHANGE
    return FINISHED if record[3:5] == b"\0\1" else record[13]


def record_of(like: bytes, body: bytes) -> bytes:
    return like[:11] + struct.pack(">H", len(body)) + body


def lose(what: int | str) -> Mangle:
    """Lose the first record with this content."""

    left = [what]

    def mangle(data: bytes) -> list[bytes]:
        kept = []
        for record in records(data):
            if left and content(record) == left[0]:
                left.clear()
            else:
                kept.append(record)
        return [b"".join(kept)] if kept else []

    return mangle


def split(data: bytes) -> list[bytes]:
    """Cut each plain handshake message into fragments with a datagram each, and repeat them."""

    parts = []
    for record in records(data):
        if isinstance(content(record), str):
            parts.append(record)
            continue
        head, body = record[13:19], record[25:]
        start = int.from_bytes(record[19:22], "big")
        for at in range(0, len(body), 50):
            part = body[at : at + 50]
            place = (start + at).to_bytes(3, "big") + len(part).to_bytes(3, "big")
            parts += [record_of(record, head + place + part)] * 2
    return parts


def whole_flight(change: Callable[[list[bytes]], list[bytes]], times: int) -> Mangle:
    """Hold the client's flight back until its Finished, then send what @p change makes of it."""

    held: list[bytes] = []
    left = [times]

    def mangle(data: bytes) -> list[bytes]:
        if left[0] == 0 or content(records(data)[0]) == 1:
            return [data]
        held.extend(records(data))
        if content(held[-1]) != FINISHED:
            return []
        left[0] -= 1
        flight, held[:] = held[:], []
        return change(flight)

    return mangle


def reshape_hello(number: int, change: Callable[[list[bytes]], list[bytes]]) -> Mangle:
    """Hold the fragments of a ClientHello back, the first or the one with the cookie, until its
    end. Then send what @p change makes of them, once."""

    held: list[bytes] = []
    left = [1]

    def mangle(data: bytes) -> list[bytes]:
        if not left or content(data) != 1 or int.from_bytes(data[17:19], "big") != number:
            return [data]
        held.append(data)
        total, start, part = (int.from_bytes(data[at : at + 3], "big") for at in (14, 19, 22))
        if start + part != total:
            return []
        left.clear()
        return change(held)

    return mangle


def join(flight: list[bytes]) -> list[bytes]:
    """One record with all plain messages, as BoringSSL packs them, and one datagram."""

    plain = [record for record in flight if isinstance(content(record), int)]
    rest = [record for record in flight if isinstance(content(record), str)]
    return [record_of(plain[0], b"".join(r[13:] for r in plain)) + b"".join(rest)]


def forge(flight: list[bytes]) -> list[bytes]:
    """The flight with ChangeCipherSpec and a false encrypted record before each message."""

    change = bytes.fromhex("14fefd0000000000000099000101")
    false = bytes.fromhex("16fefd00010000000000090030") + bytes(48)
    return [packet for record in flight for packet in (change + false, record)]


def expose(flight: list[bytes]) -> list[bytes]:
    """The flight with a Finished that is not encrypted before the real one."""

    verify = next(record for record in flight if content(record) == VERIFY)
    sequence = int.from_bytes(verify[17:19], "big") + 1
    body = struct.pack(">B3xH6x", 20, sequence)
    return [*flight[:-1], record_of(verify, body), flight[-1]]


def damage(flight: list[bytes]) -> list[bytes]:
    """The flight with another signature in its CertificateVerify."""

    return [r[:-1] + bytes([r[-1] ^ 1]) if content(r) == VERIFY else r for r in flight]


def aes_ctr(key: bytes, counter: bytes, data: bytes) -> bytes:
    """AES-128 in counter mode by OpenSSL."""

    return subprocess.run(
        [OPENSSL, "enc", "-aes-128-ctr", "-K", key.hex(), "-iv", counter.hex()],
        input=data,
        capture_output=True,
        check=True,
    ).stdout


class SrtpKeys:
    """The session keys of RFC 3711 section 4.3 for one direction."""

    def __init__(self, master: bytes, salt: bytes) -> None:
        def derive(label: int, size: int) -> bytes:
            block = bytearray(salt + b"\0\0")
            block[7] ^= label
            return aes_ctr(master, bytes(block), bytes(size))

        self.rtp = derive(0, 16), derive(1, 20), derive(2, 14)
        self.rtcp = derive(3, 16), derive(4, 20), derive(5, 14)

    @staticmethod
    def crypt(keys: tuple[bytes, bytes, bytes], ssrc: int, index: int, data: bytes) -> bytes:
        nonce = int.from_bytes(keys[2] + b"\0\0", "big") ^ (ssrc << 64) ^ (index << 16)
        return aes_ctr(keys[0], nonce.to_bytes(16, "big"), data)

    def open_rtp(self, packet: bytes, roc: int) -> bytes | None:
        body, tag = packet[:-10], packet[-10:]
        if hmac.digest(self.rtp[1], body + struct.pack(">I", roc), "sha1")[:10] != tag:
            return None
        sequence, _, ssrc = struct.unpack(">HII", packet[2:12])
        return self.crypt(self.rtp, ssrc, roc << 16 | sequence, body[12:])

    def open_rtcp(self, packet: bytes) -> bytes | None:
        body, tag = packet[:-10], packet[-10:]
        if hmac.digest(self.rtcp[1], body, "sha1")[:10] != tag:
            return None
        ssrc = struct.unpack(">I", packet[4:8])[0]
        index = struct.unpack(">I", body[-4:])[0]
        assert index >> 31
        return body[:8] + self.crypt(self.rtcp, ssrc, index & 0x7FFFFFFF, body[8:-4])

    def seal_rtcp(self, packet: bytes, index: int) -> bytes:
        ssrc = struct.unpack(">I", packet[4:8])[0]
        body = packet[:8] + self.crypt(self.rtcp, ssrc, index, packet[8:])
        body += struct.pack(">I", index | 1 << 31)
        return body + hmac.digest(self.rtcp[1], body, "sha1")[:10]


class Viewer:
    """One browser: an ICE client in front of OpenSSL's DTLS client."""

    def __init__(self, text: str) -> None:
        self.ufrag = re.search(r"a=ice-ufrag:(\S+)", text)[1]
        self.password = re.search(r"a=ice-pwd:(\S+)", text)[1].encode()
        self.fingerprint = re.search(r"a=fingerprint:sha-256 (\S+)", text)[1]
        self.camera = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.camera.connect(("127.0.0.1", PORT))
        self.camera.settimeout(5)
        self.relay = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.relay.bind(("127.0.0.1", 0))
        self.media: list[bytes] = []
        self.dtls = None

    def stun(self, nominate: bool = True) -> tuple[bytes, bytes]:
        """Send a Binding request as an ICE client. Return its transaction ID and the answer."""

        transaction = hashlib.sha256(str(time.monotonic_ns()).encode()).digest()[:12]
        name = f"{self.ufrag}:peer".encode()
        padded = name + bytes(-len(name) % 4)
        attributes = struct.pack(">HH", 6, len(name)) + padded
        if nominate:
            attributes += struct.pack(">HH", 0x25, 0)
        head = struct.pack(">HHI", 1, len(attributes) + 24, MAGIC) + transaction
        digest = hmac.digest(self.password, head + attributes, "sha1")
        self.camera.send(head + attributes + struct.pack(">HH", 8, 20) + digest)
        return transaction, self.camera.recv(2048)

    def handshake(
        self, identity: Path | None, mangle: Mangle, protocol: tuple[str, ...] = ("-dtls1_2",)
    ) -> SrtpKeys:
        """Run DTLS through the ICE socket and return the keys of the camera's direction.

        @p identity is a PEM file with certificate and key. An error has OpenSSL's output.
        """

        self.dtls = subprocess.Popen(
            [
                OPENSSL,
                "s_client",
                "-mtu",  # Fragments the ClientHello, as a post-quantum key share does.
                "256",
                *protocol,
                "-legacy_server_connect",  # Browsers also connect without RFC 5746.
                "-connect",
                f"127.0.0.1:{self.relay.getsockname()[1]}",
                "-use_srtp",
                "SRTP_AES128_CM_SHA1_80",
                "-keymatexport",
                "EXTRACTOR-dtls_srtp",
                "-keymatexportlen",
                "60",
                "-showcerts",
                *(["-cert", str(identity), "-key", str(identity)] if identity else []),
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        client: list[tuple[str, int]] = []

        def to_camera() -> None:
            while True:
                try:
                    data, address = self.relay.recvfrom(4096)
                except OSError:
                    return
                client[:] = [address]
                for packet in mangle(data):
                    self.camera.send(packet)

        def from_camera() -> None:
            while True:
                try:
                    data = self.camera.recv(4096)
                except OSError:
                    return
                if 20 <= data[0] <= 63:
                    self.relay.sendto(data, client[0])
                else:
                    self.media.append(data)

        self.camera.settimeout(None)
        for target in (to_camera, from_camera):
            threading.Thread(target=target, daemon=True).start()
        output, match = "", None
        for raw in self.dtls.stdout:
            output += raw.decode(errors="replace")
            if match := re.search(r"Keying material: ([0-9A-F]{120})", output):
                break
        if not match or "alert number" in output:  # OpenSSL has material after an alert, too.
            raise AssertionError(output)
        self.output = output
        certificate = re.search(r"-----BEGIN.*?END CERTIFICATE-----", output, re.DOTALL)[0]
        der = binascii.a2b_base64("".join(certificate.splitlines()[1:-1]))
        assert hashlib.sha256(der).digest().hex(":").upper() == self.fingerprint
        material = bytes.fromhex(match[1])
        # Keys of client and server, then their salts. The camera is the server.
        self.own = SrtpKeys(material[:16], material[32:46])
        return SrtpKeys(material[16:32], material[46:60])

    def receive(self, count: int) -> list[bytes]:
        """Wait for @p count media packets."""

        end = time.monotonic() + 5
        while len(self.media) < count and time.monotonic() < end:
            time.sleep(0.01)
        packets, self.media[:] = self.media[:], []
        return packets

    def close(self) -> None:
        if self.dtls:
            self.dtls.kill()
            self.dtls.communicate()
        for item in (self.camera, self.relay):
            item.close()


@unittest.skipUnless(OPENSSL and SERVER.is_file(), "needs openssl and make test-crypto")
class CameraWebRtcTest(unittest.TestCase):
    """Offer and answer, the handshake, and the media of the camera's one session."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.files = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.files.cleanup)
        cls.identity, cls.fingerprint = cls.certificate("viewer", "EC", "P-256")
        cls.offer = sdp((VIDEO, "0"), (AUDIO, "1"), head=cls.fingerprint)

    @classmethod
    def certificate(cls, name: str, kind: str, curve: str) -> tuple[Path, str]:
        """Make a viewer's key with its certificate, and the fingerprint line of its SDP."""

        path = Path(cls.files.name) / name
        command = f"req -x509 -nodes -newkey {kind} -pkeyopt ec_paramgen_curve:{curve} -subj /CN=v"
        made = subprocess.run(
            [OPENSSL, *command.split(), "-keyout", "-", "-out", "-"],
            capture_output=True,
            check=True,
        ).stdout.decode()
        path.write_text(made)
        pem = re.search(r"-----BEGIN CERTIFICATE-----(.*?)-----END", made, re.DOTALL)[1]
        digest = hashlib.sha256(binascii.a2b_base64(pem)).digest().hex(":").upper()
        return path, f"a=fingerprint:sha-256 {digest}\r\n"

    def setUp(self) -> None:
        self.server = subprocess.Popen([SERVER], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.directory = tempfile.TemporaryDirectory()
        self.viewers: list[Viewer] = []

    def tearDown(self) -> None:
        for viewer in self.viewers:
            viewer.close()
        self.server.stdin.close()
        self.assertEqual(self.server.wait(5), 0)
        self.server.stdout.close()
        self.directory.cleanup()

    def command(self, name: str, text: str | None = None) -> str:
        """Run one command of the server and return what it prints."""

        if text is not None:
            path = Path(self.directory.name) / "sdp"
            path.write_text(text, newline="")
            name += f" {path}"
        self.server.stdin.write(name.encode() + b"\n")
        self.server.stdin.flush()
        return b"".join(iter(self.server.stdout.readline, b".\n")).decode()

    def viewer(self, text: str) -> Viewer:
        viewer = Viewer(text)
        self.viewers.append(viewer)
        return viewer

    def connect(
        self,
        text: str,
        mangle: Mangle = lambda data: [data],
        identity: Path | None = None,
        protocol: tuple[str, ...] = ("-dtls1_2",),
    ) -> tuple[Viewer, SrtpKeys]:
        viewer = self.viewer(text)
        transaction, answer = viewer.stun()
        self.assertEqual(answer[:8], struct.pack(">HHI", 0x0101, 44, MAGIC))
        self.assertEqual(answer[8:20], transaction)
        address = struct.pack(">HHBBH", 0x20, 8, 0, 1, viewer.camera.getsockname()[1] ^ 0x2112)
        address += struct.pack(">I", 0x7F000001 ^ MAGIC)
        self.assertEqual(answer[20:32], address)
        signed = answer[:2] + struct.pack(">H", 36) + answer[4:32]
        self.assertEqual(answer[36:56], hmac.digest(viewer.password, signed, "sha1"))
        crc = binascii.crc32(answer[:56]) ^ 0x5354554E
        self.assertEqual(answer[56:], struct.pack(">HHI", 0x8028, 4, crc))
        return viewer, viewer.handshake(identity or self.identity, mangle, protocol)

    def assert_silent(self, viewer: Viewer) -> None:
        """The camera sends nothing to this address."""

        viewer.camera.settimeout(0.2)
        self.assertRaises(TimeoutError, viewer.camera.recv, 2048)
        viewer.camera.settimeout(5)

    def check_media(self, viewer: Viewer, keys: SrtpKeys, video_type: int) -> None:
        """Receive one round of frames and compare it with what the server sent."""

        self.assertEqual(self.command("send").split()[0], "1")
        packets = viewer.receive(9)
        reports = [p for p in packets if p[1] == 200]
        video = [p for p in packets if p[1] & 0x7F == video_type]
        audio = [p for p in packets if p[1] & 0x7F == 109]
        self.assertEqual((len(reports), len(video), len(audio)), (2, 6, 1))

        start = struct.unpack(">H", video[0][2:4])[0]
        units, times, markers = [], [], []
        for number, packet in enumerate(video):
            sequence, stamp = struct.unpack(">HI", packet[2:8])
            self.assertEqual(sequence, (start + number) & 0xFFFF)
            payload = keys.open_rtp(packet, (start + number) >> 16)
            self.assertIsNotNone(payload)
            times.append(stamp)
            markers.append(packet[1] >> 7)
            if payload[0] & 0x1F == 28:  # FU-A
                if payload[1] & 0x80:
                    units.append(bytes([payload[0] & 0xE0 | payload[1] & 0x1F]))
                units[-1] += payload[2:]
                self.assertEqual(payload[1] >> 6 & 1, packet[1] >> 7)
            else:
                units.append(payload)
        counting = bytes(i % 251 + 1 for i in range(3000))
        self.assertEqual(units[:2], [bytes.fromhex("674200298d01"), bytes.fromhex("68ca43")])
        self.assertEqual(units[2:], [b"\x65" + counting[1:], b"\x41" + counting[1:500]])
        self.assertEqual(markers, [0, 0, 0, 0, 1, 1])
        self.assertEqual({(t - times[0]) & 0xFFFFFFFF for t in times[:5]}, {0})
        self.assertEqual((times[5] - times[0]) & 0xFFFFFFFF, 4500)
        sequence = struct.unpack(">H", audio[0][2:4])[0]
        self.assertEqual(keys.open_rtp(audio[0], 0), bytes([8, 1, 2, 3]), sequence)

        # The first reports say how far each track is; both use one clock.
        clocks = []
        for packet in reports:
            report = keys.open_rtcp(packet)
            self.assertIsNotNone(report)
            seconds, _, stamp, sent, octets = struct.unpack(">IIIII", report[8:28])
            clocks.append(seconds)
            if report[4:8] == video[0][8:12]:
                self.assertEqual((stamp, sent), (times[0], 5))
                self.assertEqual(octets, sum(len(p) - 22 for p in video[:5]))
            else:
                self.assertEqual((sent, octets), (1, 4))
        self.assertLessEqual(max(clocks) - min(clocks), 1)

    def test_answer_media_and_reload(self) -> None:
        answer = self.command("answer", self.offer)
        self.assertIn("m=video 5005 UDP/TLS/RTP/SAVPF 103\r\n", answer)
        self.assertIn(
            "a=fmtp:103 packetization-mode=1;profile-level-id=420029;"
            "sprop-parameter-sets=Z0IAKY0B,aMpD\r\n",
            answer,
        )
        self.assertIn("a=setup:passive\r\n", answer)
        self.assertIn("a=rtpmap:109 opus/48000/2\r\n", answer)
        self.assertIn("a=candidate:1 1 udp 2130706431 127.0.0.1 5005 typ host\r\n", answer)
        self.assertEqual(self.command("send").split()[0], "0")
        viewer, keys = self.connect(answer)
        self.check_media(viewer, keys, 103)

        # A picture loss indication asks the encoder for a keyframe, once.
        asked = int(self.command("send").split()[1])
        loss = viewer.own.seal_rtcp(struct.pack(">BBHII", 0x81, 206, 2, 1, 2), 1)
        viewer.camera.send(loss)
        viewer.camera.send(loss[:-1] + bytes([loss[-1] ^ 1]))
        time.sleep(0.2)
        self.assertEqual(int(self.command("send").split()[1]), asked + 1)

        # A reload of the page while the camera sends: new credentials, keys and a new viewer.
        again = self.command("answer", self.offer)
        self.assertNotEqual(re.search("ice-pwd.*", again)[0], re.search("ice-pwd.*", answer)[0])
        self.assertEqual(self.command("send").split()[0], "0")
        viewer, keys = self.connect(again)
        self.check_media(viewer, keys, 103)

        # A restart of the camera ends the session and gives it another certificate.
        self.command("stop")
        self.assertEqual(self.command("send").split()[0], "0")
        self.assertEqual(self.command("answer", self.offer), "")
        self.assertEqual(self.command("start"), "1\n")
        self.assertEqual(self.command("send").split()[0], "0")
        restarted = self.command("answer", self.offer)
        prints = [re.search("a=fingerprint.*", text)[0] for text in (answer, again, restarted)]
        self.assertEqual(prints[0], prints[1])
        self.assertNotEqual(prints[1], prints[2])
        viewer, keys = self.connect(restarted)
        self.check_media(viewer, keys, 103)

    def test_feedback_senders(self) -> None:
        """A browser reports each track under its own SSRC, and each SSRC counts its reports."""

        viewer, keys = self.connect(self.command("answer", self.offer))
        self.check_media(viewer, keys, 103)
        first, second, third = 0x1111, 0x2222, 0x3333

        def loss(ssrc: int, index: int) -> bytes:
            return viewer.own.seal_rtcp(struct.pack(">BBHII", 0x81, 206, 2, ssrc, 2), index)

        def asked(packet: bytes) -> int:
            """The keyframes that this packet asks for."""

            before = int(self.command("send").split()[1])
            viewer.camera.send(packet)
            time.sleep(0.1)
            return int(self.command("send").split()[1]) - before

        for ssrc, index, count in (
            (first, 5, 1),
            (second, 1, 1),  # below the other's index
            (first, 5, 0),
            (second, 1, 0),
            (second, 5, 1),
            (first, 6, 1),
            (second, 5, 0),
            (first, 4, 0),
        ):
            with self.subTest(ssrc=ssrc, index=index):
                self.assertEqual(asked(loss(ssrc, index)), count)
        # Senders without the key take no place of the two.
        for ssrc in (third, third + 1):
            self.assertEqual(asked(loss(ssrc, 9)[:-1] + b"?"), 0)
        self.assertEqual(asked(loss(first, 6)), 0)
        self.assertEqual(asked(loss(second, 5)), 0)
        # One more sender is heard, and the others still are.
        for ssrc, index in ((third, 1), (first, 7), (second, 6), (third, 2)):
            with self.subTest(ssrc=ssrc, index=index):
                self.assertEqual(asked(loss(ssrc, index)), 1)

        # The next session counts anew.
        viewer, keys = self.connect(self.command("answer", self.offer))
        self.check_media(viewer, keys, 103)
        self.assertEqual(asked(loss(first, 1)), 1)

    def test_h264_profile(self) -> None:
        """The encoder's Baseline goes to a Baseline type if the viewer has one."""

        def video(*formats: tuple[int, int, str]) -> str:
            types = " ".join(str(number) for number, _, _ in formats)
            return f"m=video 9 UDP/TLS/RTP/SAVPF {types}\r\n" + "".join(
                f"a=rtpmap:{number} H264/90000\r\na=fmtp:{number} level-asymmetry-allowed=1;"
                f"packetization-mode={mode};profile-level-id={profile}\r\n"
                for number, mode, profile in formats
            )

        high, main = (96, 1, "640c1f"), (97, 1, "4d001f")
        for name, formats, taken in (
            ("Baseline last", (high, (98, 0, "42e01f"), main, (99, 1, "42e01f")), 99),
            ("upper case", (high, (99, 1, "42E01F"), (100, 1, "42001F")), 99),
            ("High alone", (high,), 96),
            ("no Baseline", (main, high), 97),
            ("Baseline in mode 0 only", ((98, 0, "42e01f"), high, main), 96),
            ("mode 0 alone", ((95, 0, "640c1f"), (98, 0, "42e01f")), 95),
        ):
            with self.subTest(name):
                answer = self.command("answer", sdp((video(*formats), "0"), head=self.fingerprint))
                self.assertIn(f"m=video 5005 UDP/TLS/RTP/SAVPF {taken}\r\n", answer)
                self.assertIn(f"a=fmtp:{taken} packetization-mode=1;profile-level-id=42", answer)

    def test_offer(self) -> None:
        reply = self.offer.replace("v=0\r\n", "v=0\r\na=setup:active\r\n")
        self.assertEqual(self.command("accept", reply), "0\n")
        offer = self.command("offer")
        self.assertIn("a=setup:actpass\r\n", offer)
        self.assertIn("c=IN IP4 127.0.0.1\r\n", offer)
        self.assertIn("a=group:BUNDLE 0 1\r\n", offer)
        passive = reply.replace("setup:active", "setup:passive")
        self.assertEqual(self.command("accept", passive), "0\n")
        self.assertEqual(self.command("accept", reply.replace(self.fingerprint, "")), "0\n")
        self.assertEqual(self.command("accept", reply), "1\n")
        viewer, keys = self.connect(offer)
        self.check_media(viewer, keys, 103)
        self.assertEqual(self.command("answer", "no SDP"), "")

    def test_offer_answered_without_audio(self) -> None:
        offer = self.command("offer")
        rejected = AUDIO.replace("audio 9", "audio 0")
        reply = sdp((VIDEO, "0"), (rejected, "1"), head=self.fingerprint, group="0")
        self.assertEqual(self.command("accept", reply), "1\n")
        self.check_video_only(*self.connect(offer))

    def check_video_only(self, viewer: Viewer, keys: SrtpKeys) -> None:
        """The six packets and the report of the video, and no sound."""

        self.assertEqual(self.command("send").split()[0], "0")
        packets = viewer.receive(7)
        self.assertEqual([p[1] & 0x7F for p in packets if p[1] != 200], [103] * 6)
        self.assertEqual(len(packets), 7)
        self.assertIsNotNone(keys.open_rtp(packets[0], 0))

    def test_sections(self) -> None:
        head = self.fingerprint
        ours = "UDP/TLS/RTP/SAVPF"
        data = ["m=application 0 UDP/DTLS/SCTP webrtc-datachannel", "a=inactive"]

        # The answer has the offer's sections and names, here with audio first.
        answer = self.command("answer", sdp((DATA, "d"), (AUDIO, "snd"), (VIDEO, "pic"), head=head))
        audio = [f"m=audio 5005 {ours} 109", "a=mid:snd", "a=sendonly"]
        video = [f"m=video 5005 {ours} 103", "a=mid:pic", "a=sendonly"]
        self.assertEqual(
            outline(answer), ["a=group:BUNDLE snd pic", *data, "a=mid:d", *audio, *video]
        )
        viewer, keys = self.connect(answer)
        self.check_media(viewer, keys, 103)

        # Without audio there is no such section and no sound; the fingerprint is in the section.
        answer = self.command("answer", sdp((VIDEO + head, "video")))
        video[1] = "a=mid:video"
        self.assertEqual(outline(answer), ["a=group:BUNDLE video", *video])
        self.check_video_only(*self.connect(answer))

        # Chrome and Safari repeat the fingerprint in each section.
        answer = self.command("answer", sdp((VIDEO + head, "0"), (AUDIO + head, "1")))
        viewer, keys = self.connect(answer)
        self.check_media(viewer, keys, 103)

        # Sound alone.
        answer = self.command("answer", sdp((AUDIO, "snd"), head=head))
        self.assertEqual(outline(answer), ["a=group:BUNDLE snd", *audio])
        viewer, keys = self.connect(answer)
        self.assertEqual(self.command("send").split()[0], "1")
        self.assertEqual(sorted(p[1] for p in viewer.receive(2)), [109, 200])

        # Only the first of a kind that receives H.264 is taken.
        vp8 = f"m=video 9 {ours} 96\r\na=rtpmap:96 VP8/90000\r\n"
        sends = VIDEO.replace("recvonly", "sendonly")
        off = VIDEO.replace("video 9", "video 0")
        sections = ((vp8, "a"), (sends, "b"), (off, "c"), (VIDEO, "d"), (VIDEO, "e"))
        answer = self.command("answer", sdp(*sections, head=head))
        lines = [line for line in outline(answer) if line[0] == "m"]
        self.assertEqual(
            [line.split()[1] for line in lines], ["0", "0", "0", "5005", "0"], outline(answer)
        )
        self.assertIn("a=group:BUNDLE d\r\n", answer)

        # Port 0 is no refusal when the section waits for its group.
        waiting = AUDIO.replace("audio 9", "audio 0") + "a=bundle-only\r\n"
        answer = self.command("answer", sdp((VIDEO, "0"), (waiting, "1"), head=head))
        self.assertIn("a=group:BUNDLE 0 1\r\n", answer)
        self.assertIn(f"m=audio 5005 {ours} 109\r\n", answer)

        # One port has one transport, so tracks that do not share it cannot both come.
        answer = self.command("answer", sdp((VIDEO, "0"), (AUDIO, "1"), head=head, group=""))
        self.assertNotIn("BUNDLE", answer)
        self.assertIn(f"m=audio 0 {ours} 109\r\n", answer)

        # What it cannot answer leaves the session as it is.
        session = self.command("session")
        self.assertNotEqual(session, "0\n")
        for text in (
            sdp((DATA, "0"), head=head),
            sdp((vp8, "0"), head=head),
            sdp((VIDEO, "0"), (AUDIO, "1")),
            sdp((VIDEO, "0"), head=head[:-5] + "\r\n"),
            sdp((VIDEO, "0"), head=head.replace("sha-256", "sha-1")),
            sdp((VIDEO, "0"), ("m=video\r\n", "1"), head=head),
        ):
            with self.subTest(text=text):
                self.assertEqual(self.command("answer", text), "")
                self.assertEqual(self.command("session"), session)
        many = sdp((VIDEO, "0"), *((DATA, str(i)) for i in range(1, 60)), head=head)
        self.assertEqual(self.command("answer", many), "")

    def test_flights(self) -> None:
        """The client's flight in every shape the network and other clients give it."""

        for name, mangle in (
            ("certificate lost", lose(CERTIFICATE)),
            ("key exchange lost", lose(KEY_EXCHANGE)),
            ("verify lost", lose(VERIFY)),
            ("change lost", lose(CHANGE)),
            ("finished lost", lose(FINISHED)),
            ("fragments, each twice", split),
            ("backwards", whole_flight(lambda flight: flight[::-1], 1)),
            ("one record", whole_flight(join, 1)),
            ("encrypted records too early", whole_flight(forge, 1)),
            ("Finished not encrypted", whole_flight(expose, 1)),
        ):
            with self.subTest(name):
                viewer, keys = self.connect(self.command("answer", self.offer), mangle)
                self.check_media(viewer, keys, 103)

    def test_client_hello(self) -> None:
        """Browsers offer DTLS 1.3 too, with a post-quantum key share, and accept DTLS 1.2."""

        options = subprocess.run([OPENSSL, "s_client", "-help"], capture_output=True, check=True)
        if not all(name in options.stderr for name in (b"-dtls1_3", b"-grease")):
            self.skipTest("needs an OpenSSL with DTLS 1.3 and GREASE")
        groups = "X25519MLKEM768:X25519:P-256"
        browser = ("-dtls", "-min_protocol", "DTLSv1.2", "-groups", groups, "-grease")
        shapes = {
            "whole": lambda parts: parts,
            "first lost": lambda parts: parts[1:],
            "last lost": lambda parts: parts[:-1],
            "backwards": lambda parts: parts[::-1],
            "each twice": lambda parts: [part for part in parts for _ in range(2)],
            "all twice": lambda parts: parts * 2,
            "two datagrams": lambda parts: [b"".join(parts[:4]), b"".join(parts[4:])],
        }
        cases = [(number, name, "256") for number in (0, 1) for name in shapes]
        for number, name, mtu in (*cases, (0, "whole", "1200")):
            with self.subTest(hello=number, shape=name, mtu=mtu):
                sizes = []

                def change(parts: list[bytes], name: str = name, sizes: list = sizes) -> list:
                    sizes += [len(parts), int.from_bytes(parts[0][14:17], "big")]
                    return shapes[name](parts)

                viewer, keys = self.connect(
                    self.command("answer", self.offer),
                    reshape_hello(number, change),
                    protocol=(*browser, "-mtu", mtu),
                )
                self.assertGreater(sizes[0], 1)
                self.assertGreater(sizes[1], 1400)
                self.assertIn("\nClient Certificate Types: ECDSA sign\n", viewer.output)
                self.assertIn(
                    "\nRequested Signature Algorithms: ecdsa_secp256r1_sha256\n", viewer.output
                )
                self.check_media(viewer, keys, 103)

    def test_viewer_certificate(self) -> None:
        other, _ = self.certificate("other", "EC", "P-256")
        curve, fingerprint = self.certificate("curve", "EC", "P-384")
        wide = sdp((VIDEO, "0"), head=fingerprint)
        for name, offer, identity, mangle, alert in (
            ("another certificate", self.offer, other, None, 42),
            ("no certificate", self.offer, Path(), None, 42),
            ("another curve", wide, curve, None, 43),
            ("another key", self.offer, self.identity, whole_flight(damage, 1), 51),
        ):
            with self.subTest(name):
                viewer = self.viewer(self.command("answer", offer))
                viewer.stun()
                with self.assertRaisesRegex(AssertionError, f"alert number {alert}"):
                    viewer.handshake(
                        identity if identity.name else None, mangle or (lambda data: [data])
                    )
                self.assertEqual(self.command("send").split()[0], "0")

    def test_addresses(self) -> None:
        """Only an address that knows the ICE password takes part."""

        hello = bytes.fromhex("16fefd0000000000000000003c 0100003000000000000000 30fefd")
        hello += bytes(33) + bytes.fromhex("000002c02b0100 0004 00170000")
        answer = self.command("answer", self.offer)
        stranger = self.viewer(answer)
        stranger.camera.send(hello)
        self.assert_silent(stranger)
        for name, value in (("password", b"wrong"), ("ufrag", "X" + stranger.ufrag)):
            with self.subTest(name):
                right = getattr(stranger, name)
                setattr(stranger, name, value)
                stranger.camera.settimeout(0.2)
                self.assertRaises(TimeoutError, stranger.stun)
                setattr(stranger, name, right)
        stranger.camera.send(hello)
        self.assert_silent(stranger)

        viewer, keys = self.connect(answer)
        self.check_media(viewer, keys, 103)
        for packet in (b"\x14", bytes.fromhex("15fefd000000000000000900020100"), hello):
            stranger.camera.send(packet)
        self.command("send")
        self.assertEqual(len(viewer.receive(7)), 7)
        self.assert_silent(stranger)

        # The viewer moves to another address: it checks it, then nominates it.
        stranger.stun(nominate=False)
        self.command("send")
        self.assertEqual(len(viewer.receive(7)), 7)
        self.assert_silent(stranger)
        stranger.stun()
        self.command("send")
        self.assertIsNotNone(keys.open_rtp(stranger.camera.recv(2048), 0))
        self.assertEqual(viewer.media, [])

        # The same hello from a checked address gets its HelloVerifyRequest.
        fresh = self.viewer(self.command("answer", self.offer))
        fresh.stun()
        fresh.camera.send(hello)
        self.assertEqual(fresh.camera.recv(2048)[13], 3)

    def test_end(self) -> None:
        viewer, _ = self.connect(self.command("answer", self.offer))
        session = int(self.command("session"))
        self.command(f"end {session + 1}")
        self.assertEqual(self.command("send").split()[0], "1")
        self.command(f"end {session}")
        self.assertEqual(self.command("send").split()[0], "0")
        self.assertEqual(self.command("session"), "0\n")
        late = self.viewer(f"a=ice-ufrag:{viewer.ufrag}\na=ice-pwd:x\na=fingerprint:sha-256 x")
        late.password = viewer.password
        late.camera.settimeout(0.2)
        self.assertRaises(TimeoutError, late.stun)
        viewer, keys = self.connect(self.command("answer", self.offer))
        self.check_media(viewer, keys, 103)

    def test_stop_while_congested(self) -> None:
        """The rest of a picture, here of 48 packets, does not delay a stop."""

        self.connect(self.command("answer", self.offer))
        before, after = map(int, self.command("congested").split())
        self.assertGreaterEqual(before, 4)
        self.assertLessEqual(after, 1)
        self.assertEqual(self.command("start"), "1\n")
        viewer, keys = self.connect(self.command("answer", self.offer))
        self.check_media(viewer, keys, 103)


if __name__ == "__main__":
    unittest.main()
