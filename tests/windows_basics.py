#!/usr/bin/env python3
"""デバイス・ネットワーク上のパス・シバン・FD の引き継ぎなど、README に書いた基本の機能を検査する。

どれも、過去に直した不具合が戻っていないことを短い台本で確かめる。

使い方:
    python tests/windows_basics.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

from peer import work_dir

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def run(exe: Path, script: str, **env: str) -> subprocess.CompletedProcess:
    """空のフォルダで script を実行する。台本の中の zsh と python は、検査に使っているものになる。"""
    paths = [str(exe.parent), str(Path(sys.executable).parent), os.environ["PATH"]]
    with work_dir() as work:
        Path(work, "t.zsh").write_text(script, "utf-8", newline="\n")
        return subprocess.run(
            [str(exe), "-f", "t.zsh"],
            cwd=work,
            env=os.environ | {"PATH": os.pathsep.join(paths)} | env,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
            creationflags=NO_WINDOW,
        )


def test_devices(exe: Path) -> None:
    """/dev/zero などが、zsh の中と、外部プログラムの標準入力で使えること。"""
    script = r"""
zmodload zsh/system
for d in zero full random urandom; do [[ -c /dev/$d ]] || print "$d が無い"; done
sysread -s 4 x < /dev/zero; [[ $x == $'\0\0\0\0' ]]; print zero $?
for d in random urandom; do
  sysread -s 8 x < /dev/$d; sysread -s 8 y < /dev/$d; [[ $x != $y ]]; print $d $?
done
print x > /dev/zero; print write-zero $?
print x > /dev/full; print write-full $?
python -c 'import sys; d = sys.stdin.buffer.read(3000000); print(len(d), set(d))' < /dev/zero
python -c 'import sys; print(len(set(sys.stdin.buffer.read(4096))) > 200)' < /dev/urandom
python -c 'print("unread")' < /dev/urandom
"""
    done = run(exe, script)
    expected = (
        "zero 0|random 0|urandom 0|write-zero 0|write-full 1|3000000 {0}|True|unread"
    )
    check(done.stdout.splitlines(), expected.split("|"))
    check("no space left on device" in done.stderr, True)


def test_script_interpreters(exe: Path) -> None:
    """Unix の置き場所を書いたシバンと .ps1 が動き、無いインタープリターは 127 になること。"""
    script = r"""
print -l '#!/bin/bash' 'echo "bash [$1]"; exit 4' > b.sh
print -l '#!/usr/bin/python' 'import sys; print("python", sys.argv[1:])' > p
print -l '#!/usr/bin/env -S python -B' 'import sys; print("env", sys.flags.dont_write_bytecode)' > e
print -l 'param($x) "ps1 [$x]"; exit 7' > t.ps1
print -l '#!/no/such/interpreter' > bad
./b.sh "a b"; print $?
./p "a b"; ./e
./t.ps1 "a b"; print $?
./bad; print $?
"""
    done = run(exe, script)
    expected = ["bash [a b]", "4", "python ['a b']", "env 1", "ps1 [a b]", "7", "127"]
    check(done.stdout.splitlines(), expected)
    check("bad interpreter: /no/such/interpreter" in done.stderr, True)


def test_cd_to_network_path(exe: Path) -> None:
    """ネットワーク上のパスへ cd でき、cd .. が共有の外へ出ないこと。管理共有を開けない環境では飛ばす。"""
    drive, folder = os.environ["SystemRoot"].replace("\\", "/").split(":/", 1)
    share = f"//localhost/{drive.lower()}$"
    if not os.path.isdir(f"{share}/{folder}/System32"):
        print(f"SKIP test_cd_to_network_path: {share} を開けない")
        return
    ups = "/".join([".."] * (folder.count("/") + 3))
    script = f"""
cd $SHARE/{folder}/System32 && print -r -- $PWD; cd ..; print -r -- $PWD
cd {ups}; print -r -- $PWD; cd /; print -r -- $PWD; cd //; print -r -- $PWD
"""
    lines = run(exe, script, SHARE=share).stdout.splitlines()
    inside = [f"{share}/{folder}/System32", f"{share}/{folder}", f"{share}/"]
    check(lines[:3], inside)
    check([line.upper() for line in lines[3:]], [f"{drive.upper()}:/"] * 2)


def test_drive_root(exe: Path) -> None:
    """ドライブ名から始まるパスの親をたどると / で終わり、mkdir -p が既にあるフォルダで失敗しないこと。"""
    script = r"""
for dir in C:/Windows/System32 C:/ //server/share/dir /tmp; do
  integer steps=0
  while [[ $dir != / ]] && (( ++steps < 20 )); do dir=${dir:h}; done
  print -rn -- "$dir "
done
print -r -- ${${:-C:/a}:h}
zmodload -F zsh/files b:zf_mkdir
zf_mkdir -p $PWD/top/a/b; print -n "$? "; zf_mkdir -p $PWD/top/a/b; print -n "$? "
[[ -d top/a/b ]]; print -n "$? "; zf_mkdir $PWD/top 2>/dev/null; print $?
"""
    done = run(exe, script)
    check((done.stdout.splitlines(), done.stderr), (["/ / / / C:/", "0 0 0 1"], ""))


def test_inherited_fd_numbers(exe: Path) -> None:
    """FD 3 以降が、番号を保ったまま外部プログラムへ引き継がれること。"""
    script = r"""
zsh -fc 'print -u7 seven; print -u8 eight' 7>f7 8>f8; print "$(<f7) $(<f8)"
print "$(zsh -fc 'print -u5 five' 5>&1 >/dev/null)"
print hello > in; zsh -fc 'read -u6 x; print $x' 6<in
exec 4>f4; zsh -fc 'print -u4 four'; exec 4>&-; print "$(<f4)"
zsh -fc '(print -u4 x) 2>/dev/null; print closed $?'
python -c 'import os; os.write(9, b"nine")' 9>f9; print "$(<f9)"
"""
    done = run(exe, script)
    check(done.stdout.split(), "seven eight five hello four closed 1 nine".split())


def test_signal_in_builtin_loop(exe: Path) -> None:
    """外部コマンドを一切呼ばないループの最中でも、シグナルと trap が処理されること。

    ループに入ったことをファイルで確かめてから送る。HUP は、本家と同じく status 1 で終わる。
    シグナルが届かなくてもプロセスが残らないよう、ループは 30 秒で終わる。
    """
    script = r"""
zmodload zsh/zselect
begun() { while [[ ! -e $1 ]]; do zselect -t 1; done; zselect -t 5 }
for sig in TERM HUP USR2; do
  ( : > $sig; while (( SECONDS < 30 )); do :; done ) & pid=$!
  begun $sig; kill -$sig $pid; wait $pid; print $sig $?
done
( trap 'print trapped; exit 7' USR1; : > USR1; while (( SECONDS < 30 )); do :; done ) & pid=$!
begun USR1; kill -USR1 $pid; wait $pid; print USR1 $?
"""
    done = run(exe, script)
    expected = ["TERM 143", "HUP 1", "USR2 140", "trapped", "USR1 7"]
    check(done.stdout.splitlines(), expected)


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
