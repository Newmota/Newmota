"""BK7258 wired flashing: bk7231tools with the chip's own identification and flash regions."""

from __future__ import annotations

import struct
from collections.abc import Iterator
from contextlib import contextmanager
from typing import Any

from newmota.device import DeviceError, ProbeResult, common_monitor
from newmota.factory_package import FactoryPackage, describe_factory_package
from newmota.host import load_sdk_version
from newmota.model import WORK_DIR, ApplicationUpdate, Environment
from newmota.package import FirmwarePackage, LayoutFacts
from newmota.platforms.beken.armino.images import (
    FACTORY_REGIONS,
    UPDATE_REGIONS,
    resolve_layout,
)
from newmota.platforms.beken.device import (
    BekenFlasher,
    _connected,
    _program,
    _serial_class,
    _write_plan,
)
from newmota.progress import Progress

DEFAULT_BAUD = 921_600
# Names of the code and update regions in the table that the SDK's packer appends to the
# bootloader, and the layout regions they stand for. The bootloader works by this table.
BOOTLOADER_TABLE = {"app": "cp", "app1": "application", "download": "ota"}


def _layout_for(environment: Environment) -> LayoutFacts:
    sdk = load_sdk_version("armino")
    return resolve_layout(environment, sdk, WORK_DIR / environment.name / "flash-layout")


def check_regions(
    layout: LayoutFacts, images: list[tuple[str, int, bytes]], allowed: tuple[str, ...]
) -> None:
    """Refuse images whose sectors reach any layout region other than the allowed ones."""

    for name, offset, data in images:
        end = offset + -(-len(data) // layout.erase_size) * layout.erase_size
        for region in layout.regions:
            if region.name not in allowed and offset < region.end and region.offset < end:
                raise DeviceError(
                    f"{name} at {offset:#x}-{end:#x} reaches the {region.name} region, which "
                    "this operation must not write"
                )


def check_installed_layout(bootloader: bytes, layout: LayoutFacts) -> None:
    """Require the installed bootloader's table to place code and updates where @p layout does.

    The image runs only at the offsets it is linked for, and the bootloader looks for an update
    only where its own table says.
    """

    # Code regions hold a CRC16 after every 32 bytes.
    data = b"".join(bootloader[start : start + 32] for start in range(0, len(bootloader), 34))
    for name, region_name in BOOTLOADER_TABLE.items():
        region = layout.region(region_name)
        entry = struct.pack("<4s24s", b"01PE", name.encode("ascii"))
        # The name of the flash chip (24 bytes) precedes offset and size.
        position = data.find(entry) + len(entry) + 24
        installed = data[position : position + 8] if entry in data else b""
        if installed != struct.pack("<II", region.offset, region.size):
            raise DeviceError(
                f"the board uses another flash layout: its bootloader does not place "
                f"{region_name} at {region.offset:#x} with {region.size:#x} bytes. Choose the "
                "environment with the board's layout, or write the board once with make flash. "
                "Nothing was written"
            )


class ArminoFlasher(BekenFlasher):
    """Factory flash writes bootloader, code and LittleFS; an update only the OTA region."""

    platform_name = "Beken Armino"

    @contextmanager
    def _open(self, port: str, baud: int | None) -> Iterator[Any]:
        _serial_class("armino")
        from newmota.platforms.beken.armino.bootrom import BK7258Serial

        with _connected(port, baud or DEFAULT_BAUD, BK7258Serial, repeat_reset=True) as device:
            # Every sector is checked, which would print several lines per sector.
            device.info = lambda *_values: None
            yield device

    @staticmethod
    def _check_capacity(probe: ProbeResult, required: int) -> None:
        if probe.flash_bytes != required:
            raise DeviceError(
                f"physical flash is {probe.flash_bytes} bytes; the layout is for {required}"
            )

    def _write(
        self,
        environment: Environment,
        source: FactoryPackage | ApplicationUpdate,
        images: list[tuple[str, int, bytes]],
        operation: str,
        port: str,
        baud: int | None,
        installed: LayoutFacts | None = None,
    ) -> None:
        """Identify the chip, then erase, write and verify each image and restart.

        With @p installed, the board must already have that flash layout.
        """

        components: list[dict[str, object]] = [
            {"name": name, "offset": offset, "size": len(data)} for name, offset, data in images
        ]
        try:
            with self._open(port, baud) as device:
                probe = self._probe_connected(device, environment, port)
                self._check_capacity(probe, environment.flash_kb * 1024)
                if installed is not None:
                    bootloader = installed.region("bootloader")
                    check_installed_layout(
                        device.flash_read_bytes(bootloader.offset, bootloader.size, crc_check=True),
                        installed,
                    )
                _write_plan(environment, source, probe, components, operation)
                progress = Progress("Writing", sum(len(data) for _, _, data in images))
                done = 0
                for name, offset, data in images:
                    done = _program(device, None, data, offset, progress, f"Writing {name}", done)
                progress.end_line()
                device.reboot_chip()
        except DeviceError:
            raise
        except Exception as error:
            raise DeviceError(f"Beken {operation} failed: {error}") from error
        print(f"Beken {operation} write/verify completed; chip reboot requested.")

    def flash(
        self,
        environment: Environment,
        package: FirmwarePackage,
        port: str,
        baud: int | None,
    ) -> None:
        description, files = describe_factory_package(package)
        images = {name: path.read_bytes() for name, path in files.items()}
        factory = FactoryPackage(package.manifest_path, description, images)
        self.flash_factory(environment, factory, port, baud)

    def flash_factory(
        self,
        environment: Environment,
        factory: FactoryPackage,
        port: str,
        baud: int | None,
    ) -> None:
        """Write a factory package from its description alone, as the web flasher does."""

        factory.steps((), self.platform_name)
        images = [
            (item["name"], item["offset"], factory.images[item["file"]])
            for item in factory.description["write"]
        ]
        check_regions(_layout_for(environment), images, FACTORY_REGIONS)
        print(
            "Beken factory flash writes the bootloader and both firmware images and resets "
            "LittleFS; " + ", ".join(factory.description["preserve"]) + " are preserved.",
            flush=True,
        )
        self._write(environment, factory, images, "factory-flash", port, baud)

    def update(
        self,
        environment: Environment,
        update: ApplicationUpdate,
        port: str,
        baud: int | None,
    ) -> None:
        """Write the OTA image; the bootloader checks and installs it on the next start."""

        images = [("application", update.offset, update.image.read_bytes())]
        layout = _layout_for(environment)
        check_regions(layout, images, UPDATE_REGIONS)
        self._write(environment, update, images, "ota-update", port, baud, layout)
        print("The bootloader now installs the update; do not cut the power before it starts.")

    def monitor(
        self,
        environment: Environment,
        package: FirmwarePackage | None,
        port: str,
        baud: int | None,
        after_flash: bool,
    ) -> None:
        del environment, package, after_flash
        # An asserted RTS holds the boards that wire it to reset.
        common_monitor(port, baud or self.default_monitor_baud, "--rts", "0", "--dtr", "0")
