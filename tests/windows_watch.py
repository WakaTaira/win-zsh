#!/usr/bin/env python3
"""フォルダの変更監視 (zsh/win/watch の zfswatch) を検査する。

使い方:
    python tests/windows_watch.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

from peer import Process, alive, descendants, identify, until, work_dir
from windows_broker import brokers

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
PRELUDE = """
zmodload zsh/win/watch zsh/zselect
show() { local k p o; for k p o in "${reply[@]}"; do print -rn -- "$k|$p|$o "; done; print }
"""


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def start(exe: Path, work: str, script: str) -> subprocess.Popen:
    Path(work, "t.zsh").write_text(PRELUDE + script, "utf-8", newline="\n")
    return subprocess.Popen(
        [str(exe), "-f", "t.zsh"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        cwd=work,
        creationflags=NO_WINDOW,
    )


def run(exe: Path, script: str) -> list[str]:
    """空のフォルダ w のある場所で script を実行し、出力を行ごとに返す。"""
    with work_dir() as work:
        Path(work, "w").mkdir()
        process = start(exe, work, script)
        try:
            out, _ = process.communicate(timeout=40)
        finally:
            process.kill()
    return [line.rstrip() for line in out.decode("utf-8", "replace").splitlines()]


def watchers(process: subprocess.Popen) -> list[Process]:
    """zsh が始めた監視のプロセス。同じ zsh.exe で動く子孫のうち、Broker 以外が当たる。"""
    root = identify(process.pid)
    until(lambda: brokers(root), "Broker が居ない")
    others = [root, *brokers(root)]
    return [p for p in descendants(root) if p.image == root.image and p not in others]


def test_events(exe: Path) -> None:
    """作成・変更・改名・削除と、日本語の名前を受け取れること。開始直後の変更も失わないこと。

    遅い環境でも 1 回にまとまるよう、静かになるのを待つ時間 (-w) を長くする。test_filters も同じ。
    """
    script = """
zfswatch -w 1 -r -v fd w; print $? $(( fd >= 10 )); mkdir w/s; print x > 'w/s/日本 語'; zfswatch -u $fd; print $?; show
print y >> 'w/s/日本 語'; zfswatch -u $fd; show
mv 'w/s/日本 語' w/b; zfswatch -u $fd; show
mv w/b .; zfswatch -u $fd; show
"""
    out = run(exe, script)
    check(out[:2], ["0 1", "0"])
    check(out[2], "create|w/s| create|w/s/日本 語|")
    check(out[3], "modify|w/s/日本 語|")
    assert out[4] in (
        "rename|w/b|w/s/日本 語",
        "delete|w/s/日本 語| create|w/b|",
    ), out[4]
    check(out[5], "delete|w/b|")


def test_recreated_after_rename(exe: Path) -> None:
    """ログの切り替えのように、改名した直後に同じ名前で作り直したものを失わないこと。"""
    script = """
zfswatch -v fd w; print 1 > w/log; mv w/log w/log.1; print 2 > w/log
while zfswatch -u $fd -t 1; do print -r -- "$reply"; done
"""
    out = " ".join(run(exe, script))
    check(out.count("create w/log"), 2)
    assert "w/log.1" in out, out
    script = """
zfswatch -r -v fd w; mkdir w/d; print 1 > w/d/f; mv w/d w/e; mkdir w/d; print 2 > w/d/f
while zfswatch -u $fd -t 1; do print -r -- "$reply"; done
"""
    check(" ".join(run(exe, script)).count("create w/d/f"), 2)


def test_replaced_folder(exe: Path) -> None:
    """フォルダごと入れ替わったとき、同じ名前の別のファイルの変更が失われないこと。"""
    out = run(
        exe,
        """
zfswatch -r -v fd w; mkdir w/d; print 1 > w/d/f; mv w/d old; mkdir w/d; print 2 > w/d/f
while zfswatch -u $fd -t 1; do print -r -- "$reply"; done; zfswatch -c $fd
mkdir w/e; print 1 > w/e/f; zfswatch -r -v fd w
rm -r w/e; mv w/d w/e; rm w/e/f
while zfswatch -u $fd -t 1; do print -r -- "$reply"; done
""",
    )
    check(out[0].split()[-2:], ["create", "w/d/f"])
    check(out[1].split()[-2:], ["delete", "w/e/f"])


def test_special_names(exe: Path) -> None:
    """Windows で使えない文字を含む名前を、元の名前で受け取れること。"""
    # PATH にある mkdir は、Windows 製だとこの名前のフォルダを作れない
    script = """
