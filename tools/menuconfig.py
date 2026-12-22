#!/usr/bin/env python3
"""Configure a user build in user_config/, then build, flash or monitor it (`make config`).

Interactive:
  make config                         start from a checked-in environment
  make config ENV=esp32c3-4m          start from that environment, or a user configuration

Keys b, f, u and m write user_config/<name>.yaml and run make build, flash, update or
flash-monitor ENV=<name>; o runs make monitor without writing. Builds and flashes show their
output in a pane and save it to build/config-logs/; the monitor gets the terminal, and
Ctrl+] leaves it.

Scripted (no terminal needed):
  uv run python tools/menuconfig.py --env esp32c3-4m --enable USE_BLE --name my-c3 --write
  uv run python tools/menuconfig.py --env my-c3 --build
  uv run python tools/menuconfig.py --env my-c3 --flash --port /dev/ttyUSB0
  uv run python tools/menuconfig.py --env my-c3 --monitor
  uv run python tools/menuconfig.py --env esp32c3-4m --list-features
"""

from __future__ import annotations

import argparse
import codecs
import os
import re
import select
import shlex
import signal
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

from newmota.catalog import CatalogError, load_environments, project_version
from newmota.configurator import (
    PROFILES,
    ConfigSession,
    application_environments,
    bases,
    chips,
    default_base,
    grouped_features,
    languages,
    platforms,
    user_files,
)
from newmota.host import SdkVersionError
from newmota.model import ROOT, Environment, SetupUnavailable
from newmota.package import package_manifest_path
from newmota.progress import format_elapsed

TABS = ("Target", "Features", "Summary", "Help")
PLATFORM_NAMES = {
    "esp-idf": "ESP-IDF (Espressif ESP32 family)",
    "beken": "Beken (BK72xx)",
    "bouffalo": "Bouffalo Lab (BL60x, BL61x)",
    "amebad": "Realtek AmebaD (RTL872x)",
    "pico-sdk": "Raspberry Pi Pico (RP2040, RP2350)",
}
MARKERS = {
    "selected": "[*]",
    "default": "[=]",
    "implied": "[+]",
    "off": "[ ]",
    "disabled": "[ ]",
    "blocked": "[-]",
}
HELP = (
    "On Target pick the platform family, then the chip and environment to start from.",
    "Choose features on Features. Summary previews the file.",
    "w writes user_config/<name>.yaml; b, f, u and m write it and build, flash or update it.",
    "Port on Target picks the serial port; auto takes the only one or asks which.",
    "",
    "Feature markers",
    "  [*] selected by you           [=] on in the base environment",
    "  [+] on because a selected feature needs it (cannot be turned off alone)",
    "  [ ] off                       [-] unavailable here; the detail line says why",
    "",
    "Keys",
    "  Left/Right, Tab   switch tab         Up/Down, PgUp/PgDn, Home/End   move",
    "  Space, Enter      toggle / change    /   filter features (Esc clears)",
    "  a / z             expand / collapse all groups",
    "  w                 write user_config/<name>.yaml",
    "  b                 write, then build (make build ENV=<name>)",
    "  f                 write, build and flash (make flash ENV=<name>)",
    "  u                 write, build and update the app partition (make update ENV=<name>)",
    "  m                 write, build, flash and monitor (make flash-monitor ENV=<name>)",
    "  o                 monitor only, no write (make monitor ENV=<name>)",
    "                    Ctrl+] leaves the monitor; Enter then returns to make config",
    "  h, ?              this help; h again returns to the previous tab",
    "  q                 quit (asks before discarding changes)",
    "",
    "While b, f, u or m runs, its output fills the screen (m opens the monitor after it)",
    "  Up/Down, PgUp/PgDn, Home/End   scroll; End follows new output again",
    "  c, Ctrl+C         stop the command",
    "  q, Enter          return once it has ended",
    "  The full output is kept in build/config-logs/<name>-<command>.log.",
    "",
    "Turning a feature off also turns off the features you selected on top of it.",
    "Selecting one pulls in its dependencies; they stay out of the file.",
    "The name follows the chosen environment until you set one yourself.",
)


@dataclass
class Row:
    text: str
    style: str = "item"  # item, header, dim, error
    key: str | None = None
    action: str = ""


def detail_env(name):
    item = load_environments()[name]
    return [
        f"Environment: {item.name}  ({PLATFORM_NAMES.get(item.platform_directory, item.platform)})",
        f"Board: {item.board}  Chip: {item.chip}  Flash: {item.flash_kb}K",
        f"Profile: {item.profile}  Language: {item.language}  Safeboot: {item.safeboot or '-'}",
        f"Features set by the environment: {', '.join(item.features) or 'none'}",
    ]


def environment_label(item) -> str:
    return f"{item.name:<28} {item.board:<28} {item.flash_kb // 1024}M"


