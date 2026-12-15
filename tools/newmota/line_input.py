"""Local echo, line editing and history for the serial monitors.

Every monitor reads the keyboard one key at a time: pyserial's miniterm for Beken, Bouffalo,
AmebaD and Pico, esp-idf-monitor for ESP. LineInput collects those keys into a line that is
shown and edited locally and sent whole on Enter, through the monitor's own line-ending
translation. Device output keeps streaming: the line leaves the screen before each chunk and
is drawn again after it, like a readline prompt. Keys the editor does not use (Ctrl+C, Tab,
other control keys) go to the device at once, as before; the monitors' exit and menu keys
never reach it.

Editing: Left/Right, Home/End, Backspace/Delete, Up/Down for the history of this session,
Ctrl+A/E/B/F/P/N/U/K/W, and Alt+B/F or Ctrl/Alt+Left/Right for words.

Standard library only: the ESP monitor imports this module in the ESP-IDF Python.
`python -m newmota.line_input` takes miniterm's arguments and runs it with line input.
"""

from __future__ import annotations

import codecs
import shutil
import threading
import unicodedata
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from typing import Any

ENTER = "\r\n"
BACKSPACE = "\x08\x7f"
CONTROL_KEYS = {
    "\x01": "home",
    "\x02": "left",
    "\x05": "end",
    "\x06": "right",
    "\x0b": "kill_end",
    "\x0e": "down",
    "\x10": "up",
    "\x15": "kill_home",
    "\x17": "kill_word",
}
# ESC [ <final> and ESC O <final>; a modifier (ESC [ 1 ; 5 D) on Left/Right moves by word.
CURSOR_KEYS = {"A": "up", "B": "down", "C": "right", "D": "left", "H": "home", "F": "end"}
WORD_KEYS = {"C": "word_right", "D": "word_left", "b": "word_left", "f": "word_right"}
TILDE_KEYS = {"1": "home", "7": "home", "4": "end", "8": "end", "3": "delete"}


def _width(character: str) -> int:
    if unicodedata.combining(character):
        return 0
    return 2 if unicodedata.east_asian_width(character) in ("W", "F") else 1


def _terminal_columns() -> int:
    return max(shutil.get_terminal_size().columns, 1)


def _key_action(sequence: str) -> str | None:
    """The editing action of a key escape sequence; None while it is incomplete."""

    if len(sequence) < 2:
        return None
    kind = sequence[1]
    if kind == "O":
        return None if len(sequence) < 3 else CURSOR_KEYS.get(sequence[2], "")
    if kind != "[":
        return WORD_KEYS.get(kind, "") if kind in "bf" else ""
    final = sequence[-1]
    if len(sequence) < 3 or not "\x40" <= final <= "\x7e":
        return None
    parameters = sequence[2:-1]
    if final == "~":
        return TILDE_KEYS.get(parameters.split(";")[0], "")
    if ";" in parameters and final in "CD":
        return WORD_KEYS[final]
    return CURSOR_KEYS.get(final, "")


def _output_escape_done(sequence: str) -> bool:
    """Whether an escape sequence in device output is complete (CSI, OSC, charset, two-byte)."""

    if len(sequence) < 2:
        return False
    kind = sequence[1]
    if kind == "[":
        return len(sequence) > 2 and "\x40" <= sequence[-1] <= "\x7e"
    if kind == "]":
        return sequence.endswith(("\x07", "\x1b\\"))
    if kind in "()*+":
        return len(sequence) > 2
    return True


def _word_start(line: list[str], cursor: int) -> int:
    while cursor and line[cursor - 1].isspace():
        cursor -= 1
    while cursor and not line[cursor - 1].isspace():
        cursor -= 1
    return cursor


def _word_end(line: list[str], cursor: int) -> int:
    while cursor < len(line) and line[cursor].isspace():
        cursor += 1
    while cursor < len(line) and not line[cursor].isspace():
        cursor += 1
    return cursor


