"""Armino SDK of the beken platform; no SDK or device imports at registration time."""

from ... import PlatformDefinition

PLATFORM = PlatformDefinition(
    key="beken",
    sdk_key="armino",
    package=__name__,
    adapter_name="ArminoAdapter",
    flasher_name="ArminoFlasher",
)
