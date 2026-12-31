"""独立したセッション (別の端末に相当するルート zsh) を起動し、外から観察する補助ライブラリ。

止める相手は、この補助ライブラリが起動したプロセスと、その子孫に限る。
"""

from __future__ import annotations

import contextlib
import ctypes as ct
import os
import shutil
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable, Iterator
from ctypes import wintypes as wt
from dataclasses import dataclass
from pathlib import Path

# CI の実行環境は低い優先度で動いており、そのまま引き継ぐと優先度の検査が成り立たない
NORMAL = subprocess.NORMAL_PRIORITY_CLASS
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
K32 = ct.WinDLL("kernel32", use_last_error=True)
K32.CreateToolhelp32Snapshot.restype = wt.HANDLE
K32.OpenProcess.restype = wt.HANDLE
K32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
K32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
K32.TerminateProcess.argtypes = [wt.HANDLE, wt.UINT]
K32.CloseHandle.argtypes = [wt.HANDLE]
K32.SetProcessAffinityMask.argtypes = [wt.HANDLE, ct.c_size_t]
K32.GetProcessAffinityMask.argtypes = [wt.HANDLE] + [ct.POINTER(ct.c_size_t)] * 2
K32.GetProcessTimes.argtypes = [wt.HANDLE] + [ct.POINTER(ct.c_uint64)] * 4
K32.QueryFullProcessImageNameW.argtypes = [
    wt.HANDLE,
    wt.DWORD,
    wt.LPWSTR,
    ct.POINTER(wt.DWORD),
]
SYNCHRONIZE, PROCESS_TERMINATE, QUERY_LIMITED = 0x100000, 1, 0x1000
SUSPEND_RESUME = 0x800
QUERY_SET_INFORMATION = 0x600
NT = ct.WinDLL("ntdll")
NT.NtSuspendProcess.argtypes = NT.NtResumeProcess.argtypes = [wt.HANDLE]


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


@dataclass(frozen=True)
class Process:
    """PID の再利用を見分けられるよう、作成時刻と実行ファイルのパスを添えたプロセス。"""

    pid: int
    born: int
    image: str


def _describe(handle: int, pid: int) -> Process | None:
    if K32.WaitForSingleObject(handle, 0) == 0:
        return None
    times = [ct.c_uint64() for _ in range(4)]
    name, size = ct.create_unicode_buffer(1024), wt.DWORD(1024)
    if not K32.GetProcessTimes(handle, *map(ct.byref, times)):
        return None
    if not K32.QueryFullProcessImageNameW(handle, 0, name, ct.byref(size)):
        return None
    return Process(pid, times[0].value, os.path.normcase(name.value))


def identify(pid: int) -> Process | None:
    """動いているプロセスの素性を返す。終わっているか、調べられなければ None を返す。"""
    handle = K32.OpenProcess(SYNCHRONIZE | QUERY_LIMITED, False, pid)
    if not handle:
        return None
    try:
        return _describe(handle, pid)
    finally:
        K32.CloseHandle(handle)


def identify_program(pid: int, since: int) -> Process:
    """台本が報告した PID の素性を返す。検査が使うプログラムで、since 以後に作られたことを確かめる。"""
    process = identify(pid)
    own = {os.path.normcase(p) for p in (sys.executable, sys._base_executable)}
    known = process and (process.image in own or process.image.endswith("\\zsh.exe"))
    if not known or process.born < since:
        raise AssertionError(f"{pid} は検査が起動したプロセスではない: {process}")
    return process


def _children_table() -> dict[int, list[int]]:
    snap, entry = K32.CreateToolhelp32Snapshot(2, 0), ProcessEntry()
    table: dict[int, list[int]] = {}
    entry.dwSize = ct.sizeof(entry)
    more = K32.Process32FirstW(wt.HANDLE(snap), ct.byref(entry))
    while more:
        table.setdefault(entry.ppid, []).append(entry.pid)
        more = K32.Process32NextW(wt.HANDLE(snap), ct.byref(entry))
    K32.CloseHandle(snap)
    return table


def descendants(root: Process) -> list[Process]:
    """root 自身と、その子孫。

    OS が記録する親の PID は、親が終わった後も残る。同じ PID を得た別のプロセスを親と取り違えないよう、
    動いている親より後に作られたものだけを子とみなす。
    """
    if identify(root.pid) != root:
        return []
    table, found = _children_table(), [root]
    for parent in found:
        for pid in table.get(parent.pid, []):
            child = identify(pid)
            if child and child.born >= parent.born and child not in found:
                found.append(child)
    # 調べている間に終わった親の PID が再利用されていれば、その子は信用できない
    return found if identify(root.pid) == root else []


def alive(process: Process) -> bool:
    return identify(process.pid) == process


def terminate(process: Process) -> bool:
    """そのプロセスだけを強制終了し、消えるまで待つ。照合と終了を同じハンドルで行い、別のプロセスは決して止めない。"""
    access = SYNCHRONIZE | QUERY_LIMITED | PROCESS_TERMINATE
    handle = K32.OpenProcess(access, False, process.pid)
    if not handle:
        return False
    try:
        if _describe(handle, process.pid) != process:
            return False
        done = bool(K32.TerminateProcess(handle, 1))
        K32.WaitForSingleObject(handle, 5000)
        return done
    finally:
        K32.CloseHandle(handle)


