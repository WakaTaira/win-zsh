#!/usr/bin/env python3
"""稼働中の zsh.exe の全スレッドのスタックを関数名付きで表示する診断ツール (gdb が無い環境用)。

使い方: python tools/stackdump.py PID [...]    (nm.exe が PATH に必要。最適化で一部の枠は欠ける)
"""

import bisect
import ctypes as C
import subprocess
import sys
from ctypes import wintypes as W

K = C.WinDLL("kernel32", use_last_error=True)
D = C.WinDLL("dbghelp", use_last_error=True)
CONTEXT_SIZE, CONTEXT_ALL = 1232, 0x10000B
RIP, RSP, RBP = 0xF8, 0x98, 0xA0
for name in ("OpenProcess", "OpenThread", "CreateToolhelp32Snapshot"):
    getattr(K, name).restype = W.HANDLE
D.SymFunctionTableAccess64.restype = C.c_void_p
D.SymFunctionTableAccess64.argtypes = [W.HANDLE, C.c_uint64]
D.SymGetModuleBase64.restype = C.c_uint64
D.SymGetModuleBase64.argtypes = [W.HANDLE, C.c_uint64]
D.SymInitializeW.argtypes = [W.HANDLE, W.LPCWSTR, W.BOOL]


class Address(C.Structure):
    _fields_ = [("offset", C.c_uint64), ("segment", W.WORD), ("mode", C.c_int)]


class Frame(C.Structure):
    _fields_ = [
        ("pc", Address),
        ("ret", Address),
        ("frame", Address),
        ("stack", Address),
        ("bstore", Address),
        ("rest", C.c_uint64 * 32),
    ]


class ThreadEntry(C.Structure):
    _fields_ = [
        ("size", W.DWORD),
        ("usage", W.DWORD),
        ("tid", W.DWORD),
        ("pid", W.DWORD),
        ("pri", W.LONG),
        ("delta", W.LONG),
        ("flags", W.DWORD),
    ]


class SymbolInfo(C.Structure):
    _fields_ = [
        ("size", W.ULONG),
        ("type", W.ULONG),
        ("reserved", C.c_uint64 * 2),
        ("index", W.ULONG),
        ("sz", W.ULONG),
        ("mod_base", C.c_uint64),
        ("flags", W.ULONG),
        ("value", C.c_uint64),
        ("address", C.c_uint64),
        ("reg", W.ULONG),
        ("scope", W.ULONG),
        ("tag", W.ULONG),
        ("name_len", W.ULONG),
        ("max_len", W.ULONG),
        ("name", C.c_char * 512),
    ]


def load_symbols(exe):
    """nm の出力から (相対アドレス, 名前) の昇順リストを作る。"""
    out = subprocess.run(["nm", "-n", exe], capture_output=True, text=True).stdout
    base, table = 0x140000000, []  # MinGW の既定イメージベース
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tT":
            table.append((int(parts[0], 16), parts[2]))
    return sorted((a - base, n) for a, n in table)


def module_path(hproc, base):
    buf = C.create_unicode_buffer(1024)
    C.WinDLL("psapi").GetModuleFileNameExW(W.HANDLE(hproc), C.c_void_p(base), buf, 1024)
    return buf.value


def describe(hproc, pc, cache):
    base = D.SymGetModuleBase64(hproc, pc)
    path = module_path(hproc, base) if base else "?"
    if path.lower().endswith("zsh.exe"):
        if path not in cache:
            cache[path] = load_symbols(path)
        table = cache[path]
        i = bisect.bisect_right(table, (pc - base, "\xff")) - 1
        return f"zsh!{table[i][1]}+0x{pc - base - table[i][0]:x}" if i >= 0 else hex(pc)
    info, disp = SymbolInfo(), C.c_uint64()
    info.size, info.max_len = 88, 500
    if D.SymFromAddr(W.HANDLE(hproc), C.c_uint64(pc), C.byref(disp), C.byref(info)):
        return f"{path.split(chr(92))[-1]}!{info.name.decode(errors='replace')}+0x{disp.value:x}"
    return f"{path.split(chr(92))[-1]}+0x{pc - base:x}"


def threads_of(pid):
    snap = K.CreateToolhelp32Snapshot(4, 0)
    entry = ThreadEntry()
    entry.size = C.sizeof(entry)
    ok = K.Thread32First(W.HANDLE(snap), C.byref(entry))
    while ok:
        if entry.pid == pid:
            yield entry.tid
        ok = K.Thread32Next(W.HANDLE(snap), C.byref(entry))


def walk(hproc, tid, cache):
    hthread = K.OpenThread(0x1FFFFF, False, tid)
    raw = C.create_string_buffer(CONTEXT_SIZE + 16)
    ctx = (C.addressof(raw) + 15) & ~15
    C.c_uint32.from_address(ctx + 0x30).value = CONTEXT_ALL
    K.SuspendThread(W.HANDLE(hthread))
    try:
        if not K.GetThreadContext(W.HANDLE(hthread), C.c_void_p(ctx)):
            return
        frame = Frame()
        for field, off in (("pc", RIP), ("stack", RSP), ("frame", RBP)):
            getattr(frame, field).offset = C.c_uint64.from_address(ctx + off).value
            getattr(frame, field).mode = 3
        for _ in range(60):
            if (
                not D.StackWalk64(
                    0x8664,
                    W.HANDLE(hproc),
                    W.HANDLE(hthread),
                    C.byref(frame),
                    C.c_void_p(ctx),
                    None,
                    D.SymFunctionTableAccess64,
                    D.SymGetModuleBase64,
                    None,
                )
                or not frame.pc.offset
            ):
                break
            print("    " + describe(hproc, frame.pc.offset, cache))
    finally:
        K.ResumeThread(W.HANDLE(hthread))


def main():
    cache = {}
    for pid in map(int, sys.argv[1:]):
        hproc = K.OpenProcess(0x1FFFFF, False, pid)
        if not hproc:
            print(f"{pid}: 開けない ({C.get_last_error()})")
            continue
        D.SymInitializeW(hproc, None, True)
        for tid in threads_of(pid):
            print(f"  pid={pid} tid={tid}")
            walk(hproc, tid, cache)


if __name__ == "__main__":
    main()