zmodload -F zsh/files b:zf_mkdir
zf_mkdir w/dir:1; zfswatch -w 1 -r -v fd w w/dir:1; print x > 'w/a?b:c'; print y > 'w/dir:1/e*'; zfswatch -u $fd
print -rl -- ${(ou)${(M)reply:#w/*}}
"""
    check(run(exe, script), ["w/a?b:c", "w/dir:1/e*"])


def test_filters(exe: Path) -> None:
    """再帰しない指定・名前・種別の絞り込みが効くこと。"""
    script = """
mkdir w/s w/.git
zfswatch -w 1 -v fd w; : > w/s/deep; : > w/top; zfswatch -u $fd; show; zfswatch -c $fd
zfswatch -w 1 -r -p '*.(c|h)' -i '(.git|*.gen.c)' -v fd w
: > w/s/a.c; : > w/a.gen.c; : > w/.git/b.c; : > w/c.o; : > w/d.h; zfswatch -u $fd; show; zfswatch -c $fd
zfswatch -w 1 -r -p 'w/s/*' -v fd .; : > w/e; : > w/s/f; zfswatch -u $fd; show; zfswatch -c $fd
zfswatch -w 1 -e modify -v fd w; : > w/g; print x > w/top; zfswatch -u $fd; show
"""
    check(
        run(exe, script),
        [
            "create|w/top|",
            "create|w/s/a.c| create|w/d.h|",
            "create|./w/s/f|",
            "modify|w/top|",
        ],
    )


def test_settle_merges_burst(exe: Path) -> None:
    """連続した変更は 1 回にまとまり、-w 0 では待たずに届くこと。"""
    script = """
zfswatch -w 0.5 -v fd w; n=0
( for i in 1 2 3 4; do print $i > w/a; zselect -t 10; done ) &
while zfswatch -u $fd -t 1.5; do (( n++ )); show; done; print n=$n; zfswatch -c $fd
zfswatch -w 0 -v fd w; print x > w/b; zfswatch -u $fd -t 5; print $?
"""
    check(run(exe, script), ["create|w/a|", "n=1", "0"])


def write_slowly(path: Path, seconds: float) -> float:
    """path を開いたまま少しずつ書き、書き込みの間隔が最も長く空いた時間を返す。"""
    end, last, longest = time.monotonic() + seconds, time.monotonic(), 0.0
    with path.open("wb", buffering=0) as f:
        while last < end:
            time.sleep(0.2)
            f.write(b"x" * 1000)
            longest = max(longest, time.monotonic() - last)
            last = time.monotonic()
        f.write(b"end")
    return longest


def test_waits_for_slow_writer(exe: Path) -> None:
    """開いたまま書き続けられるファイルを、書き終わる前に伝えないこと。"""
    script = """
zfswatch -w 2 -v fd w; print ready; zfswatch -u $fd -t 30; show; [[ $(<w/a) == *end ]]; print $?
"""
    for _ in range(3):
        with work_dir() as work:
            Path(work, "w").mkdir()
            process = start(exe, work, script)
            try:
                check(process.stdout.readline().strip(), b"ready")
                longest = write_slowly(Path(work, "w", "a"), 5)
                out, _ = process.communicate(timeout=40)
            finally:
                process.kill()
        # 混んでいて書き込みが途切れたときは、途中で伝わるのが正しいため、やり直す
        if longest < 1.5:
            check([line.strip() for line in out.splitlines()], [b"create|w/a|", b"0"])
            return
    print("SKIP test_waits_for_slow_writer: 混んでいて、間を空けずに書けない")


def test_network_folder(exe: Path) -> None:
    """ネットワーク上のフォルダも監視できること。変更が無いうちに監視が終わらないこと。"""
    script = """
for args in "$SHARE/w" "-r $SHARE/w" .; do
  cd $SHARE/w; zfswatch -v fd $=args; zfswatch -u $fd -t 0.5; print -n "$? "
  : > new; zfswatch -u $fd -t 20; print "$? $reply[1] ${reply[2]:t}"; zfswatch -c $fd; rm new
done
"""
    with work_dir() as work:
        here = Path(work).as_posix()
        os.environ["SHARE"] = share = f"//localhost/{here[0]}${here[2:]}"
        if not os.access(share, os.W_OK):
            print("SKIP test_network_folder: 管理用の共有を使えない")
            return
        Path(work, "w").mkdir()
        process = start(exe, work, script)
        try:
            out, _ = process.communicate(timeout=60)
        finally:
            process.kill()
    check(out.decode().split("\n")[:-1], ["1 0 create new"] * 3)


def test_overflow_is_reported(exe: Path) -> None:
    """個別に伝えられないほど多い変更は、黙って捨てずに overflow と伝えること。"""
    script = "zfswatch -w 3 -v fd w; for i in {1..4500}; do : > w/$i; done; zfswatch -u $fd; print ${reply[1,2]}"
    check(run(exe, script), ["overflow w"])


def test_fd_waits(exe: Path) -> None:
    """zselect・read・時間切れ・サブシェルで待てること。"""
    script = """
zfswatch -v fd w; zfswatch -t 0.2 -u $fd; print $?
( zselect -t 30; : > w/a ) & zselect -t 1000 -r $fd; print -r -- $reply[1] $(( reply[2] == fd )); zfswatch -u $fd; show
: > w/b; ( zfswatch -u $fd; show ); : > w/c; print -r -- "$(zfswatch -u $fd; show)"
: > w/d; : | { zfswatch -u $fd; show }
: > w/e; for i in 1 2 3; do IFS= read -r -d '' -u $fd v; print -rn "<$v>"; done; print
"""
    check(
        run(exe, script),
        [
            "1",
            "-r 1",
            "create|w/a|",
            "create|w/b|",
            "create|w/c|",
            "create|w/d|",
            "<create><w/e><>",
        ],
    )


def test_started_in_clone(exe: Path) -> None:
    """サブシェルとパイプの中からも監視を始められること。"""
    script = """
( zfswatch -v fd w; : > w/a; zfswatch -u $fd; show )
: | { zfswatch -v fd w; : > w/b; zfswatch -u $fd; show }
"""
    check(run(exe, script), ["create|w/a|", "create|w/b|"])


def test_run_on_change(exe: Path) -> None:
    """-x が変更のたびにコマンドを実行し、exit と return に従うこと。"""
    script = """
f() { zfswatch -a ev -x 'print -r run $ev; [[ $ev[2] == w/end ]] && return 7' w }
( zselect -t 30; : > w/a; zselect -t 50; : > w/end ) & f; print $?
( zselect -t 30; : > w/z ) & zfswatch -x 'exit 5' w; print unreachable
"""
    check(run(exe, script), ["run create w/a", "run create w/end", "7"])


def test_usage_errors(exe: Path) -> None:
    script = """
for args in "nodir" "t.zsh" "-e foo w" "-t 1 w" "-p a -p b w" "-w x w" "" "-u 1" "-u 99" "-c 0" "-v 1x w"; do
  zfswatch $=args 2>/dev/null; print -n "$? "
done; print
zfswatch -v fd w; exec {fd}<&-; zfswatch -u $fd 2>/dev/null; print $?
"""
    check(run(exe, script), [" ".join(["2"] * 11), "2"])


def test_external_program_does_not_hold(exe: Path) -> None:
    """監視 FD を外部プログラムへ渡さず、閉じれば監視プロセスも終わること。"""
    script = 'zfswatch -v fd w; print ready; read x; "$PY" -c "import time;time.sleep(4)" & zfswatch -c $fd; print closed; read x\n'
    os.environ["PY"] = Path(sys.executable).as_posix()
    with work_dir() as work:
        Path(work, "w").mkdir()
        process = start(exe, work, script)
        try:
            check(process.stdout.readline().strip(), b"ready")
            [watcher] = watchers(process)
            process.stdin.write(b"go\n")
            process.stdin.flush()
            check(process.stdout.readline().strip(), b"closed")
            until(lambda: not alive(watcher), "監視プロセスが残る", 3)
        finally:
            process.kill()
            process.wait()
        time.sleep(4)


def test_watcher_ends_with_shell(exe: Path) -> None:
    """zsh が正常終了しても強制終了されても、監視プロセスが残らないこと。"""
    for kill in (False, True):
        with work_dir() as work:
            Path(work, "w").mkdir()
            process = start(exe, work, "zfswatch -v fd w; print ready; read x\n")
            try:
                check(process.stdout.readline().strip(), b"ready")
                [watcher] = watchers(process)
                if kill:
                    process.kill()
                else:
                    process.stdin.close()
                process.wait(10)
                until(lambda: not alive(watcher), "監視プロセスが残る", 3)
            finally:
                process.kill()


def test_lost_watcher(exe: Path) -> None:
    """監視プロセスが消えたとき、待ち続けずに終わりを伝えること。"""
    script = (
        "( exit 3 ); zfswatch -v fd w; print ready; read x; zfswatch -u $fd; print $?\n"
    )
    find = (
        "(Get-CimInstance Win32_Process -Filter \"Name='zsh.exe' and ParentProcessId=%d\" | "
        "Where-Object CommandLine -notlike '*--winzsh-broker*').ProcessId"
    )
    with work_dir() as work:
        Path(work, "w").mkdir()
        process = start(exe, work, script)
        try:
            check(process.stdout.readline().strip(), b"ready")
            command = ["powershell", "-NoProfile", "-Command", find % process.pid]
            found = subprocess.run(
                command, capture_output=True, text=True, creationflags=NO_WINDOW
            )
            for pid in found.stdout.split():
                os.kill(int(pid), 9)
            out, _ = process.communicate(b"go\n", timeout=10)
        finally:
            process.kill()
    check(out.split(), [b"2"])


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
        except (AssertionError, ValueError, OSError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {name}: {err}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
