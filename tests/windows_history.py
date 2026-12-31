#!/usr/bin/env python3
"""履歴ファイルの読み書きを検査する。

使い方:
    python tests/windows_history.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import contextlib
import ctypes
import os
import stat
import subprocess
import sys
import time
from collections.abc import Iterator
from pathlib import Path

from offscreen import ensure_offscreen
from peer import work_dir
from windows_files import K32

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
GENERIC_READ, OPEN_EXISTING, INVALID_HANDLE = 0x80000000, 3, ctypes.c_void_p(-1).value
# ほかのプログラムがファイルを開くときに許す共有の種類
SHARE_NONE, SHARE_READ, SHARE_READ_WRITE = 0, 1, 3
# -f で起動した zsh は、このオプションを戻さなければ、終了するときに履歴を保存しない
SETUP = "setopt rcs no_global_rcs; HISTFILE=h HISTSIZE=99 SAVEHIST=99; "


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def start(exe: Path, work: str, *args: str) -> subprocess.Popen:
    """対話モードの zsh を起動する。標準入力から行を渡せるよう、行編集は無効にする。"""
    return subprocess.Popen(
        [str(exe), "-fi", "+Z", *args],
        cwd=work,
        env=os.environ | {"PS1": ""},
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        encoding="utf-8",
        errors="replace",
        creationflags=NO_WINDOW,
    )


def run(exe: Path, work: str, script: str) -> str:
    """script を実行して終了し、表示を返す。終了するときに、履歴が保存される。"""
    return start(exe, work, "-c", f"{SETUP}{script}\nexit").communicate(timeout=60)[0]


def access_of(path: Path) -> list[str]:
    """アクセス権の一覧を返す。継承したものには (I) が付く。"""
    done = subprocess.run(["icacls", path.name], cwd=path.parent, capture_output=True)
    return [line.split()[-1].decode("ascii") for line in done.stdout.splitlines()[:-2]]


def test_protection_is_kept(exe: Path) -> None:
    """履歴を保存しても、履歴ファイルのアクセス権、継承の設定、隠し属性が変わらないこと。"""
    user = f"{os.environ['USERDOMAIN']}\\{os.environ['USERNAME']}:F"
    hidden = stat.FILE_ATTRIBUTE_HIDDEN
    changes = (["/inheritance:r", "/grant", user], ["/grant", "*S-1-1-0:R"], [])
    add = "fc -R; print -s print two"
    # 終了するときの保存と、サブシェルでの保存を試す。後者では、終了するときに保存しない。
    # 親が先に保存すると、サブシェルだけの失敗が見えなくなる。
    scripts = (
        add,
        f"unsetopt append_history; {add}",
        f"setopt share_history; {add}",
        f"setopt inc_append_history; {add}",
        f"{add}; (fc -W); unset HISTFILE",
        f"{add}; : $(fc -AI); unset HISTFILE",
    )
    for change in changes:
        for script in scripts:
            with work_dir() as work:
                path = Path(work, "h")
                path.write_text("print one\n")
                if change:
                    grant = ["icacls", str(path), *change]
                    subprocess.run(grant, check=True, capture_output=True)
                K32.SetFileAttributesW(str(path), hidden)
                before = access_of(path)
                check(run(exe, work, script), "")
                kept = path.stat().st_file_attributes & hidden
                check(
                    (change, script, access_of(path), kept),
                    (change, script, before, hidden),
                )
                check("print two" in path.read_text(), True)


@contextlib.contextmanager
def held(path: Path, share: int) -> Iterator[None]:
    """ほかのプログラムの代わりに、指定した共有だけを許して path を開いておく。"""
    handle = K32.CreateFileW(
        str(path), GENERIC_READ, share, None, OPEN_EXISTING, 0, None
    )
    if handle == INVALID_HANDLE:
        raise ctypes.WinError()
    try:
        yield
    finally:
        K32.CloseHandle(handle)


def exit_while_held(exe: Path, option: str, share: int, release: bool) -> tuple:
    """履歴ファイルがつかまれている間に zsh を終える。表示、履歴の行、残ったファイルを返す。"""
    with work_dir() as work:
        path = Path(work, "h")
        path.write_text("print one\n")
        zsh = start(exe, work)
        zsh.stdin.write(f"{SETUP}{option}; fc -R; print ready\n")
        zsh.stdin.flush()
        check(zsh.stdout.readline(), "ready\n")
        with held(path, share):
            zsh.stdin.write("print two >/dev/null; exit\n")
            zsh.stdin.flush()
            if release:
                time.sleep(0.2)
            else:
                zsh.wait(30)
        shown = zsh.communicate(timeout=60)[0]
        lines = path.read_text().splitlines()
        saved = [any(word in line for line in lines) for word in ("one", "two")]
        return shown, saved, os.listdir(work)


def test_file_held_for_a_moment(exe: Path) -> None:
    """終了するときに、ほかのプログラムが履歴ファイルを短い間つかんでいても、履歴を失わないこと。"""
    for option in (":", "unsetopt append_history", "setopt hist_fcntl_lock"):
        for share in (SHARE_NONE, SHARE_READ, SHARE_READ_WRITE):
            got = exit_while_held(exe, option, share, release=True)
            check((option, share, *got), (option, share, "", [True, True], ["h"]))


def test_file_held_for_long(exe: Path) -> None:
    """名前の変更だけを妨げるプログラムがファイルをつかみ続けていても、履歴を保存できること。"""
    options = (":", "unsetopt append_history", "setopt share_history")
    options += ("unsetopt append_history; setopt hist_fcntl_lock",)
    for option in options:
        got = exit_while_held(exe, option, SHARE_READ_WRITE, release=False)
        check((option, *got), (option, "", [True, True], ["h"]))


def test_shorter_history_over_held_file(exe: Path) -> None:
    """つかまれたファイルへ直接書くとき、前より短い履歴でも、古い中身が後ろに残らないこと。"""
    with work_dir() as work:
        path = Path(work, "h")
        path.write_text("print long\n" * 5000)
        with held(path, SHARE_READ_WRITE):
            check(run(exe, work, "unsetopt append_history; print -s short"), "")
        check(path.read_text(), "short\n")


def test_ignored_words(exe: Path) -> None:
    """HISTORY_IGNORE に日本語を書いても、一致する行が保存されないこと。"""
    script = """HISTORY_IGNORE='(*秘密*|*あ*|print パスワード)'
