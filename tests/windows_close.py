"""端末のクローズ・ログオフ・シャットダウンの通知が、trap へ届くことの検査 (test_windows.py から呼ぶ)。

クローズは ConPTY を閉じて実際に起こす。ログオフとシャットダウンは起こさず、OS が通知のために対象の
プロセスで動かすのと同じ kernelbase.dll の CtrlRoutine を、通知の番号を付けて動かす。
"""

from __future__ import annotations

import ctypes as ct
import os
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes as wt
from pathlib import Path

from conpty import K32, Session
from peer import (
    Process,
    alive,
    descendants,
    identify,
    identify_program,
    terminate,
    until,
)
from windows_broker import brokers, kill_broker

CTRL_CLOSE, CTRL_LOGOFF, CTRL_SHUTDOWN = 2, 5, 6
DETACHED_PROCESS = 0x8
# trap の中で外部プログラムも動かし、後始末に使える時間があることを確かめる。
# 起動の直後は Broker の準備が済んでいないため、外部プログラムを 1 度動かしてから始める
TRAPS = """
zmodload zsh/system
sleep 0
for s in HUP TERM; do
    trap "print $NAME $s >> \\$LOG; \\$PY -c 'print(\\"$NAME external\\")' >> \\$LOG; exit" $s
done
print $NAME ready $sysparams[pid] >> $LOG
while :; do sleep 0.02; done
"""

# trap を動かしても終わらずに続ける。通知が重複すれば、記録が 2 行になる
STAY = """
trap "print $NAME HUP >> \\$LOG" HUP
print $NAME ready $sysparams[pid] >> $LOG
# 通知から 4 秒で OS に終わらせられるため、混んでいても遅れない組み込みで待つ
zmodload zsh/zselect
for i in {1..60}; do zselect -t 2; done
print $NAME end >> $LOG
"""

K32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
K32.OpenProcess.restype = wt.HANDLE
K32.GetModuleHandleW.argtypes = [wt.LPCWSTR]
K32.GetModuleHandleW.restype = wt.HMODULE
K32.GetProcAddress.argtypes = [wt.HMODULE, ct.c_char_p]
K32.GetProcAddress.restype = ct.c_void_p
K32.CreateRemoteThread.argtypes = [
    wt.HANDLE,
    ct.c_void_p,
    ct.c_size_t,
    ct.c_void_p,
    ct.c_void_p,
    wt.DWORD,
    ct.c_void_p,
]
K32.CreateRemoteThread.restype = wt.HANDLE
K32.K32EnumProcessModules.argtypes = [
    wt.HANDLE,
    ct.POINTER(wt.HMODULE),
    wt.DWORD,
    ct.POINTER(wt.DWORD),
]
K32.K32GetModuleBaseNameW.argtypes = [wt.HANDLE, wt.HMODULE, wt.LPWSTR, wt.DWORD]


def console_host(pid: int) -> Process:
    """pid がつながっている端末の本体 (conhost)。この検査が作ったものであることを確かめて返す。"""
    query, host = ct.WinDLL("ntdll").NtQueryInformationProcess, ct.c_size_t()
    query.argtypes = [wt.HANDLE, ct.c_int, ct.c_void_p, wt.ULONG, ct.c_void_p]
    process = K32.OpenProcess(0x1000, False, pid)
    query(process, 49, ct.byref(host), ct.sizeof(host), None)
    K32.CloseHandle(process)
    found = identify(host.value & ~3)
    if not found or found not in descendants(identify(os.getpid())):
        raise AssertionError(f"検査が作った端末ではない: {found}")
    return found


def notify(pid: int, event: int) -> None:
    """OS が送るのと同じ形で、コンソールの制御通知を 1 つのプロセスへ届ける。"""
    routine = K32.GetProcAddress(K32.GetModuleHandleW("kernelbase.dll"), b"CtrlRoutine")
    process = K32.OpenProcess(0x1FFFFF, False, pid)
    thread = K32.CreateRemoteThread(process, None, 0, routine, event, 0, None)
    if not thread:
        raise ct.WinError(ct.get_last_error())
    K32.CloseHandle(thread)
    K32.CloseHandle(process)


