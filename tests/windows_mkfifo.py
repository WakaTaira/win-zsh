#!/usr/bin/env python3
"""mkfifo で作る FIFO のうち、Windows に固有の振る舞い (shim_mkfifo.c) を検査する。

Linux と同じになるべき振る舞いは tests/compat の io_mkfifo* で確かめる。

使い方:
    python tests/windows_mkfifo.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import contextlib
import os
import shutil
import subprocess
import sys
import time
from collections.abc import Iterator
from pathlib import Path

from peer import (
    Peer,
    Process,
    cpu_seconds,
    identify,
    suspended,
    terminate,
    until,
    work_dir,
)
from windows_broker import brokers, kill_broker
from windows_pipes import PIPES, K32, create_pipe

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def start(exe: Path, work: str, script: str) -> subprocess.Popen:
    return subprocess.Popen(
        [str(exe), "-fc", script],
        cwd=work,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        creationflags=NO_WINDOW,
    )


def output(process: subprocess.Popen, timeout: float = 30) -> list[str]:
    try:
        out, _ = process.communicate(timeout=timeout)
    finally:
        process.kill()
    return out.decode("utf-8", "replace").splitlines()


def run(exe: Path, script: str) -> list[str]:
    with work_dir() as work:
        return output(start(exe, work, script))


def test_between_sessions(exe: Path) -> None:
    """別々に起動した zsh の間で受け渡せること。どちらが先に開いても、読み手に終わりが伝わること。"""
    with work_dir() as work:
        check(output(start(exe, work, "mkfifo p")), [])
        for reader_first in (True, False):
            scripts = ["cat p; print end", "{ print a; print b } > p; print wrote"]
            order = scripts if reader_first else scripts[::-1]
            first = start(exe, work, order[0])
            time.sleep(0.5)
            second = start(exe, work, order[1])
            got = sorted([output(first), output(second)])
            check(got, [["a", "b", "end"], ["wrote"]])


def test_host_leaves(exe: Path) -> None:
    """最初に開いた zsh が終わっても、待っていた者は開けること。開き終えた者は使い続けられること。"""
    with work_dir() as work:
        host = start(exe, work, "mkfifo p; exec 3<>p; print up > ready; sleep 1.5")
        while not Path(work, "ready").exists():
            time.sleep(0.02)
        user = start(
            exe, work, "exec 4<>p; sleep 2.5; print -u4 kept; read -u4 x; print $x"
        )
        output(host)
        check(output(user), ["kept"])

        host = start(exe, work, "( : < p ) & sleep 1; kill $!")
        time.sleep(0.4)
        writer = start(exe, work, "sleep 0.8; print late > p; print wrote")
        reader = start(exe, work, "sleep 1.5; read x < p; print $x")
        output(host)
        check([output(writer), output(reader)], [["wrote"], ["late"]])


def test_host_exits_while_in_use(exe: Path) -> None:
    """最初に開いた zsh が終わった後も、開いたままの別の zsh へ、新しい書き手がつながること。"""
    with work_dir() as work:
        host = start(exe, work, "mkfifo p; print one > p; print out")
        while not Path(work, "p").exists():
            time.sleep(0.02)
        server = start(
            exe, work, "exec 3<>p; read -r -u3 a; read -r -t 10 -u3 b; print $a $b"
        )
        check(output(host, 5), ["out"])
        time.sleep(0.3)
        check(output(start(exe, work, "print two > p; print sent"), 10), ["sent"])
        check(output(server), ["one two"])


@contextlib.contextmanager
def doomed_host(exe: Path, work: str) -> Iterator[Process]:
    """FIFO の p を作って 1 行目を書く、世話役のセッション。強制終了すれば、Broker も一緒に消える。"""
    host = subprocess.Popen(
        [str(exe), "--headless", "-fc", "mkfifo p; print first > p; sleep 60"],
        cwd=work,
        stdin=subprocess.DEVNULL,
        creationflags=NO_WINDOW,
    )
    root = identify(host.pid)
    try:
        until(lambda: Path(work, "p").exists(), "FIFO ができない")
        yield root
    finally:
        terminate(root)
        host.wait()


def test_host_is_killed(exe: Path) -> None:
    """最初に開いた zsh が強制終了されても、両用で開いたままの zsh へ、新しい書き手がつながること。"""
    with work_dir() as work:
        with doomed_host(exe, work):
            script = """
