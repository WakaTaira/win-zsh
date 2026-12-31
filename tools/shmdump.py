#!/usr/bin/env python3
"""shmdump.py - 稼働中の win-zsh セッションの共有プロセステーブルを表示する診断ツール

Slot、FifoHold、Shm、SpawnRequest は、win32/include/winzsh_internal.h の wzsh_proc_slot_t、
wzsh_fifo_hold_t、wzsh_shm_t、wzsh_broker_req_hdr_t に一致させる必要がある。
食い違いは、構造体の大きさを含む magic の照合で検出する。

使い方: python tools/shmdump.py [root_pid ...]   (省略時は全 zsh.exe を走査)
"""

import ctypes as C
import json
import subprocess
import sys
from ctypes import wintypes as W

STATES = {0: "UNUSED", 1: "RUNNING", 2: "STOPPED", 3: "EXITED", 4: "SIGNALED"}


class Slot(C.Structure):
    _fields_ = [
        ("in_use", W.LONG),
        ("pid", W.DWORD),
        ("ppid", W.DWORD),
        ("pgid", W.DWORD),
        ("left_pgid", W.DWORD),
        ("win32_exec_pid", W.DWORD),
        ("exec_is_shell", C.c_int),
        ("exec_ignores_interrupt", C.c_int),
        ("exec_new_group", C.c_int),
        ("suspended_pid", W.DWORD),
        ("state", C.c_int),
        ("exit_code", C.c_int),
        ("term_sig", C.c_int),
        ("stop_sig", C.c_int),
        ("stop_reported", C.c_int),
        ("cont_reported", C.c_int),
        ("pending", C.c_uint64),
        ("ignored", C.c_uint64),
        ("caught", C.c_uint64),
        ("interrupted_at", C.c_uint64),
        ("feeds_procsubst", C.c_int),
        ("birth_seq", W.LONG),
        ("flags", W.LONG),
        ("utime", C.c_uint64),
        ("stime", C.c_uint64),
        ("peak_memory", C.c_uint64),
        ("page_faults", C.c_uint64),
        ("rlimits", C.c_uint64 * 20),
        ("start_time", C.c_uint64),
        ("write_status", C.c_uint64),
        ("write_tid", W.DWORD),
        ("write_seq", W.LONG),
        ("terminal_reads", W.LONG),
        ("stdio_ptys", C.c_int * 3),
        ("starter_pid", W.DWORD),
        ("wrapper_pid", W.DWORD),
        ("exec_job", C.c_uint64),
        ("ctty_pty", C.c_int),
        ("ctty_holder", W.DWORD),
        ("ctty_read", C.c_uint64),
        ("ctty_write", C.c_uint64),
        ("hangup_delivered", W.LONG),
        ("held", C.c_uint64),
        ("notified_sig", C.c_int),
        ("awaits_session", W.LONG),
    ]


class SpawnRequest(C.Structure):
    """中身は読まず、大きさだけを magic の計算に使う。"""

    _fields_ = [
        ("ids", W.DWORD * 6),
        ("limits", C.c_uint64 * 2),
        ("flags", C.c_uint32 * 3),
        ("stdio", C.c_uint64 * 3),
        ("extra_handle_count", C.c_uint32),
        ("extra_handles", C.c_uint64 * 64),
        ("extra_fds", C.c_int32 * 64),
        ("app_path", C.c_wchar * 4096),
        ("cwd", C.c_wchar * 260),
        ("lengths", C.c_uint32 * 2),
    ]


class Termios(C.Structure):
    _fields_ = [
        ("flags", C.c_uint * 4),
        ("line", C.c_ubyte),
        ("cc", C.c_ubyte * 32),
        ("speeds", C.c_uint * 2),
    ]


class Pty(C.Structure):
    _fields_ = [
        ("id", C.c_int),
        ("owner_pid", W.DWORD),
        ("fg_pgid", W.DWORD),
        ("leader_pid", W.DWORD),
        ("leader_start", C.c_uint64),
        ("eof_count", W.LONG),
        ("tio", Termios),
        ("winsize", C.c_ushort * 4),
        ("line_len", C.c_uint32),
        ("line", C.c_ubyte * 4096),
    ]


class FifoHold(C.Structure):
    _fields_ = [
        ("holder", C.c_int64),
        ("ends", C.c_uint64 * 2),
        ("name", C.c_wchar * 80),
    ]