# make target -> (title, status after success). All but monitor write the file first.
ACTIONS = {
    "build": ("Build", "Built {name}: build/firmware/{name}/"),
    "flash": ("Flash", "Flashed {name}"),
    "update": ("Update", "Updated the app partition of {name}"),
    "flash-monitor": ("Flash and monitor", "Flashed {name}; monitor closed"),
    "monitor": ("Monitor", "Monitor of {name} closed"),
}
MONITOR_EXIT = "Ctrl+] leaves the monitor."
ACTION_KEYS = {
    ord(letter): command
    for letters, command in (
        ("bB", "build"),
        ("fF", "flash"),
        ("uU", "update"),
        ("mM", "flash-monitor"),
        ("oO", "monitor"),
    )
    for letter in letters
}


def make_command(command: str, name: str, port: str | None = None) -> str:
    """The make line equivalent to newmota_command()."""

    line = f"make {command} ENV={name}"
    return line + (f" PORT={shlex.quote(port)}" if port and command != "build" else "")


def newmota_command(
    command: str, name: str, port: str | None = None, extra: tuple[str, ...] = ()
) -> tuple[list[str], dict[str, str]]:
    """The command `make <command> ENV=<name> [PORT=<port>]` runs, with its environment."""

    env = {**os.environ, "PYTHONPATH": str(ROOT / "tools")}
    argv = [sys.executable, "-m", "newmota", command, name]
    if port and command != "build":
        argv += ["--port", port]
    return [*argv, *extra], env


def run_newmota(
    command: str, name: str, port: str | None = None, extra: tuple[str, ...] = ()
) -> int:
    argv, env = newmota_command(command, name, port, extra)
    print(f"$ {make_command(command, name, port)}", flush=True)
    if "monitor" in command:
        print(MONITOR_EXIT, flush=True)
    return subprocess.run(argv, cwd=ROOT, env=env, check=False).returncode


def programs_over_serial(environment: Environment) -> bool:
    """Whether flash and update take a serial port (Pico uses USB BOOTSEL instead)."""

    from newmota.device import DeviceAdapter
    from newmota.platforms import flasher_for

    resolve = type(flasher_for(environment)).resolve_programming_port
    return resolve is DeviceAdapter.resolve_programming_port


# Commands the output pane runs; m runs flash there and the monitor in the terminal.
PANE_COMMANDS = {"build": "build", "flash": "flash", "update": "update", "flash-monitor": "flash"}
LOG_DIR = ROOT / "build" / "config-logs"
STOP_GRACE = 3.0  # seconds between SIGTERM and SIGKILL when a run is stopped
# CSI (colors, erase line), OSC (titles, links), character sets, two-byte escapes.
ANSI = re.compile(r"\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07\x1b]*(?:\x07|\x1b\\)?|[()*+].|[@-Z\\-_])")
SEVERITY = re.compile(r"\b(error|fatal|failed|warning)\b", re.IGNORECASE)


def clean_line(raw: str) -> str:
    """One output line as a terminal would leave it: no escapes, the last \\r rewrite wins."""

    text = ANSI.sub("", raw).rstrip("\r")
    text = text[text.rfind("\r") + 1 :].expandtabs()
    return "".join(character for character in text if character.isprintable())


def severity(line: str) -> str:
    """'error' or 'warning' after the first such word in the line, else ''."""

    found = SEVERITY.search(line)
    if not found:
        return ""
    return "warning" if found.group(1).lower() == "warning" else "error"


class Transcript:
    """Child output as display lines; a line still being written can change."""

    def __init__(self) -> None:
        self.lines: list[str] = []
        self.partial = ""
        self._wrapped: list[tuple[str, str]] = []
        self._width = 0
        self._count = 0

    def feed(self, text: str) -> None:
        *done, partial = (self.partial + text).split("\n")
        self.lines += [clean_line(line) for line in done]
        # Keep only the last rewrite of a progress line, so it cannot grow without bound.
        cut = partial.rstrip("\r").rfind("\r")
        self.partial = partial[cut + 1 :]

    def rows(self, width: int) -> tuple[list[tuple[str, str]], list[tuple[str, str]]]:
        """(finished, current) display rows wrapped to width, each as (text, severity)."""

        if width != self._width:
            self._wrapped, self._width, self._count = [], width, 0
        for line in self.lines[self._count :]:
            self._wrapped += wrap(line, width)
        self._count = len(self.lines)
        return self._wrapped, wrap(clean_line(self.partial), width) if self.partial else []


def wrap(line: str, width: int) -> list[tuple[str, str]]:
    kind = severity(line)
    return [(line[start : start + width], kind) for start in range(0, max(len(line), 1), width)]