exec 3<>p; read -u3 a; print $a > ready; read -t 20 -u3 b; print $a $b
exec 3>&-; print last > p & read c < p; print $c
"""
            server = start(exe, work, script)
            until(lambda: Path(work, "ready").exists(), "1 行目が届かない")
            time.sleep(0.2)
        time.sleep(0.2)
        writer = start(exe, work, "print second > p; print sent")
        check(
            [output(writer, 10), output(server)], [["sent"], ["first second", "last"]]
        )


def host_pipes(fifo: Path) -> list[str]:
    """FIFO の世話役が待ち受けているパイプの名前。末尾はファイル番号である。"""
    number = f"-{fifo.stat().st_ino:032x}"
    names = os.listdir(PIPES)
    return [n for n in names if n.startswith("winzsh-mkfifo-") and n.endswith(number)]


def replace_host(host: Process, fifo: Path) -> int:
    """世話役を強制終了し、誰もつなげないパイプを同じ名前で作る。"""
    [name] = host_pipes(fifo)
    terminate(host)
    until(lambda: not host_pipes(fifo), "世話役が消えない")
    return create_pipe(name, "D:(D;;GA;;;WD)")


def test_name_is_taken(exe: Path) -> None:
    """世話役の消えた FIFO の名前を他人のパイプが占めても、CPU を使い続けないこと。空けば引き継ぐこと。"""
    with work_dir() as work, doomed_host(exe, work) as host:
        script = "exec 3<>p; read -u3 a; print $a > ready; read -t 60 -u3 b; print $b"
        server = start(exe, work, script)
        until(lambda: Path(work, "ready").exists(), "1 行目が届かない")
        fifo, session = Path(work, "p"), identify(server.pid)
        until(lambda: brokers(session), "Broker が居ない")
        [broker] = brokers(session)
        # 名前を占める前に引き継がれないよう、その間だけ見張りを止める
        with suspended(broker):
            pipe = replace_host(host, fifo)
        try:
            used = cpu_seconds(broker)
            time.sleep(2)
            used = cpu_seconds(broker) - used
        finally:
            K32.CloseHandle(pipe)
        until(lambda: host_pipes(fifo), "引き継がれない")
        check(output(start(exe, work, "print second > p; print sent"), 10), ["sent"])
        check(output(server), ["second"])
        if used > 0.5:
            raise AssertionError(f"Broker が 2 秒間に CPU を {used:.2f} 秒使った")


def test_own_broker_is_lost(exe: Path) -> None:
    """自分の Broker が落ちても、両用で開いた FD へ、自分の子と別の zsh の両方からつながること。"""
    script = """
cd ${LOG:h}; mkfifo p; exec 3<>p; print ready
until [[ -e go ]]; do sleep 0.02; done
( print child > p ) & read -t 10 -u3 x; print got $x; wait
read -t 10 -u3 x; print got $x; exec 3>&-; print end
"""
    with Peer(exe, script) as peer:
        peer.wait_line("ready")
        kill_broker(peer.process)
        work = peer.log.parent
        Path(work, "go").touch()
        check(peer.wait_line("got "), "child")
        check(output(start(exe, str(work), "print other > p; print sent")), ["sent"])
        peer.wait_line("end")
        check([s for s in peer.lines() if "got" in s], ["got child", "got other"])


def test_next_reader(exe: Path) -> None:
    """書き手が開いたままなら、入れ替わった読み手が続きを読めること。読み残しも残っていること。"""
    script = """
