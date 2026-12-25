#!/usr/bin/env python3
"""コンソールを持たない親 (タスクスケジューラ等と同じ条件) から zsh を起動し、--headless を検査する。

自身をコンソール無しで起動し直し、その中から zsh を起動する。
ウィンドウは、起動した zsh とその子孫が所有するものだけを調べる。

ウィンドウを実際に開く検査は、--visible を付けたときだけ実行する。

使い方:
    python tests/test_headless.py [zsh.exe のパス] [-k 部分一致] [--visible]
"""

from __future__ import annotations

import argparse
import ctypes
import shutil
import subprocess
import sys
import time
import traceback
from concurrent.futures import ThreadPoolExecutor
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
AREA = ROOT / "build" / "headless"
MIN_BUILD = 26100  # consoleAllocationPolicy に対応する Windows 11 24H2
SW_SHOWMINNOACTIVE = 7
TH32CS_SNAPPROCESS = 2
SYNCHRONIZE = 0x100000
WAIT_TIMEOUT = 0x102

user32 = ctypes.WinDLL("user32")
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
EnumProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
user32.EnumWindows.argtypes = [EnumProc, wintypes.LPARAM]
user32.IsWindowVisible.argtypes = [wintypes.HWND]
user32.GetWindowThreadProcessId.argtypes = [
    wintypes.HWND,
    ctypes.POINTER(wintypes.DWORD),
]
kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
kernel32.OpenProcess.restype = wintypes.HANDLE
kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.SetStdHandle.argtypes = [wintypes.DWORD, wintypes.HANDLE]


class ProcessEntry(ctypes.Structure):
    _fields_ = [
        ("dwSize", wintypes.DWORD),
        ("cntUsage", wintypes.DWORD),
        ("th32ProcessID", wintypes.DWORD),
        ("th32DefaultHeapID", ctypes.c_size_t),
        ("th32ModuleID", wintypes.DWORD),
        ("cntThreads", wintypes.DWORD),
        ("th32ParentProcessID", wintypes.DWORD),
        ("pcPriClassBase", wintypes.LONG),
        ("dwFlags", wintypes.DWORD),
        ("szExeFile", wintypes.WCHAR * 260),
    ]


for step in (kernel32.Process32FirstW, kernel32.Process32NextW):
    step.argtypes = [wintypes.HANDLE, ctypes.POINTER(ProcessEntry)]


def descendants(root: int) -> dict[int, str]:
    """root 自身と、その子孫の PID と実行ファイル名を返す。"""
    snap = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    entry = ProcessEntry(dwSize=ctypes.sizeof(ProcessEntry))
    procs = []
    more = kernel32.Process32FirstW(snap, ctypes.byref(entry))
    while more:
        procs.append((entry.th32ProcessID, entry.th32ParentProcessID, entry.szExeFile))
        more = kernel32.Process32NextW(snap, ctypes.byref(entry))
    kernel32.CloseHandle(snap)
    found = {pid: name for pid, _, name in procs if pid == root}
    grew = bool(found)
    while grew:
        new = {p: n for p, pp, n in procs if pp in found and p not in found}
        found.update(new)
        grew = bool(new)
    return found


def has_visible_window(pids: dict[int, str]) -> bool:
    hits = []

    def check(hwnd, _):
        pid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if pid.value in pids and user32.IsWindowVisible(hwnd):
            hits.append(hwnd)
        return True

    user32.EnumWindows(EnumProc(check), 0)
    return bool(hits)


def is_alive(pid: int) -> bool:
    handle = kernel32.OpenProcess(SYNCHRONIZE, False, pid)
    if not handle:
        return False
    alive = kernel32.WaitForSingleObject(handle, 0) == WAIT_TIMEOUT
    kernel32.CloseHandle(handle)
    return alive


