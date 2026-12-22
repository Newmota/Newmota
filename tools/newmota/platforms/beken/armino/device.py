"""Device operations of the Armino chips; none is implemented yet."""

from __future__ import annotations

from newmota.device import UnqualifiedFlasher


class ArminoFlasher(UnqualifiedFlasher):
    """Refuses every operation at its first step, before a port is chosen or a build starts."""

    platform_name = "Beken Armino"
    reason = "not implemented yet"

    def resolve_programming_port(self, requested: str | None) -> str:
        del requested
        raise self._unavailable("wired programming")

    def resolve_monitor_port(self, requested: str | None, programming_port: str) -> str:
        del requested, programming_port
        raise self._unavailable("monitor")
