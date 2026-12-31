"""zsh が使うパイプの、名前と権限の検査 (test_windows.py から呼ぶ)。

ほかの利用者の代わりには、匿名のトークンを使う。別のアカウントも管理者の権限も要らず、
「全員」に許されていることだけができる。どのパイプも、この検査が起動した zsh のものだけを開く。
"""

from __future__ import annotations

import contextlib
import ctypes as ct
import os
import subprocess
import sys
from collections.abc import Iterator
from ctypes import wintypes as wt
from pathlib import Path

from peer import K32, NO_WINDOW, Peer, descendants, until
from windows_broker import brokers, kill_broker, signal

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import shmdump  # noqa: E402

PIPES = "\\\\.\\pipe\\"
GENERIC_READ = 0x80000000
OPEN_EXISTING, FILE_MAP_ALL_ACCESS = 3, 0xF001F
ACCESS_DENIED = 5
INVALID = wt.HANDLE(-1).value

ADV = ct.WinDLL("advapi32", use_last_error=True)
ADV.ImpersonateAnonymousToken.argtypes = [wt.HANDLE]
ADV.ConvertStringSecurityDescriptorToSecurityDescriptorW.argtypes = [
    wt.LPCWSTR,
    wt.DWORD,
    ct.c_void_p,
    ct.c_void_p,
]
K32.GetCurrentThread.restype = wt.HANDLE
K32.CreateFileW.restype = wt.HANDLE
K32.CreateFileW.argtypes = [
    wt.LPCWSTR,
    wt.DWORD,
    wt.DWORD,
    ct.c_void_p,
    wt.DWORD,
    wt.DWORD,
    wt.HANDLE,
]
K32.CreateNamedPipeW.restype = wt.HANDLE
K32.CreateNamedPipeW.argtypes = [wt.LPCWSTR] + [wt.DWORD] * 6 + [ct.c_void_p]
K32.PeekNamedPipe.argtypes = [wt.HANDLE] + [ct.c_void_p] * 5
K32.OpenFileMappingW.restype = wt.HANDLE
K32.MapViewOfFile.restype = ct.c_void_p
K32.MapViewOfFile.argtypes = [wt.HANDLE, wt.DWORD, wt.DWORD, wt.DWORD, ct.c_size_t]
K32.UnmapViewOfFile.argtypes = [ct.c_void_p]


