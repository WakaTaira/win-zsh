#!/usr/bin/env python3
"""ConPTY の中のコンソールから、実際の画面の文字とカーソルの位置、入出力のモードを読む。

conpty.py の Session が集めるのは、画面へ送られた列である。桁のずれや消し残りは、列を見ても分からない。
そのため、別のプロセスを相手のコンソールに接続し、画面そのものを読ませる。

使い方:
    screen = read_screen(session.pid)
    screen.lines, screen.column
    read_modes(session.pid).input
"""

from __future__ import annotations

import ctypes as ct
import dataclasses
import json
import subprocess
import sys
from ctypes import wintypes as wt

DETACHED_PROCESS = 0x00000008
GENERIC_READ_WRITE = 0xC0000000
SHARE_READ_WRITE = 3
OPEN_EXISTING = 3


@dataclasses.dataclass
class Screen:
    lines: list[str]
    row: int
    column: int

    def current(self) -> str:
        """カーソルのある行。"""
        return self.lines[self.row]


@dataclasses.dataclass(frozen=True)
class Modes:
    """コンソールの設定。同じコンソールを使うすべてのプログラムが共有する。"""

    input: int
    output: int
    input_page: int
    output_page: int


class ScreenBufferInfo(ct.Structure):
    _fields_ = [
        ("size", wt._COORD),
        ("cursor", wt._COORD),
        ("attributes", wt.WORD),
        ("window", wt.SMALL_RECT),
        ("maximum", wt._COORD),
    ]


def ask(what: str, pid: int) -> dict:
    """別のプロセスを pid のコンソールに接続し、読み取った内容を受け取る。"""
    done = subprocess.run(
        [sys.executable, __file__, what, str(pid)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=20,
        creationflags=DETACHED_PROCESS,
        check=True,
    )
    return json.loads(done.stdout)


def read_screen(pid: int) -> Screen:
    return Screen(**ask("screen", pid))


def read_modes(pid: int) -> Modes:
    return Modes(**ask("modes", pid))


def attach(pid: int) -> ct.WinDLL:
    k32 = ct.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wt.HANDLE
    if not k32.AttachConsole(pid):
        raise ct.WinError(ct.get_last_error())
    return k32


def open_device(k32: ct.WinDLL, name: str) -> wt.HANDLE:
    return wt.HANDLE(
        k32.CreateFileW(
            name, GENERIC_READ_WRITE, SHARE_READ_WRITE, None, OPEN_EXISTING, 0, None
        )
    )


def capture_modes(pid: int) -> Modes:
    """pid のコンソールに接続し、モードとコードページを読み取る。"""
    k32 = attach(pid)
    modes = []
    for name in ("CONIN$", "CONOUT$"):
        mode = wt.DWORD()
        if not k32.GetConsoleMode(open_device(k32, name), ct.byref(mode)):
            raise ct.WinError(ct.get_last_error())
        modes.append(mode.value)
    return Modes(*modes, k32.GetConsoleCP(), k32.GetConsoleOutputCP())


def capture_screen(pid: int) -> Screen:
    """pid のコンソールに接続し、画面を読み取る。"""
    k32 = attach(pid)
    k32.ReadConsoleOutputCharacterW.argtypes = [
        wt.HANDLE,
        wt.LPWSTR,
        wt.DWORD,
        wt._COORD,
        wt.LPDWORD,
    ]
    handle = open_device(k32, "CONOUT$")
    info = ScreenBufferInfo()
    if not k32.GetConsoleScreenBufferInfo(handle, ct.byref(info)):
        raise ct.WinError(ct.get_last_error())
    width, top = info.size.X, info.window.Top
    lines = []
    for y in range(top, info.window.Bottom + 1):
        text, got = ct.create_unicode_buffer(width + 1), wt.DWORD()
        k32.ReadConsoleOutputCharacterW(
            handle, text, width, wt._COORD(0, y), ct.byref(got)
        )
        lines.append(text[: got.value].rstrip())
    return Screen(lines, info.cursor.Y - top, info.cursor.X)


if __name__ == "__main__":
    capture = {"screen": capture_screen, "modes": capture_modes}[sys.argv[1]]
    print(json.dumps(dataclasses.asdict(capture(int(sys.argv[2])))))