mkfifo p
{ exec 3>p; print 1 >&3; print 2 >&3; sleep 1; print 3 >&3; sleep 0.5 } & 
read a < p; sleep 0.3; read b < p; read c < p; print $a $b $c; wait $!; print rc=$?
"""
    check(run(exe, script), ["1 2 3", "rc=0"])


def test_both_ways_to_program(exe: Path) -> None:
    """`cmd <>p` では、書き手が来る前に終わらず、書き手が入れ替わっても読み続けること。"""
    script = """
mkfifo p; cat <>p & sleep 0.6; print a > p; sleep 0.2; print b > p; sleep 0.3
kill -0 $! && print alive; kill $!; wait $!; print rc=$?
"""
    check(run(exe, script), ["a", "b", "alive", "rc=143"])


def test_nobody_stays(exe: Path) -> None:
    """使い終えたら、zsh と一緒に Broker も終わること。書き込みで開けずに失敗した後も同じであること。"""
    fail = "zmodload zsh/system; sysopen -w -o nonblock -u n p 2>/dev/null"
    for body in (fail, "print a > p & read x < p; wait", "exec 3<>p"):
        with work_dir() as work:
            script = f"mkfifo p; {body}; print $$; read -r _ < /dev/null"
            pid = output(start(exe, work, script))[-1]
            names = f"winzsh-broker-{pid}-"
            for _ in range(100):
                left = [n for n in os.listdir(r"\\.\pipe\\") if n.startswith(names)]
                if not left:
                    break
                time.sleep(0.05)
            check(left, [])


def test_child_shell(exe: Path) -> None:
    """両用で開いた FD 3 以降を、別に起動した zsh も読み書きできること。閉じれば終わりが伝わること。"""
    script = """
mkfifo p; exec 3<>p; exec 7<>p
$ZSH_EXE -fc 'print -u3 a; print -u7 b; $0 -fc "read -u7 x; print \\$x; print -u3 c"' $ZSH_EXE
read -u3 x; read -u7 y; print $x $y; $ZSH_EXE -fc '{ print open >&2044 } 2>/dev/null || print unused'
exec 3>&- 7>&-; print last > p & cat p; wait
"""
    check(
        run(exe, f"ZSH_EXE={exe.as_posix()}\n{script}"),
        ["a", "b c", "unused", "last"],
    )


def test_symlink(exe: Path) -> None:
    """FIFO を指すシンボリックリンクも FIFO として開け、目印の中身を壊さないこと。"""
    with work_dir() as work:
        try:
            Path(work, "l").symlink_to("p")
        except OSError:
            print("SKIP test_symlink: シンボリックリンクを作る権限が無い")
            return
        script = """
mkfifo p; [[ -p l ]] && print pipe
for w in 'print a > l' 'print b >> l'; do eval $w & cat l; wait; done
print c > p & read x < l; print $x; wait; [[ -p p ]] && print still
"""
        check(output(start(exe, work, script)), ["pipe", "a", "b", "c", "still"])


def test_errors(exe: Path) -> None:
    """同じ名前のファイルやフォルダがあれば、「既にある」と報告すること。"""
    script = "mkdir d; : > f; mkfifo p; for n in d f p; do mkfifo $n 2>&1; done"
    out = run(exe, script)
    check(
        [line.endswith("file exists") for line in out] + [len(out)],
        [True, True, True, 3],
    )


def test_nonblocking_open(exe: Path) -> None:
    """読み手のいない FIFO を O_NONBLOCK で書くと失敗し、読む側はすぐに開けること。"""
    script = """
zmodload zsh/system; mkfifo p
sysopen -w -o nonblock -u n p 2>/dev/null; print $?
sysopen -r -o nonblock -u n p; print $?
sysopen -w -o nonblock -u m p; print $?; print -u$m x; read -u$n x; print $x
"""
    check(run(exe, script), ["2", "0", "0", "x"])


def test_redirections(exe: Path) -> None:
    """`>>`・noclobber・外部プログラムの標準入出力・別の zsh から開けて、目印の中身が壊れないこと。"""
    script = """
