"""Build-tail size report: image slots and static RAM against what the target offers."""

from __future__ import annotations

import json
import re
import struct
from collections.abc import Mapping
from pathlib import Path

from newmota.model import ROOT, ApplicationUpdate, BuildError, MemoryUsage

BAR_WIDTH = 20
WARN_PERCENT = 90
SHF_ALLOC = 0x2


def package_usage(manifest: Path) -> tuple[MemoryUsage, ...]:
    """Read the application and safeboot slot use from a firmware package manifest."""

    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise BuildError(f"cannot read {manifest}: {error}") from error
    rows = []
    for update in data.get("ota", {}).get("artifacts", ()):
        if update.get("role") == "application-update":
            used = update.get("native_size") or update["size"]
            rows.append(MemoryUsage("app", used, update["size_limit"]))
    safeboot = data.get("safeboot")
    if safeboot:
        image = manifest.parent / safeboot["path"]
        rows.append(MemoryUsage("safeboot", image.stat().st_size, safeboot["size_limit"]))
    return tuple(rows)


def check_slot_fit(image: Path, label: str, slot: str, limit: int) -> int:
    """Return the image size; fail when the image is missing, empty, or larger than its slot."""

    if not image.is_file():
        raise BuildError(f"{label} image is missing: {image}")
    size = image.stat().st_size
    if size == 0 or size > limit:
        raise BuildError(f"{label} image is {size} bytes but its {slot} slot allows {limit} bytes")
    return size


def application_update(
    image: Path, label: str, slot: str, offset: int, limit: int
) -> ApplicationUpdate:
    """Check an application-only image against its slot and describe the wired write."""

    size = check_slot_fit(image, label, slot, limit)
    print(
        f"Application update: {image.relative_to(ROOT)} -> {slot} at {offset:#x} "
        f"({size}/{limit} bytes)"
    )
    return ApplicationUpdate(image, offset, limit)


def update_usage(update: ApplicationUpdate) -> MemoryUsage:
    """Slot use of an application-only image; matches the package report's app row."""

    return MemoryUsage("app", update.image.stat().st_size, update.size_limit)


def elf_sections(path: Path) -> list[tuple[str, int, int]]:
    """Return (name, address, size) for every allocated section of a 32-bit ELF."""

    data = path.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 1:
        raise BuildError(f"{path} is not a 32-bit ELF file")
    order = "<" if data[5] == 1 else ">"
    (table,) = struct.unpack_from(order + "I", data, 0x20)
    entry_size, count, names_index = struct.unpack_from(order + "HHH", data, 0x2E)
    headers = [
        struct.unpack_from(order + "10I", data, table + index * entry_size)
        for index in range(count)
    ]
    names = headers[names_index][4]
    sections = []
    for name, _type, flags, address, _offset, size, *_ in headers:
        if flags & SHF_ALLOC and size:
            start = names + name
            sections.append((data[start : data.index(b"\0", start)].decode(), address, size))
    return sections


def linker_regions(path: Path) -> dict[str, tuple[int, int]]:
    """Parse the GNU ld "Memory Configuration" table into name -> (origin, length)."""

    text = path.read_text(encoding="utf-8", errors="replace")
    match = re.search(
        r"^Memory Configuration\n\nName +Origin +Length.*\n((?:.+\n)+)", text, re.MULTILINE
    )
    if match is None:
        raise BuildError(f"{path} has no linker memory configuration")
    regions = {}
    pending = ""
    for line in match.group(1).splitlines():
        fields = (pending + " " + line).split()
        if len(fields) < 3:
            pending = " ".join(fields)  # ld wraps names longer than its column
            continue
        pending = ""
        if fields[0] != "*default*":
            regions[fields[0]] = (int(fields[1], 16), int(fields[2], 16))
    return regions


def linker_ram_usage(elf: Path, linker_map: Path, regions: Mapping[str, bool]) -> MemoryUsage:
    """Sum allocated sections placed in RAM regions.

    regions maps a linker region name to whether its length counts toward the total;
    aliases of the same physical RAM (cached/uncached windows) count only once.
    """

    declared = linker_regions(linker_map)
    present = {name: declared[name] for name in regions if name in declared}
    if not any(regions[name] for name in present):
        raise BuildError(f"{linker_map} declares none of the RAM regions {', '.join(regions)}")
    used = sum(
        size
        for _name, address, size in elf_sections(elf)
        if any(origin <= address < origin + length for origin, length in present.values())
    )
    total = sum(length for name, (_origin, length) in present.items() if regions[name])
    return MemoryUsage("ram", used, total)


def format_usage(rows: tuple[MemoryUsage, ...]) -> list[str]:
    """Render one bar line per row: label, bar, percent, used / total KiB, warning."""

    if not rows:
        return []
    label_width = max(len(row.name) for row in rows)
    used_width = max(len(f"{row.used / 1024:.1f}") for row in rows)
    total_width = max(len(f"{row.total / 1024:.1f}") for row in rows)
    lines = ["Size:"]
    for row in rows:
        percent = row.used * 100 // row.total if row.total else 100
        filled = min(BAR_WIDTH, row.used * BAR_WIDTH // row.total if row.total else BAR_WIDTH)
        bar = "#" * filled + "." * (BAR_WIDTH - filled)
        line = (
            f"  {row.name:<{label_width}}  [{bar}] {percent:>3}%  "
            f"{row.used / 1024:>{used_width}.1f} / {row.total / 1024:>{total_width}.1f} KiB"
        )
        lines.append(line + ("  !" if percent >= WARN_PERCENT else ""))
    return lines


def print_usage(rows: tuple[MemoryUsage, ...]) -> None:
    """Print the size table at the end of a build."""

    lines = format_usage(rows)
    if lines:
        print("\n" + "\n".join(lines), flush=True)
