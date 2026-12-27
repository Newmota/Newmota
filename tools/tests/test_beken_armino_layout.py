"""Host-side tests for the Armino flash map and the SDK's factory and OTA images."""

from __future__ import annotations

import binascii
import gzip
import tempfile
import unittest
from pathlib import Path

from newmota.catalog import resolve_environment
from newmota.host import load_sdk_version
from newmota.model import ROOT
from newmota.platforms.beken.armino.images import (
    ArminoLayoutError,
    load_ota_keys,
    logical_size,
    partition_table,
    resolve_layout,
    validate_images,
)
from newmota.platforms.beken.codec import (
    OTA_COMPRESSION,
    OTA_ENCRYPTION,
    BekenRblHeader,
    _aes_encrypt,
    _crc_wrap,
    fnv1a,
)


class ArminoLayoutTest(unittest.TestCase):
    def setUp(self) -> None:
        self.environment = resolve_environment("generic-t5-e1-8m")
        (ROOT / "build" / "host").mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT / "build" / "host") as temporary:
            self.layout = resolve_layout(
                self.environment, load_sdk_version("armino"), ROOT / temporary
            )
        self.keys = load_ota_keys(self.environment)

    def images(self, cp: bytes, application: bytes) -> tuple[bytes, bytes]:
        """Pack two images the way the SDK does."""

        cp_region = self.layout.region("cp")
        application_region = self.layout.region("application")
        factory = bytearray(b"\xff" * application_region.offset)
        wrapped = _crc_wrap(cp)
        factory[cp_region.offset : cp_region.offset + len(wrapped)] = wrapped
        factory += _crc_wrap(application)

        logical = cp.ljust(logical_size(cp_region.size), b"\xff") + application
        payload = _aes_encrypt(gzip.compress(logical), self.keys.key, self.keys.iv)
        header = BekenRblHeader(
            OTA_ENCRYPTION["aes256"],
            OTA_COMPRESSION["gzip"],
            0,
            "app",
            "2",
            "0",
            binascii.crc32(payload),
            fnv1a(logical),
            len(logical),
            len(payload),
        )
        return bytes(factory), header.serialize() + payload

    def test_offsets_and_settings_regions_match_an_sdk_table(self) -> None:
        stock = {
            line.split(",")[0]: line.split(",")
            for line in (
                load_sdk_version("armino").source
                / "projects/lvgl/benchmark_v9/partitions/bk7258/auto_partitions.csv"
            )
            .read_text(encoding="utf-8")
            .splitlines()
            if line and not line.startswith("#")
        }
        end = 0
        rows = [line.split(",") for line in partition_table(self.layout).splitlines()[1:]]
        for name, offset, size, kind, _read, write in rows:
            if name == "newmota_fs":
                continue
            with self.subTest(partition=name):
                expected = stock.pop(name)
                self.assertEqual(int(offset, 0), int(expected[1], 0) if expected[1] else end)
                self.assertEqual(size.upper(), expected[2].upper())
                self.assertEqual((kind, write), (expected[3], expected[5]))
            end = int(offset, 0) + int(size[:-1]) * 1024
        self.assertEqual(stock, {})
        # LittleFS fills the gap in front of the SDK's settings, calibration and MAC regions.
        filesystem = self.layout.region("filesystem")
        self.assertEqual(filesystem.offset, self.layout.region("user-config").end)
        self.assertEqual(filesystem.end, self.layout.region("easyflash").offset)

    def test_large_layout_moves_only_the_code_ota_and_file_regions(self) -> None:
        with tempfile.TemporaryDirectory(dir=ROOT / "build" / "host") as temporary:
            large = resolve_layout(
                resolve_environment("generic-t5-e1-8m-large"),
                load_sdk_version("armino"),
                ROOT / temporary,
            )
        end = 0
        for region in large.regions:
            with self.subTest(region=region.name):
                self.assertEqual(region.offset, end)
                if region.image_budget is not None:
                    # The SDK asks for code regions in steps of 68 KiB.
                    self.assertEqual((region.offset % 0x11000, region.size % 0x11000), (0, 0))
            end = region.end
        self.assertEqual(end, 8 << 20)
        for name in ("bootloader", "easyflash", "easyflash-ap", "rf", "net"):
            self.assertEqual(large.region(name), self.layout.region(name))
        self.assertEqual(large.region("application").image_budget, 2 << 20)
        # An update for one layout must not install on the other.
        self.assertNotEqual(large.identity, self.layout.identity)

    def test_ram_split_keeps_sram_and_the_cp_heap(self) -> None:
        def regions(path: Path) -> dict[str, tuple[str, int]]:
            rows = (line.split(",") for line in path.read_text(encoding="utf-8").splitlines())
            return {
                row[0]: (row[1].strip(), int(row[3], 0))
                for row in rows
                if len(row) == 4 and not row[0].startswith("#")
            }

        source = load_sdk_version("armino").source
        stock = regions(source / "projects/app/partitions/bk7258/ram_regions.csv")
        split = regions(ROOT / "config/build/beken/bk7258/ram_regions.csv")
        sram = {name: region for name, region in stock.items() if region[0] == "SRAM"}
        self.assertEqual({n: r for n, r in split.items() if r[0] == "SRAM"}, sram)
        self.assertEqual(split["CP_PSRAM_HEAP"], stock["CP_PSRAM_HEAP"])
        self.assertEqual(sum(size for kind, size in split.values() if kind == "PSRAM"), 8 << 20)

    def test_packed_images_must_hold_the_linked_images(self) -> None:
        cp, application = bytes(range(256)) * 5 + b"cp", bytes(range(255, -1, -1)) * 3 + b"app"
        factory, ota = self.images(cp, application)
        validate_images(factory, ota, cp, application, self.layout, self.keys)
        for name, arguments in (
            ("CP", (factory, ota, cp[:-1] + b"X", application)),
            ("application", (factory, ota, cp, application[:-1] + b"X")),
            ("stale factory", (self.images(cp, application[::-1])[0], ota, cp, application)),
            ("damaged OTA", (factory, ota[:-1] + b"\0", cp, application)),
        ):
            with self.subTest(name), self.assertRaises(ArminoLayoutError):
                validate_images(*arguments, self.layout, self.keys)

    def test_images_must_stay_inside_their_regions(self) -> None:
        factory, ota = self.images(b"cp" * 16, b"ap" * 16)
        too_long = factory.ljust(self.layout.region("application").end + 1, b"\xff")
        with self.assertRaisesRegex(ArminoLayoutError, "behind the application region"):
            validate_images(too_long, ota, b"cp" * 16, b"ap" * 16, self.layout, self.keys)
        too_large = ota.ljust(self.layout.region("ota").size + 1, b"\xff")
        with self.assertRaisesRegex(ArminoLayoutError, "its region holds"):
            validate_images(factory, too_large, b"cp" * 16, b"ap" * 16, self.layout, self.keys)


if __name__ == "__main__":
    unittest.main()
