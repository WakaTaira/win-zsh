#!/usr/bin/env python3
"""外部プログラムへの INT・HUP・TERM で後始末が動くこと (shim_notify.c) を検査する。

使い方:
    python tests/windows_notify.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

from peer import work_dir

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
SYSTEM = Path(os.environ["SystemRoot"])

# 起動を終えたら up を作る。KeyboardInterrupt では、時間のかかる後始末をして 7 で終わる
CLEANER = """
import sys, time
open("up", "w").close()
try:
    while True: time.sleep(0.05)
except KeyboardInterrupt:
    time.sleep(0.3); print("cleaned", flush=True); sys.exit(7)
"""
# 制御イベントの番号を出力するハンドラを登録する。引数は、ハンドラの中での秒数、戻った後に終わるまでの秒数 (負なら終わらない)
HANDLER = """
import ctypes, sys, threading, time
inside, after = map(float, sys.argv[1:])
done = threading.Event()
@ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_uint)
def handler(event):
    print("event", event, flush=True); time.sleep(inside); print("handled", flush=True); done.set(); return 1
ctypes.windll.kernel32.SetConsoleCtrlHandler(handler, 1)
open("up", "w").close()
done.wait()
if after < 0: time.sleep(60)
time.sleep(after); print("bye", flush=True); sys.exit(7)
"""
PRELUDE = """
setopt monitor
zmodload zsh/datetime
ready() { repeat 400; do [[ -e up ]] && break; sleep 0.05; done; [[ -e up ]] || print 'not ready' }
"""


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def run(exe: Path, script: str, **env: str) -> list[str]:
    """空のフォルダで script を実行し、出力を行ごとに返す。ジョブの番号の行は除く。"""
    with work_dir() as work:
        Path(work, "cleaner.py").write_text(CLEANER, "utf-8")
        Path(work, "handler.py").write_text(HANDLER, "utf-8")
        Path(work, "t.zsh").write_text(PRELUDE + script, "utf-8", newline="\n")
        done = subprocess.run(
            [str(exe), "-f", "t.zsh"],
            env=os.environ | {"PY": Path(sys.executable).as_posix()} | env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            cwd=work,
            timeout=60,
            creationflags=NO_WINDOW,
        )
    lines = done.stdout.decode("utf-8", "replace").splitlines()
    return [line for line in lines if not re.match(r"\[\d+\] ", line)]


def find_git() -> Path | None:
    """Git for Windows の場所を返す。"""
    git = shutil.which("git")
    roots = [p for p in Path(git).resolve().parents] if git else []
    roots += [
        Path(os.environ["ProgramFiles"], "Git"),
        Path.home() / "scoop/apps/git/current",
    ]
    return next((r for r in roots if (r / "usr/bin/kill.exe").exists()), None)


def test_interrupt_runs_cleanup(exe: Path) -> None:
    """INT で Python の後始末が動き、返した終了コードが伝わること。timeout と、別の zsh からの INT も同じであること。"""
    script = """
$PY cleaner.py & ready; kill -INT $!; wait $!; print rc=$?; rm up
$PY cleaner.py & ready; $ZSH_EXE -fc 'kill -INT $1' z $!; wait $!; print rc=$?; rm up
timeout -s INT 2 $PY cleaner.py; print rc=$?; rm up
timeout -p -s INT 2 $PY cleaner.py; print rc=$?
"""
    out = run(exe, script, ZSH_EXE=exe.as_posix())
    check(out, ["cleaned", "rc=7"] * 2 + ["cleaned", "rc=124", "cleaned", "rc=7"])


def test_events_of_signals(exe: Path) -> None:
    """INT・HUP・TERM が、それぞれ Ctrl-C・閉じる・シャットダウンとして届き、ハンドラの後始末を待つこと。"""
    script = """
for s in INT HUP TERM; do
    $PY handler.py 1.5 0 & ready; kill -$s $!; wait $!; print rc=$?; rm up