class Job:
    """One newmota run with merged, piped output; the raw output also goes to a log file."""

    def __init__(self, argv: list[str], env: dict[str, str], log: Path, header: str) -> None:
        log.parent.mkdir(parents=True, exist_ok=True)
        self.path = log
        self.log = log.open("wb")
        self.log.write(header.encode())
        try:
            self.process = subprocess.Popen(
                argv,
                cwd=ROOT,
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                start_new_session=True,  # own process group; no access to the curses terminal
            )
        except OSError:
            self.log.close()
            raise
        assert self.process.stdout is not None
        self.pipe = self.process.stdout.fileno()
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.output = Transcript()
        self.started = time.monotonic()
        self.elapsed = 0.0
        self.stop_requested: float | None = None
        self.code: int | None = None

    @property
    def running(self) -> bool:
        return self.code is None

    def state(self) -> str:
        if self.running:
            return "stopping" if self.stop_requested else "running"
        if self.code == 0:
            return "ok"
        return "stopped" if self.stop_requested else f"failed (exit {self.code})"

    def readable(self) -> bool:
        return bool(select.select([self.pipe], [], [], 0)[0])

    def read(self) -> bool:
        """Take in one chunk of output; False at end of file."""

        data = os.read(self.pipe, 65536)
        if data:
            self.log.write(data)
            self.output.feed(self.decoder.decode(data))
        return bool(data)

    def check(self) -> None:
        """Escalate a stop after the grace period; finish once the process has exited."""

        if not self.running:
            return
        now = time.monotonic()
        self.elapsed = now - self.started
        exited = self.process.poll() is not None
        if not exited and self.stop_requested and now - self.stop_requested > STOP_GRACE:
            self._signal(signal.SIGKILL)
        if not exited:
            return
        # Output written just before the exit is still in the pipe.
        for _ in range(64):
            if not (self.readable() and self.read()):
                break
        self.output.feed(self.decoder.decode(b"", final=True))
        self.process.stdout.close()
        self.log.close()
        self.code = self.process.returncode

    def kill(self) -> None:
        self._signal(signal.SIGKILL)
        self.process.wait()
        self.check()

    def stop(self) -> None:
        if self.running and self.stop_requested is None:
            self.stop_requested = time.monotonic()
            self._signal(signal.SIGTERM)

    def _signal(self, number: int) -> None:
        try:
            os.killpg(self.process.pid, number)
        except (ProcessLookupError, PermissionError):
            pass  # the group is gone; macOS answers EPERM when only zombies are left


def built(name: str) -> bool:
    """Whether build/firmware/<name>/ has a package for the current version."""

    return package_manifest_path(name, project_version()).is_file()


class Configurator:
    """Rows and details for each tab; no terminal access, so it can run headless."""

    def __init__(self, session: ConfigSession):
        self.session = session
        self.collapsed = {group for group, _ in grouped_features()}
        self.filter = ""
        self.saved = session.document()
        self.port: str | None = None  # session only; None lets newmota choose like make flash

    @property
    def dirty(self) -> bool:
        return self.session.document() != self.saved

    def target_rows(self) -> list[Row]:
        s = self.session
        origin = f"  (opened from {s.loaded_path.name})" if s.loaded_path else ""
        name = f"{s.name}  (follows the environment)" if s.auto_name else s.name
        platform = s.base.platform_directory
        return [
            Row(f"Platform family   {PLATFORM_NAMES.get(platform, platform)}", action="platform"),
            Row(f"Chip              {s.base.chip}", action="chip"),
            Row(f"Environment       {s.base.name}{origin}", action="base"),
            Row(f"Name              {name}", action="name"),
            Row(f"Profile           {s.profile}", action="profile"),
            Row(f"Language          {s.language}", action="language"),
            Row("", "dim", action="none"),
            Row("Open a user configuration...", action="open"),
            Row(f"Port              {self.port or 'auto'}", action="port"),
            Row("Write and build", action="build"),
            Row("Write, build and flash", action="flash"),
            Row("Write, build and update app partition", action="update"),
            Row("Write, build, flash and monitor", action="flash-monitor"),
            Row("Monitor only", action="monitor"),
        ]

    def target_detail(self, row: Row) -> list[str]:
        s = self.session
        lines = {
            "platform": ["Choose the SDK family first; chips and environments follow it."],
            "chip": [f"Chips with an application environment on {s.base.platform_directory}."],
            "base": ["The checked-in environment this one inherits board and defaults from."],
            "name": [f"Becomes user_config/{s.name}.yaml and the target: make build ENV={s.name}"],
            "profile": ["Feature baseline: Compact, Standard or Extended."],
            "language": ["Build-time web UI language (language/*.toml). Not a runtime switch."],
            "none": [""],
            "open": [f"{len(user_files())} file(s) in user_config/. Opening replaces this one."],
            "port": [
                "Serial port for flash, update and monitor; never written to the file.",
                "auto chooses like make flash: one port directly, several open a picker.",
                *(
                    ["Pico flashes over USB BOOTSEL: keep auto for f, u and m."]
                    if s.base.platform_directory == "pico-sdk"
                    else []
                ),
            ],
            "build": [f"Write user_config/{s.name}.yaml, then run make build ENV={s.name}."],
            "flash": [
                f"Write user_config/{s.name}.yaml, then run {self.make('flash')}.",
                "Builds, probes and writes the complete image.",
            ],
            "update": [
                f"Write user_config/{s.name}.yaml, then run {self.make('update')}.",
                "Builds and writes only the app partition.",
            ],
            "flash-monitor": [
                f"Write user_config/{s.name}.yaml, then run {self.make('flash-monitor')}.",
                MONITOR_EXIT,
            ],
            "monitor": [
                f"Run {self.make('monitor')} without writing or building.",
                MONITOR_EXIT
                if built(s.name)
                else f"No build of {s.name} yet; b, f, u or m build it.",
            ],
        }[row.action]
        return [*lines, "", *detail_env(s.base.name)]

    def make(self, command: str) -> str:
        return make_command(command, self.session.name, self.port)

    def feature_rows(self) -> list[Row]:
        s = self.session
        needle = self.filter.lower()
        rows: list[Row] = []
        for group, names in grouped_features():
            shown = [
                name
                for name in names
                if not needle or needle in name.lower() or needle in s.state(name).summary.lower()
            ]
            if not shown:
                continue
            opened = bool(needle) or group not in self.collapsed
            on = sum(1 for name in names if s.values.get(name))
            rows.append(
                Row(
                    f"{'v' if opened else '>'} {group}  ({on}/{len(names)} on)",
                    "header",
                    key=group,
                    action="group",
                )
            )
            if not opened:
                continue
            for name in shown:
                state = s.state(name)
                style = "dim" if state.kind == "blocked" else "item"
                rows.append(
                    Row(
                        f"  {MARKERS[state.kind]} {name:<34} {state.summary}",
                        style,
                        key=name,
                        action="feature",
                    )
                )
        return rows

    def feature_detail(self, row: Row) -> list[str]:
        if row.action == "group":
            return ["Enter opens or closes the group."]
        state = self.session.state(row.key)
        lines = [f"{state.name}: {state.summary}"]
        lines.append(
            {
                "selected": "Selected by you.",
                "default": "On in the base environment and profile.",
                "implied": "On because "
                + ", ".join(state.required_by or ("a selected feature",))
                + " needs it.",
                "disabled": "Turned off by you although the base enables it.",
                "off": "Off.",
                "blocked": "Unavailable: " + state.reason,
            }[state.kind]
        )
        if state.needs:
            lines.append("Needs: " + ", ".join(state.needs))
        if state.required_by and state.kind != "implied":
            lines.append("Needed by: " + ", ".join(state.required_by))
        return lines

    def summary_lines(self) -> list[str]:
        s = self.session
        problem = s.check() or s.error
        lines = [("Problem: " + problem) if problem else "Valid: this configuration builds."]
        selected = [n for n, v in s.requested.items() if v]
        removed = [n for n, v in s.requested.items() if not v]
        lines.append(
            f"Selected {len(selected)}, turned off {len(removed)}, "
            f"added through dependencies {len(s.implied())}."
        )
        lines.append(
            f"File: {s.path.relative_to(ROOT)}" + ("  (exists)" if s.path.exists() else "")
        )
        lines += ["", *s.document().splitlines()]
        return lines