print -s 'print 秘密 1'; print -s 'print あ 2'; print -s 'print パスワード'; print -s 'print 漢字 3'"""
    with work_dir() as work:
        check(run(exe, work, script), "")
        saved = Path(work, "h").read_bytes().splitlines()
        check([line[-1:] for line in saved], [b"3"])


def test_crlf_history(exe: Path) -> None:
    """CR LF で保存された履歴ファイルを、LF のときと同じように読むこと。値の途中の CR は残すこと。"""
    lines = ["print one", "print A \\", "B", "", "print a\rb", "print " + "x" * 3000]
    script = "fc -R; print -r -- ${(qqqq)history[1]} ${(qqqq)history[2]} ${(qqqq)history[4]} $#history[5] $#history[6]"
    want = r"$'print one' $'print A \nB' $'print a\rb' 3006 "
    for newline in ("\n", "\r\n"):
        # 1024 バイトずつ読むため、CR と LF が区切りで分かれる長さも試す
        for size in (1015, 1016, 1017, 1018):
            with work_dir() as work:
                text = newline.join([*lines, "print " + "y" * size, ""])
                Path(work, "h").write_text(text, newline="")
                shown = run(exe, work, script)
                check((newline, size, shown), (newline, size, f"{want}{size + 6}\n"))


def test_crlf_history_of_other_shell(exe: Path) -> None:
    """share_history で、CR LF の行が後から加わっても、続きだけを正しく読むこと。"""
    now = int(time.time())
    with work_dir() as work:
        path = Path(work, "h")
        path.write_text(f": {now}:0;print one\r\n: {now}:0;print two\r\n", newline="")
        zsh = start(exe, work)
        zsh.stdin.write("setopt share_history; fc -p h 99 99; print ready\n")
        zsh.stdin.flush()
        check(zsh.stdout.readline(), "ready\n")
        with open(path, "a", newline="") as file:
            file.write(f": {now + 1}:0;print three\r\n")
        script = ":\nprint -r -- ${(qqqq)${(M)history:#print ?????}} ${(qqqq)${(M)history:#print ???}}\n"
        shown = zsh.communicate(script, timeout=60)[0]
        check(shown, "$'print three' $'print two' $'print one'\n")


def test_editor_saving_crlf(exe: Path) -> None:
    """fc で開いたエディターが CR LF で保存しても、引数に CR が付かないこと。"""
    script = r"""show() print -r -- ${(qqqq)@}
crlf() print -rn -- $'show A \\\r\nB\r\nshow C\r\n' >| $1
print -s show first; print -s; fc -e crlf show"""
    with work_dir() as work:
        shown = run(exe, work, script)
    check(shown, "show A \\\nB\nshow C\n$'A' $'B'\n$'C'\n")


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    ensure_offscreen()
    exe, failed = Path(args.exe).resolve(), 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        try:
            test(exe)
            print(f"PASS history {name}")
        except (AssertionError, OSError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL history {name}: {err}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