done
"""
    out = run(exe, script)
    expected = []
    for event in (0, 2, 6):
        expected += [f"event {event}", "handled", "bye", "rc=7"]
    check(out, expected)


def test_survivor_is_ended(exe: Path) -> None:
    """HUP と TERM では、ハンドラが戻っても終わらない相手を終わらせること。INT では終わらせないこと。"""
    script = """
for s c in HUP 129 TERM 143; do
    $PY handler.py 0 -1 & ready; t=$EPOCHREALTIME; kill -$s $!; wait $!
    print rc=$? $(( EPOCHREALTIME - t < 10 )); rm up
done
$PY handler.py 0 -1 & ready; kill -INT $!; sleep 2; kill -0 $! && print alive; kill -KILL $!; wait $!; print rc=$?
"""
    out = [
        line for line in run(exe, script) if not line.startswith(("event", "handled"))
    ]
    check(out, ["rc=129 1", "rc=143 1", "alive", "rc=137"])


def test_restarted_child_is_ended(exe: Path) -> None:
    """終わらない起動役が、待つ間に起動し直した子も残らないこと。"""
    launcher = """
import ctypes, subprocess, sys
@ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_uint)
def handler(event): return 1
ctypes.windll.kernel32.SetConsoleCtrlHandler(handler, 1)
while True:
    subprocess.run([sys.executable, "-c", "import time\\nwhile True: open('up', 'a').write('x'); time.sleep(0.1)"])
"""
    script = """
print -r -- $LAUNCHER > launcher.py; zmodload zsh/stat
$PY launcher.py & ready; kill -TERM $!; wait $!; print rc=$?
sleep 0.3; a=$(zstat +size up); sleep 1; b=$(zstat +size up); (( a == b )) && print ended
"""
    check(run(exe, script, LAUNCHER=launcher), ["rc=143", "ended"])


def test_nested_shell(exe: Path) -> None:
    """プログラムを挟んだ別の zsh のサブシェルでも、INT と TERM の trap と無視する設定が効くこと。"""
    inner = """
( trap '' INT; : > up; repeat 20 sleep 0.1; print ignored ); print rc=$?
"""
    script = """
print -r -- $INNER > inner.zsh
$PY -c 'import signal, subprocess, sys; signal.signal(signal.SIGINT, lambda *a: 0); subprocess.run(sys.argv[1:])' \\
    $ZSH_EXE -f -c 'trap : INT; source ./inner.zsh' & ready; kill -INT $!; wait $!
"""
    out = run(exe, script, INNER=inner, ZSH_EXE=exe.as_posix())
    check(out, ["ignored", "rc=0"])


def test_nested_cleanup_runs_programs(exe: Path) -> None:
    """入れ子の zsh のサブシェルが、時間のかかる後始末の後でも外部コマンドを起動できること。ジャンクション経由でも同じこと。"""
    inner = """
( trap 'sleep 2; cmd /c "echo cleaned>done"; exit 0' TERM; : > up; while :; do sleep 0.1; done )
"""
    script = """
print -r -- $INNER > inner.zsh; cmd /c "mklink /j link $BIN" >/dev/null
for sh in $BIN/zsh.exe ./link/zsh.exe; do
    $sh -fc 'cmd /c "$1 -f inner.zsh" & repeat 400; do [[ -e up ]] && break; sleep 0.05; done
        kill -TERM $!; wait $!' z ${${sh:a}//\\//\\\\}
    repeat 100; do [[ -s done ]] && break; sleep 0.05; done; cat done; command rm -f up done
done
cmd /c "rmdir link"
"""
    out = run(exe, script, INNER=inner, BIN=str(exe.parent))
    check([line.strip() for line in out], ["cleaned", "cleaned"])


def test_msys_blocked_on_pipe(exe: Path) -> None:
    """`<(...)` や引数の FIFO の読み取りで止まった Git Bash 製も、TERM・HUP・INT で終わり、trap が動くこと。"""
    root = find_git()
    if not root:
        print("SKIP test_msys_blocked_on_pipe: Git for Windows が無い")
        return
    script = r"""
