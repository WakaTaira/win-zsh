"""ConPTY 上で対話 zsh を動かし、打鍵を送って画面出力を検査する補助ライブラリ。

使い方:
    with Session(exe, ["-i"], env=..., cwd=...) as s:
        s.wait("PROMPT> ")
        s.send("print hi\\r")
        s.wait("hi")
"""

from __future__ import annotations

import ctypes as ct
import os
import re
import subprocess
import threading
import time
from ctypes import wintypes as wt

K32 = ct.WinDLL("kernel32", use_last_error=True)
EXTENDED_STARTUPINFO_PRESENT = 0x00080000
CREATE_UNICODE_ENVIRONMENT = 0x00000400
PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE = 0x00020016
STARTF_USESTDHANDLES = 0x100
ESCAPES = re.compile(
    r"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[\[(][0-9;?<>=]*[ -/]*[@-~]|\x1b[=>78M]"
)


class COORD(ct.Structure):
    _fields_ = [("X", ct.c_short), ("Y", ct.c_short)]


class STARTUPINFOEX(ct.Structure):
    _fields_ = [
        ("cb", wt.DWORD),
        ("lpReserved", wt.LPWSTR),
        ("lpDesktop", wt.LPWSTR),
        ("lpTitle", wt.LPWSTR),
        ("dwX", wt.DWORD),
        ("dwY", wt.DWORD),
        ("dwXSize", wt.DWORD),
        ("dwYSize", wt.DWORD),
        ("dwXCountChars", wt.DWORD),
        ("dwYCountChars", wt.DWORD),
        ("dwFillAttribute", wt.DWORD),
        ("dwFlags", wt.DWORD),
        ("wShowWindow", wt.WORD),
        ("cbReserved2", wt.WORD),
        ("lpReserved2", ct.c_void_p),
        ("hStdInput", wt.HANDLE),
        ("hStdOutput", wt.HANDLE),
        ("hStdError", wt.HANDLE),
        ("lpAttributeList", ct.c_void_p),
    ]


class PROCESS_INFORMATION(ct.Structure):
    _fields_ = [
        ("hProcess", wt.HANDLE),
        ("hThread", wt.HANDLE),
        ("pid", wt.DWORD),
        ("tid", wt.DWORD),
    ]


K32.CreatePseudoConsole.argtypes = [
    COORD,
    wt.HANDLE,
    wt.HANDLE,
    wt.DWORD,
    ct.POINTER(ct.c_void_p),
]
K32.ResizePseudoConsole.argtypes = [ct.c_void_p, COORD]
K32.ClosePseudoConsole.argtypes = [ct.c_void_p]
K32.InitializeProcThreadAttributeList.argtypes = [
    ct.c_void_p,
    wt.DWORD,
    wt.DWORD,
    ct.POINTER(ct.c_size_t),
]
K32.UpdateProcThreadAttribute.argtypes = [
    ct.c_void_p,
    wt.DWORD,
    ct.c_size_t,
    ct.c_void_p,
    ct.c_size_t,
    ct.c_void_p,
    ct.c_void_p,
]
K32.CreateProcessW.argtypes = [
    wt.LPCWSTR,
    wt.LPWSTR,
    ct.c_void_p,
    ct.c_void_p,
    wt.BOOL,
    wt.DWORD,
    ct.c_void_p,
    wt.LPCWSTR,
    ct.c_void_p,
    ct.POINTER(PROCESS_INFORMATION),
]
K32.ReadFile.argtypes = [
    wt.HANDLE,
    ct.c_void_p,
    wt.DWORD,
    ct.POINTER(wt.DWORD),
    ct.c_void_p,
]
K32.WriteFile.argtypes = [
    wt.HANDLE,
    ct.c_char_p,
    wt.DWORD,
    ct.POINTER(wt.DWORD),
    ct.c_void_p,
]


def _check(ok: int, what: str) -> None:
    if not ok:
        raise OSError(f"{what}: {ct.WinError(ct.get_last_error())}")


def _pipe() -> tuple[wt.HANDLE, wt.HANDLE]:
    r, w = wt.HANDLE(), wt.HANDLE()
    _check(K32.CreatePipe(ct.byref(r), ct.byref(w), None, 65536), "CreatePipe")
    return r, w


def _env_block(env: dict[str, str]) -> ct.Array:
    text = (
        "".join(
            f"{k}={v}\0" for k, v in sorted(env.items(), key=lambda kv: kv[0].upper())
        )
        + "\0"
    )
    return ct.create_unicode_buffer(text, len(text) + 1)


