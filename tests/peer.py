"""独立したセッション (別の端末に相当するルート zsh) を起動し、外から観察する補助ライブラリ。

止める相手は、この補助ライブラリが起動したプロセスと、その子孫に限る。
"""

from __future__ import annotations

import ctypes as ct
import os
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from ctypes import wintypes as wt
from pathlib import Path

NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
K32 = ct.WinDLL("kernel32", use_last_error=True)
K32.CreateToolhelp32Snapshot.restype = wt.HANDLE
K32.OpenProcess.restype = wt.HANDLE
K32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
K32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
K32.TerminateProcess.argtypes = [wt.HANDLE, wt.UINT]
K32.CloseHandle.argtypes = [wt.HANDLE]
SYNCHRONIZE, PROCESS_TERMINATE = 0x100000, 1


class ProcessEntry(ct.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD),
        ("cntUsage", wt.DWORD),
        ("pid", wt.DWORD),
        ("heap", ct.c_size_t),
        ("module", wt.DWORD),
        ("threads", wt.DWORD),
        ("ppid", wt.DWORD),
        ("priority", wt.LONG),
        ("flags", wt.DWORD),
        ("name", wt.WCHAR * 260),
    ]


def children(pid: int) -> list[int]:
    """Win32 上の子プロセスを、起動順とは限らない順で返す。"""
    snap, entry, found = K32.CreateToolhelp32Snapshot(2, 0), ProcessEntry(), []
    entry.dwSize = ct.sizeof(entry)
    more = K32.Process32FirstW(wt.HANDLE(snap), ct.byref(entry))
    while more:
        if entry.ppid == pid:
            found.append(entry.pid)
        more = K32.Process32NextW(wt.HANDLE(snap), ct.byref(entry))
    K32.CloseHandle(snap)
    return found


def alive(pid: int) -> bool:
    handle = K32.OpenProcess(SYNCHRONIZE, False, pid)
    if not handle:
        return False
    running = K32.WaitForSingleObject(handle, 0) != 0
    K32.CloseHandle(handle)
    return running


def terminate(pid: int) -> None:
    """taskkill /F /PID と同じく、そのプロセスだけを強制終了する。"""
    handle = K32.OpenProcess(PROCESS_TERMINATE, False, pid)
    if handle:
        K32.TerminateProcess(handle, 1)
        K32.CloseHandle(handle)


def until(condition: Callable[[], object], what: str, timeout: float = 15) -> None:
    deadline = time.monotonic() + timeout
    while not condition():
        if time.monotonic() > deadline:
            raise AssertionError(f"時間切れ: {what}")
        time.sleep(0.02)


class Peer:
    """台本を実行する独立したセッション。台本の出力は 1 行ずつ lines() で読める。"""

    def __init__(self, exe: Path, script: str, **extra: str):
        self._dir = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.log = Path(self._dir.name, "log")
        path = Path(self._dir.name, "peer.zsh")
        path.write_text(script, "utf-8", newline="\n")
        env = os.environ | {"PY": Path(sys.executable).as_posix()}
        env |= {"LOG": self.log.as_posix(), "ZSH_EXE": exe.as_posix()} | extra
        env.pop("WINZSH_SHM_NAME", None)
        self._pids: set[int] = set()
        with open(self.log, "wb") as sink:
            self.proc = subprocess.Popen(
                [str(exe), "-f", path.as_posix()],
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=sink,
                stderr=subprocess.STDOUT,
                creationflags=NO_WINDOW,
            )
        self.pid = self.proc.pid

    def lines(self) -> list[str]:
        return self.log.read_text("utf-8", "replace").split("\n")[:-1]

    def wait_line(self, start: str, timeout: float = 15) -> str:
        """start で始まる行が現れるまで待ち、残りの部分を返す。"""

        def find() -> str | None:
            return next((s for s in self.lines() if s.startswith(start)), None)

        try:
            until(find, f"{start!r} が出力されない", timeout)
        except AssertionError as err:
            raise AssertionError(f"{err}: {self.lines()[-5:]}") from None
        return find()[len(start) :].strip()

    def adopt(self, *pids: int) -> None:
        """後片付けの対象に加える。台本が報告した子孫の PID を渡す。"""
        self._pids.update(pids)

    def __enter__(self) -> Peer:
        return self

    def __exit__(self, *exc) -> None:
        for pid in self._pids:
            terminate(pid)
        self.proc.kill()
        self.proc.wait()
        self._dir.cleanup()


class StartupInfo(ct.Structure):
    _fields_ = [
        ("cb", wt.DWORD),
        ("reserved_name", wt.LPWSTR),
        ("desktop", wt.LPWSTR),
        ("title", wt.LPWSTR),
        ("geometry", wt.DWORD * 7),
        ("flags", wt.DWORD),
        ("show", wt.WORD),
        ("reserved_size", wt.WORD),
        ("reserved", ct.c_void_p),
        ("std", wt.HANDLE * 3),
    ]


class TokenLabel(ct.Structure):
    _fields_ = [("sid", ct.c_void_p), ("attributes", wt.DWORD)]


def run_with_low_integrity(args: list[str], output: Path) -> int:
    """権限を下げた (低い整合性レベルの) プロセスとして実行し、終了コードを返す。出力は output へ書く。"""
    import msvcrt

    adv = ct.WinDLL("advapi32", use_last_error=True)
    adv.OpenProcessToken.argtypes = [wt.HANDLE, wt.DWORD, ct.POINTER(wt.HANDLE)]
    token, low, sid = wt.HANDLE(), wt.HANDLE(), ct.c_void_p()
    ok = adv.OpenProcessToken(wt.HANDLE(-1), 0xF01FF, ct.byref(token))
    ok = ok and adv.DuplicateTokenEx(token, 0xF01FF, None, 2, 1, ct.byref(low))
    ok = ok and adv.ConvertStringSidToSidW("S-1-16-4096", ct.byref(sid))
    label = TokenLabel(sid, 0x20)
    ok = ok and adv.SetTokenInformation(low, 25, ct.byref(label), ct.sizeof(label))
    if not ok:
        raise ct.WinError(ct.get_last_error())
    with open(output, "wb") as sink:
        handle = msvcrt.get_osfhandle(sink.fileno())
        os.set_handle_inheritable(handle, True)
        si, pi = StartupInfo(), (wt.HANDLE * 3)()
        si.cb, si.flags = ct.sizeof(si), 0x100
        si.std[1] = si.std[2] = handle
        # 検査用のデスクトップは低い整合性レベルから開けない。ウィンドウは CREATE_NO_WINDOW により作られない
        si.desktop = "WinSta0\\Default"
        line = ct.create_unicode_buffer(subprocess.list2cmdline(args))
        if not adv.CreateProcessAsUserW(
            low, None, line, None, None, True, NO_WINDOW, None, None, ct.byref(si), pi
        ):
            raise ct.WinError(ct.get_last_error())
    try:
        if K32.WaitForSingleObject(pi[0], 20000) != 0:
            K32.TerminateProcess(pi[0], 1)
            raise AssertionError("権限を下げた zsh が終わらない")
        code = wt.DWORD()
        K32.GetExitCodeProcess(wt.HANDLE(pi[0]), ct.byref(code))
        return code.value
    finally:
        for h in (pi[0], pi[1], token, low):
            K32.CloseHandle(h)