mkfifo p
for s c in INT 130 HUP 129 TERM 143; do
    for cmd in '$CAT <(sleep 5)' '$CAT p'; do
        eval "$cmd &"; sleep 0.7; t=$EPOCHREALTIME; kill -$s $!; wait $!
        print rc=$(( $? - c )) $(( EPOCHREALTIME - t < 3 ))
    done
done
$BASH_EXE -c 'trap "echo trap; exit 5" TERM; read x < $0' <(sleep 5) 2>/dev/null & sleep 0.7; kill $!; wait $!; print rc=$?
"""
    bin_dir = root / "usr/bin"
    out = run(
        exe,
        script,
        CAT=(bin_dir / "cat.exe").as_posix(),
        BASH_EXE=(bin_dir / "bash.exe").as_posix(),
    )
    check(out, ["rc=0 1"] * 6 + ["trap", "rc=5"])


def test_msys_forking(exe: Path) -> None:
    """Git Bash が子を次々に起動している最中の TERM でも、fork の失敗の警告が出ずに trap が動くこと。"""
    root = find_git()
    if not root:
        print("SKIP test_msys_forking: Git for Windows が無い")
        return
    script = r"""
for i in {1..30}; do
    $BASH_EXE -c 'PATH=/usr/bin; trap "echo T; exit 7" TERM; : > up; while :; do /usr/bin/true; done' > out 2>&1 &
    ready; sleep $(( 0.05 + i % 7 * 0.013 )); kill -TERM $!; wait $!; r=$?; rm up
    [[ $r == 7 && $(<out) == T ]] || { print bad rc=$r; cat out }
done
print done
"""
    bash = (root / "usr/bin/bash.exe").as_posix()
    check(run(exe, script, BASH_EXE=bash), ["done"])


def test_default_action(exe: Path) -> None:
    """ハンドラの無い相手は、送ったシグナルで終わったことになること。32 ビットの相手と cmd.exe も含む。"""
    script = """
for s c in INT 130 HUP 129 TERM 143 KILL 137; do
    for cmd in "$PING -n 60 127.0.0.1" "$PING32 -n 60 127.0.0.1" "cmd /c $PING -n 60 127.0.0.1"; do
        ${=cmd} >/dev/null & sleep 0.3; kill -$s $!; wait $!; r=$?
        (( r == c )) || print "$s: $cmd: $r"
    done
done
print done
"""
    ping, ping32 = (
        (SYSTEM / d / "ping.exe").as_posix() for d in ("System32", "SysWOW64")
    )
    check(run(exe, script, PING=ping, PING32=ping32), ["done"])


def test_stopped_program(exe: Path) -> None:
    """停止中の相手へのシグナルは、再開したときに届くこと。KILL はすぐに効くこと。"""
    script = """
$PY cleaner.py & ready; kill -STOP $!; sleep 0.2; kill -INT $!; sleep 0.5; kill -0 $! && print alive
kill -CONT $!; wait $!; print rc=$?; rm up
$PY cleaner.py & ready; kill -STOP $!; sleep 0.2; kill -KILL $!; wait $!; print rc=$?
"""
    out = [line for line in run(exe, script) if "suspended" not in line]
    check(out, ["alive", "cleaned", "rc=7", "rc=137"])


def test_background_stays_protected(exe: Path) -> None:
    """INT を届けた後も、端末の Ctrl-C を無視する印が残っていること。"""
    look = """
import ctypes as C, sys
k, n = C.WinDLL("kernel32"), C.WinDLL("ntdll")
k.OpenProcess.restype = C.c_void_p
h = C.c_void_p(k.OpenProcess(0x1010, 0, int(sys.argv[1])))
def read(at, size):
    out = C.create_string_buffer(size); assert k.ReadProcessMemory(h, C.c_void_p(at), out, C.c_size_t(size), None)
    return int.from_bytes(out.raw, "little")