class Run:
    """zsh を起動し、終了までに現れたウィンドウの有無を記録する。"""

    def __init__(self, exe: str, name: str, script: str, *options: str, flags: int = 0):
        self.log = AREA / f"{name}.log"
        path = AREA / f"{name}.zsh"
        path.write_text(
            f"exec 3>{self.log.as_posix()}\n{script}\n", encoding="utf-8", newline="\n"
        )
        # ウィンドウが出る場合も、利用者の入力を奪わないよう最小化したまま開く
        info = subprocess.STARTUPINFO(
            dwFlags=subprocess.STARTF_USESHOWWINDOW, wShowWindow=SW_SHOWMINNOACTIVE
        )
        self.proc = subprocess.Popen(
            [exe, *options, "-f", path.as_posix(), "引数 1"],
            startupinfo=info,
            creationflags=flags,
        )
        self.window = False

    def watch(self, seconds: float, until: str | None = None) -> None:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline and self.proc.poll() is None:
            self.window |= has_visible_window(descendants(self.proc.pid))
            if until and until in self.text():
                return
            time.sleep(0.02)

    def text(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.exists() else ""

    def finish(self, seconds: float = 30) -> int | None:
        self.watch(seconds)
        code = self.proc.poll()
        if code is None:
            self.proc.kill()
        return code


WORK = """\
print -u3 -r -- "arg=$1"
print -u3 -r -- "sub=$(print 日本語; (print b))"
print -l c a b | while read x; do print -u3 -n "$x "; done; print -u3
print -u3 -r -- "cmd=$(cmd.exe /c 'echo native')"
cmd.exe /c 'exit 5'; print -u3 "code=$?"
ping.exe -n 2 127.0.0.1 >/dev/null & wait $!; print -u3 "bg=$?"
ping.exe -n 2 127.0.0.1; print -u3 "fg=$?"
read line; print -u3 "read=$?"
exit 7
"""
WORK_LOG = "arg=引数 1\nsub=日本語\nb\nc a b \ncmd=native\ncode=5\nbg=0\nfg=0\nread=1\n"


def test_no_window(exe: str) -> None:
    run = Run(exe, "no_window", WORK, "--headless")
    code = run.finish()
    assert code == 7, f"終了コードが違う: {code} {run.text()!r}"
    assert run.text() == WORK_LOG, run.text()
    assert not run.window, "ウィンドウが現れた"


def test_kill_takes_descendants(exe: str) -> None:
    script = "(while :; do ping.exe -n 60 127.0.0.1; done) &\nprint -u3 up\nping.exe -n 60 127.0.0.1"
    run = Run(exe, "kill", script, "--headless")
    run.watch(10, "up")
    run.watch(1.5)
    pids = descendants(run.proc.pid)
    names = [n.lower() for n in pids.values()]
    assert names.count("ping.exe") == 2, names
    run.proc.kill()
    deadline = time.monotonic() + 5
    while any(map(is_alive, pids)) and time.monotonic() < deadline:
        time.sleep(0.05)
    left = [n for p, n in pids.items() if is_alive(p)]
    assert not left, f"残っている: {left}"
    assert not run.window, "ウィンドウが現れた"


def test_exit_keeps_background_job(exe: str) -> None:
    script = "(sleep_=$(ping.exe -n 4 127.0.0.1); print -u3 survived) &!\nprint -u3 main\nexit 3"
    run = Run(exe, "background", script, "--headless")
    assert run.finish() == 3
    assert "survived" not in run.text(), "先に終わってしまい検査にならない"
    deadline = time.monotonic() + 10
    while "survived" not in run.text() and time.monotonic() < deadline:
        time.sleep(0.1)
    assert "survived" in run.text(), run.text()


OPENS_WINDOW = {"test_window_without_option"}


def test_window_without_option(exe: str) -> None:
    script = "[[ -t 0 && -t 1 ]] && print -u3 tty\nprint -u3 $(print sub)\n(ping.exe -n 3 127.0.0.1)\nexit 4"
    run = Run(exe, "window", script)
    assert run.finish() == 4, run.text()
    assert run.text() == "tty\nsub\n", run.text()
    assert run.window, "ウィンドウが現れない"


def test_creation_flags(exe: str) -> None:
    """起動元がウィンドウ無しを指定した場合は、オプションが無くてもウィンドウを作らない。"""
    for name in ("CREATE_NO_WINDOW", "DETACHED_PROCESS"):
        run = Run(
            exe,
            name.lower(),
            "print -u3 $(cmd.exe /c 'echo x') $(print y); (ping.exe -n 2 127.0.0.1 >/dev/null); exit 6",
            flags=getattr(subprocess, name),
        )
        assert run.finish() == 6, (name, run.text())
        assert run.text() == "x y\n", (name, run.text())
        assert not run.window, f"{name}: ウィンドウが現れた"


def run_one(name: str, exe: str) -> tuple[bool, str]:
    try:
        globals()[name](exe)
        return True, f"PASS {name}"
    except AssertionError as err:
        return False, f"FAIL {name}: {err}"
    except OSError:
        return False, f"FAIL {name}\n{traceback.format_exc()}"


def run_detached(exe: str, pattern: str, visible: bool, result: Path) -> int:
    # 親から受け継いだ標準ハンドルを zsh へ渡さない
    for std in (-10, -11, -12):
        kernel32.SetStdHandle(wintypes.DWORD(std & 0xFFFFFFFF), None)
    names = [n for n in globals() if n.startswith("test_") and pattern in n]
    skipped = [] if visible else [n for n in names if n in OPENS_WINDOW]
    names = [n for n in names if n not in skipped]
    with ThreadPoolExecutor(len(names) or 1) as pool:
        results = list(pool.map(lambda n: run_one(n, exe), names))
    failed = sum(not ok for ok, _ in results)
    lines = [text for _, text in results]
    lines += [f"SKIP {n}: 画面にウィンドウを開く (--visible で実行)" for n in skipped]
    lines.append(f"失敗 {failed} 件")
    result.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 1 if failed else 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("exe", nargs="?", default=str(ROOT / "build" / "bin" / "zsh.exe"))
    ap.add_argument("-k", default="")
    ap.add_argument(
        "--visible", action="store_true", help="画面にウィンドウを開く検査も実行する"
    )
    ap.add_argument("--detached", action="store_true", help=argparse.SUPPRESS)
    args = ap.parse_args()
    exe, result = str(Path(args.exe).resolve()), AREA / "result.txt"
    if args.detached:
        return run_detached(exe, args.k, args.visible, result)

    sys.stdout.reconfigure(encoding="utf-8")
    if sys.getwindowsversion().build < MIN_BUILD:
        print("SKIP: --headless は Windows 11 24H2 以降が対象")
        return 0
    shutil.rmtree(AREA, ignore_errors=True)
    AREA.mkdir(parents=True)
    code = subprocess.run(
        [sys.executable, __file__, exe, "-k", args.k, "--detached"]
        + ["--visible"] * args.visible,
        creationflags=subprocess.DETACHED_PROCESS,
        timeout=120,
    ).returncode
    print(result.read_text(encoding="utf-8") if result.exists() else "結果なし", end="")
    return code


if __name__ == "__main__":
    sys.exit(main())