class Session:
    def __init__(
        self,
        exe: str,
        args: list[str],
        env: dict[str, str] | None = None,
        cwd: str | None = None,
        cols: int = 120,
        rows: int = 40,
    ):
        # 「Ctrl-C を無視する」設定は子へ継承される。検査の起動元に左右されないよう解除しておく
        K32.SetConsoleCtrlHandler(None, False)
        in_r, self._in_w = _pipe()
        self._out_r, out_w = _pipe()
        self._pc = ct.c_void_p()
        hr = K32.CreatePseudoConsole(
            COORD(cols, rows), in_r, out_w, 0, ct.byref(self._pc)
        )
        if hr != 0:
            raise OSError(f"CreatePseudoConsole: 0x{hr & 0xFFFFFFFF:08x}")
        K32.CloseHandle(in_r)
        K32.CloseHandle(out_w)
        self._buf = bytearray()
        self._mark = 0
        self._lock = threading.Lock()
        self._start(exe, args, dict(os.environ if env is None else env), cwd)
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def _start(
        self, exe: str, args: list[str], env: dict[str, str], cwd: str | None
    ) -> None:
        size = ct.c_size_t()
        K32.InitializeProcThreadAttributeList(None, 1, 0, ct.byref(size))
        attrs = ct.create_string_buffer(size.value)
        _check(
            K32.InitializeProcThreadAttributeList(attrs, 1, 0, ct.byref(size)),
            "InitializeProcThreadAttributeList",
        )
        _check(
            K32.UpdateProcThreadAttribute(
                attrs,
                0,
                PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                self._pc,
                ct.sizeof(ct.c_void_p),
                None,
                None,
            ),
            "UpdateProcThreadAttribute",
        )
        si = STARTUPINFOEX()
        si.cb = ct.sizeof(si)
        si.dwFlags = STARTF_USESTDHANDLES
        si.lpAttributeList = ct.cast(attrs, ct.c_void_p)
        self._pi = PROCESS_INFORMATION()
        env.pop("WINZSH_SHM_NAME", None)
        cmdline = ct.create_unicode_buffer(subprocess.list2cmdline([exe, *args]))
        _check(
            K32.CreateProcessW(
                exe,
                cmdline,
                None,
                None,
                False,
                EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                _env_block(env),
                cwd,
                ct.byref(si),
                ct.byref(self._pi),
            ),
            "CreateProcessW",
        )
        self.pid = self._pi.pid

    def _read_loop(self) -> None:
        chunk = ct.create_string_buffer(65536)
        got = wt.DWORD()
        while (
            K32.ReadFile(self._out_r, chunk, len(chunk), ct.byref(got), None)
            and got.value
        ):
            with self._lock:
                self._buf += chunk.raw[: got.value]

    def raw(self) -> str:
        with self._lock:
            return self._buf[self._mark :].decode("utf-8", "replace")

    def text(self) -> str:
        """前回の mark() 以降の出力から、エスケープ列を除いた文字列。"""
        return ESCAPES.sub("", self.raw())

    def mark(self) -> None:
        with self._lock:
            self._mark = len(self._buf)

    def send(self, keys: str) -> None:
        data = keys.encode("utf-8")
        done = wt.DWORD()
        _check(
            K32.WriteFile(self._in_w, data, len(data), ct.byref(done), None),
            "WriteFile",
        )

    def wait(self, pattern: str, timeout: float = 10) -> bool:
        """mark() 以降の出力に正規表現が現れるまで待つ。"""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if re.search(pattern, self.text(), re.S):
                return True
            time.sleep(0.02)
        return False

    def command(self, line: str, prompt: str, timeout: float = 10) -> str:
        """1 行実行し、次のプロンプトが出るまでの表示を返す。"""
        self.mark()
        self.send(line + "\r")
        self.wait(r"\n.*" + prompt, timeout)
        time.sleep(0.05)
        return self.text()

    def resize(self, cols: int, rows: int) -> None:
        K32.ResizePseudoConsole(self._pc, COORD(cols, rows))

    _closed = False

    def exit_code(self, timeout: float = 5) -> int | None:
        if K32.WaitForSingleObject(self._pi.hProcess, int(timeout * 1000)) != 0:
            return None
        code = wt.DWORD()
        K32.GetExitCodeProcess(self._pi.hProcess, ct.byref(code))
        return code.value

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        # 疑似コンソールを閉じると、接続中のプロセスには CTRL_CLOSE_EVENT が届く
        K32.ClosePseudoConsole(self._pc)
        if self.exit_code(6) is None:
            K32.TerminateProcess(self._pi.hProcess, 1)
        for h in (self._in_w, self._out_r, self._pi.hThread, self._pi.hProcess):
            K32.CloseHandle(h)

    def __enter__(self) -> "Session":
        return self

    def __exit__(self, *exc) -> None:
        self.close()