info = (C.c_void_p * 6)(); n.NtQueryInformationProcess(h, 0, info, C.sizeof(info), None)
print("flags", read(read(info[1] + 0x20, 8) + 0x18, 4) & 1)
"""
    child = (
        "import os; print(os.getpid(), file=open('pid', 'w'), flush=True)\n" + HANDLER
    )
    script = """
print -r -- $LOOK > look.py; print -r -- $CHILD > child.py
$PY child.py 0 -1 & ready; $PY look.py $(<pid); repeat 3 kill -INT $!; $PY look.py $(<pid); kill -KILL $!
"""
    out = [
        line
        for line in run(exe, script, LOOK=look, CHILD=child)
        if line.startswith("flags")
    ]
    check(out, ["flags 1", "flags 1"])


def test_program_outside_session(exe: Path) -> None:
    """zsh が起動したものでないプログラムにも、PID を指定して届けられること。"""
    with work_dir() as work:
        process = subprocess.Popen(
            [sys.executable, "-c", CLEANER],
            cwd=work,
            stdout=subprocess.PIPE,
            creationflags=NO_WINDOW | subprocess.CREATE_NEW_PROCESS_GROUP,
        )
        try:
            script = (
                "repeat 400; do [[ -e up ]] && break; sleep 0.05; done; kill -INT $1"
            )
            subprocess.run(
                [str(exe), "-fc", script, "z", str(process.pid)],
                cwd=work,
                timeout=30,
                check=True,
                creationflags=NO_WINDOW,
            )
            out, _ = process.communicate(timeout=20)
        finally:
            process.kill()
    check((out.decode().split(), process.returncode), (["cleaned"], 7))


def test_survivor_outside_session(exe: Path) -> None:
    """kill した zsh がすぐに終わっても、ハンドラが戻って動き続ける相手を終わらせること。"""
    with work_dir() as work:
        process = subprocess.Popen(
            [sys.executable, "-c", HANDLER, "0", "-1"],
            cwd=work,
            stdout=subprocess.DEVNULL,
            creationflags=NO_WINDOW,
        )
        try:
            script = (
                "repeat 400; do [[ -e up ]] && break; sleep 0.05; done; kill -TERM $1"
            )
            subprocess.run(
                [str(exe), "-fc", script, "z", str(process.pid)],
                cwd=work,
                timeout=30,
                check=True,
                creationflags=NO_WINDOW,
            )
            check(process.wait(timeout=20), 0xC000013A)
        finally:
            process.kill()


def test_msys_traps(exe: Path) -> None:
    """Git Bash の trap が、起動役を挟んでも動くこと。trap が無ければ、そのシグナルで終わること。"""
    root = find_git()
    if not root:
        print("SKIP test_msys_traps: Git for Windows が無い")
        return
    script = r"""
body='PATH=/usr/bin; for s in INT HUP TERM; do trap "echo $s; exit 7" $s; done; : > up; while :; do sleep 0.1; done'
for s c in INT 130 HUP 129 TERM 143; do
    $GIT/usr/bin/bash.exe -c $body & ready; kill -$s $!; wait $!; print rc=$?; rm up
    $GIT/bin/bash.exe -c $body & ready; kill -$s $!; wait $!; sleep 0.5; rm up
    $GIT/usr/bin/sleep.exe 60 & sleep 0.5; kill -$s $!; wait $!; (( $? == c )) || print "$s: $?"
done
"""
    expected = []
    for name in ("INT", "HUP", "TERM"):
        expected += [name, "rc=7", name]
    check(run(exe, script, GIT=root.as_posix()), expected)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", nargs="?", type=Path, default=ROOT / "build/bin/zsh.exe")
    parser.add_argument("-k", default="", help="名前に含まれる文字列で絞り込む")
    args = parser.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        try:
            test(args.exe.resolve())
            print(f"PASS {name}")
        except (AssertionError, subprocess.SubprocessError, OSError) as e:
            failed += 1
            print(f"FAIL {name}: {e}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
