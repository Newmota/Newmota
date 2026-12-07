"""Stage the vendored Tamp decompressor for the shared unit src/app/support/tamp.c."""

from __future__ import annotations

from pathlib import Path

from newmota.host import copy_if_changed
from newmota.model import ROOT

TAMP = ROOT / "src/third_party/tamp"
# The decompressor sources, staged as tamp/<name> for the one file that compiles them.
TAMP_FILES = ("common.c", "common.h", "decompressor.c", "decompressor.h")
STAGED = tuple(f"tamp/{name}" for name in TAMP_FILES)


def stage_tamp(directory: Path) -> None:
    """Copy the decompressor sources beside the feature header."""

    (directory / "tamp").mkdir(parents=True, exist_ok=True)
    for name in TAMP_FILES:
        copy_if_changed(TAMP / name, directory / "tamp" / name)
