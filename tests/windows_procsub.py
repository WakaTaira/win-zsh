#!/usr/bin/env python3
"""プロセス置換のうち、Windows に固有の振る舞い (shim_fifo.c、shim_fd_arg.c) を検査する。

Linux と同じ台本で確かめられるものは tests/compat の io_procsubst* にある。

使い方:
    python tests/windows_procsub.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import ctypes
import os
import shlex
import subprocess
import sys
from pathlib import Path

import test_compat
from peer import identify, terminate_tree, work_dir

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
# どの台本の前にも置く。arrive はファイルに中身が書かれるのを、hold は release が作られるのを待つ。
# copying は、引数の写しができるまで待つ
PRELUDE = """
arrive() { repeat 500; do [[ -s $1 ]] && return; sleep 0.02; done; print "timed out: $1" }
hold() { repeat 200; do [[ -e release ]] && return; sleep 0.1; done }
copying() { repeat 500; do sleep 0.02; copy=(temp/zfd*(N)); (( $#copy )) && return; done; print "no copy" }
"""
# プロセス置換の名前を受け取り、いろいろな開き方をするプログラム
OPENER = """
import os, sys, time
from pathlib import Path
how, name = sys.argv[1:3]
if how == "stat":
    for count in range(100):
        os.stat(name)
        if count % 20 == 19: time.sleep(0.05)
    print(open(name).read(), end="")
elif how == "pathlib":
    path = Path(name)
    path.exists(), path.is_dir(), path.is_file()
    print(path.read_text(), end="")
elif how == "late":
    os.path.exists(name)
    time.sleep(0.3)
    with open(name, "w") as file: file.write("late\\n")
elif how == "empty":
    open(name, "w").close()
elif how == "three":
    print(open(name, "rb", 0).read(3).decode())
"""


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def run(exe: Path, script: str) -> list[str]:
    """空のフォルダで台本を動かし、出力の行を返す。引数の写しが残っていないことも確かめる。"""
    with work_dir() as work:
        temp = Path(work, "temp")
        temp.mkdir()
        done = subprocess.run(
            [str(exe), "-fc", PRELUDE + script],
            cwd=work,
            env=os.environ
            | {
                "PATH": f"{test_compat.find_msys_bin()};{os.environ['PATH']}",
                "TEMP": str(temp),
                "TMP": str(temp),
                "OPEN": f"{shlex.quote(Path(sys.executable).as_posix())} -c {shlex.quote(OPENER)}",
            },
            stdin=subprocess.DEVNULL,
            capture_output=True,
            timeout=60,
            creationflags=NO_WINDOW,
        )
        check([p.name for p in temp.iterdir()], [])
    return done.stdout.decode("utf-8", "replace").splitlines()


def test_tac(exe: Path) -> None:
    """末尾から読む tac に、少しずつ書かれる入力をパイプの名前で渡しても、全部の行が逆順に出ること。"""
    script = """
slowly() { print -l {1..10000}; sleep 0.2; print -l {10001..20000} }
slowly > lines; command tac < lines > want
command tac <(slowly) | cmp - want; print $pipestatus
slowly | command tac /dev/stdin | cmp - want; print $pipestatus
mkfifo p; slowly > p & command tac p | cmp - want; print $pipestatus
command tac -s , <(print -n a,b,) /dev/fd/3 3< <(print -n c,d,); print
command tac nosuch 2>/dev/null; print $?
"""
    check(run(exe, script), ["0 0", "0 0 0", "0 0", "b,a,d,c,", "1"])


def test_killed_while_copying(exe: Path) -> None:
    """引数の写しを作る途中で止められても、一時ファイルが残らないこと。"""
    script = """
command tac <(print a; hold) & copying; kill $!; wait $!; print $?; : > release
"""
    check(run(exe, script), ["143"])


def test_hangup_while_copying(exe: Path) -> None:
    """引数の写しを作る途中でも、起動したプログラムと同じように SIGHUP で止まり、無視する設定なら止まらないこと。"""
    script = """
SECONDS=0; command tac <(hold) & copying; kill -HUP $!; wait $!; print $?; (( SECONDS < 15 )); print $?; : > release
(trap '' HUP; command tac <(print a; sleep 0.5; print b)) & copying; kill -HUP $!; wait $!; print $?
"""
    check(run(exe, script), ["129", "0", "b", "a", "0"])


def test_git_diff_no_index(exe: Path) -> None:
    """git diff --no-index が、プロセス置換の中身を比べること。違いを見落として 0 を返さないこと。"""
    script = """
compare() { git diff --no-index --no-color "$@" | grep '^[-+][a-z]'; print $pipestatus[1] }
print b > file
compare <(print a) <(print b); compare <(print b) <(print b)
compare file <(print b); print a | compare /dev/stdin file
"""
    check(run(exe, script), ["-a", "+b", "1", "0", "0", "-a", "+b", "1"])


def test_bash_startup_file(exe: Path) -> None:
    """bash の --rcfile と --init-file に渡したプロセス置換が、読み飛ばされずに実行されること。"""
    script = """
for option in --rcfile --init-file; do
  bash $option <(print 'value=ok') -i -c 'echo $value' 2>/dev/null
done
"""
    check(run(exe, script), ["ok", "ok"])


def test_repeated_probes(exe: Path) -> None:
    """名前を何度確かめた後でも、開いて読めること。os.stat は 1 回で 3 回接続するため、待ち受けの数 (64) を大きく超える。"""
    script = """
eval "$OPEN stat <(print a)"; eval "$OPEN pathlib <(print b)"
twice() { command ls $1 $1 >/dev/null; cat $1 }; twice <(print c)
"""
    check(run(exe, script), ["a", "b", "c"])


def test_slow_writer(exe: Path) -> None:
    """名前を確かめてから間を置いて書いても届くこと。何も書かずに閉じれば、読む側に終わりが伝わること。"""
    script = """
eval "$OPEN late >(cat > out)"; arrive out; cat out
eval "$OPEN empty >(cat; print end > done)"; arrive done; cat done
"""
    check(run(exe, script), ["late", "end"])


def test_three_byte_read(exe: Path) -> None:
    """ネイティブ製のプログラムが、最初に 3 バイトだけ読めること。"""
    script = """
eval "$OPEN three <(print abcdef)"; print ghijkl | eval "$OPEN three /dev/stdin"
"""
    check(run(exe, script), ["abc", "ghi"])


def test_unopened_with_other_job(exe: Path) -> None:
    """誰も開かない置換が、無関係なジョブの終わりを待たずに片付くこと。"""
    script = """
sleep 40 & job=$!
SECONDS=0; true >(cat); true <(print a); : >(cat) <(print b); (( SECONDS < 20 )); print $?
kill $job
"""
    check(run(exe, script), ["0"])


def test_starved_cpu(exe: Path) -> None:
    """CPU が足りず、スレッドがなかなか動けないときも、固まらずに最後まで進むこと。"""
    script = """
both() { local x y; read -r x < $1; read -r y < $2; [[ $x$y == 12 ]] || print "bad $x$y" }
rounds() { repeat 30 both <(print 1) <(print 2) }
read -r go; repeat 16; do rounds & done; wait; print done
"""
    with subprocess.Popen(
        [str(exe), "-fc", script],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        creationflags=NO_WINDOW,
    ) as shell:
        # 子にも引き継がれる。2 個の CPU を奪い合わせる (1 個では、以前の停止は再現しない)
        handle = ctypes.c_void_p(int(shell._handle))
        check(
            ctypes.windll.kernel32.SetProcessAffinityMask(handle, ctypes.c_size_t(3)), 1
        )
        try:
            out, _ = shell.communicate(b"go\n", timeout=120)
        except subprocess.TimeoutExpired:
            terminate_tree(identify(shell.pid))
            raise
    check(out.decode().split(), ["done"])


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    exe, failed = Path(args.exe).resolve(), 0
    for name, test in list(globals().items()):
        if not callable(test) or not name.startswith("test_") or args.k not in name:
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
