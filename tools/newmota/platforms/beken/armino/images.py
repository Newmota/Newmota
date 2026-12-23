"""Armino native layout, partition table, and image validation."""

from __future__ import annotations

import binascii
import hashlib
import json
import shutil
from dataclasses import dataclass, replace
from pathlib import Path

from newmota.factory_package import write_factory_package
from newmota.host import SdkVersion, load_toml, sha256, source_state
from newmota.model import ROOT, Artifact, BuildContext, BuildError, Environment, PackageResult
from newmota.package import (
    PACKAGE_SCHEMA,
    LayoutFacts,
    LayoutRegion,
    _artifact,
    create_filesystem_image,
    load_package,
    package_manifest_path,
    write_layout_facts,
)
from newmota.platforms.beken.codec import (
    OTA_COMPRESSION,
    OTA_ENCRYPTION,
    RBL_SERIALIZED_SIZE,
    BekenRblHeader,
    crc_unwrap,
    decode_ota_payload,
    fnv1a,
    update_config_header,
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


# The SDK appends the partition table to the bootloader, so a factory flash writes both. Every
# other region is preserved.
FACTORY_REGIONS = ("bootloader", "cp", "application", "filesystem")
# The bootloader unpacks the image from here over cp and application.
UPDATE_REGIONS = ("ota",)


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
            application_update_reach=UPDATE_REGIONS,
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


def ota_compatibility_tag(environment: Environment, layout: LayoutFacts) -> str:
    """Bind OTA images to this chip and flash map, as the BDK chips' images are."""

    identity = "\0".join(("newmota-armino-rbl-v1", str(environment.chip), layout.identity))
    return "NM1" + hashlib.sha256(identity.encode("utf-8")).hexdigest()[:21]


def tag_ota_image(packed: bytes, tag: str) -> bytes:
    """Put Newmota's compatibility tag where the SDK's packer writes the same serial everywhere.

    The bootloader checks the header's magic and CRC and the payload CRC before it erases the code,
    and the content hash only after installing. It looks up the target partition by the header's
    name without checking that it exists. It does not read the serial.
    """

    header = BekenRblHeader.parse(packed[:RBL_SERIALIZED_SIZE])
    return replace(header, serial=tag).serialize() + packed[RBL_SERIALIZED_SIZE:]


def ota_update_config(environment: Environment, layout: LayoutFacts) -> str:
    """Render what the image checks before it accepts an OTA image from the network."""

    return update_config_header(
        layout,
        {"kOta": "ota", "kFilesystem": "filesystem"},
        # One image spans both code regions, without CRCs.
        raw_limit=logical_size(layout.region("cp").size + layout.region("application").size),
        # The SDK's packer always compresses with gzip and encrypts with AES-256.
        encryption=OTA_ENCRYPTION["aes256"],
        compression=OTA_COMPRESSION["gzip"],
        tag=ota_compatibility_tag(environment, layout),
    )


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


def package_armino(
    context: BuildContext, layout: LayoutFacts, factory_image: Path, ota_image: Path
) -> PackageResult:
    """Package the SDK's validated factory and OTA images with a fresh LittleFS image."""

    item = context.environment
    filesystem = layout.region("filesystem")
    ota = layout.region("ota")
    staging = context.work_dir / "package-staging"
    if staging.exists():
        shutil.rmtree(staging)
    (staging / "factory").mkdir(parents=True)
    (staging / "ota").mkdir()
    firmware = Path(shutil.copy2(factory_image, staging / "factory" / "firmware.bin"))
    littlefs = staging / "factory" / "littlefs.bin"
    create_filesystem_image(littlefs, filesystem.size, item.filesystem)
    update = Path(shutil.copy2(ota_image, staging / "ota" / "application.rbl"))

    layout_metadata = {
        **layout.metadata(),
        "file": str(layout.manifest.relative_to(ROOT)),
        "sha256": sha256(layout.manifest),
    }
    manifest: dict[str, object] = {
        "schema": PACKAGE_SCHEMA,
        "product": "newmota",
        "version": context.version,
        "source": source_state(),
        "target": {
            "environment": item.name,
            "board": item.board,
            "chip": item.chip,
            "platform": item.platform,
            "profile": item.profile,
            "language": item.language,
            "flash_bytes": item.flash_kb * 1024,
            "psram_bytes": item.psram_kb * 1024 if item.psram_kb is not None else None,
            "console": item.console,
            "sdk_target": item.sdk_target,
            "role": item.role,
            "safeboot": item.safeboot,
        },
        "sdk": {
            "name": context.sdk.name,
            "version": context.sdk.version,
            "revision": context.sdk.revision,
            "programmer": context.sdk.programmer,
            "programmer_version": context.sdk.programmer_version,
            "programmer_status": context.sdk.programmer_status,
            "programmer_sha256": context.sdk.programmer_sha256,
        },
        "host_tools": {"bk7231tools": context.sdk.programmer_version},
        "configuration": {
            "environment": item.configuration_provenance(),
            "identity": context.native_config.identity,
            "features": context.features.identity,
            "hardware": context.hardware.identity,
            "layout": layout_metadata,
        },
        "layout": layout_metadata,
        "qualification": {
            "factory": "armino-bk7231tools-raw",
            "safeboot": "not-applicable",
            "ota": "armino-rbl",
            "deployment": "unqualified",
        },
        "flashable": True,
        "deployable": False,
        "signing": {"status": "unsigned-development"},
        "ota": {
            "status": "armino-rbl",
            "artifacts": [
                {
                    "role": "application-update",
                    "format": "rbl",
                    "path": str(update.relative_to(staging)),
                    "offset": ota.offset,
                    "size": update.stat().st_size,
                    "size_limit": ota.size,
                }
            ],
            "erases": [],
            "preserves": [
                region.name
                for region in layout.regions
                if region.name not in ("cp", "application", *UPDATE_REGIONS)
            ],
        },
        "flash": {
            "protocol": "bk7231tools-python",
            "protocol_version": context.sdk.programmer_version,
            "before": "hardware-reset-or-manual",
            "after": "chip-reboot",
            "preserves": [
                region.name for region in layout.regions if region.name not in FACTORY_REGIONS
            ],
            "components": [
                {
                    "name": path.name,
                    "role": role,
                    "path": str(path.relative_to(staging)),
                    "offset": offset,
                }
                for path, role, offset in (
                    (firmware, "factory", 0),
                    (littlefs, "factory-component", filesystem.offset),
                )
            ],
        },
        "monitor": {"baud": 115200},
        "artifacts": [
            _artifact(staging, firmware, "factory", offset=0),
            _artifact(staging, littlefs, "factory-component", offset=filesystem.offset),
            _artifact(
                staging, update, "application-update", offset=ota.offset, size_limit=ota.size
            ),
        ],
    }
    (staging / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    destination = package_manifest_path(item.name, context.version).parent
    if destination.exists():
        shutil.rmtree(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    staging.rename(destination)
    print(f"Firmware package: {(destination / 'manifest.json').relative_to(ROOT)}")

    package = load_package(destination / "manifest.json")
    print(f"Factory package: {write_factory_package(package).relative_to(ROOT)}")
    artifacts = tuple(
        Artifact(package.file(str(record["path"])), str(record["role"]))
        for record in package.data["artifacts"]
    )
    return PackageResult(status="flashable", flashable=True, deployable=False, artifacts=artifacts)