def loaded_modules(pid: int) -> set[str]:
    process = K32.OpenProcess(0x0410, False, pid)
    modules, need = (wt.HMODULE * 256)(), wt.DWORD()
    K32.K32EnumProcessModules(process, modules, ct.sizeof(modules), ct.byref(need))
    names = set()
    for module in modules[: need.value // ct.sizeof(wt.HMODULE)]:
        text = ct.create_unicode_buffer(260)
        K32.K32GetModuleBaseNameW(process, module, text, 260)
        names.add(text.value.lower())
    K32.CloseHandle(process)
    return names


class Terminal:
    """ConPTY の中で zsh を動かし、台本がファイルへ書いた行を集める。console が偽なら、端末の無い状態から起動する。"""

    def __init__(self, exe: Path, *args: str, script: str = TRAPS, console=True):
        self._dir = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
        self.log = Path(self._dir.name, "log")
        path = Path(self._dir.name, "script.zsh")
        path.write_text(script, "utf-8", newline="\n")
        env = os.environ | {
            "PY": Path(sys.executable).as_posix(),
            "ZSH_EXE": exe.as_posix(),
            "LOG": self.log.as_posix(),
            "SCRIPT": path.as_posix(),
            "NAME": "root",
        }
        env.pop("WINZSH_SHM_NAME", None)
        args = [a.replace("SCRIPT", path.as_posix()) for a in args]
        self.session = None
        if console:
            self.session = Session(str(exe), args, env=env, cwd=self._dir.name)
            self.pid = self.session.pid
        else:
            self._proc = subprocess.Popen(
                [str(exe), *args],
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                creationflags=DETACHED_PROCESS,
            )
            self.pid = self._proc.pid
        self.process = identify(self.pid)
        self._processes = [self.process]

    def type(self, line: str) -> None:
        self.session.wait(r"[%#]\s", 20)
        self.session.send(line + "\r")

    def lines(self) -> list[str]:
        return self.log.read_text("utf-8").split("\n")[:-1] if self.log.exists() else []

    def wait_ready(self, name: str) -> int:
        """台本が通知を受け取れる状態になるまで待ち、PID を返す。"""
        start = f"{name} ready "
        until(lambda: any(s.startswith(start) for s in self.lines()), start)
        pid = next(int(s[len(start) :]) for s in self.lines() if s.startswith(start))
        self._processes.append(identify_program(pid, self.process.born))
        return pid

    def received(self) -> list[str]:
        """これまでに記録された行。終わりきる前の書き込みを逃さないよう、すべての zsh の終了を待つ。"""
        until(lambda: not any(map(alive, self._processes)), "通知を受けても終わらない")
        return [s for s in self.lines() if " ready " not in s]

    def close(self) -> None:
        """ウィンドウを閉じるのと同じ通知を、接続中の全プロセスへ送る。"""
        K32.ClosePseudoConsole(self.session._pc)
        self.session._pc = None

    def vanish(self) -> None:
        """通知を一切送らずに、端末そのものを消す。"""
        if not terminate(console_host(self.pid)):
            raise AssertionError("端末を消せない")

    def __enter__(self) -> Terminal:
        return self

    def __exit__(self, *exc) -> None:
        for process in self._processes:
            terminate(process)
        if self.session:
            self.session.close()
        self._dir.cleanup()


def equal(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def check_close(exe: Path) -> None:
    """端末を閉じると、対話・スクリプト・--headless・入れ子のどれでも HUP の trap が最後まで走ること。"""
    nested = "cat > $LOG.s <<'E'\n" + TRAPS + "E\nNAME=nested $ZSH_EXE -f $LOG.s"
    cases = {
        "script": (["-f", "SCRIPT"], TRAPS, None, "root"),
        "headless": (["--headless", "-f", "SCRIPT"], TRAPS, None, "root"),
        "interactive": (["-f", "-i"], TRAPS, ". $SCRIPT", "root"),
        "nested": (["-f", "-i"], TRAPS, "NAME=nested $ZSH_EXE -f $SCRIPT", "nested"),
        "nested in script": (["-f", "SCRIPT"], nested, None, "nested"),
        "subshell": (["-f", "-i"], TRAPS, "( NAME=sub; . $SCRIPT )", "sub"),
    }
    for name, (args, script, line, target) in cases.items():
        with Terminal(exe, *args, script=script) as t:
            if line:
                t.type(line)
            t.wait_ready(target)
            t.close()
            want = [f"{target} HUP", f"{target} external"]
            equal((name, t.received()), (name, want))


def as_job(body: str, line: str) -> str:
    """body をサブシェルで動かす関数 job を用意し、line を実行する台本。"""
    return f"zmodload zsh/system\njob() {{ NAME=sub\n{body}}}\n{line}"


def check_close_reaches_subshells(exe: Path) -> None:
    """OS が通知しないサブシェルにも、前面のグループにいれば HUP が届くこと。代表の台本でも、入れ子の台本でも同じ。"""
    lines = [
        "job & wait",
        "job | read x",
        "( job )",
        "x=$(job)",
        "job & $PY -c 'import time;time.sleep(20)'",
    ]
    for line in lines:
        for nested in (False, True):
            args = ["-f", "-i"] if nested else ["-f", "SCRIPT"]
            with Terminal(exe, *args, script=as_job(TRAPS, line)) as t:
                if nested:
                    t.type("$ZSH_EXE -f $SCRIPT")
                t.wait_ready("sub")
                t.close()
                want = ["sub HUP", "sub external"]
                equal((line, nested, t.received()), (line, nested, want))


def check_close_notifies_once(exe: Path) -> None:
    """HUP の trap は 1 回だけ動くこと。"""
    for end in ("", " &", " &!"):
        with Terminal(exe, "-f", "-i", script=as_job(STAY, "( job )")) as t:
            t.type("$ZSH_EXE -f $SCRIPT" + end)
            t.wait_ready("sub")
            t.close()
            # 背景の台本のサブシェルは前面のグループに居ないため、通知は届かない
            want = ["sub end"] if end else ["sub HUP", "sub end"]
            equal((end, t.received()), (end, want))
        with Terminal(exe, "-f", "-i", script="zmodload zsh/system\n" + STAY) as t:
            t.type("$ZSH_EXE -f $SCRIPT" + end)
            t.wait_ready("root")
            t.close()
            equal((end, t.received()), (end, ["root HUP", "root end"]))


def check_broker_outlives_late_notice(exe: Path) -> None:
    """クローズの通知が zsh に先に届き、Broker に遅れて届いても、trap の続きで外部プログラムを使えること。"""
    script = """
zmodload zsh/system zsh/zselect
trap '$PY -c "print(\\"first\\")" >> $LOG; until [[ -e $LOG.go ]]; do zselect -t 1; done
      $PY -c "print(\\"second\\")" >> $LOG; exit' HUP
/c/Windows/System32/cmd.exe /c exit
print root ready $sysparams[pid] >> $LOG
while :; do zselect -t 2; done
"""
    with Terminal(exe, "-f", "SCRIPT", script=script) as t:
        shell = t.wait_ready("root")
        [broker] = brokers(t.process)
        notify(shell, CTRL_CLOSE)
        until(lambda: "first" in t.lines(), "trap の外部プログラムが動かない", 4)
        notify(broker.pid, CTRL_CLOSE)
        time.sleep(0.2)
        equal(alive(broker), True)
        Path(f"{t.log}.go").touch()
        equal(t.received(), ["first", "second"])


def check_close_without_broker(exe: Path) -> None:
    """Broker が落ちたまま端末を閉じても、HUP の trap で外部プログラムを使え、履歴も保存されること。"""
    with Terminal(exe, "-f", "-i") as t:
        t.type("setopt rcs; HISTFILE=$LOG.hist SAVEHIST=9")
        t.type(
            "trap '$PY -c \"print(1)\" >> $LOG; print root end $? >> $LOG; exit' HUP; print root ready $$ >> $LOG"
        )
        t.wait_ready("root")
        kill_broker(t.process)
        t.close()
        equal(t.received(), ["1", "root end 0"])
        equal("root ready" in Path(f"{t.log}.hist").read_text("utf-8"), True)


def check_broker_restart_after_close(exe: Path) -> None:
    """端末が消えた後に Broker が落ちても、残った zsh が外部プログラムを使えること。"""
    script = """
trap 'print HUP >> $LOG' HUP
$PY -c ''; print root ready $$ >> $LOG
until [[ -e $LOG.go ]]; do :; done
$PY -c 'print("external")' >> $LOG; print end $? >> $LOG
"""
    with Terminal(exe, "-f", "SCRIPT", script=script) as t:
        t.wait_ready("root")
        t.vanish()
        until(lambda: "HUP" in t.lines(), "HUP が届かない")
        kill_broker(t.process)
        Path(f"{t.log}.go").touch()
        equal(t.received(), ["HUP", "external", "end 0"])


def check_lost_terminal(exe: Path) -> None:
    """端末が通知なしに消えても、どの zsh にも HUP がちょうど 1 回届くこと。

    Windows 11 24H2 より前では、クローズの通知が一部の zsh にだけ届いて端末が消えることがある。
    """
    cases = {
        "script": (["-f", "SCRIPT"], None, "root"),
        "nested": (["-f", "-i"], "NAME=nested $ZSH_EXE -f $SCRIPT", "nested"),
        "subshell": (["-f", "-i"], "( NAME=sub; . $SCRIPT )", "sub"),
    }
    for name, (args, line, target) in cases.items():
        with Terminal(exe, *args) as t:
            if line:
                t.type(line)
            t.wait_ready(target)
            t.vanish()
            want = [f"{target} HUP", f"{target} external"]
            equal((name, t.received()), (name, want))
    with Terminal(exe, "-f", "SCRIPT", script="zmodload zsh/system\n" + STAY) as t:
        t.wait_ready("root")
        t.vanish()
        equal(t.received(), ["root HUP", "root end"])


def check_lost_terminal_ends_input(exe: Path) -> None:
    """HUP を無視している対話シェルも、端末が消えれば、入力の終わりとして終了すること。"""
    with Terminal(exe, "-f", "-i") as t:
        t.type("trap '' HUP; print root ready $$ >> $LOG")
        t.wait_ready("root")
        t.vanish()
        equal(t.received(), [])


def check_close_while_idle(exe: Path) -> None:
    """プロンプトで待っている対話シェルを閉じると、EXIT の trap を実行し、履歴を保存して終わること。"""
    with Terminal(exe, "-f", "-i") as t:
        t.type(
            "setopt rcs; HISTFILE=$LOG.hist SAVEHIST=9; TRAPEXIT() { print root EXIT >> $LOG }"
        )
        t.type("print root ready $$ >> $LOG")
        t.wait_ready("root")
        t.close()
        equal(t.received(), ["root EXIT"])
        equal("root ready" in Path(f"{t.log}.hist").read_text("utf-8"), True)


def check_logoff_and_shutdown(exe: Path) -> None:
    """ログオフは HUP、シャットダウンは TERM として届くこと。TERM を無視している対話シェルには HUP が届くこと。"""
    for event, sig in ((CTRL_LOGOFF, "HUP"), (CTRL_SHUTDOWN, "TERM")):
        for args in (["-f", "SCRIPT"], ["--headless", "-f", "SCRIPT"]):
            with Terminal(exe, *args, console=False) as t:
                notify(t.wait_ready("root"), event)
                want = [f"root {sig}", "root external"]
                equal((event, args, t.received()), (event, args, want))
        with Terminal(exe, "-f", "-i") as t:
            t.type(
                "trap 'print root HUP >> $LOG; exit' HUP; print root ready $$ >> $LOG"
            )
            notify(t.wait_ready("root"), event)
            equal((event, t.received()), (event, ["root HUP"]))


def check_logoff_saves_history(exe: Path) -> None:
    """ログオフでは端末がしばらく残る。それでも trap の後に入力の終わりとして終了し、履歴を保存すること。"""
    for setup in ("trap 'print root HUP >> $LOG' HUP", "trap '' HUP"):
        with Terminal(exe, "-f", "-i") as t:
            t.type(
                "setopt rcs; HISTFILE=$LOG.hist SAVEHIST=9; zshexit() { print root end >> $LOG }"
            )
            t.type(f"{setup}; print root ready $$ >> $LOG")
            notify(t.wait_ready("root"), CTRL_LOGOFF)
            want = ["root HUP"] * ("print" in setup) + ["root end"]
            equal((setup, t.received()), (setup, want))
            equal("root ready" in Path(f"{t.log}.hist").read_text("utf-8"), True)


def check_not_a_gui_process(exe: Path) -> None:
    """user32.dll と gdi32.dll を読み込まないこと。読み込むと、OS がログオフとシャットダウンを通知しなくなる。"""
    with Terminal(exe, "-f", "SCRIPT") as t:
        t.wait_ready("root")
        shells = [p for p in descendants(t.process) if p.image.endswith("\\zsh.exe")]
        equal(len(shells) >= 2, True)
        for process in shells:
            equal(loaded_modules(process.pid) & {"user32.dll", "gdi32.dll"}, set())


CHECKS = [
    check_close,
    check_close_reaches_subshells,
    check_close_notifies_once,
    check_broker_outlives_late_notice,
    check_close_without_broker,
    check_broker_restart_after_close,
    check_lost_terminal,
    check_lost_terminal_ends_input,
    check_close_while_idle,
    check_logoff_and_shutdown,
    check_logoff_saves_history,
    check_not_a_gui_process,
]
