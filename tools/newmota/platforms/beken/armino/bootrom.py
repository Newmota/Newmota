"""BK7258 mask-ROM download protocol, as the differences from bk7231tools' BK7231N one.

The ROM answers the same frames as the BK7231N BootROM ("FULL" in bk7231tools).
"""

from __future__ import annotations

import time
from enum import IntEnum
from typing import ClassVar

from bk7231tools.serial import BK7231Serial
from bk7231tools.serial.base import BkProtocolType, EraseSize

# SYS_VERSION. bk7231tools reads the ID of the older chips at 0x00800000, which does not exist here.
CHIP_ID_REGISTER = 0x44010004


class ArminoChip(IntEnum):
    """Chips by the upper half of their ID, which names a family; the lower half is the revision.

    BK7236 belongs to the same family, so this ID does not tell the two apart.
    """

    BK7258 = 0x7236


class BK7258Serial(BK7231Serial):
    """A BK7258 in download mode; the ROM listens only for a moment after a reset."""

    # Flash addresses are plain; the offset by the flash size is for the BK7231N bootloader area.
    boot_protection_bypass = False
    # Status register bytes of the flash chips in the SDK's flash_driver.c that bk7231tools lacks.
    FLASH_SR_SIZE: ClassVar[dict[bytes, int]] = {
        **BK7231Serial.FLASH_SR_SIZE,
        b"\xc8\x40\x17": 1,
        b"\xcd\x60\x17": 2,
        b"\xcd\x70\x17": 2,
    }

    def hw_reset(self) -> None:
        """Pulse reset on boards that wire it to RTS, as the Tuya T5 boards do."""

        self.serial.dtr = False
        self.serial.rts = True
        time.sleep(0.3)
        self.serial.rts = False

    def detect_chip(self) -> None:
        """Identify the chip by its ID register alone, whatever bootloader the flash holds."""

        self.protocol_type = BkProtocolType.FULL
        self.bk_chip_id = self.register_read(CHIP_ID_REGISTER)
        family = self.bk_chip_id >> 16
        self.chip_type = next((chip for chip in ArminoChip if chip == family), None)
        self.info(f"chip ID {self.bk_chip_id:#010x}")

    def flash_erase_block(self, start: int, size: EraseSize, dry_run: bool = False) -> None:
        """Read back every erased sector: program_flash() does not check the ones it leaves blank."""

        self.flash_erase_checked = False
        super().flash_erase_block(start, size, dry_run)
