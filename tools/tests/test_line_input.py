"""Checks of the monitors' line input, tools/newmota/line_input.py, without hardware."""

from __future__ import annotations

import os
import re
import select
import subprocess
import sys
import termios
import time
import unittest
from pathlib import Path

from newmota.line_input import LineInput
from newmota.model import ROOT

CSI = re.compile(r"\x1b\[([\d;]*)([A-Za-z])")


class Screen:
    """The VT100 subset LineInput writes, with the right-margin delay of real terminals."""

    def __init__(self, columns: int) -> None:
        self.columns = columns
        self.rows: list[list[str]] = [[]]
        self.row = self.column = 0
        self.pending = False

    def write(self, text: str) -> None:
        position = 0
        while position < len(text):
            match = CSI.match(text, position)
            if match:
                self._control(int(match.group(1).split(";")[0] or 1), match.group(2))
                position = match.end()
                continue
            self._character(text[position])
            position += 1

    def _cell(self) -> list[str]:
        while len(self.rows) <= self.row:
            self.rows.append([])
        line = self.rows[self.row]
        while len(line) <= self.column:
            line.append(" ")
        return line

    def _character(self, character: str) -> None:
        if character == "\r":
            self.column, self.pending = 0, False
        elif character == "\n":
            self.row, self.pending = self.row + 1, False
            self._cell()
        else:
            if self.pending:
                self.row, self.column, self.pending = self.row + 1, 0, False
            self._cell()[self.column] = character
            if self.column == self.columns - 1:
                self.pending = True
            else:
                self.column += 1

    def _control(self, count: int, final: str) -> None:
        self.pending = False
        if final == "A":
            self.row = max(self.row - count, 0)
        elif final == "B":
            self.row += count
        elif final == "G":
            self.column = count - 1
        elif final == "J":
            del self._cell()[self.column :]
            del self.rows[self.row + 1 :]
        elif final != "m":
            raise AssertionError(f"unexpected control sequence {final}")

    def lines(self) -> list[str]:
        return ["".join(line).rstrip() for line in self.rows]