mkfifo p; setopt noclobber
for w in 'print one >> p' 'print two > p' 'cmd /c "echo three" > p' "$ZSH_EXE -fc 'print four > p'"; do
    eval $w & read -r x < p; print -r -- ${x%$'\\r'}; wait
done
print five > p & cmd /c "findstr five" < p | tr -d '\\r'; wait
exec 5<>p; cmd /c "echo six" >&5; read -r -u5 x; print -r -- ${x%$'\\r'}; exec 5>&-
[[ -p p ]] && print still
"""
    out = run(exe, f"ZSH_EXE={exe.as_posix()}\n{script}")
    check(out, ["one", "two", "three", "four", "five", "six", "still"])


def test_arguments(exe: Path) -> None:
    """読むだけのプログラムへ引数で渡せること。ファイルを扱うプログラムには、FIFO そのものが渡ること。"""
    script = """
mkfifo p q; print b > p & print a > q & sort p q; wait
seq 3 > p & sed -n 1,2p ./p; wait
print x | tee p >/dev/null & cat < p; wait
ls -1; mv p r; [[ -p r ]] && print renamed
"""
    check(run(exe, script), ["a", "b", "1", "2", "x", "p", "q", "renamed"])


def test_argument_positions(exe: Path) -> None:
    """検索語や sed の式が FIFO と同じ名前でも開かないこと。`--` の後ろの名前は開くこと。"""
    script = """
mkfifo p log ./-x; print 'log p' > f
grep log f; grep -e p f; grep -c -- p f; sed -n p f; sed -e p f | wc -l | tr -d ' '
print pat > ./-x & cat -- -x; wait
print log > p & grep -f p f; wait
print 'p here' > p & grep p p; wait
"""
    expected = ["log p", "log p", "1", "log p", "2", "pat", "log p", "p here"]
    check(run(exe, script), expected)


def test_ordered_arguments(exe: Path) -> None:
    """2 つの FIFO を順に書く書き手がいても、相手が順に読めば終わること。"""
    script = """
mkfifo r s
{ repeat 2000; do print -r -- ${(l:99::0:)}; done > r; print done > s } & cat r s | wc -c | tr -d ' '; wait
"""
    check(run(exe, script), ["200005"])


def test_other_programs(exe: Path) -> None:
    """ほかのプログラムが目印を開いても止まらず、説明を読めること。git add も失敗しないこと。"""
    # git が作る読み取り専用のファイルは、作業フォルダを消す前に書き込めるようにする
    script = "mkfifo p; cmd /c 'type p' | head -n 1; git init -q . && git -c core.fsmonitor=false add . 2>/dev/null && git ls-files; print rc=$?; chmod -R +w .git"
    if not shutil.which("git"):
        print("SKIP test_other_programs: git が無い")
        return
    check(run(exe, script), ["!<winzsh-fifo>", "p", "rc=0"])


def test_repeated_use(exe: Path) -> None:
    """開いて閉じるのを繰り返しても、取りこぼしや止まりが無いこと。複数の書き手の行が混ざらないこと。"""
    script = """
mkfifo p
for i in {1..60}; do print $i > p & read x < p; [[ $x == $i ]] || print "bad $i $x"; wait; done
exec 3<>p
for w in {1..8}; do { for n in {1..200}; do print "$w-$n-end"; done } > p & done
repeat 1600; do read -r -u3 l; [[ $l == [1-8]-<1-200>-end ]] || print "torn $l"; (( c++ )); done
print $c; wait
"""
    check(run(exe, script), ["1600"])


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    exe, failed = Path(args.exe).resolve(), 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        try:
            test(exe)
            print(f"PASS {name}", flush=True)
        except (AssertionError, OSError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {name}: {err}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
