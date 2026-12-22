"""BK7258 flashing over the real bk7231tools framing, against a simulated mask ROM."""

from __future__ import annotations

import tempfile
import unittest
from binascii import crc32
from pathlib import Path
from unittest import mock

from bk7231tools.serial.base import EraseSize
from bk7231tools.serial.base.packets import BkFlashEraseBlockCmnd
from newmota.catalog import resolve_environment
from newmota.device import DeviceError
from newmota.factory_package import FactoryPackage
from newmota.host import load_sdk_version
from newmota.model import ROOT, ApplicationUpdate
from newmota.platforms.beken import device as beken_device
from newmota.platforms.beken.armino import bootrom
from newmota.platforms.beken.armino import device as armino_device
from newmota.platforms.beken.armino.images import FACTORY_REGIONS, resolve_layout

FLASH_BYTES = 8 * 1024 * 1024
SECTOR = 4096
OLD = 0x5A


class Port:
    """A serial port whose other end answers whole command frames."""

    def __init__(self, answer):
        self.answer = answer
        self.received = bytearray()
        self.baudrate = 115200
        self.timeout = 1.0
        self.closed = False

    def write(self, data):
        self.received += self.answer(bytes(data))

    def flush(self):
        pass

    def read(self, count):
        data = bytes(self.received[:count])
        del self.received[:count]
        return data

    def read_until(self, end):
        position = self.received.find(end)
        return self.read(len(self.received) if position < 0 else position + len(end))

    def close(self):
        self.closed = True


class MaskRom:
    """The commands the flasher uses, over an in-memory flash."""

    def __init__(self, chip_id=0x72360101, size_code=0x17):
        self.registers = {0x44010004: chip_id}
        self.flash_id = bytes((0xC8, 0x65, size_code))
        self.flash = bytearray([OLD]) * FLASH_BYTES
        self.status = {0x05: 0x38, 0x35: 0x0A}
        self.changed: set[int] = set()
        self.rebooted = False

    def answer(self, frame):
        assert frame[:3] == b"\x01\xe0\xfc"
        if frame[3:5] == b"\xff\xf4":
            assert int.from_bytes(frame[5:7], "little") == len(frame) - 7
            body = self.flash_command(frame[7], frame[8:])
            size = (len(body) + 1).to_bytes(2, "little")
            return b"\x04\x0e\xff\x01\xe0\xfc\xf4" + size + frame[7:8] + body
        assert frame[3] == len(frame) - 4
        code, data = frame[4], frame[5:]
        if code == 0x0E:
            self.rebooted = True
            return b""
        if code == 0x00:
            code, body = 0x01, b"\0"
        elif code == 0x03:
            value = self.registers[int.from_bytes(data, "little")]
            body = data + value.to_bytes(4, "little")
        elif code == 0x0F:
            body = data
        elif code == 0x10:
            start, last = (int.from_bytes(data[at : at + 4], "little") for at in (0, 4))
            body = (crc32(self.flash[start : last + 1]) ^ 0xFFFFFFFF).to_bytes(4, "little")
        else:
            raise AssertionError(f"unexpected command {code:#x}")
        return b"\x04\x0e" + bytes((len(body) + 4,)) + b"\x01\xe0\xfc" + bytes((code,)) + body

    def flash_command(self, code, data):
        if code == 0x0E:
            return b"\0\0" + self.flash_id
        if code == 0x0C:
            return b"\0" + data + bytes((self.status[data[0]],))
        if code == 0x0D:
            self.status = {0x05: data[1], 0x35: data[2]}
            return b"\0" + data
        assert not self.status[0x05] & 0x7C and not self.status[0x35] & 0x40, "flash is protected"
        if code == 0x0F:
            assert data[0] == EraseSize.SECTOR_4K
            start, content = int.from_bytes(data[1:5], "little"), b"\xff" * SECTOR
        else:
            assert code == 0x07 and len(data) == 4 + SECTOR
            start, content = int.from_bytes(data[:4], "little"), data[4:]
            data = data[:4]
        assert start % SECTOR == 0
        self.flash[start : start + SECTOR] = content
        self.changed.add(start)
        return b"\0" + data