class LineInputTest(unittest.TestCase):
    def setUp(self) -> None:
        self.screen = Screen(20)
        self.line = LineInput(self.screen.write, columns=lambda: self.screen.columns)

    def device(self, text: str) -> None:
        with self.line.above():
            self.screen.write(text)
            self.line.track(text)

    def cursor(self) -> tuple[int, int]:
        return self.screen.row, self.screen.column

    def test_typed_line_is_echoed_and_sent_on_enter(self) -> None:
        self.assertEqual(self.line.key("Status 0"), "")
        self.assertEqual(self.screen.lines(), ["Status 0"])
        self.assertEqual(self.line.key("\r"), "Status 0\n")
        self.assertEqual(self.screen.lines(), ["Status 0", ""])
        self.assertEqual(self.cursor(), (1, 0))
        self.assertEqual(self.line.key("\n"), "\n")

    def test_device_output_streams_above_the_line(self) -> None:
        self.line.key("Pow")
        self.device("12:00:01 log one\r\n12:00:02 log two\r\n")
        self.assertEqual(self.screen.lines(), ["12:00:01 log one", "12:00:02 log two", "Pow"])
        self.line.key("er")
        self.assertEqual(self.screen.lines()[-1], "Power")
        self.assertEqual(self.cursor(), (2, 5))

    def test_unfinished_device_line_is_kept(self) -> None:
        self.device("\x1b[0;32mboot: ")
        self.line.key("ab")
        self.assertEqual(self.screen.lines(), ["boot: ab"])
        self.device("done\x1b[0m\r\nnext")
        self.assertEqual(self.screen.lines(), ["boot: done", "nextab"])
        self.assertEqual(self.line.key("\r"), "ab\n")
        self.device("reply\r\n")
        self.assertEqual(self.screen.lines(), ["boot: done", "nextab", "reply", ""])

    def test_editing_keys(self) -> None:
        self.line.key("helo")
        self.line.key("\x1b[D")
        self.line.key("l")
        self.assertEqual((self.line.text, self.screen.lines()), ("hello", ["hello"]))
        self.line.key("\x01X")  # Ctrl+A
        self.line.key("\x1b[F!")  # End
        self.assertEqual(self.line.text, "Xhello!")
        self.line.key("\x1b[H\x1b[3~")  # Home, Delete
        self.assertEqual(self.line.text, "hello!")
        self.line.key("\x05\x7f\x7f")  # Ctrl+E, Backspace twice
        self.assertEqual(self.line.text, "hell")
        self.line.key(" world\x17")  # Ctrl+W
        self.assertEqual(self.line.text, "hell ")
        self.line.key("one two\x1b[1;5D\x0b")  # Ctrl+Left, Ctrl+K
        self.assertEqual(self.line.text, "hell one ")
        self.line.key("\x1bb\x15")  # Alt+B, Ctrl+U
        self.assertEqual((self.line.text, self.line.cursor), ("one ", 0))
        self.line.key("\x05\x02\x02\x06")  # Ctrl+E, Ctrl+B twice, Ctrl+F
        self.assertEqual(self.line.cursor, 3)
        self.assertEqual(self.screen.lines(), ["one"])
        self.assertEqual(self.cursor(), (0, 3))

    def test_history(self) -> None:
        for command in ("Status", "Power", "Power"):
            self.line.key(command + "\r")
        self.assertEqual(self.line.history, ["Status", "Power"])
        self.line.key("dra")
        self.line.key("\x1b[A")
        self.assertEqual(self.line.text, "Power")
        self.line.key("\x1bOA\x1b[A")  # SS3 form; the oldest entry stays
        self.assertEqual(self.line.text, "Status")
        self.line.key("\x0e")  # Ctrl+N
        self.assertEqual(self.line.text, "Power")
        self.line.key("\x1b[B")
        self.assertEqual((self.line.text, self.screen.lines()[-1]), ("dra", "dra"))
        self.assertEqual(self.line.key("\x10\r"), "Power\n")  # Ctrl+P, Enter
        self.assertEqual(self.line.history, ["Status", "Power"])

    def test_shared_history(self) -> None:
        self.line.key("Status\r")
        other = LineInput(self.screen.write, history=self.line.history)
        other.key("\x1b[A")
        self.assertEqual(other.text, "Status")

    def test_other_keys_go_to_the_device(self) -> None:
        self.line.key("abc")
        self.assertEqual(self.line.key("\x03"), "\x03")  # Ctrl+C also drops the line
        self.assertEqual((self.line.text, self.screen.lines()), ("", [""]))
        self.assertEqual(self.line.key("\t\x04"), "\t\x04")
        self.assertEqual(self.line.key("\x1b[15~\x1bOP"), "")  # F5, F1: ignored

    def test_pasted_lines_are_sent_one_by_one(self) -> None:
        self.assertEqual(self.line.key("Backlog a\nPower 1\nTi"), "Backlog a\nPower 1\n")
        self.assertEqual(self.line.text, "Ti")
        self.assertEqual(self.screen.lines(), ["Backlog a", "Power 1", "Ti"])

    def test_wrapped_line_is_erased_and_redrawn(self) -> None:
        self.device("0123456789")
        self.line.key("A" * 25)
        self.assertEqual(self.screen.lines(), ["0123456789" + "A" * 10, "A" * 15])
        self.line.key("\x01")
        self.assertEqual(self.cursor(), (0, 10))
        self.device("\r\nlog\r\n")
        self.assertEqual(self.screen.lines(), ["0123456789", "log", "A" * 20, "A" * 5])
        self.assertEqual(self.cursor(), (2, 0))
        self.line.key("\x0b")
        self.assertEqual(self.screen.lines(), ["0123456789", "log", ""])

    def test_line_ending_at_the_right_edge(self) -> None:
        self.line.key("B" * 20)
        self.assertEqual(self.cursor(), (1, 0))
        self.line.key("\x7f")
        self.assertEqual(self.screen.lines(), ["B" * 19])
        self.line.key("B\r")
        self.assertEqual(self.screen.lines(), ["B" * 20, ""])
        self.assertEqual(self.cursor(), (1, 0))

    def test_device_carriage_return_and_tab(self) -> None:
        self.device("progress 10%\rprogress 50%")
        self.line.key("x")
        self.assertEqual(self.screen.lines(), ["progress 50%x"])
        self.device("\r\na\tb")
        self.line.key("\x01")
        self.assertEqual(self.cursor(), (1, 9))

    def test_hidden_line_waits_for_the_menu(self) -> None:
        self.line.key("abc")
        with self.line.hidden():
            self.assertEqual(self.screen.lines(), [""])
            self.line.key("d")
            self.assertEqual(self.screen.lines(), [""])
        self.assertEqual(self.screen.lines(), ["abcd"])


@unittest.skipUnless(os.name == "posix", "needs a pseudo-terminal")
class MinitermLineInputTest(unittest.TestCase):
    """python -m newmota.line_input on pyserial's loop:// port, typed into a pseudo-terminal."""

    def test_line_is_sent_once_with_crlf(self) -> None:
        primary, secondary = os.openpty()
        process = subprocess.Popen(
            [sys.executable, "-m", "newmota.line_input", "--filter", "direct", "loop://"],
            stdin=secondary,
            stdout=secondary,
            stderr=secondary,
            env={**os.environ, "PYTHONPATH": str(ROOT / "tools")},
            cwd=Path(ROOT),
        )
        output = b""

        def read_until(marker: bytes) -> None:
            nonlocal output
            deadline = time.monotonic() + 10
            while marker not in output:
                self.assertLess(time.monotonic(), deadline, output)
                if select.select([primary], [], [], 0.1)[0]:
                    output += os.read(primary, 4096)

        try:
            read_until(b"--- Quit")
            # Typing before miniterm switches the terminal to raw mode would be echoed by it.
            deadline = time.monotonic() + 10
            while termios.tcgetattr(secondary)[3] & termios.ECHO:
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.05)
            os.write(primary, b"abc\x1b[DX\r")
            # Local echo, then the loop:// port returns what was sent.
            read_until(b"\r\r\nabXc\r\r\n")
            self.assertEqual(output.count(b"abXc"), 2)
            os.write(primary, b"\x1d")  # Ctrl+]
            # Miniterm restores the terminal only once its output has been read.
            read_until(b"--- exit ---")
            self.assertEqual(process.wait(timeout=10), 0)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            os.close(primary)
            os.close(secondary)


if __name__ == "__main__":
    unittest.main()