def run_curses(app: Configurator) -> None:
    import curses

    os.environ.setdefault("ESCDELAY", "25")

    def main(scr):
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        scr.keypad(True)
        curses.use_default_colors()
        attrs = {
            "item": curses.A_NORMAL,
            "header": curses.A_BOLD,
            "dim": curses.A_DIM,
            "error": curses.A_BOLD,
            "warning": curses.A_BOLD,
        }
        if curses.has_colors():
            curses.start_color()
            curses.use_default_colors()
            curses.init_pair(1, curses.COLOR_WHITE, curses.COLOR_BLUE)
            curses.init_pair(2, curses.COLOR_BLACK, curses.COLOR_CYAN)
            curses.init_pair(3, curses.COLOR_YELLOW, -1)
            curses.init_pair(4, curses.COLOR_RED, -1)
            attrs["header"] = curses.color_pair(3) | curses.A_BOLD
            attrs["error"] = curses.color_pair(4) | curses.A_BOLD
            attrs["warning"] = curses.color_pair(3)
        bar_on = curses.color_pair(1) | curses.A_BOLD if curses.has_colors() else curses.A_REVERSE
        cursor_attr = curses.color_pair(2) if curses.has_colors() else curses.A_REVERSE

        def put(win, y, x, text, attr=curses.A_NORMAL):
            height, width = win.getmaxyx()
            if 0 <= y < height and 0 <= x < width - 1:
                try:
                    win.addstr(y, x, text[: width - x - 1], attr)
                except curses.error:
                    pass

        def box(title, footer, rows, columns):
            height, width = scr.getmaxyx()
            box_h = min(height - 2, rows + 2)
            box_w = min(width - 2, max(columns + 4, len(footer) + 4, len(title) + 4))
            win = curses.newwin(
                box_h, box_w, max(0, (height - box_h) // 2), max(0, (width - box_w) // 2)
            )
            win.box()
            put(win, 0, 2, f" {title} ", curses.A_BOLD)
            put(win, box_h - 1, 2, f" {footer} ", curses.A_DIM)
            return win

        def pick(title, items, current=0):
            """Choose from a list; typing filters it. Return the index into `items` or None."""
            text, index = "", current
            while True:
                found = [i for i, item in enumerate(items) if text.lower() in item.lower()]
                index = max(0, min(index, len(found) - 1))
                visible = min(len(items), scr.getmaxyx()[0] - 8)
                win = box(
                    title,
                    "Enter select  Esc cancel  type to filter",
                    visible + 1,
                    max(len(item) for item in items),
                )
                put(win, 1, 2, "Filter: " + text, curses.A_DIM)
                top = max(0, min(index - visible + 1, len(found) - visible))
                for line, i in enumerate(found[top : top + visible]):
                    attr = cursor_attr if top + line == index else curses.A_NORMAL
                    put(win, 2 + line, 2, items[i].ljust(win.getmaxyx()[1] - 5), attr)
                win.refresh()
                key = scr.getch()
                if key == 27:
                    return None
                if key in (curses.KEY_ENTER, 10, 13):
                    return found[index] if found else None
                if key == curses.KEY_UP:
                    index -= 1
                elif key == curses.KEY_DOWN:
                    index += 1
                elif key in (curses.KEY_BACKSPACE, 127, 8):
                    text = text[:-1]
                elif 32 <= key < 127:
                    text += chr(key)

        def prompt(title, initial=""):
            text = initial
            while True:
                win = box(title, "Enter accept  Esc cancel", 1, 40)
                put(win, 1, 2, text + "_")
                win.refresh()
                key = scr.getch()
                if key == 27:
                    return None
                if key in (curses.KEY_ENTER, 10, 13):
                    return text
                if key in (curses.KEY_BACKSPACE, 127, 8):
                    text = text[:-1]
                elif 32 <= key < 127:
                    text += chr(key)

        def confirm(question):
            win = box("Confirm", "y yes  n no", 1, len(question))
            put(win, 1, 2, question)
            win.refresh()
            while True:
                key = scr.getch()
                if key in (ord("y"), ord("Y")):
                    return True
                if key in (ord("n"), ord("N"), 27):
                    return False

        views = {tab: {"cursor": 0, "top": 0} for tab in TABS}
        back = 0
        tab = 0
        message, bad = "", False

        def rows_for_tab():
            if TABS[tab] == "Target":
                return app.target_rows(), app.target_detail
            if TABS[tab] == "Features":
                return app.feature_rows(), app.feature_detail
            if TABS[tab] == "Summary":
                return [
                    Row(line, "error" if line.startswith("Problem") else "item")
                    for line in app.summary_lines()
                ], None
            return [Row(line) for line in HELP], None

        def write():
            """Validate and write; return whether the file on disk matches the session."""
            nonlocal message, bad
            s = app.session
            problem = s.check()
            if problem:
                message, bad = problem, True
                return False
            if (
                s.path.exists()
                and s.path != s.loaded_path
                and not confirm(f"{s.path.name} exists. Overwrite?")
            ):
                return False
            problem = s.write(overwrite=True)
            if problem:
                message, bad = problem, True
                return False
            s.auto_name = False
            app.saved = s.document()
            message = f"Wrote {s.path.relative_to(ROOT)} - b builds it"
            return True

        def in_terminal(title, command, name, port, extra=()):
            """Leave curses, run newmota <command> in the terminal, and come back."""
            curses.def_prog_mode()
            curses.endwin()
            # Ctrl+C belongs to the child; make config keeps running.
            previous = signal.signal(signal.SIGINT, lambda *_: None)
            try:
                try:
                    code = run_newmota(command, name, port, extra)
                except OSError as error:
                    print(f"{command} could not start: {error}")
                    code = -1
                print(
                    f"\n{title} {'succeeded' if code == 0 else f'failed (exit {code})'}. "
                    "Press Enter to return to make config.",
                    flush=True,
                )
                try:
                    input()
                except EOFError:
                    pass
            finally:
                signal.signal(signal.SIGINT, previous)
            curses.reset_prog_mode()
            scr.clear()
            return code

        def pane_port(command):
            """(go, port, note): the Port row, or auto resolved here for a serial flash.

            The pane gives newmota no terminal for its own port picker.
            """
            nonlocal message, bad
            from newmota.device import DeviceError, discover_ports

            if app.port or command not in ("flash", "update"):
                return True, app.port, None
            try:
                if not programs_over_serial(app.session.base):
                    return True, None, None
                ports = discover_ports()
            except DeviceError as error:
                message, bad = str(error), True
                return False, None, None
            if not ports:
                message, bad = "No typical USB/UART serial device found; connect one", True
                return False, None, None
            if len(ports) == 1:
                return True, ports[0].device, f"Auto-selected serial port: {ports[0].label()}"
            chosen = pick(f"Port for {command}", [port.label() for port in ports])
            if chosen is None:
                message = "Port selection cancelled"
                return False, None, None
            return True, ports[chosen].device, None

        def output_pane(job, line, leave_on_success=False):
            """Show the job's output until it has ended and the user leaves."""
            follow, top = True, 0
            previous = signal.signal(signal.SIGINT, lambda *_: job.stop())
            curses.raw()  # Ctrl+C arrives as a key, not as a signal to make and uv
            scr.nodelay(True)
            try:
                while True:
                    height, width = scr.getmaxyx()
                    body = max(1, height - 2)
                    done, current = job.output.rows(max(1, width - 1))
                    total = len(done) + len(current)
                    last = max(0, total - body)
                    top = last if follow else max(0, min(top, last))
                    follow = top >= last  # at the bottom, new output scrolls into view
                    scr.erase()
                    state = job.state()
                    put(scr, 0, 0, f" $ {line}".ljust(width - 1), bar_on)
                    clock = f" {format_elapsed(job.elapsed)}  {state} "
                    put(
                        scr,
                        0,
                        max(0, width - 1 - len(clock)),
                        clock,
                        bar_on if state in ("running", "ok") else attrs["error"] | curses.A_REVERSE,
                    )
                    for row in range(top, min(top + body, total)):
                        text, kind = done[row] if row < len(done) else current[row - len(done)]
                        put(scr, 1 + row - top, 0, text, attrs.get(kind, curses.A_NORMAL))
                    where = "end" if top >= last else f"{top + body}/{total}"
                    if job.running:
                        hint = f"Up/Down PgUp/PgDn Home/End scroll  c stop  [{where}]"
                    else:
                        hint = f"q, Enter back  log: {job.path.relative_to(ROOT)}  [{where}]"
                    put(scr, height - 1, 0, hint, curses.A_DIM)
                    scr.refresh()

                    waiting = [sys.stdin] + ([job.pipe] if job.running else [])
                    ready = select.select(waiting, [], [], 0.25)[0]
                    if job.running and job.pipe in ready:
                        job.read()
                    job.check()
                    if leave_on_success and job.code == 0:
                        return
                    while (key := scr.getch()) != -1:
                        if key in (ord("c"), ord("C"), 3):
                            job.stop()
                        elif not job.running and key in (
                            ord("q"),
                            ord("Q"),
                            10,
                            13,
                            27,
                            curses.KEY_ENTER,
                        ):
                            return
                        elif key == curses.KEY_UP:
                            follow, top = False, top - 1
                        elif key == curses.KEY_PPAGE:
                            follow, top = False, top - (body - 1)
                        elif key == curses.KEY_HOME:
                            follow, top = False, 0
                        elif key == curses.KEY_DOWN:
                            top += 1
                        elif key == curses.KEY_NPAGE:
                            top += body - 1
                        elif key == curses.KEY_END:
                            follow = True
            finally:
                scr.nodelay(False)
                curses.noraw()
                curses.cbreak()
                signal.signal(signal.SIGINT, previous)
                if job.running:  # left by an exception: do not leave the child behind
                    job.kill()
                scr.clear()

        def run_action(command):
            """Write (except for monitor), run make <command> in the output pane, come back.

            The monitor needs the terminal: o runs it there, m runs flash in the pane first.
            """
            nonlocal message, bad
            name = app.session.name
            title, done = ACTIONS[command]
            if command == "monitor":
                if not built(name):
                    message, bad = f"No build of {name} yet; b, f, u or m build it", True
                    return
                code = in_terminal(title, command, name, app.port)
                again = app.make(command)
                message, bad = (
                    (done.format(name=name), False)
                    if code == 0
                    else (f"{title} of {name} failed (exit {code}); rerun {again} to read it", True)
                )
                return
            if not write():
                return
            run = PANE_COMMANDS[command]
            go, port, note = pane_port(run)
            if not go:
                return
            line = make_command(run, name, port)
            argv, env = newmota_command(run, name, port)
            env["PYTHONUNBUFFERED"] = "1"
            log = LOG_DIR / f"{name}-{run}.log"
            try:
                job = Job(argv, env, log, f"$ {line}\n" + (f"{note}\n" if note else ""))
            except OSError as error:
                message, bad = f"{run} could not start: {error}", True
                return
            if note:
                job.output.feed(note + "\n")
            output_pane(job, line, leave_on_success=command == "flash-monitor")
            if job.code != 0:
                verb = "stopped" if job.stop_requested else f"failed (exit {job.code})"
                message, bad = f"{title} of {name} {verb}; log: {log.relative_to(ROOT)}", True
                return
            if command == "flash-monitor":
                # As make flash-monitor: same port, and the monitor knows the target was reset.
                code = in_terminal(title, "monitor", name, port, ("--after-flash",))
                if code != 0:
                    message, bad = f"Flashed {name}; monitor failed (exit {code})", True
                    return
            message, bad = done.format(name=name), False

        def choose_port():
            nonlocal message, bad
            from newmota.device import DeviceError, discover_ports

            try:
                ports = discover_ports()
            except DeviceError as error:
                message, bad = str(error), True
                return
            devices = [None, *(port.device for port in ports)]
            chosen = pick(
                "Port",
                ["auto", *(port.label() for port in ports)],
                devices.index(app.port) if app.port in devices else 0,
            )
            if chosen is not None:
                app.port = devices[chosen]

        def retarget(base):
            nonlocal message, bad
            s = app.session
            if base.name == s.base.name:
                return
            app.session, dropped = s.retarget(base)
            message = ("Dropped what does not fit: " + ", ".join(dropped)) if dropped else ""
            bad = bool(dropped)

        def edit_target(row):
            nonlocal message, bad
            s = app.session
            platform = s.base.platform_directory
            if row.action == "platform":
                options = platforms()
                chosen = pick(
                    "Platform family",
                    [PLATFORM_NAMES.get(item, item) for item in options],
                    options.index(platform) if platform in options else 0,
                )
                if chosen is not None and options[chosen] != platform:
                    retarget(default_base(options[chosen]))
            elif row.action == "chip":
                options = chips(platform)
                labels = [
                    f"{chip:<12} {len(bases(platform, chip))} environment(s)" for chip in options
                ]
                chosen = pick(
                    "Chip", labels, options.index(s.base.chip) if s.base.chip in options else 0
                )
                if chosen is not None and options[chosen] != s.base.chip:
                    retarget(default_base(platform, options[chosen]))
            elif row.action == "base":
                options = bases(platform, s.base.chip)
                chosen = pick(
                    f"Environment for {s.base.chip}",
                    [environment_label(item) for item in options],
                    next((i for i, b in enumerate(options) if b.name == s.base.name), 0),
                )
                if chosen is not None:
                    retarget(options[chosen])
            elif row.action == "name":
                value = prompt("Name (lowercase, kebab-case)", s.name)
                if value and value.strip() != s.name:
                    s.name, s.auto_name = value.strip(), False
            elif row.action == "profile":
                chosen = pick(
                    "Profile",
                    list(PROFILES),
                    PROFILES.index(s.profile) if s.profile in PROFILES else 0,
                )
                if chosen is not None:
                    problem = s.set_profile(PROFILES[chosen])
                    message, bad = problem, bool(problem)
            elif row.action == "language":
                options = languages()
                chosen = pick(
                    "Language", options, options.index(s.language) if s.language in options else 0
                )
                if chosen is not None:
                    s.language = options[chosen]
            elif row.action == "open":
                files = user_files()
                if not files:
                    message = "user_config/ has no user configurations yet"
                    return
                chosen = pick("User configuration", [f.name for f in files])
                if chosen is not None and (not app.dirty or confirm("Discard unsaved changes?")):
                    try:
                        app.session = ConfigSession.from_file(files[chosen])
                        app.saved = app.session.document()
                    except CatalogError as error:
                        message, bad = str(error), True
            elif row.action == "port":
                choose_port()
            elif row.action in ACTIONS:
                run_action(row.action)

        while True:
            height, width = scr.getmaxyx()
            if height < 13 or width < 50:
                scr.erase()
                put(scr, 0, 0, "Terminal too small (need 50x13). Resize, or q to quit.")
                scr.refresh()
                if scr.getch() in (ord("q"), ord("Q")):
                    return
                continue
            rows, detail = rows_for_tab()
            view = views[TABS[tab]]
            view["cursor"] = max(0, min(view["cursor"], len(rows) - 1))
            detail_h = 7 if detail else 0
            list_h = height - 4 - detail_h - (1 if detail else 0)
            view["top"] = max(0, min(view["top"], max(0, len(rows) - list_h)))
            view["top"] = min(view["top"], view["cursor"])
            if view["cursor"] >= view["top"] + list_h:
                view["top"] = view["cursor"] - list_h + 1

            scr.erase()
            x = 0
            for i, title in enumerate(TABS):
                label = f" {title} "
                put(scr, 0, x, label, bar_on if i == tab else curses.A_REVERSE)
                x += len(label) + 1
            dirty = "*" if app.dirty else " "
            put(
                scr,
                0,
                max(x + 1, width - 40),
                f"{dirty}{app.session.name} <- {app.session.base.name}"[:38],
                curses.A_DIM,
            )
            scrolls = TABS[tab] in ("Summary", "Help")
            for line, row in enumerate(rows[view["top"] : view["top"] + list_h]):
                index = view["top"] + line
                attr = attrs.get(row.style, curses.A_NORMAL)
                current = index == view["cursor"] and not scrolls
                put(
                    scr,
                    1 + line,
                    0,
                    row.text.ljust(width - 1) if current else row.text,
                    cursor_attr if current else attr,
                )
            if detail and rows:
                put(scr, height - 4 - detail_h, 0, "-" * (width - 1), curses.A_DIM)
                for line, text in enumerate(detail(rows[view["cursor"]])[:detail_h]):
                    put(
                        scr,
                        height - 3 - detail_h + line,
                        1,
                        text,
                        attrs["header"] if line == 0 else curses.A_NORMAL,
                    )
            status = message or app.session.error
            put(
                scr,
                height - 3,
                0,
                status,
                attrs["error"] if (bad or app.session.error) else curses.A_DIM,
            )
            hint = {
                "Target": "Enter change  Tab switch tab  h help  q quit",
                "Features": "Space toggle  / filter  a/z expand/collapse all  h help  q quit",
                "Summary": "Up/Down scroll  Tab switch tab  h help  q quit",
                "Help": "Up/Down scroll  h back  q quit",
            }[TABS[tab]]
            put(scr, height - 2, 0, hint, curses.A_DIM)
            put(
                scr,
                height - 1,
                0,
                "w write  b build  f flash  u update  m flash+monitor  o monitor",
                curses.A_DIM,
            )
            scr.refresh()

            key = scr.getch()
            message, bad = "", False
            if key in (ord("q"), ord("Q")):
                if not app.dirty or confirm("Discard unsaved changes?"):
                    return
            elif key in (curses.KEY_RIGHT, 9):
                tab = (tab + 1) % len(TABS)
            elif key in (curses.KEY_LEFT, curses.KEY_BTAB):
                tab = (tab - 1) % len(TABS)
            elif key == curses.KEY_DOWN:
                view["cursor"] += 1
            elif key == curses.KEY_UP:
                view["cursor"] -= 1
            elif key == curses.KEY_NPAGE:
                view["cursor"] += list_h - 1
            elif key == curses.KEY_PPAGE:
                view["cursor"] -= list_h - 1
            elif key == curses.KEY_HOME:
                view["cursor"] = 0
            elif key == curses.KEY_END:
                view["cursor"] = len(rows) - 1
            elif key in (ord("h"), ord("H"), ord("?")):
                help_tab = TABS.index("Help")
                tab, back = (back, help_tab) if tab == help_tab else (help_tab, tab)
            elif key in (ord("w"), ord("W")):
                write()
            elif key in ACTION_KEYS:
                run_action(ACTION_KEYS[key])
            elif key == curses.KEY_RESIZE:
                pass
            elif TABS[tab] == "Features":
                row = rows[view["cursor"]] if rows else None
                if key == ord("/"):
                    value = prompt("Filter features", app.filter)
                    if value is not None:
                        app.filter, view["cursor"] = value.strip(), 0
                elif key == 27:
                    app.filter = ""
                elif key == ord("a"):
                    app.collapsed.clear()
                elif key == ord("z"):
                    app.collapsed.update(group for group, _ in grouped_features())
                elif row and key in (ord(" "), 10, 13, curses.KEY_ENTER):
                    if row.action == "group":
                        app.collapsed.symmetric_difference_update({row.key})
                    else:
                        problem = app.session.toggle(row.key)
                        message, bad = problem, bool(problem)
            elif TABS[tab] == "Target" and key in (ord(" "), 10, 13, curses.KEY_ENTER):
                edit_target(rows[view["cursor"]])

    curses.wrapper(main)


def build_session(args: argparse.Namespace) -> ConfigSession:
    """Open the session the command line asks for."""

    environments = {item.name: item for item in application_environments()}
    user = {path.stem: path for path in user_files()}
    target = args.env
    if target in user:
        session = ConfigSession.from_file(user[target])
    elif target in environments:
        session = ConfigSession.from_base(environments[target])
    elif target:
        raise CatalogError(f"unknown environment '{target}'")
    else:
        session = ConfigSession.from_base(default_base(platforms()[0]))
    if args.name:
        session.name, session.auto_name = args.name, False
    if args.profile and (problem := session.set_profile(args.profile)):
        raise CatalogError(problem)
    if args.language:
        if args.language not in languages():
            raise CatalogError(f"unknown language '{args.language}'")
        session.language = args.language
    for name in args.enable:
        if problem := session.enable(name):
            raise CatalogError(f"--enable {name}: {problem}")
    for name in args.disable:
        if problem := session.disable(name):
            raise CatalogError(f"--disable {name}: {problem}")
    return session


def list_features(session: ConfigSession) -> None:
    for group, names in grouped_features():
        print(group)
        for name in names:
            state = session.state(name)
            reason = f"  [{state.reason}]" if state.reason else ""
            print(f"  {MARKERS[state.kind]} {name:<34} {state.summary}{reason}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Configure a user build in user_config/.")
    parser.add_argument("--env", help="checked-in environment or user configuration to start from")
    parser.add_argument("--name", help="name of the user configuration")
    parser.add_argument("--profile", choices=PROFILES)
    parser.add_argument("--language", help="build-time locale, such as de_DE")
    parser.add_argument("--enable", action="append", default=[], metavar="USE_X")
    parser.add_argument("--disable", action="append", default=[], metavar="USE_X")
    parser.add_argument("--write", action="store_true", help="write user_config/<name>.yaml")
    actions = parser.add_mutually_exclusive_group()
    for flag, help_text in (
        ("build", "write, then build the result (make build)"),
        ("flash", "write, build and flash (make flash)"),
        ("update", "write, build and write only the app partition (make update)"),
        ("flash-monitor", "write, build, flash and monitor (make flash-monitor)"),
        ("monitor", "monitor a built configuration without writing (make monitor)"),
    ):
        actions.add_argument(
            f"--{flag}", dest="action", action="store_const", const=flag, help=help_text
        )
    parser.add_argument("--port", help="serial port for the device actions (default: auto)")
    parser.add_argument("--force", action="store_true", help="overwrite an existing file")
    parser.add_argument("--print", action="store_true", help="print the file instead of writing")
    parser.add_argument(
        "--list-features", action="store_true", help="show every feature's state for this base"
    )
    args = parser.parse_args()
    if args.port and args.action in (None, "build"):
        parser.error("--port needs --flash, --update, --flash-monitor or --monitor")
    scripted = args.write or args.action or args.print or args.list_features
    try:
        session = build_session(args)
        if args.list_features:
            list_features(session)
        if args.print:
            sys.stdout.write(session.document())
        if args.write or args.action not in (None, "monitor"):
            if problem := session.write(overwrite=args.force):
                raise CatalogError(problem)
            print(f"Wrote {session.path.relative_to(ROOT)}")
        if args.action == "monitor" and not built(session.name):
            raise CatalogError(f"no build of {session.name} in build/firmware/; build it first")
        if args.action:
            return run_newmota(args.action, session.name, args.port)
        if scripted:
            return 0
        if not (sys.stdin.isatty() and sys.stdout.isatty()):
            raise CatalogError("make config needs a terminal; use --print or --write to script it")
        run_curses(Configurator(session))
    except (CatalogError, OSError, SdkVersionError, SetupUnavailable, ValueError) as error:
        print(f"configuration error: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
