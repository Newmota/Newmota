"""Pack and check Berry extension packages, /ext/<id>.next.

From the repository root:
    PYTHONPATH=tools python3 -m newmota.ext_pack <id>.next <id>.be [<member> ...]
    PYTHONPATH=tools python3 -m newmota.ext_pack --check <id>.next

Members keep their file names; the first is the main file <id>.be. A member is a Tamp stream
with a 10-bit window, or its stored bytes where Tamp does not make it smaller.
"""

from __future__ import annotations

import argparse
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from newmota.host import cross_build_environment
from newmota.model import BuildError
from newmota.tamp import TAMP

MAGIC = b"NXT1"
TAMP_FLAG = 0x01
# offset, stored_size, raw_size, flags, name_len; the name follows.
ENTRY = struct.Struct("<IIIBB")
NAME_CHARACTERS = frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")
# The firmware's filesystem path limit (kPathCapacity 192 with the terminator).
PATH_LIMIT = 191
COMPRESSOR = Path(__file__).with_name("ext_compress.c")


def compile_tool(directory: Path) -> Path:
    """Build the host Tamp tool from the vendored sources."""

    compiler = next(filter(None, map(shutil.which, ("cc", "clang", "gcc"))), None)
    if compiler is None:
        raise BuildError("ext_pack needs a host C compiler (cc, clang, or gcc)")
    binary = directory / "ext_compress"
    subprocess.run(
        [
            compiler,
            "-std=c99",
            "-O2",
            "-w",
            "-DTAMP_LAZY_MATCHING=0",
            "-DTAMP_EXTENDED=1",
            "-DTAMP_STREAM=0",
            f"-I{TAMP}",
            str(COMPRESSOR),
            *(str(TAMP / name) for name in ("common.c", "compressor.c", "decompressor.c")),
            "-o",
            str(binary),
        ],
        check=True,
        env=cross_build_environment(),
    )
    return binary


def _tamp(tool: Path, mode: str, data: bytes) -> bytes:
    """Compress (c) or decompress (d) one member with the host tool."""

    source, result = tool.with_name("input"), tool.with_name("output")
    source.write_bytes(data)
    process = subprocess.run(
        [str(tool), mode, str(source), str(result)],
        capture_output=True,
        text=True,
        env=cross_build_environment(),
    )
    if process.returncode:
        raise BuildError(process.stderr.strip() or "ext_compress failed")
    return result.read_bytes()


def _check_names(package: str, names: list[str]) -> None:
    if not package.endswith(".next"):
        raise BuildError(f"{package}: a package is named <id>.next")
    package_id = package.removesuffix(".next")
    if not names or names[0] != f"{package_id}.be":
        raise BuildError(f"member 0 must be {package_id}.be")
    if len(names) > 0xFFFF:
        raise BuildError("too many members")
    seen: set[str] = set()
    for name in names:
        if not name or not set(name) <= NAME_CHARACTERS:
            raise BuildError(f"{name!r}: member names use only A-Z a-z 0-9 . _ -")
        if name in seen:
            raise BuildError(f"{name}: duplicate member")
        seen.add(name)
        if len(f"/ext/{package}/{name}") > PATH_LIMIT:
            raise BuildError(f"/ext/{package}/{name}: longer than {PATH_LIMIT} bytes")


def pack(output: Path, members: list[Path], tool: Path) -> None:
    """Write the package after every Tamp member has decompressed to its bytes."""

    names = [member.name for member in members]
    _check_names(output.name, names)
    entries = []
    for name, member in zip(names, members):
        raw = member.read_bytes()
        stream = _tamp(tool, "c", raw)
        if _tamp(tool, "d", stream) != raw:
            raise BuildError(f"{name}: the Tamp stream does not decompress to the member")
        tamp = len(stream) < len(raw)
        entries.append((name, len(raw), stream if tamp else raw, tamp))
    offset = len(MAGIC) + 2 + sum(ENTRY.size + len(name) for name in names)
    parts = [MAGIC, struct.pack("<H", len(entries))]
    for name, raw_size, payload, tamp in entries:
        flags = TAMP_FLAG if tamp else 0
        parts.append(ENTRY.pack(offset, len(payload), raw_size, flags, len(name)) + name.encode())
        offset += len(payload)
    parts.extend(payload for _, _, payload, _ in entries)
    output.write_bytes(b"".join(parts))


def check(path: Path, tool: Path) -> list[tuple[str, int, bool]]:
    """Validate a package and return name, raw size and Tamp flag of each member."""

    data = path.read_bytes()
    if data[: len(MAGIC)] != MAGIC or len(data) < len(MAGIC) + 2:
        raise BuildError(f"{path.name}: no {MAGIC.decode()} package")
    (count,) = struct.unpack_from("<H", data, len(MAGIC))
    position = len(MAGIC) + 2
    entries = []
    for _ in range(count):
        if position + ENTRY.size > len(data):
            raise BuildError(f"{path.name}: the index is cut short")
        offset, stored, raw, flags, length = ENTRY.unpack_from(data, position)
        position += ENTRY.size + length
        name = data[position - length : position].decode("latin-1")
        if position > len(data):
            raise BuildError(f"{path.name}: the index is cut short")
        entries.append((name, offset, stored, raw, flags))
    _check_names(path.name, [entry[0] for entry in entries])
    members = []
    for name, offset, stored, raw, flags in entries:
        if flags & ~TAMP_FLAG or offset < position or offset + stored > len(data):
            raise BuildError(f"{name}: the index entry points outside the payloads")
        payload = data[offset : offset + stored]
        tamp = bool(flags & TAMP_FLAG)
        if tamp and stored >= raw:
            raise BuildError(f"{name}: a Tamp member must be smaller than its raw bytes")
        size = len(_tamp(tool, "d", payload)) if tamp else stored
        if size != raw:
            raise BuildError(f"{name}: holds {size} bytes, the index says {raw}")
        members.append((name, raw, tamp))
    return members


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="ext_pack", description="Pack or check a Berry extension package, /ext/<id>.next."
    )
    parser.add_argument("--check", action="store_true", help="check the package instead")
    parser.add_argument("package", type=Path, help="the <id>.next file")
    parser.add_argument("members", type=Path, nargs="*", help="member files, <id>.be first")
    args = parser.parse_args(argv)
    if args.check == bool(args.members):
        parser.error("give the members to pack, or --check without members")
    with tempfile.TemporaryDirectory() as directory:
        try:
            tool = compile_tool(Path(directory))
            if not args.check:
                pack(args.package, args.members, tool)
            for name, raw, tamp in check(args.package, tool):
                print(f"{name}: {raw} bytes, {'Tamp' if tamp else 'stored'}")
        except (BuildError, OSError, subprocess.CalledProcessError) as error:
            print(f"ext_pack: {error}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
