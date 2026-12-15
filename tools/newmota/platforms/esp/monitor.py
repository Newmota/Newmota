"""Run esp-idf-monitor with Newmota's line input: local echo, line editing and history.

Keys for the device go through newmota.line_input and reach esp-idf-monitor as whole lines,
so its EOL translation, exit key, menu and address decoding stay as they are. Output written
by the monitor (chip output, notes, decoded backtraces) keeps the input line below it. With
--on-chip-usb the port opens without the DTR/RTS changes that reset an on-chip USB console.
"""

from __future__ import annotations

import sys
from pathlib import Path

# This script runs in the ESP-IDF Python, which does not have newmota on its path.
sys.path.append(str(Path(__file__).resolve().parents[3]))

from esp_idf_monitor.base import console_reader
from esp_idf_monitor.base.key_config import (
    COMMAND_KEYS,
    EXIT_KEY,
    MENU_KEY,
    SKIP_MENU_KEY,
)
from esp_idf_monitor.base.serial_reader import SerialReader
from esp_idf_monitor.idf_monitor import main as idf_monitor_main
from serial.tools import miniterm

from newmota.line_input import LineInput

# The input line of the interactive console, once the monitor has created it.
active_line: LineInput | None = None


class LineParser:
    """esp-idf-monitor's key parser behind the line editor; monitor keys pass straight on."""

    def __init__(self, parser: object, line: LineInput) -> None:
        self._parser = parser
        self._line = line

    def __getattr__(self, name: str) -> object:
        return getattr(self._parser, name)

    def parse(self, key: str) -> tuple | None:
        parser = self._parser
        if (
            parser._pressed_menu_key
            or key in (MENU_KEY, EXIT_KEY)
            or (SKIP_MENU_KEY and key in COMMAND_KEYS)
        ):
            with self._line.hidden():
                return parser.parse(key)
        text = self._line.key(key)
        return parser.parse(text) if text else None


def _above_line(function):  # type: ignore[no-untyped-def]
    """Wrap a monitor message printer; its messages end with a newline."""

    def printer(*args, **kwargs):  # type: ignore[no-untyped-def]
        line = active_line
        if line is None:
            return function(*args, **kwargs)
        with line.above():
            result = function(*args, **kwargs)
            line.track("\n")
            return result

    return printer


def _open_without_control_line_changes(reader: SerialReader, reset: bool) -> None:
    if reset:
        raise RuntimeError("on-chip USB monitor requires --no-reset")

    # The stock monitor changes DTR and RTS around every open. On an ESP32-S3
    # on-chip USB port that is a device reset/bootloader control sequence, not
    # an inert serial-port setup operation. Preserve the running application.
    reader.serial.dtr = False
    reader.serial.rts = False
    reader.serial.open()


def _install_line_console() -> None:
    """Keep the input line below what the monitor writes through miniterm's console.

    Console itself is patched, not replaced: pyserial's Console calls super(Console, self).
    """

    console = miniterm.Console
    console_init, write, write_bytes = console.__init__, console.write, console.write_bytes

    def init(self) -> None:  # type: ignore[no-untyped-def]
        global active_line
        console_init(self)
        self.line = active_line = LineInput(lambda text: write(self, text))

    def write_text(self, text: str) -> None:  # type: ignore[no-untyped-def]
        with self.line.above():
            write(self, text)
            self.line.track(text)

    def write_raw(self, data: bytes) -> None:  # type: ignore[no-untyped-def]
        with self.line.above():
            write_bytes(self, data)
            self.line.track_bytes(data)

    console.__init__, console.write, console.write_bytes = init, write_text, write_raw


def main() -> None:
    if "--on-chip-usb" in sys.argv:
        sys.argv.remove("--on-chip-usb")
        SerialReader.open_serial = _open_without_control_line_changes

    _install_line_console()
    reader_init = console_reader.ConsoleReader.__init__

    def init_with_line_input(self, console, *args, **kwargs):  # type: ignore[no-untyped-def]
        reader_init(self, console, *args, **kwargs)
        if isinstance(console, miniterm.Console):
            self.parser = LineParser(self.parser, console.line)

    console_reader.ConsoleReader.__init__ = init_with_line_input
    try:
        from esp_pylib.logger import EspLog  # esp-idf-monitor 1.10 and later
    except ImportError:
        from esp_idf_monitor.base import output_helpers

        output_helpers.color_print = _above_line(output_helpers.color_print)
    else:
        EspLog.print = _above_line(EspLog.print)
    idf_monitor_main()


if __name__ == "__main__":
    main()