class Shm(C.Structure):
    _fields_ = [
        ("magic", C.c_uint32),
        ("lock", C.c_int64),
        ("fifo_seq", W.LONG),
        ("root_pid", W.DWORD),
        ("console_owner_pid", W.DWORD),
        ("fg_pgid", W.DWORD),
        ("shell_pgid", W.DWORD),
        ("interrupts", W.LONG),
        ("interrupted_pgid", W.DWORD),
        ("zle_pid", W.DWORD),
        ("zle_interrupt_lent", W.LONG),
        ("input_discards", W.LONG),
        ("sentinel", C.c_uint64),
        ("sentinel_read", C.c_uint64),
        ("broker_pid", W.DWORD),
        ("broker_start_time", C.c_uint64),
        ("broker_starter", C.c_int64),
        ("broker_wanted", W.LONG),
        ("no_ctty", W.LONG),
        ("owner_handle", C.c_uint64),
        ("console_closing", W.LONG),
        ("termination_forwarded", W.LONG),
        ("hangup_seq", W.LONG),
        ("early_exit_pgid", W.DWORD),
        ("early_exit_started_at", C.c_uint64),
        ("early_exit_ended_at", C.c_uint64),
        ("early_exit_is_lone_cmd", C.c_int),
        ("early_exit_by_interrupt", C.c_int),
        ("fork_works", W.LONG),
        ("last_interrupt", C.c_int64),
        ("console_tio_ready", C.c_int),
        ("console_tio", Termios),
        ("console_modes_set", W.DWORD * 2),
        ("broker_pipe", C.c_wchar * 128),
        ("shm_name", C.c_wchar * 128),
        ("pty_serial", C.c_uint32),
        ("ptys", Pty * 16),
        ("fifo_holds", FifoHold * 16),
        ("procs_used", W.LONG),
        ("procs_committed", W.LONG),
        ("procs", Slot * 0),
    ]


# WZSH_MAX_PROCS と同じ値
MAX_PROCS = 16384
MAGIC = (
    0x575A0000
    ^ (C.sizeof(Shm) + MAX_PROCS * C.sizeof(Slot))
    ^ (C.sizeof(SpawnRequest) << 8)
)

k32 = C.WinDLL("kernel32", use_last_error=True)
k32.OpenFileMappingW.restype = W.HANDLE
k32.OpenFileMappingW.argtypes = [W.DWORD, W.BOOL, W.LPCWSTR]
k32.OpenProcess.restype = W.HANDLE
k32.OpenProcess.argtypes = [W.DWORD, W.BOOL, W.DWORD]
k32.MapViewOfFile.restype = C.c_void_p
k32.MapViewOfFile.argtypes = [W.HANDLE, W.DWORD, W.DWORD, W.DWORD, C.c_size_t]


def live_zsh():
    ps = (
        "[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
        "Get-CimInstance Win32_Process -Filter \"Name='zsh.exe'\" | "
        "select ProcessId,ParentProcessId,CommandLine,ThreadCount | ConvertTo-Json"
    )
    out = subprocess.run(
        ["pwsh", "-NoProfile", "-c", ps], capture_output=True, encoding="utf-8"
    ).stdout
    data = json.loads(out) if out.strip() else []
    return data if isinstance(data, list) else [data]


def os_state(pid):
    """Win32 から見た実際の生死を返す (共有表の状態との食い違いを見つけるため)。"""
    h = k32.OpenProcess(0x1000, False, pid)
    if not h:
        return "gone"
    code = W.DWORD()
    k32.GetExitCodeProcess(W.HANDLE(h), C.byref(code))
    k32.CloseHandle(W.HANDLE(h))
    return "alive" if code.value == 259 else f"dead({code.value:#x})"


def open_table(root):
    """root のセッションの共有メモリを開く。無いか、構造体の定義が異なれば None を返す。"""
    h = k32.OpenFileMappingW(4, False, f"Local\\winzsh-shm-{root}")
    if not h:
        return None
    shm = C.cast(k32.MapViewOfFile(h, 4, 0, 0, 0), C.POINTER(Shm)).contents
    k32.CloseHandle(W.HANDLE(h))
    if shm.magic != MAGIC:
        print(f"== shm root={root}: 構造体の定義が zsh.exe と異なるため表示できない")
        return None
    return shm


def close_table(shm):
    k32.UnmapViewOfFile(C.byref(shm))


def slots_of(shm):
    slots = (Slot * shm.procs_used).from_address(C.addressof(shm) + Shm.procs.offset)
    return [s for s in slots if s.in_use]


def dump(root):
    shm = open_table(root)
    if not shm:
        return
    print(
        f"== shm root={root} lock={shm.lock & 0xFFFFFFFF} console={shm.console_owner_pid} fg={shm.fg_pgid}"
    )
    for s in slots_of(shm):
        print(
            f"  pid={s.pid} ppid={s.ppid} pgid={s.pgid} exec={s.win32_exec_pid} {STATES.get(s.state)}"
            f" ec={s.exit_code} sig={s.term_sig} pend={s.pending:#x} ign={s.ignored:#x} caught={s.caught:#x} os={os_state(s.pid)}"
        )
    for p in shm.ptys:
        if p.id:
            print(
                f"  pty id={p.id} owner={p.owner_pid} fg={p.fg_pgid} os={os_state(p.owner_pid)}"
            )


if __name__ == "__main__":
    procs = live_zsh()
    for p in procs:
        print(
            p["ProcessId"], "<-", p["ParentProcessId"], (p["CommandLine"] or "")[:150]
        )
    for r in [int(a) for a in sys.argv[1:]] or [p["ProcessId"] for p in procs]:
        dump(r)
