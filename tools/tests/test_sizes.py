import tempfile
import unittest
from pathlib import Path

from newmota.model import MemoryUsage
from newmota.sizes import format_usage, linker_regions

MAP = """Archive member included to satisfy reference by file (symbol)

Memory Configuration

Name             Origin             Length             Attributes
RAM              0x20000000         0x00080000         xrw
A_VERY_LONG_REGION_NAME
                 0x20080000         0x00001000         xrw
*default*        0x00000000         0xffffffff

Linker script and memory map
"""


class SizeReportTest(unittest.TestCase):
    def test_bar_percent_and_warning(self) -> None:
        lines = format_usage(
            (MemoryUsage("app", 1024 * 39, 1024 * 100), MemoryUsage("safeboot", 90, 100))
        )
        self.assertEqual(lines[0], "Size:")
        self.assertIn("[#######.............]  39%", lines[1])
        self.assertIn("39.0 / 100.0 KiB", lines[1])
        self.assertFalse(lines[1].endswith("!"))
        self.assertIn("[##################..]  90%", lines[2])
        self.assertTrue(lines[2].endswith("  !"))

    def test_full_slot_bar_is_capped(self) -> None:
        (line,) = format_usage((MemoryUsage("app", 120, 100),))[1:]
        self.assertIn("[####################] 120%", line)

    def test_no_rows_prints_nothing(self) -> None:
        self.assertEqual(format_usage(()), [])

    def test_linker_regions_with_wrapped_name(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "image.map"
            path.write_text(MAP, encoding="utf-8")
            self.assertEqual(
                linker_regions(path),
                {"RAM": (0x20000000, 0x80000), "A_VERY_LONG_REGION_NAME": (0x20080000, 0x1000)},
            )


if __name__ == "__main__":
    unittest.main()
