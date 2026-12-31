#!/usr/bin/env python3
"""ConPTY の中のコンソールから、実際の画面の文字とカーソルの位置を読む。

conpty.py の Session が集めるのは、画面へ送られた列である。桁のずれや消し残りは、列を見ても分からない。
そのため、別のプロセスを相手のコンソールに接続し、画面そのものを読ませる。

使い方:
    screen = read_screen(session.pid)
    screen.lines, screen.column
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


class ScreenBufferInfo(ct.Structure):
    _fields_ = [
        ("size", wt._COORD),
        ("cursor", wt._COORD),
        ("attributes", wt.WORD),
        ("window", wt.SMALL_RECT),
        ("maximum", wt._COORD),
    ]


def read_screen(pid: int) -> Screen:
    done = subprocess.run(
        [sys.executable, __file__, str(pid)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=20,
        creationflags=DETACHED_PROCESS,
        check=True,
    )
    return Screen(**json.loads(done.stdout))


def capture(pid: int) -> Screen:
    """pid のコンソールに接続し、画面を読み取る。"""
    k32 = ct.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wt.HANDLE
    k32.ReadConsoleOutputCharacterW.argtypes = [
        wt.HANDLE,
        wt.LPWSTR,
        wt.DWORD,
        wt._COORD,
        wt.LPDWORD,
    ]
    if not k32.AttachConsole(pid):
        raise ct.WinError(ct.get_last_error())
    handle = wt.HANDLE(
        k32.CreateFileW(
            "CONOUT$",
            GENERIC_READ_WRITE,
            SHARE_READ_WRITE,
            None,
            OPEN_EXISTING,
            0,
            None,
        )
    )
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
    print(json.dumps(dataclasses.asdict(capture(int(sys.argv[1])))))