def equal(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


@contextlib.contextmanager
def as_someone_else() -> Iterator[None]:
    """呼び出したスレッドだけを、匿名の利用者として動かす。"""
    if not ADV.ImpersonateAnonymousToken(K32.GetCurrentThread()):
        raise ct.WinError(ct.get_last_error())
    try:
        yield
    finally:
        ADV.RevertToSelf()


class SecurityAttributes(ct.Structure):
    _fields_ = [("size", wt.DWORD), ("sd", ct.c_void_p), ("inherit", wt.BOOL)]


def create_pipe(name: str, sddl: str = "") -> int:
    """名前付きパイプを 1 つ作る。sddl を省けば、OS の既定の権限になる。"""
    sa = SecurityAttributes(ct.sizeof(SecurityAttributes), None, False)
    if sddl and not ADV.ConvertStringSecurityDescriptorToSecurityDescriptorW(
        sddl, 1, ct.byref(sa, SecurityAttributes.sd.offset), None
    ):
        raise ct.WinError(ct.get_last_error())
    pipe = K32.CreateNamedPipeW(
        PIPES + name, 3, 0, 255, 65536, 65536, 0, ct.byref(sa) if sddl else None
    )
    error = ct.get_last_error()
    K32.LocalFree(ct.c_void_p(sa.sd))
    if pipe == INVALID:
        raise ct.WinError(error)
    return pipe


def open_error(name: str) -> int:
    """パイプを読み取り用に開き、エラー番号を返す。開けたら 0 を返す。"""
    pipe = K32.CreateFileW(PIPES + name, GENERIC_READ, 0, None, OPEN_EXISTING, 0, None)
    if pipe == INVALID:
        return ct.get_last_error()
    K32.CloseHandle(pipe)
    return 0


def pipes_of(*pids: int) -> list[str]:
    """名前に pids のどれかを含む、zsh のパイプ。"""
    marks = {str(pid) for pid in pids}
    return [
        name
        for name in os.listdir(PIPES)
        if name.startswith("winzsh-") and marks & set(name.split("-"))
    ]


HOLD = """
import os, time
print("ready", os.getpid(), flush=True)
while not os.path.exists(os.environ["LOG"] + ".go"): time.sleep(0.02)
"""


def check_plain_pipes_have_no_name(exe: Path) -> None:
    """パイプライン・コマンド置換・zpty・デバイスの内容を流すパイプが、パイプの一覧に現れないこと。"""
    script = """
zmodload zsh/zpty; zpty z 'read x'
{ $PY -c $HOLD } | cat &
: $($PY -c $HOLD >&2) &
$PY -c $HOLD < /dev/zero &
wait; zpty -d z; print end
"""
    with Peer(exe, script, HOLD=HOLD) as peer:
        until(lambda: len(peer.lines()) == 3, "準備ができない")
        # パイプの名前には、それを作った zsh の PID が入っていた
        pids = [p.pid for p in descendants(peer.process)]
        kinds = {name.split("-")[1] for name in pipes_of(*pids)}
        signal(peer, "go")
        peer.wait_line("end")
        equal(kinds - {"broker", "kill"}, set())


def check_named_pipes_are_private(exe: Path) -> None:
    """名前の要るパイプ (プロセス置換、FIFO の世話役、Broker、シグナルの中継) を、別の利用者が開けないこと。"""
    script = """
cd ${LOG:h}; mkfifo fifo; exec 3<>fifo
() { print name ${1:t}; until [[ -e $LOG.go ]]; do sleep 0.02; done; cat $1 } <(print secret)
"""
    before = set(os.listdir(PIPES))
    with Peer(exe, script) as peer:
        procsubst = peer.wait_line("name ")
        [broker] = [n for n in pipes_of(peer.pid) if n.startswith("winzsh-broker-")]
        hosts = {
            n for n in set(os.listdir(PIPES)) - before if n.startswith("winzsh-mkfifo-")
        }
        relay = f"winzsh-kill-{brokers(peer.process)[0].pid}"
        control = f"winzsh-test-{os.getpid()}"
        pipe = create_pipe(control)
        try:
            with as_someone_else():
                # 既定の権限のパイプは開ける。開けないなら、この検査は何も確かめていない
                equal(open_error(control), 0)
                errors = {n: open_error(n) for n in [procsubst, broker, relay, *hosts]}
        finally:
            K32.CloseHandle(pipe)
        equal(errors, dict.fromkeys(errors, ACCESS_DENIED))
        signal(peer, "go")
        peer.wait_line("secret")


def check_names_in_use_are_refused(exe: Path) -> None:
    """既にある名前では、プロセス置換と同じ種類のパイプを作らないこと。"""
    name = f"winzsh-proc-test-{os.getpid()}"
    pipe = create_pipe(name)
    try:
        done = subprocess.run(
            [str(exe), "-fc", f"mkfifo //./pipe/{name} 2>/dev/null; print $?"],
            capture_output=True,
            text=True,
            creationflags=NO_WINDOW,
            timeout=30,
        )
    finally:
        K32.CloseHandle(pipe)
    equal(done.stdout, "1\n")


def check_broker_name_is_not_reused(exe: Path) -> None:
    """落ちた Broker の名前を、つなげない他人のパイプが使っていても、次のコマンドが成功すること。"""
    script = """
cmd=/c/Windows/System32/cmd.exe; $cmd /c exit; print ready
until [[ -e $LOG.go ]]; do :; done; $cmd /c echo second; print st $?
until [[ -e $LOG.end ]]; do :; done
"""

    def broker_names() -> list[str]:
        return [n for n in pipes_of(peer.pid) if n.startswith("winzsh-broker-")]

    with Peer(exe, script) as peer:
        peer.wait_line("ready")
        [name] = broker_names()
        kill_broker(peer.process)
        pipe = create_pipe(name, "D:(D;;GA;;;WD)")
        try:
            signal(peer, "go")
            equal(peer.wait_line("st "), "0")
        finally:
            K32.CloseHandle(pipe)
        equal(("second" in peer.lines(), len(broker_names())), (True, 1))
        equal(broker_names() == [name], False)
        signal(peer, "end")


@contextlib.contextmanager
def session_table(pid: int) -> Iterator[shmdump.Shm]:
    """pid が代表であるセッションの共有メモリを、書き込めるように開く。"""
    shared = K32.OpenFileMappingW(
        FILE_MAP_ALL_ACCESS, False, f"Local\\winzsh-shm-{pid}"
    )
    view = K32.MapViewOfFile(wt.HANDLE(shared), FILE_MAP_ALL_ACCESS, 0, 0, 0)
    K32.CloseHandle(wt.HANDLE(shared))
    if not view:
        raise ct.WinError(ct.get_last_error())
    try:
        table = ct.cast(view, ct.POINTER(shmdump.Shm)).contents
        equal(table.magic, shmdump.MAGIC)
        yield table
    finally:
        K32.UnmapViewOfFile(view)


def check_lock_of_reused_pid(exe: Path) -> None:
    """ロックや起動し直しの役を持ったまま終わった zsh の PID を、別のプロセスが使っていても、すぐに引き継ぐこと。"""
    script = """
cmd=/c/Windows/System32/cmd.exe; $cmd /c exit; print ready
until [[ -e $LOG.go ]]; do :; done; ( print sub ); $cmd /c echo second; print st $?
"""
    with Peer(exe, script) as peer:
        peer.wait_line("ready")
        # この検査自身の PID を、生成時刻の違う持ち主として書く
        stale = 1 << 32 | os.getpid()
        kill_broker(peer.process)
        with session_table(peer.pid) as table:
            until(lambda: table.lock == 0, "ロックが空かない")
            table.broker_starter = stale
            table.lock = stale
            signal(peer, "go")
            equal(peer.wait_line("st ", 5), "0")
        equal(peer.lines()[-3:-1], ["sub", "second"])


CHECKS = [
    check_plain_pipes_have_no_name,
    check_named_pipes_are_private,
    check_names_in_use_are_refused,
    check_broker_name_is_not_reused,
    check_lock_of_reused_pid,
]
