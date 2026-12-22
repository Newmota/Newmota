"""Armino native layout, partition table, and image validation."""

from __future__ import annotations

import binascii
from dataclasses import dataclass
from pathlib import Path

from newmota.host import SdkVersion, load_toml
from newmota.model import ROOT, BuildError, Environment
from newmota.package import LayoutFacts, LayoutRegion, write_layout_facts
from newmota.platforms.beken.codec import (
    RBL_SERIALIZED_SIZE,
    BekenRblHeader,
    crc_unwrap,
    decode_ota_payload,
    fnv1a,
)


class ArminoLayoutError(BuildError):
    """Raised when an Armino layout or a packaged image contradicts the flash map."""


@dataclass(frozen=True)
class NativePartition:
    """How the SDK's partition table names one Newmota layout region."""

    name: str
    kind: str
    role: str


# In flash order. The SDK numbers the code partitions by their row, so they come first.
PARTITIONS = {
    "bootloader": NativePartition("primary_bootloader", "code", "bootloader"),
    "cp": NativePartition("primary_cp_app", "code", "vendor-firmware"),
    "application": NativePartition("primary_ap_app", "code", "application"),
    "ota": NativePartition("ota", "data", "ota-staging"),
    "user-config": NativePartition("usr_config", "data", "vendor-data"),
    # Not "littlefs": the SDK's file system commands would claim, and format, that name.
    "filesystem": NativePartition("newmota_fs", "data", "littlefs"),
    "easyflash": NativePartition("easyflash", "data", "vendor-data"),
    "easyflash-ap": NativePartition("easyflash_ap", "data", "vendor-data"),
    "rf": NativePartition("sys_rf", "data", "vendor-metadata"),
    "net": NativePartition("sys_net", "data", "vendor-metadata"),
}


@dataclass(frozen=True)
class OtaKeys:
    """AES-256-CBC parameters of the SDK packer's OTA image."""

    key: bytes
    iv: bytes


def _load_document(environment: Environment) -> tuple[Path, dict[str, object]]:
    path = environment.partition
    if path is None:
        raise ArminoLayoutError("Armino requires a TOML partition default")
    try:
        document = load_toml(path)
    except (OSError, UnicodeError, ValueError) as error:
        raise ArminoLayoutError(f"cannot read Armino layout {path}: {error}") from error
    if document.get("schema") != 1:
        raise ArminoLayoutError("Armino layout schema must be 1")
    return path, document


def logical_size(physical: int) -> int:
    """Return how many image bytes fit a CRC-protected code region."""

    return physical // 34 * 32


def resolve_layout(environment: Environment, sdk: SdkVersion, work_dir: Path) -> LayoutFacts:
    """Resolve the checked-in flash map into normalized layout facts."""

    del sdk
    path, document = _load_document(environment)
    flash_bytes = document.get("flash_bytes")
    if flash_bytes != environment.flash_kb * 1024:
        raise ArminoLayoutError(
            f"Armino layout declares {flash_bytes} bytes, expected {environment.flash_kb * 1024}"
        )
    table = document.get("partitions")
    if not isinstance(table, dict) or tuple(table) != tuple(PARTITIONS):
        raise ArminoLayoutError(
            "Armino layout partitions must be, in order: " + ", ".join(PARTITIONS)
        )
    regions = []
    for name, bounds in table.items():
        if (
            not isinstance(bounds, list)
            or len(bounds) != 2
            or not all(isinstance(value, int) and not isinstance(value, bool) for value in bounds)
        ):
            raise ArminoLayoutError(f"Armino layout partitions.{name} must be [offset, size]")
        offset, size = bounds
        native = PARTITIONS[name]
        budget = logical_size(size) if native.kind == "code" else None
        regions.append(LayoutRegion(name, native.role, offset, size, budget))
    try:
        return write_layout_facts(
            platform="beken",
            flash_bytes=environment.flash_kb * 1024,
            erase_size=int(document["erase_size"]),
            regions=tuple(regions),
            overlaps=(),
            application_update_reach=("ota",),
            settings_filesystem_preserved=True,
            source_files=(path.relative_to(ROOT),),
            destination=work_dir / "config" / "layout_facts.json",
        )
    except (KeyError, ValueError) as error:
        raise ArminoLayoutError(f"Armino layout is invalid: {error}") from error


def partition_table(layout: LayoutFacts) -> str:
    """Render the layout as the SDK's auto_partitions.csv."""

    lines = ["#Name,Offset,Size,Type,Read,Write"]
    for region in layout.regions:
        native = PARTITIONS[region.name]
        write = "FALSE" if native.kind == "code" else "TRUE"
        lines.append(
            f"{native.name},{region.offset:#x},{region.size // 1024}K,{native.kind},TRUE,{write}"
        )
    return "\n".join(lines) + "\n"


def load_ota_keys(environment: Environment) -> OtaKeys:
    """Read the OTA image's AES parameters from the layout descriptor."""

    _, document = _load_document(environment)
    table = document.get("ota")
    if not isinstance(table, dict):
        raise ArminoLayoutError("Armino layout requires an [ota] table")
    try:
        return OtaKeys(str(table["key"]).encode("ascii"), str(table["iv"]).encode("ascii"))
    except KeyError as error:
        raise ArminoLayoutError(f"Armino layout has no ota.{error.args[0]}") from error


def validate_images(
    factory: bytes, ota: bytes, cp: bytes, application: bytes, layout: LayoutFacts, keys: OtaKeys
) -> None:
    """Check that the factory and OTA images hold exactly the two linked images.

    The factory image starts at flash offset 0 and must end inside the application region, so
    that writing it cannot reach the regions behind it.
    """

    cp_region = layout.region("cp")
    application_region = layout.region("application")
    if len(factory) > application_region.end:
        raise ArminoLayoutError(
            f"factory image ends at {len(factory):#x}, behind the application region "
            f"({application_region.end:#x})"
        )
    if len(ota) > layout.region("ota").size:
        raise ArminoLayoutError(
            f"OTA image is {len(ota)} bytes; its region holds {layout.region('ota').size}"
        )

    header = BekenRblHeader.parse(ota[:RBL_SERIALIZED_SIZE])
    payload = ota[RBL_SERIALIZED_SIZE:]
    if len(payload) != header.data_size or binascii.crc32(payload) != header.data_crc:
        raise ArminoLayoutError("OTA image payload does not match its RBL header")
    logical = decode_ota_payload(payload, header, keys.key, keys.iv)
    if len(logical) != header.raw_size or fnv1a(logical) != header.data_hash:
        raise ArminoLayoutError("OTA image content does not match its RBL header")

    for region, image in ((cp_region, cp), (application_region, application)):
        # The OTA image spans both code regions, without CRCs.
        start = logical_size(region.offset - cp_region.offset)
        if logical[start : start + len(image)] != image:
            raise ArminoLayoutError(f"OTA image does not hold the linked {region.name} image")
        # Only the image itself carries CRCs; the rest of its region stays erased.
        padded = image + b"\xff" * (-len(image) % 32)
        wrapped = factory[region.offset : region.offset + len(padded) // 32 * 34]
        if crc_unwrap(wrapped, len(padded)) != padded:
            raise ArminoLayoutError(f"factory image does not hold the linked {region.name} image")
