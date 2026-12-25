#!/usr/bin/env python3
"""コマンドを、画面に表示されない別のウィンドウステーションの中で実行する。

検査がウィンドウを開いても利用者の画面には現れず、フォーカスも奪わない。クリップボードも別になる。
デスクトップを分けるだけでは、既定の端末 (Windows Terminal) が利用者の画面にウィンドウを開いてしまう。
標準出力と標準エラー出力はそのまま呼び出し元へ流れ、終了コードも引き継ぐ。

使い方:
    python tests/offscreen.py <コマンド> [引数...]
"""

from __future__ import annotations

import ctypes
import os
import shutil
import subprocess
import sys
from ctypes import wintypes

GENERIC_ALL = 0x10000000
STARTF_USESTDHANDLES = 0x100
CREATE_NO_WINDOW = 0x08000000
TOKEN_ADJUST_PRIVILEGES = 0x20
CREATE_UNICODE_ENVIRONMENT = 0x400
INFINITE = 0xFFFFFFFF
UOI_NAME = 2
MARKER = "WINZSH_TEST_OFFSCREEN"


class StartupInfo(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("reserved", wintypes.LPWSTR),
        ("desktop", wintypes.LPWSTR),
        ("title", wintypes.LPWSTR),
        *((name, wintypes.DWORD) for name in ("x", "y", "cx", "cy", "cols", "rows")),
        ("fill", wintypes.DWORD),
        ("flags", wintypes.DWORD),
        ("show", wintypes.WORD),
        ("reserved2_size", wintypes.WORD),
        ("reserved2", ctypes.c_void_p),
        ("stdin", wintypes.HANDLE),
        ("stdout", wintypes.HANDLE),
        ("stderr", wintypes.HANDLE),
    ]


class ProcessInformation(ctypes.Structure):
    _fields_ = [
        ("process", wintypes.HANDLE),
        ("thread", wintypes.HANDLE),
        ("pid", wintypes.DWORD),
        ("tid", wintypes.DWORD),
    ]


def create_station() -> tuple[str, tuple[int, int]]:
    """見えないウィンドウステーションとデスクトップを作る。最後の利用者が終わると自動で消える。"""
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    for function in (user32.CreateWindowStationW, user32.CreateDesktopW):
        function.restype = wintypes.HANDLE
    user32.GetProcessWindowStation.restype = wintypes.HANDLE
    user32.SetProcessWindowStation.argtypes = [wintypes.HANDLE]
    # 名前を指定した作成には管理者権限が要る。省略時の名前はログオンごとに決まり、同時に使うと共有される
    station = user32.CreateWindowStationW(None, 0, GENERIC_ALL, None)
    if not station:
        raise ctypes.WinError(ctypes.get_last_error())
    # デスクトップは、呼び出したプロセスが属するウィンドウステーションの中に作られる
    original = user32.GetProcessWindowStation()
    user32.SetProcessWindowStation(station)
    desktop_name = f"winzsh-test-{os.getpid()}"
    desktop = user32.CreateDesktopW(desktop_name, None, None, 0, GENERIC_ALL, None)
    error = ctypes.get_last_error()
    user32.SetProcessWindowStation(original)
    if not desktop:
        raise ctypes.WinError(error)
    station_name = ctypes.create_unicode_buffer(256)
    user32.GetUserObjectInformationW(
        wintypes.HANDLE(station), UOI_NAME, station_name, 512, None
    )
    return f"{station_name.value}\\{desktop_name}", (station, desktop)


def standard_handles() -> list[int]:
    import msvcrt

    handles = []
    for fd in range(3):
        os.set_inheritable(fd, True)
        handles.append(msvcrt.get_osfhandle(fd))
    return handles


class TokenPrivilege(ctypes.Structure):
    """特権を 1 つだけ持つ TOKEN_PRIVILEGES。"""

    _fields_ = [
        ("count", wintypes.DWORD),
        ("luid", wintypes.DWORD * 2),
        ("attributes", wintypes.DWORD),
    ]


def disable_debug_privilege() -> None:
    """SeDebugPrivilege を、通常の環境と同じ無効の状態にする。

    GitHub Actions では有効になっており、継承した conhost がアクセス権に関係なくどのプロセスも開ける。
    古い Windows での通知の扱い (win32/src/shim_attach.c) が、利用者の環境とは違う動きになる。
    """
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
    kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    advapi32.OpenProcessToken.argtypes = [
        wintypes.HANDLE,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.HANDLE),
    ]
    token, privilege = wintypes.HANDLE(), TokenPrivilege(count=1)
    process = kernel32.GetCurrentProcess()
    if not (
        advapi32.LookupPrivilegeValueW(
            None, "SeDebugPrivilege", ctypes.byref(privilege.luid)
        )
        and advapi32.OpenProcessToken(
            process, TOKEN_ADJUST_PRIVILEGES, ctypes.byref(token)
        )
    ):
        raise ctypes.WinError(ctypes.get_last_error())
    # 特権を持たない利用者でも成功として返る。その場合は何も変わらない
    advapi32.AdjustTokenPrivileges(token, False, ctypes.byref(privilege), 0, None, None)
    kernel32.CloseHandle(token)


def run(command: list[str]) -> int:
    """command を見えないウィンドウステーションで実行し、終了コードを返す。"""
    desktop, _handles = create_station()  # ハンドルは子が終わるまで保つ
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    disable_debug_privilege()
    os.environ[MARKER] = "1"
    info, process = StartupInfo(), ProcessInformation()
    info.cb = ctypes.sizeof(info)
    info.desktop = desktop
    info.flags = STARTF_USESTDHANDLES
    info.stdin, info.stdout, info.stderr = standard_handles()
    line = ctypes.create_unicode_buffer(subprocess.list2cmdline(command))
    created = kernel32.CreateProcessW(
        shutil.which(command[0]) or command[0],
        line,
        None,
        None,
        True,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        None,
        None,
        ctypes.byref(info),
        ctypes.byref(process),
    )
    if not created:
        raise ctypes.WinError(ctypes.get_last_error())
    kernel32.WaitForSingleObject(process.process, INFINITE)
    code = wintypes.DWORD()
    kernel32.GetExitCodeProcess(process.process, ctypes.byref(code))
    return ctypes.c_int32(code.value).value


def ensure_offscreen() -> None:
    """まだ見えないウィンドウステーションの中でなければ、このスクリプト自身をその中で実行し直して終了する。"""
    if os.name == "nt" and not os.environ.get(MARKER):
        sys.stdout.flush()
        sys.exit(run([sys.executable, *sys.argv]))


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    sys.exit(run(sys.argv[1:]))
