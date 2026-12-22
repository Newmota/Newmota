"""One explicit, lazy registry for native builds, setup, and device operations."""

from __future__ import annotations

from dataclasses import dataclass
from importlib import import_module
from pathlib import Path
from types import ModuleType
from typing import TYPE_CHECKING

from ..model import ROOT, BuildError, SetupUnavailable

if TYPE_CHECKING:
    from ..device import DeviceAdapter
    from ..model import ChipDefinition, Environment, PlatformAdapter


@dataclass(frozen=True)
class PlatformDefinition:
    key: str
    sdk_key: str
    package: str
    adapter_name: str
    flasher_name: str
    # Other SDKs of the family with their own build and device code; a chip's `sdk` selects one.
    sdks: tuple[PlatformDefinition, ...] = ()

    def for_sdk(self, sdk_key: str) -> PlatformDefinition:
        return next((item for item in self.sdks if item.sdk_key == sdk_key), self)

    @property
    def build(self) -> ModuleType:
        return import_module(f"{self.package}.build")

    @property
    def adapter(self) -> type[PlatformAdapter]:
        return getattr(self.build, self.adapter_name)

    def setup(self, chips: list[str], dry_run: bool, sdk_key: str) -> None:
        if self.key == "esp":
            self.build.setup(chips, dry_run, sdk_key=sdk_key)
        else:
            self.build.setup(chips, dry_run)

    def setup_issue(self, chips: list[str], sdk_key: str) -> str | None:
        if self.key == "esp":
            return self.build.setup_issue(chips, sdk_key=sdk_key)
        return self.build.setup_issue(chips)

    def flasher(self) -> DeviceAdapter:
        return getattr(import_module(f"{self.package}.device"), self.flasher_name)()

    def build_input_paths(self) -> tuple[Path, ...]:
        """Track shared tooling and all selected-platform helpers, including new ones."""
        root = ROOT / "tools" / "newmota"
        return tuple(
            sorted(
                (
                    *root.glob("*.py"),
                    root / "platforms" / "__init__.py",
                    *(root / "platforms" / self.key).rglob("*.py"),
                )
            )
        )


def _registry() -> dict[str, PlatformDefinition]:
    from .amebad import PLATFORM as amebad
    from .beken import PLATFORM as beken
    from .bouffalo import PLATFORM as bouffalo
    from .esp import PLATFORM as esp
    from .pico import PLATFORM as pico

    return {item.key: item for item in (esp, bouffalo, beken, amebad, pico)}


PLATFORM_REGISTRY = _registry()


def platform_for_build(target: Environment | ChipDefinition) -> PlatformDefinition:
    try:
        return PLATFORM_REGISTRY[target.platform].for_sdk(target.sdk_key)
    except KeyError as error:
        raise BuildError(f"platform '{target.platform}' has no native build adapter") from error


def platform_for_setup(key: str, sdk_key: str) -> PlatformDefinition:
    try:
        return PLATFORM_REGISTRY[key].for_sdk(sdk_key)
    except KeyError as error:
        raise SetupUnavailable(f"unknown setup platform: {key}") from error


def flasher_for(environment: Environment) -> DeviceAdapter:
    from ..device import DeviceError

    try:
        definition = PLATFORM_REGISTRY[environment.platform]
    except KeyError as error:
        raise DeviceError(
            f"platform '{environment.platform}' has no wired device adapter"
        ) from error
    return definition.for_sdk(environment.sdk_key).flasher()