class ArminoFlashTest(unittest.TestCase):
    def setUp(self):
        (ROOT / "build" / "host").mkdir(parents=True, exist_ok=True)
        temporary = tempfile.TemporaryDirectory(dir=ROOT / "build" / "host")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.environment = resolve_environment("generic-t5-e1-8m")
        self.layout = resolve_layout(self.environment, load_sdk_version("armino"), self.root)
        for target, name, value in (
            (armino_device, "_layout_for", lambda environment: self.layout),
            (beken_device, "_probe_directory", lambda environment, flash_bytes: self.root),
            (bootrom.time, "sleep", lambda seconds: None),
        ):
            patcher = mock.patch.object(target, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def connect(self, rom):
        port = Port(rom.answer)
        patcher = mock.patch("bk7231tools.serial.main.Serial", lambda **arguments: port)
        patcher.start()
        self.addCleanup(patcher.stop)

    def factory(self, writes):
        description = {
            "write": [
                {"name": name, "offset": offset, "size": len(data), "file": name}
                for name, offset, data in writes
            ],
            "steps": [],
            "preserve": ["rf", "net"],
        }
        path = self.root / "factory.zip"
        path.write_bytes(b"")
        return FactoryPackage(path, description, {name: data for name, _, data in writes})

    def flash(self, writes):
        armino_device.ArminoFlasher().flash_factory(
            self.environment, self.factory(writes), "/dev/null", None
        )

    def test_frames_match_a_recorded_board(self):
        # From tyutool's recording of a T5AI board writing 16 KiB; the 4 KiB payload is left out.
        recorded = {
            "01e0fc050304000144": "040e0c01e0fc030400014401013672",
            "01e0fcfff405000e9f000000": "040eff01e0fcf406000e0000c86517",
            "01e0fcfff402000c05": "040eff01e0fcf404000c000538",
            "01e0fcfff406000f2000100000": "040eff01e0fcf407000f002000100000",
            "01e0fc091000100000ff1f0000": "040e0801e0fc1001a2c8ec",
        }
        port = Port(lambda frame: bytes.fromhex(recorded[frame.hex()]))
        with mock.patch("bk7231tools.serial.main.Serial", lambda **arguments: port):
            device = bootrom.BK7258Serial("/dev/null")
        device.detect_chip()
        self.assertEqual(device.chip_type, bootrom.ArminoChip.BK7258)
        self.assertEqual(device.flash_read_id()["size"], FLASH_BYTES)
        self.assertEqual(device.flash_read_sr(), 0x38)
        device.command(BkFlashEraseBlockCmnd(EraseSize.SECTOR_4K, 0x1000))
        self.assertEqual(device.read_flash_range_crc(0x1000, 0x2000), 0xECC8A201 ^ 0xFFFFFFFF)

    def test_factory_flash_changes_only_its_regions(self):
        rom = MaskRom()
        self.connect(rom)
        filesystem = self.layout.region("filesystem")
        firmware = b"\x01" * SECTOR + b"\xff" * SECTOR + b"\x02" * 100
        littlefs = (b"\x03" * SECTOR).ljust(filesystem.size, b"\xff")
        self.flash([("firmware.bin", 0, firmware), ("littlefs.bin", filesystem.offset, littlefs)])

        expected = bytearray([OLD]) * FLASH_BYTES
        expected[: 3 * SECTOR] = firmware.ljust(3 * SECTOR, b"\xff")
        expected[filesystem.offset : filesystem.end] = littlefs
        self.assertTrue(rom.flash == expected)
        for region in self.layout.regions:
            if region.name not in FACTORY_REGIONS:
                sectors = range(region.offset, region.end, SECTOR)
                self.assertTrue(rom.changed.isdisjoint(sectors), region.name)
        self.assertTrue(rom.rebooted)

    def test_update_changes_only_the_ota_region(self):
        rom = MaskRom()
        self.connect(rom)
        ota = self.layout.region("ota")
        image = self.root / "application.rbl"
        image.write_bytes(b"\x04" * 5000)
        update = ApplicationUpdate(image, ota.offset, ota.size)
        armino_device.ArminoFlasher().update(self.environment, update, "/dev/null", None)
        self.assertEqual(rom.changed, {ota.offset, ota.offset + SECTOR})
        self.assertTrue(rom.rebooted)

    def test_wrong_chip_or_flash_size_writes_nothing(self):
        for name, rom in (
            ("chip", MaskRom(chip_id=0x7231C)),
            ("smaller flash", MaskRom(size_code=0x16)),
            ("larger flash", MaskRom(size_code=0x18)),
        ):
            with self.subTest(name):
                self.connect(rom)
                with self.assertRaises(DeviceError):
                    self.flash([("firmware.bin", 0, b"\x01" * SECTOR)])
                self.assertEqual(rom.changed, set())
                self.assertFalse(rom.rebooted)

    def test_images_reaching_a_protected_region_are_refused(self):
        filesystem = self.layout.region("filesystem")
        for name in ("ota", "user-config", "easyflash", "easyflash-ap", "rf", "net"):
            region = self.layout.region(name)
            with self.subTest(name), self.assertRaisesRegex(DeviceError, f"the {name} region"):
                self.flash([("image", region.offset, b"\x01")])
        # One byte too many costs the next region a whole sector.
        with self.assertRaisesRegex(DeviceError, "the easyflash region"):
            self.flash([("littlefs.bin", filesystem.offset, b"\xff" * (filesystem.size + 1))])


if __name__ == "__main__":
    unittest.main()