class LineInput:
    """One editable input line kept below streaming output; safe to use from two threads.

    Positions are display columns counted from the start of the current output line, so a
    line that wraps or follows unfinished device output is still erased exactly.
    """

    def __init__(
        self,
        write: Callable[[str], None],
        columns: Callable[[], int] = _terminal_columns,
        history: list[str] | None = None,
    ) -> None:
        self._write = write
        self._columns = columns
        self.history = [] if history is None else history
        self._lock = threading.RLock()
        self._hidden = 0
        self._line: list[str] = []
        self._cursor = 0
        self._recall = len(self.history)
        self._draft: list[str] = []
        self._escape = ""
        self._column = 0
        self._output_escape = ""
        self._decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self._shown_at: int | None = None
        self._shown_width = 0

    @property
    def text(self) -> str:
        return "".join(self._line)

    @property
    def cursor(self) -> int:
        return self._cursor

    def key(self, keys: str) -> str:
        """Handle console keys; return what goes to the device now, if anything.

        A finished line comes back with a trailing newline, for the monitor's EOL translation.
        """

        with self._lock:
            return "".join(self._key(character) for character in keys)

    @contextmanager
    def hidden(self) -> Iterator[None]:
        """Keep the line off the screen meanwhile, without blocking the other thread."""

        with self._lock:
            self._hidden += 1
            self._emit(self._erase())
        try:
            yield
        finally:
            with self._lock:
                self._hidden -= 1
                self._emit(self._draw())

    @contextmanager
    def above(self) -> Iterator[None]:
        """Write output meanwhile; the line comes back below it. Key echo waits."""

        with self._lock, self.hidden():
            yield

    def track(self, text: str) -> None:
        """Follow the cursor column through text written to the terminal in above()."""

        with self._lock:
            newline = text.rfind("\n")
            if newline >= 0:
                self._column, self._output_escape = 0, ""
                text = text[newline + 1 :]
            column, escape = self._column, self._output_escape
            for character in text:
                if escape:
                    escape += character
                    if _output_escape_done(escape):
                        escape = ""
                elif character == "\x1b":
                    escape = character
                elif character == "\r":
                    # To the start of the screen row; a full row still counts as the one before.
                    columns = self._columns()
                    column = (column - 1) // columns * columns if column else 0
                elif character == "\b":
                    column = max(column - 1, 0)
                elif character == "\t":
                    columns = self._columns()
                    within = column % columns
                    column += min(within // 8 * 8 + 8, columns - 1) - within
                elif character.isprintable():
                    column += _width(character)
            self._column, self._output_escape = column, escape

    def track_bytes(self, data: bytes) -> None:
        self.track(self._decoder.decode(data))

    def _emit(self, text: str) -> None:
        if text:
            self._write(text)

    def _key(self, character: str) -> str:
        if self._escape:
            self._escape += character
            action = _key_action(self._escape)
            if action is not None:
                self._escape = ""
                if action:
                    self._edit(action)
            return ""
        if character == "\x1b":
            self._escape = character
        elif character in ENTER:
            return self._enter()
        elif character in BACKSPACE:
            self._edit("backspace")
        elif character in CONTROL_KEYS:
            self._edit(CONTROL_KEYS[character])
        elif character == "\x03":
            self._recall, self._draft = len(self.history), []
            self._show([], 0)
            return character
        elif character.isprintable():
            self._insert(character)
        else:
            return character
        return ""

    def _edit(self, action: str) -> None:
        line, cursor = self._line, self._cursor
        if action in ("up", "down"):
            self._recall_history(-1 if action == "up" else 1)
            return
        if action == "left":
            cursor = max(cursor - 1, 0)
        elif action == "right":
            cursor = min(cursor + 1, len(line))
        elif action == "home":
            cursor = 0
        elif action == "end":
            cursor = len(line)
        elif action == "word_left":
            cursor = _word_start(line, cursor)
        elif action == "word_right":
            cursor = _word_end(line, cursor)
        elif action == "backspace" and cursor:
            line, cursor = line[: cursor - 1] + line[cursor:], cursor - 1
        elif action == "delete":
            line = line[:cursor] + line[cursor + 1 :]
        elif action == "kill_home":
            line, cursor = line[cursor:], 0
        elif action == "kill_end":
            line = line[:cursor]
        elif action == "kill_word":
            start = _word_start(line, cursor)
            line, cursor = line[:start] + line[cursor:], start
        self._show(line, cursor)

    def _recall_history(self, step: int) -> None:
        index = self._recall + step
        if not 0 <= index <= len(self.history):
            return
        if self._recall == len(self.history):
            self._draft = self._line
        self._recall = index
        line = list(self.history[index]) if index < len(self.history) else self._draft
        self._show(line, len(line))

    def _insert(self, character: str) -> None:
        if self._shown_at is None or self._hidden or self._cursor != len(self._line):
            line = self._line[: self._cursor] + [character] + self._line[self._cursor :]
            self._show(line, self._cursor + 1)
            return
        # Typing or pasting at the end: write just the new character.
        self._line = self._line + [character]
        self._cursor += 1
        self._shown_width += _width(character)
        self._shown_at = self._column + self._shown_width
        self._emit(character + ("\r\n" if self._shown_at % self._columns() == 0 else ""))

    def _enter(self) -> str:
        text = self.text
        if text and (not self.history or self.history[-1] != text):
            self.history.append(text)
        self._recall, self._draft = len(self.history), []
        # The sent line stays on screen, as with a terminal's local echo.
        output = "\r\n"
        if self._shown_at is not None:
            columns = self._columns()
            end = self._column + self._shown_width
            output = self._move(self._shown_at, end, columns) + (
                "" if end % columns == 0 else "\r\n"
            )
        self._emit(output)
        self._line, self._cursor, self._shown_at, self._shown_width = [], 0, None, 0
        self._column = 0
        return text + "\n"

    def _show(self, line: list[str], cursor: int) -> None:
        if line == self._line and cursor == self._cursor:
            return
        output = self._erase()
        self._line, self._cursor = line, cursor
        self._emit(output + self._draw())

    def _erase(self) -> str:
        if self._shown_at is None:
            return ""
        output = self._move(self._shown_at, self._column, self._columns()) + "\x1b[J"
        self._shown_at, self._shown_width = None, 0
        return output

    def _draw(self) -> str:
        if not self._line or self._hidden or self._shown_at is not None:
            return ""
        columns = self._columns()
        width = sum(map(_width, self._line))
        end = self._column + width
        at = self._column + sum(map(_width, self._line[: self._cursor]))
        # A line that ends at the right edge leaves the cursor on that row until the next
        # character; move it to the next row so every position maps to one screen cell.
        output = self.text + ("\r\n" if end % columns == 0 else "")
        self._shown_at, self._shown_width = at, width
        return output + self._move(end, at, columns)

    @staticmethod
    def _move(source: int, target: int, columns: int) -> str:
        rows = target // columns - source // columns
        vertical = f"\x1b[{-rows}A" if rows < 0 else f"\x1b[{rows}B" if rows else ""
        return f"{vertical}\x1b[{target % columns + 1}G"


def line_miniterm(miniterm: Any, history: list[str] | None = None) -> type:
    """pyserial's Miniterm class with keyboard input for the device going through LineInput.

    miniterm is the serial.tools.miniterm module; history may be shared between sessions.
    """

    class LineMiniterm(miniterm.Miniterm):
        def __init__(self, *args: Any, **kwargs: Any) -> None:
            super().__init__(*args, **kwargs)
            console = self.console
            write, write_bytes = console.write, console.write_bytes
            line = self.line_input = LineInput(write, history=history)

            def write_text(text: str) -> None:
                with line.above():
                    write(text)
                    line.track(text)

            def write_raw(data: bytes) -> None:
                with line.above():
                    write_bytes(data)
                    line.track_bytes(data)

            console.write, console.write_bytes = write_text, write_raw

        def writer(self) -> None:
            """miniterm's writer; keys for the device go through the line editor."""

            menu_active = False
            try:
                while self.alive:
                    try:
                        key = self.console.getkey()
                    except KeyboardInterrupt:
                        key = "\x03"
                    if not self.alive:
                        break
                    if menu_active:
                        menu_active = False
                        # Not above(): menu actions may stop the reader, which waits for it.
                        with self.line_input.hidden():
                            self.handle_menu_key(key)
                    elif key == self.menu_character:
                        menu_active = True
                    elif key == self.exit_character:
                        self.stop()
                        break
                    else:
                        text = self.line_input.key(key)
                        if text:
                            for transformation in self.tx_transformations:
                                text = transformation.tx(text)
                            self.serial.write(self.tx_encoder.encode(text))
            except BaseException:
                self.alive = False
                raise

    return LineMiniterm


def main() -> None:
    """Run pyserial's miniterm, with its own arguments, and line input."""

    from serial.tools import miniterm

    miniterm.Miniterm = line_miniterm(miniterm)
    miniterm.main()


if __name__ == "__main__":
    main()
