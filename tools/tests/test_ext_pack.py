"""Checks of the Berry extension packer, tools/newmota/ext_pack.py."""

from __future__ import annotations

import io
import random
import struct
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path

from newmota.ext_pack import ENTRY, check, compile_tool, main, pack
from newmota.model import ROOT, BuildError

SOURCE = "".join(f"var value_{index} = {index * index}   # repeats\n" for index in range(80))


class ExtPackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        (ROOT / "build").mkdir(exist_ok=True)
        cls.directory = tempfile.TemporaryDirectory(dir=ROOT / "build")
        cls.root = Path(cls.directory.name)
        (cls.root / "tool").mkdir()
        cls.tool = compile_tool(cls.root / "tool")

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def member(self, name: str, data: bytes | str, folder: str = "src") -> Path:
        path = self.root / folder / name
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(data.encode() if isinstance(data, str) else data)
        return path

    def pack(self, name: str, *members: Path) -> Path:
        output = self.root / name
        pack(output, list(members), self.tool)
        return output

    def test_tamp_and_stored_members(self):
        noise = random.Random(1).randbytes(300)
        output = self.pack(
            "demo.next",
            self.member("demo.be", SOURCE),
            self.member("noise.bin", noise),
            self.member("empty", b""),
        )
        self.assertEqual(
            check(output, self.tool),
            [("demo.be", len(SOURCE), True), ("noise.bin", 300, False), ("empty", 0, False)],
        )
        data = output.read_bytes()
        self.assertEqual(data[:6], b"NXT1" + struct.pack("<H", 3))
        offset = ENTRY.unpack_from(data, 6)[0]
        self.assertEqual(data[offset] >> 5, 10 - 8, "window of 10 bits in the stream header")

    def test_member_zero_is_the_main_file(self):
        with self.assertRaisesRegex(BuildError, "member 0 must be demo.be"):
            self.pack("demo.next", self.member("other.be", SOURCE))
        with self.assertRaisesRegex(BuildError, "named <id>.next"):
            self.pack("demo.npk", self.member("demo.be", SOURCE))

    def test_names(self):
        main = self.member("demo.be", SOURCE)
        with self.assertRaisesRegex(BuildError, "only A-Z"):
            self.pack("demo.next", main, self.member("a b.be", "x"))
        with self.assertRaisesRegex(BuildError, "duplicate member"):
            self.pack("demo.next", main, self.member("demo.be", "x", "other"))
        with self.assertRaisesRegex(BuildError, "longer than 191 bytes"):
            self.pack("demo.next", main, self.member("x" * 180, "x"))

    def test_check_rejects_a_wrong_raw_size_and_a_large_window(self):
        output = self.pack("demo.next", self.member("demo.be", SOURCE))
        data = bytearray(output.read_bytes())
        offset, stored, raw, flags, length = ENTRY.unpack_from(data, 6)
        for wrong in (raw - 1, raw + 1):
            ENTRY.pack_into(data, 6, offset, stored, wrong, flags, length)
            output.write_bytes(data)
            with self.assertRaisesRegex(BuildError, f"the index says {wrong}"):
                check(output, self.tool)
        ENTRY.pack_into(data, 6, offset, stored, raw, flags, length)
        data[offset] += 1 << 5  # 11-bit window
        output.write_bytes(data)
        with self.assertRaisesRegex(BuildError, "window above 10 bits"):
            check(output, self.tool)
        data[offset] -= 1 << 5
        data[offset] |= 1 << 2  # custom dictionary
        output.write_bytes(data)
        with self.assertRaisesRegex(BuildError, "custom dictionary"):
            check(output, self.tool)

    def test_main_reports_errors_without_a_traceback(self):
        with redirect_stderr(io.StringIO()) as error:
            self.assertEqual(main(["--check", str(self.root / "missing.next")]), 1)
        self.assertTrue(error.getvalue().startswith("ext_pack: "))


if __name__ == "__main__":
    unittest.main()