@contextlib.contextmanager
def _opened(process: Process, access: int) -> Iterator[int]:
    """プロセスのハンドルを開く。PID が別のプロセスに再利用されていれば失敗する。"""
    access |= SYNCHRONIZE | QUERY_LIMITED
    handle = K32.OpenProcess(access, False, process.pid)
    try:
        if not handle or _describe(handle, process.pid) != process:
            raise AssertionError(f"既に終わっている: {process}")
        yield handle
    finally:
        if handle:
            K32.CloseHandle(handle)


@contextlib.contextmanager
def suspended(process: Process) -> Iterator[None]:
    """その間だけ、プロセスの全スレッドを止める。"""
    with _opened(process, SUSPEND_RESUME) as handle:
        if NT.NtSuspendProcess(handle) != 0:
            raise AssertionError(f"一時停止できない: {process}")
        try:
            yield
        finally:
            NT.NtResumeProcess(handle)


@contextlib.contextmanager
def starved(process: Process) -> Iterator[None]:
    """その間だけ、プロセスを 1 つの CPU に限り、その CPU を優先度の高い処理で埋めて、ほとんど動けなくする。

    suspended と違い、OS は新しいスレッドを作れる。混んだ PC で、通知を受けたスレッドが動き出せない状態になる。
    """
    # 同じ優先度の処理は交代で動くため、多くのスレッドで埋める。hashlib は GIL を離すので、同時に動ける
    code = """import ctypes, hashlib, threading
k = ctypes.WinDLL("kernel32")
k.GetCurrentProcess.restype = k.GetCurrentThread.restype = ctypes.c_void_p
k.SetPriorityClass.argtypes = k.SetThreadPriority.argtypes = [ctypes.c_void_p, ctypes.c_int]
k.SetProcessAffinityMask.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
k.SetPriorityClass(k.GetCurrentProcess(), 0x80)     # HIGH_PRIORITY_CLASS
k.SetProcessAffinityMask(k.GetCurrentProcess(), 1)
data = bytes(1 << 24)
def spin():
    k.SetThreadPriority(k.GetCurrentThread(), 15)   # THREAD_PRIORITY_TIME_CRITICAL
    for _ in range(500): hashlib.sha256(data)
threads = [threading.Thread(target=spin) for _ in range(12)]
print(1, flush=True)
for t in threads: t.start()"""
    usual, system = ct.c_size_t(), ct.c_size_t()
    with _opened(process, QUERY_SET_INFORMATION) as handle:
        K32.GetProcessAffinityMask(handle, ct.byref(usual), ct.byref(system))
        with subprocess.Popen(
            [sys.executable, "-c", code], stdout=subprocess.PIPE
        ) as busy:
            try:
                busy.stdout.read(1)
                if not K32.SetProcessAffinityMask(handle, ct.c_size_t(1)):
                    raise AssertionError(f"CPU を限れない: {process}")
                yield
            finally:
                K32.SetProcessAffinityMask(handle, usual)
                busy.kill()


def cpu_seconds(process: Process) -> float:
    """プロセスがこれまでに使った CPU 時間。"""
    times = [ct.c_uint64() for _ in range(4)]
    with _opened(process, 0) as handle:
        K32.GetProcessTimes(handle, *map(ct.byref, times))
    return (times[2].value + times[3].value) / 1e7


def terminate_tree(root: Process | None) -> None:
    """root と、その子孫だけを強制終了する。既に終わっていれば何もしない。"""
    for process in descendants(root) if root else []:
        terminate(process)


def remove_tree(path: str) -> bool:
    try:
        shutil.rmtree(path)
    except PermissionError:
        return False
    return True


@contextlib.contextmanager
def work_dir() -> Iterator[str]:
    """作業フォルダを作る。zsh の子や Broker は本体より少し遅れて終わるため、消せるまで待つ。"""
    path = tempfile.mkdtemp()
    try:
        yield path
    finally:
        until(lambda: remove_tree(path), f"{path} を使うプロセスの終了")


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
        self._others: set[Process] = set()
        with open(self.log, "wb") as sink:
            self.proc = subprocess.Popen(
                [str(exe), "-f", path.as_posix()],
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=sink,
                stderr=subprocess.STDOUT,
                creationflags=NO_WINDOW | NORMAL,
            )
        self.pid = self.proc.pid
        self.process = identify(self.pid)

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

    def adopt(self, *pids: int) -> list[Process]:
        """台本が報告した子孫の PID を、照合できる形にして返す。後片付けの対象にも加える。"""
        found = [identify_program(pid, self.process.born) for pid in pids]
        self._others.update(found)
        return found

    def __enter__(self) -> Peer:
        return self

    def __exit__(self, *exc) -> None:
        for process in {*descendants(self.process), *self._others}:
            terminate(process)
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
