#!/usr/bin/env python3
"""Windows 固有の振る舞い（引数渡し、終了コード、設定ファイルの場所、ストアアプリ）を検査する。

使い方:
    python tests/test_windows.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import contextlib
import ctypes
import ctypes.wintypes
import dataclasses
import json
import mmap
import msvcrt
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import winreg
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from types import ModuleType

import soak
import test_compat
import windows_basics
import windows_broker
import windows_build
import windows_clipboard
import windows_close
import windows_files
import windows_history
import windows_mkfifo
import windows_notify
import windows_pipes
import windows_poll
import windows_procsub
import windows_trace
import windows_watch
from offscreen import ensure_offscreen

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import shmdump  # noqa: E402
from skips import skipped
from peer import (
    Peer,
    alive,
    descendants,
    identify,
    identify_program,
    run_with_low_integrity,
    terminate,
    until,
    work_dir,
)
from windows_logins import logged_on_users

ROOT = Path(__file__).resolve().parent.parent
# CI の実行環境は低い優先度で動いており、そのまま引き継ぐと優先度の検査が成り立たない
NORMAL = subprocess.NORMAL_PRIORITY_CLASS
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
SHOW_ARGS = "import json,sys;sys.stdout.write(json.dumps(sys.argv[1:]))"


def zsh(
    exe: Path, *args: str, timeout: float = 30, stdin: str | None = None, **env: str
) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(exe), *args],
        input=stdin,
        env=os.environ | {"PY": Path(sys.executable).as_posix()} | env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
        creationflags=NO_WINDOW | NORMAL,
    )


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def run_part(part, exe: Path) -> None:
    """別のファイルにある検査を実行する。失敗したときは、どの部分であるかを添える。"""
    try:
        part(exe)
    except AssertionError as err:
        raise AssertionError(f"{part.__name__}: {err}") from None


def test_native_arguments(exe: Path) -> None:
    """記号を含む引数が、ネイティブ製プログラムへ書いたまま届くこと。"""
    marks = ["*", "?", "[a]", "{x,y}", "(x)", "~", "~/x", "@f", "'", '"', "\\", "\\\\"]
    args = [a + m + b for m in marks for a in ("", "a ") for b in ("", "b", '"')]
    args += ["", " ", "%PATH%", "^&|<>", "日本😀"]
    with work_dir() as work:
        script = Path(work, "args.zsh")
        quoted = " ".join(map(shlex.quote, args))
        script.write_text(f'$PY -X utf8 -c "$SHOW" {quoted}\n', "utf-8", newline="\n")
        done = zsh(exe, "-f", script.as_posix(), SHOW=SHOW_ARGS)
    check(json.loads(done.stdout), args)


def test_batch_arguments(exe: Path) -> None:
    """記号を含む引数が .cmd の %* へ書いたまま届き、cmd.exe のコマンドや変数として解釈されないこと。"""
    args = ["", "x y", "a&echo b", "a|more", "a>out", "a<in", "^", "a^b", "!x!"]
    args += ["%USERNAME%", "a%b", '"q"', 'a" & echo "b', "(p)", "c:\\d\\", "a b\\"]
    args += ["日本 語", "a;b", "a,b", "a=b", "plain"]
    body = f"""./show.cmd {" ".join(map(shlex.quote, args))}
./show.cmd $'a\\nb' 2>/dev/null; print -r -- "[$?]"; print -r -- *"""
    with work_dir() as work:
        Path(work, "show.cmd").write_text('@"%PY%" show.py %*\r\n', newline="")
        # 結果は ASCII だけで返る。cmd.exe のコードページに左右されない
        Path(work, "show.py").write_text(
            "import json, sys; print(json.dumps(sys.argv[1:]))"
        )
        done = zsh(exe, "-fc", f"cd {shlex.quote(Path(work).as_posix())}\n{body}")
    shown, *rest = done.stdout.splitlines()
    check(json.loads(shown), args)
    # 改行は cmd.exe に渡せないため、実行せずに断る。引数の記号で、ファイルが作られることもない
    check(rest, ["[127]", "show.cmd show.py"])


def test_cmd_prompt_is_not_inherited(exe: Path) -> None:
    """cmd.exe の書式の PROMPT は引き継がず、zsh の書式の PROMPT は引き継ぐこと。"""
    script = "print -r -- $PROMPT"
    for value in ("$P$G", "(venv) $P$G", "$p$_$g ", "$E[32m$G$E[0m"):
        # 対話でない zsh では、引き継がなければ空になる
        check((value, zsh(exe, "-fc", script, PROMPT=value).stdout), (value, "\n"))
    for value in ("%~ %# ", "$PWD> ", "$GIT %# "):
        check(zsh(exe, "-fc", script, PROMPT=value).stdout, value + "\n")


def test_msys_launcher_arguments(exe: Path) -> None:
    """MSYS 製へ中継ぎする起動役 (git の bin/sh.exe、scoop の shim) にも、引数が書いたまま届くこと。"""
    git = subprocess.run(["git", "--exec-path"], capture_output=True, text=True)
    root = next(
        p for p in Path(git.stdout.strip()).parents if (p / "usr/bin/sh.exe").exists()
    )
    shells = [
        root / "bin/sh.exe",
        root / "usr/bin/sh.exe",
        Path.home() / "scoop/shims/sh.exe",
    ]
    args = [r"a\\*b", r"q\\" + '"\\', "C:\\x y\\", "\\\\\\", "it's *"]
    show = 'for a in "$@"; do printf \'%s\\n\' "$a"; done'
    for shell in filter(Path.exists, shells):
        words = " ".join(map(shlex.quote, ["-c", show, "x", *args]))
        done = zsh(exe, "-fc", f"$SHELL_EXE {words}", SHELL_EXE=shell.as_posix())
        check(done.stdout.splitlines(), args)


def test_backslash_command_path(exe: Path) -> None:
    r"""C:\... と \\server\... の形のコマンド名を実行でき、whence などの答えも一致すること。"""
    tool = str(Path(os.environ["SystemRoot"], "System32", "hostname.exe"))
    unc = "\\\\localhost\\" + tool.replace(":", "$", 1)
    name = zsh(exe, "-fc", '"$T"', T=Path(tool).as_posix()).stdout
    check(bool(name.strip()), True)
    paths = [tool, tool.removesuffix(".exe")] + ([unc] if os.path.exists(unc) else [])
    for path in paths:
        script = '"$T"; ("$T"); print -r -- "$("$T")"; whence -- $T; command -v $T; whence -w $T'
        done = zsh(exe, "-fc", script, T=path)
        check(done.stdout, name * 3 + f"{path}\n{path}\n{path}: command\n")
    script = r"'C:\no\such.exe'; print $?; 'a\b'; print $?; whence 'C:\no\such.exe'; print $?"
    check(zsh(exe, "-fc", script).stdout.split(), ["127", "127", "1"])
    done = zsh(exe, "-fc", 'setopt restricted; "$T"; print $?', T=tool)
    check(name.strip() in done.stdout, False)


READ_ARG = "import sys;sys.stdout.write(open(sys.argv[1]).read())"
WRITE_ARG = "import sys;open(sys.argv[1],'w').write('W\\n')"


def test_native_opens_fd_arguments(exe: Path) -> None:
    """ネイティブ製プログラムが、引数の /dev/fd/N や /dev/stdin を開けること。"""
    script = r"""cd $D
    print file > in; $PY -c $R /dev/fd/3 3< in
    print pipe | $PY -c $R /dev/stdin; ( print sub | $PY -c $R /dev/stdin ) | $PY -c $R /dev/stdin
    $PY -c $R /dev/fd/4 4< <(print fd4)
    { read a; $PY -c $R /dev/stdin; read b; print "$a$b" } <<< $'1\n2'
    $PY -c $W /dev/stdout | while read v; do print out$v; done
    { $PY -c $W /dev/stderr } 2>&1 | while read v; do print err$v; done
    $PY -c $W /dev/fd/5 5> out5; print "$(<out5)"
    { $PY -c "import sys;print(open(sys.argv[1],'rb',0).read(4))" /dev/stdin; $PY -c $R /dev/stdin } < <(print abcdef)
    $PY -c pass /dev/stdin < <(print unread); $PY -c pass /dev/stdout | read; print st=$pipestatus[1]
    $PY -c $R /dev/fd/9 2> /dev/null; print closed=$?
    """
    with work_dir() as work:
        done = zsh(exe, "-fc", script, D=work, R=READ_ARG, W=WRITE_ARG)
    expected = "file pipe sub fd4 1 2 12 outW errW W b'abcd' ef st=0 closed=1"
    check((done.stdout.split(), done.stderr), (expected.split(), ""))


def test_script_from_pipe(exe: Path) -> None:
    """パイプやヒアドキュメントで渡した台本が、黙って読み飛ばされずに実行され、一時ファイルも残らないこと。"""
    script = r"""
    $PY <(print 'print("procsubst")'); print 'print("stdin")' | $PY -W once /dev/stdin
    $PY /dev/stdin x <<< 'import sys;print("heredoc",sys.argv[1])'
    $SH <(print 'echo sh $1') arg; print 'echo bash' | $SH -eo pipefail /dev/stdin; $SH <(print 'exit 3'); print $?
    """
    git = subprocess.run(["git", "--exec-path"], capture_output=True, text=True)
    root = next(
        p for p in Path(git.stdout.strip()).parents if (p / "usr/bin/sh.exe").exists()
    )
    with work_dir() as work:
        done = zsh(
            exe,
            "-fc",
            script,
            TEMP=work,
            TMP=work,
            SH=(root / "usr/bin/sh.exe").as_posix(),
        )
        check(done.stdout.split(), "procsubst stdin heredoc x sh arg bash 3".split())
        check([p.name for p in Path(work).glob("zfd*")], [])


def test_cmd_receives_raw_symbols(exe: Path) -> None:
    """cmd.exe には、余分な引用符を付けずに渡すこと。"""
    done = zsh(exe, "-fc", "cmd.exe /c for %i in '(foo)' do @echo %i")
    check(done.stdout.strip(), "foo")


def test_cmd_keeps_inner_quotes(exe: Path) -> None:
    """cmd /c に 1 つの引数で渡したコマンドの引用符が、書いたまま届くこと。"""
    script = r"""cd -- "$WORK"
    cmd /c 'echo "a b"'
    cmd /d /s /c 'echo "a b" & echo "x&y"'
    cmd /d/c 'type "sp ace\f.txt"'
    cmd /c '"%SystemRoot%\System32\whoami.exe" >nul && echo ran'
    cmd /c 'cd /d "sp ace\" & if exist "f.txt" echo moved'
    """
    # ドライブ直下にある名前を、相対パスで指す
    root_name = Path(os.environ["SystemRoot"]).name
    relative = f'cd -- "$WORK"; cmd /c \'dir /b "{root_name}"\' 2>/dev/null; print $?'
    with work_dir() as work:
        Path(work, "sp ace").mkdir()
        Path(work, "sp ace", "f.txt").write_text("text\n")
        done = zsh(exe, "-fc", script, WORK=Path(work).as_posix())
        lines = [line.strip() for line in done.stdout.splitlines()]
        check(lines, ['"a b"', '"a b"', '"x&y"', "text", "ran", "moved"])
        found = zsh(exe, "-fc", relative, WORK=Path(work).as_posix())
        check(found.stdout.split(), ["1"])


def test_cmd_arguments_reach_program(exe: Path) -> None:
    """cmd /c の後ろに引数を分けて書いたときは、起動されたプログラムへ、それぞれがそのまま届くこと。"""
    with work_dir() as work:
        show = Path(work, "show.py")
        show.write_text(SHOW_ARGS)
        script = """cmd /c "$PY" "$F" 'a"b' 'x"y z' 'p q' /c/Windows"""
        done = zsh(exe, "-fc", script, F=show.as_posix())
    check(json.loads(done.stdout), ['a"b', 'x"y z', "p q", "/c/Windows"])


def test_batch_path_is_not_expanded(exe: Path) -> None:
    """バッチファイルの場所にある %名前% が展開されず、書いたとおりのファイルが動くこと。"""
    body = '@echo {0}\r\n@echo %~nx0 %~1\r\n@if exist "%~dp0mark" echo here\r\n@exit /b 3\r\n'
    with work_dir() as work:
        for folder, word in (("p%WZ%q", "right"), ("pwrongq", "wrong")):
            Path(work, folder).mkdir()
            for name in ("x.bat", "y y.cmd"):
                Path(work, folder, name).write_text(body.format(word), newline="")
        Path(work, "p%WZ%q", "mark").touch()
        script = """cd -- "$WORK"; ./p%WZ%q/x.bat '1%WZ%'; print $?; "$PWD/p%WZ%q/y y.cmd" 2; print $?"""
        done = zsh(exe, "-fc", script, WORK=Path(work).as_posix(), WZ="wrong")
    lines = [line.strip() for line in done.stdout.splitlines()]
    check(
        lines, ["right", "x.bat 1%WZ%", "here", "3", "right", "y y.cmd 2", "here", "3"]
    )


def test_shebang_ignores_drive_root(exe: Path) -> None:
    """シバンの /usr/... では、ドライブ直下のフォルダを見ずに、PATH から探すこと。"""
    system = Path(os.environ["SystemRoot"])
    # ドライブ直下に usr を作らずに、そこを見たかを確かめる。.. を挟むと、実在するプログラムを指す
    real = f"{system.as_posix()[2:]}/System32/whoami.exe"
    with work_dir() as work:
        first = Path(work, "bin")
        first.mkdir()
        # 引数を無視して決まった文字列を出す、同じ名前の代わり
        first.joinpath("whoami.exe.cmd").write_text("@echo from PATH\r\n", newline="")
        first.joinpath("wztool.cmd").write_text("@echo from PATH\r\n", newline="")
        for name, interp in (
            ("s1", f"/usr/..{real}"),
            ("s2", "/usr/bin/wztool"),
            ("s3", "/opt/x/wztool"),
            ("s4", "/usr/bin/nosuchtool"),
            ("s5", "/bin/sh"),
        ):
            Path(work, name).write_text(f"#!{interp}\necho sh\n", newline="\n")
        script = 'cd -- "$WORK"; path=($PWD/bin $path); for f in s*; do ./$f 2>/dev/null; print $?; done'
        done = zsh(exe, "-fc", script, WORK=Path(work).as_posix())
    lines = [line.strip() for line in done.stdout.splitlines()]
    check(lines, ["from PATH", "0"] * 3 + ["127", "sh", "0"])


def test_document_is_not_a_script(exe: Path) -> None:
    """#! の無い文書やデータを、台本として実行しないこと。拡張子の無い台本は動くこと。"""
    script = """cd -- "$WORK"; path=($PWD $path)
    for f in ./memo.md ./data.csv memo.md ./plain ./run.sh ./head.txt; do $f 2>/dev/null; print $?; done
    ./memo.md 2>&1; print -r -- "$(<important)"
    """
    with work_dir() as work:
        Path(work, "memo.md").write_text("# memo\n> important\n", newline="\n")
        Path(work, "data.csv").write_text("print ran\n", newline="\n")
        Path(work, "important").write_text("keep\n", newline="\n")
        for name in ("plain", "run.sh"):
            Path(work, name).write_text("echo ran\n", newline="\n")
        Path(work, "head.txt").write_text("#!/bin/sh\necho ran\n", newline="\n")
        done = zsh(exe, "-fc", script, WORK=Path(work).as_posix())
    expected = ["126"] * 3 + ["ran", "0"] * 3
    check(done.stdout.split()[:9], expected)
    check(done.stdout.splitlines()[9:], ["zsh:3: permission denied: ./memo.md", "keep"])


def test_env_names_missing_command(exe: Path) -> None:
    """/usr/bin/env で動かすコマンドが無いとき、env ではなく、そのコマンドの名前が示されること。"""
    script = """cd -- "$WORK"
    ./s1; print $?; /usr/bin/env nosuchcmd; print $?; /usr/bin/env ./dir; print $?
    /usr/bin/env A=1 ./s2; print $?
    """
    with work_dir() as work:
        Path(work, "dir").mkdir()
        Path(work, "s1").write_text("#!/usr/bin/env nosuchcmd\n", newline="\n")
        Path(work, "s2").write_text("#!/bin/sh\necho $A\n", newline="\n")
        done = zsh(exe, "-fc", script, WORK=Path(work).as_posix())
    missing = "env: 'nosuchcmd': No such file or directory"
    check(
        done.stderr.splitlines(), [missing, missing, "env: './dir': Permission denied"]
    )
    check(done.stdout.split(), ["127", "127", "126", "1", "0"])


def test_env_hands_over_unsupported_options(exe: Path) -> None:
    """内蔵の env に無い指定は PATH の env へ渡り、env が無ければ、その理由が示されること。"""
    msys = test_compat.find_msys_bin().as_posix()
    script = (
        "path=($BIN); /usr/bin/env --unset=GONE $BIN/printenv.exe KEPT GONE; print $?"
    )
    done = zsh(exe, "-fc", script, BIN=msys, KEPT="kept", GONE="gone")
    check((done.stdout.split(), done.stderr), (["kept", "1"], ""))
    done = zsh(exe, "-fc", "path=(); /usr/bin/env -0; print $?")
    check((done.stdout.split(), done.stderr[:23]), (["125"], "env: unsupported option"))


def test_broken_programs(exe: Path) -> None:
    """CPU の種類が違う exe と、中身が壊れた exe は、形式の誤り (126) になること。文字だけなら台本として動くこと。"""
    whole = Path(os.environ["SystemRoot"], "System32", "whoami.exe").read_bytes()
    machine = int.from_bytes(whole[0x3C:0x40], "little") + 4
    bodies = {"cut.exe": b"MZ" + bytes(200)}
    # ARM の Windows は x86 のプログラムも動かせるため、逆の組み合わせは確かめられない
    if whole[machine : machine + 2] == b"\x64\x86":
        bodies["arm.exe"] = whole[:machine] + b"\x64\xaa" + whole[machine + 2 :]
    with work_dir() as work:
        for name, body in bodies.items():
            Path(work, name).write_bytes(body)
        Path(work, "text.exe").write_bytes(b"print script $1\n")
        for name in bodies:
            done = zsh(exe, "-fc", f"cd -- $WORK; ./{name}; print $?", WORK=work)
            check(done.stdout, "126\n")
            check(done.stderr.strip(), f"zsh:1: exec format error: ./{name}")
        done = zsh(exe, "-fc", "cd -- $WORK; ./text.exe ok; print $?", WORK=work)
        check(done.stdout, "script ok\n0\n")


def test_mapped_file_is_busy(exe: Path) -> None:
    """ほかのプログラムがメモリに割り付けたファイルへの > は、使用中であることを示して失敗し、中身を残すこと。"""
    with work_dir() as work:
        target = Path(work, "t.txt")
        target.write_bytes(b"old")
        with target.open("r+b") as file, mmap.mmap(file.fileno(), 0):
            done = zsh(exe, "-fc", "cd -- $WORK; print new > t.txt", WORK=work)
            check(done.stderr.strip(), "zsh:1: text file busy: t.txt")
            check((done.returncode, target.read_bytes()), (1, b"old"))


def test_windows_path_elements(exe: Path) -> None:
    """Windows の PATH の空の要素は除き、引用符と前後の空白は外して、中からも外からもコマンドが見つかること。"""
    system = Path(os.environ["SystemRoot"], "System32")
    with work_dir() as work:
        shutil.copy(system / "whoami.exe", Path(work, "planted.exe"))
        tools = Path(work, "q dir")
        tools.mkdir()
        (tools / "qtool.cmd").write_text("@echo found\r\n", newline="")
        script = "print $#path; cd -- $WORK; planted 2>/dev/null; print $?"
        for value in (
            f"{system}",
            f";{system}",
            f"{system};;{system}",
            f"{system};",
            f"{system};;; ",
        ):
            count = value.count("System32")
            done = zsh(exe, "-fc", script, PATH=value, WORK=work)
            check((value, done.stdout), (value, f"{count}\n127\n"))
        # 空の要素だけなら、PATH が空の場合と同じになる
        same = [zsh(exe, "-fc", script, PATH=v, WORK=work).stdout for v in (";;", "")]
        check(same[0], same[1])

        for form in ('"{}"', '"{}\\"', " {}", ' "{}" ', "{}\\"):
            path = f"{form.format(tools)};{system}"
            done = zsh(
                exe, "-fc", "print -r -- $path[1]; qtool; cmd /c qtool", PATH=path
            )
            shown = done.stdout.splitlines()
            check((form, shown[0].rstrip("/")), (form, tools.as_posix()))
            check((form, shown[1:]), (form, ["found", "found"]))


def test_temp_dir_without_environment(exe: Path) -> None:
    """env -i のように環境変数が無くても、普段の一時フォルダを使い、ヒアドキュメントなどが動くこと。"""
    script = """setopt pipefail
    show() { $PY -c 'import sys; sys.stdout.write(open(sys.argv[1]).read())' $1 }
    copy() { $PY -c 'import sys; sys.stdout.write(sys.stdin.read())' }
    copy <<< string; print $?
    copy <<END
document
END
    show =(print file); print $?
    f=/tmp/wz-env-$$; ( print subshell > $f ); print $?; show $f
    zmodload zsh/files; zf_rm -f $f; print -r -- /tmp(:A)"""
    expected = ["string", "0", "document", "file", "0", "0", "subshell"]
    names = ("SystemRoot", "PATH")
    bare = {n: os.environ[n] for n in names} | {"PY": Path(sys.executable).as_posix()}
    done = subprocess.run(
        [str(exe), "-fc", script],
        env=bare,
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=60,
        creationflags=NO_WINDOW,
    )
    lines = done.stdout.splitlines()
    check((lines[:-1], done.stderr), (expected, ""))
    usual = Path(os.environ["USERPROFILE"], "AppData", "Local", "Temp")
    check(os.path.samefile(lines[-1], usual), True)
    # 変数があるときは、そちらに従う
    with work_dir() as work:
        done = zsh(exe, "-fc", "print -r -- /tmp(:A)", TMP=work, TEMP=work)
        check(os.path.samefile(done.stdout.strip(), work), True)


def test_account_without_environment(exe: Path) -> None:
    """HOME や利用者名の環境変数が無くても、本来のホームと名前になること。sh として動くときは HOME を作らないこと。"""
    show = "print -r -- $HOME; print -r -- ~; print -r -- $USERNAME $LOGNAME ${(%):-%n}"
    account = (os.environ["USERPROFILE"], os.environ["USERNAME"].lower())

    def is_account(output: str) -> None:
        home, tilde, names = output.splitlines()
        check((home, os.path.samefile(home, account[0])), (tilde, True))
        check(names.lower().split(), [account[1]] * 3)

    bare = {name: os.environ[name] for name in ("SystemRoot", "PATH")}
    done = subprocess.run(
        [str(exe), "-fc", show],
        env=bare,
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=30,
        creationflags=NO_WINDOW,
    )
    is_account(done.stdout)
    with work_dir() as work:
        script = "( unset HOME; $ZSH_EXE -fc $SHOW )"
        env = {"ZSH_EXE": exe.as_posix(), "HOME": work}
        is_account(zsh(exe, "-fc", script, SHOW=show, **env).stdout)
        script = "( unset HOME; ARGV0=sh $ZSH_EXE -c 'echo [$HOME]' )"
        check(zsh(exe, "-fc", script, **env).stdout, "[]\n")


def test_relative_program_after_cd(exe: Path) -> None:
    """cd した先の実行ファイルを、./名前 で実行できること。"""
    whoami = Path(os.environ["SystemRoot"], "System32", "whoami.exe")
    with work_dir() as work:
        shutil.copy(whoami, Path(work, "prog.exe"))
        body = (
            'cd "$WORK"; ./prog.exe >/dev/null; print $?; (./prog >/dev/null); print $?'
        )
        done = zsh(exe, "-fc", body, WORK=Path(work).as_posix())
    check(done.stdout.split(), ["0", "0"])


def test_help_switch_of_system_commands(exe: Path) -> None:
    """引数を自前で読む付属コマンドに、ヘルプの指定 (/?) がそのまま届くこと。"""
    done = zsh(
        exe,
        "-fc",
        "subst.exe '/?' >/dev/null; print $?; xcopy.exe '/?' >/dev/null; print $?",
    )
    check(done.stdout.split(), ["0", "0"])


def test_unix_socket_exists(exe: Path) -> None:
    """リンクではない再解析ポイント (UNIX ソケット) を、リンク切れと取り違えないこと。"""
    with work_dir() as work:
        path = Path(work, "s.sock").as_posix()
        make = (
            "$e=[Net.Sockets.UnixDomainSocketEndPoint]::new($env:SOCK);"
            "$s=[Net.Sockets.Socket]::new('Unix','Stream','Unspecified');"
            "$s.Bind($e);$s.Listen(1);& $env:ZSH -fc '[[ -e $SOCK ]]; print $?'"
        )
        done = subprocess.run(
            ["pwsh", "-NoProfile", "-Command", make],
            env=os.environ | {"SOCK": path, "ZSH": str(exe)},
            capture_output=True,
            text=True,
            timeout=30,
            creationflags=NO_WINDOW,
        )
        check(done.stdout.split(), ["0"])


def test_failure_never_becomes_success(exe: Path) -> None:
    """下位 8bit が 0 の失敗が、成功 (0) に化けないこと。"""
    codes = (0, 1, 255, 256, 1024, 65536, 0x80070000 - 2**32, 0xC0000000 - 2**32)
    script = 'for c in $=CODES; do $PY -c "import ctypes;ctypes.windll.kernel32.ExitProcess(ctypes.c_uint($c))"; print -n "$? "; done'
    done = zsh(exe, "-fc", script, CODES=" ".join(map(str, codes)))
    check(done.stdout.split(), "0 1 255 129 132 1 1 1".split())


def test_crash_is_reported_to_parent(exe: Path) -> None:
    """最後のコマンドがクラッシュしたとき、zsh の親にも 128 + シグナル番号が伝わること。"""
    crash = f"cmd.exe /d /c 'exit {0xC0000005 - 2**32}'"
    check(zsh(exe, "-fc", crash).returncode, 139)
    check(zsh(exe, "-fc", crash + "; exit $?").returncode, 139)


def is_removed(path: Path) -> bool:
    try:
        path.unlink()
    except PermissionError:
        return False
    return True


def test_global_startup_files(exe: Path) -> None:
    """/etc/zshenv などが、ドライブ直下ではなく設置先の etc から読まれること。"""
    with work_dir() as root:
        (Path(root) / "bin").mkdir()
        (Path(root) / "etc").mkdir()
        copied = Path(shutil.copy2(exe, Path(root) / "bin" / "zsh.exe"))
        for name in ("zshenv", "zprofile", "zlogin"):
            Path(root, "etc", name).write_text(f"print {name}\n", "utf-8", newline="\n")
        check(zsh(copied, "-fc", ":").stdout.split(), ["zshenv"])
        login = zsh(copied, "-lc", ":", ZDOTDIR=root)
        check(login.stdout.split(), ["zshenv", "zprofile", "zlogin"])
        # 同じ exe で動く Broker は、zsh より少し遅れて終わる。それまで exe は消せない
        until(lambda: is_removed(copied), "Broker の終了")


def test_store_app_alias(exe: Path) -> None:
    """ストアアプリの別名 (winget) を起動できること。"""
    if not shutil.which("winget"):
        print("SKIP winget が無い")
        return
    done = zsh(exe, "-fc", "winget --version; print rc=$?")
    check(done.stdout.split()[-1], "rc=0")


def test_unenforceable_limits_are_rejected(exe: Path) -> None:
    """強制できない資源への有限の上限はエラーになり、無制限の指定と表示は通ること。"""
    script = """
    for o in f u m l n s; do
      ulimit -$o 7 2>/dev/null; print -n "$o$? "
      ulimit -$o unlimited; print -n "$? "
    done
    limit filesize 1m 2>/dev/null; print -n "limit$? "
    ulimit -s 8192; print -n "stack$? "
    ulimit -a >/dev/null; print -n "show$?"
    """
    expected = "f1 0 u1 0 m1 0 l1 0 n1 0 s1 0 limit1 stack0 show0"
    check(zsh(exe, "-fc", script).stdout, expected)
    check(zsh(exe, "-fc", f"( {script} ) | cat").stdout, expected)


def test_limits_reach_descendants(exe: Path) -> None:
    """上限が、外部プログラム・その子・ネストした zsh まで引き継がれること。"""
    spin = "while 1: pass"
    grandchild = "import subprocess,sys;sys.exit(subprocess.call([sys.executable,'-c','while 1: pass'])!=0xC0000044)"
    kernel = "import os\nwhile 1: os.stat('.')"
    script = """
    ( ulimit -t 1; $PY -c $SPIN ); print -n "$? "
    ( ulimit -t 1; $PY -c $KERNEL ); print -n "$? "
    ( ulimit -t 1; $PY -c $GRAND ); print -n "$? "
    ( ulimit -t 1; $ZSH -fc 'ulimit -t; trap "exit 3" XCPU; while :; do :; done' ); print -n "$? "
    ( ulimit -v 200000; $PY -c 'bytearray(400 << 20)' 2>/dev/null ); print -n "$? "
    ( ulimit -Hv 200000; $ZSH -fc 'ulimit -Hv; x=${(l:400000000::x:)}' 2>/dev/null ); print -n "$? "
    ( ulimit -Sv 200000; $ZSH -fc 'ulimit -v unlimited; x=${(l:400000000::x:)}; print $#x' ); print $?
    """
    env = {"SPIN": spin, "GRAND": grandchild, "KERNEL": kernel, "ZSH": exe.as_posix()}
    done = zsh(exe, "-fc", script, **env)
    check(done.stdout.split(), "152 152 0 1 3 1 200000 1 400000000 0".split())


def test_bg_nice_lowers_priority_class(exe: Path) -> None:
    """BG_NICE を有効にした & だけが、外部プログラムも含めて低い優先度になること。"""
    show = "import ctypes as c;k=c.windll.kernel32;print(k.GetPriorityClass(c.c_void_p(-1)),end=' ')"
    script = """
    [[ -o bgnice ]]; print -n "$? "
    $PY -c $SHOW & wait
    setopt bgnice
    $PY -c $SHOW & wait
    ( $ZSH -fc '$PY -c $SHOW' ) & wait
    ( $PY -c $SHOW & wait ) & wait
    $PY -c $SHOW
    """
    done = zsh(exe, "-fc", script, SHOW=show, ZSH=exe.as_posix())
    normal, below, idle = "32", "16384", "64"
    check(done.stdout.split(), ["1", normal, below, below, idle, normal])


def test_process_table_grows(exe: Path) -> None:
    """以前の上限 (512) を超える数のジョブを同時に動かせること。"""
    script = """
    zmodload zsh/zselect zsh/parameter
    for i in {1..560}; do
      C:/Windows/System32/PING.EXE -n 200 127.0.0.1 >/dev/null &
      (( i % 20 )) || zselect -t 10
    done
    print ${#${(M)jobstates:#running*}}
    kill %${(k)^jobstates}; wait; print $#jobstates
    """
    # GitHub Actions では、割り当てられる機械によって 1 分以上かかる
    done = zsh(exe, "-fc", script, timeout=180)
    check((done.stdout.split(), done.stderr), (["560", "0"], ""))


def test_child_survives_exiting_parent(exe: Path) -> None:
    """子を起動した直後に親のサブシェルが終わっても、子が失われないこと。まれにしか起きないため、並列に繰り返す。"""
    script = """
    zmodload zsh/zselect
    for j in {1..16}; do
      for i in {1..100}; do ( exec 3>&1 3>&2; print -u 3 x ) >$j.$i.a 2>$j.$i.b; done &
    done
    wait
    repeat 100; do lost=(*.[ab](NL0)); (( $#lost )) || break; zselect -t 5; done
    print $#lost
    """
    with work_dir() as work:
        done = subprocess.run(
            [str(exe), "-fc", script],
            cwd=work,
            capture_output=True,
            text=True,
            timeout=120,
            creationflags=NO_WINDOW,
        )
    check((done.stdout, done.stderr), ("0\n", ""))


def test_deep_recursion_in_subshell(exe: Path) -> None:
    """fork した子でも、起動時に確保したスタックの範囲で深い再帰ができること。"""
    script = "f() { (( $1 )) && f $(( $1 - 1 )) || print ok; }; f 900; ( ( f 900 ) ); f 900 | cat"
    check(zsh(exe, "-fc", script).stdout.split(), ["ok"] * 3)


DAEMON = """
for s in HUP USR1 INT; do trap "print got $s" $s; done
trap 'print got TERM; exit 7' TERM
print pid $$
while :; do sleep 0.02; done
"""


def send(exe: Path, script: str, *args: object) -> str:
    """別のセッションから kill などを実行し、出力 (エラーを含む) を返す。"""
    done = zsh(exe, "-fc", script, "sender", *map(str, args))
    return (done.stdout + done.stderr).strip()


def test_signal_reaches_trap_in_other_session(exe: Path) -> None:
    """別の端末の zsh へ送ったシグナルで、相手の trap が走ること。送信元がサブシェルやパイプの中でも同じ。"""
    forms = {
        "USR1": "kill -USR1 $1; print $?",
        "HUP": "( kill -HUP $1; print $? )",
        "INT": "print x | { read; kill -INT $1; print $? } | cat",
        "TERM": "kill -TERM $1 & wait $!; print $?",
    }
    with Peer(exe, DAEMON) as peer:
        pid = int(peer.wait_line("pid "))
        check(pid, peer.pid)
        check(send(exe, "kill -0 $1; print $?", pid), "0")
        for sig, script in forms.items():
            check(send(exe, script, pid), "0")
            peer.wait_line(f"got {sig}")
        check(peer.proc.wait(10), 7)
        check(send(exe, "kill -0 $1", pid).split(":")[-1].strip(), "no such process")


def test_signal_needs_exact_pid(exe: Path) -> None:
    """実在しない番号への kill が失敗し、番号の近いプロセスへ届かないこと。zsh の子と、外で起動したものの両方で見る。"""
    script = """integer base=$1 pid
    for pid in $(( base + 1 )) $(( base + 2 )) $(( base + 3 )); do
        kill -0 $pid; print $?; kill -KILL $pid; print $?
    done 2>/dev/null
    kill -0 $base; print $?; kill -KILL $base; print $?"""
    expected = ["1"] * 6 + ["0", "0"]
    waiting = [sys.executable, "-c", "input()"]
    with subprocess.Popen(
        waiting, stdin=subprocess.PIPE, creationflags=NO_WINDOW
    ) as outside:
        check(send(exe, script, outside.pid).split(), expected)
        check(outside.wait(10), 137)
    own = '$PY -c "import time; time.sleep(30)" & 1=$!\n'
    done = send(exe, own + script + "; wait $base; print $?", 0)
    check(done.split(), [*expected, "137"])


def test_signal_reaches_subshell_in_other_session(exe: Path) -> None:
    """別の端末のサブシェルと、その中で起動した zsh へも届くこと。"""
    script = """
( trap 'print sub USR1; exit 3' USR1; print sub $sysparams[pid]; while :; do sleep 0.02; done ) & a=$!
$ZSH_EXE -fc 'trap "print nested USR1; exit 4" USR1; print nested $$; while :; do sleep 0.02; done' & b=$!
wait $a; print status $?; wait $b; print status $?; exit 4
"""
    with Peer(exe, "zmodload zsh/system" + script) as peer:
        targets = [int(peer.wait_line("sub ")), int(peer.wait_line("nested "))]
        check(send(exe, "kill -USR1 $1 $2; print $?", *targets), "0")
        check(peer.proc.wait(10), 4)
        got = sorted(s for s in peer.lines() if "USR1" in s or "status" in s)
        check(got, ["nested USR1", "status 3", "status 4", "sub USR1"])


def test_untrapped_signal_ends_other_session(exe: Path) -> None:
    """trap の無い zsh は、別の端末からのシグナルで 128 + 番号として終わること。"""
    for sig, code in (("TERM", 143), ("KILL", 137)):
        with Peer(exe, "print pid $$; while :; do sleep 0.02; done") as peer:
            peer.wait_line("pid ")
            check(send(exe, f"kill -{sig} $1; print $?", peer.pid), "0")
            check(peer.proc.wait(10), code)


def test_stop_and_continue_other_session(exe: Path) -> None:
    """別の端末の zsh と、そこで動く外部プログラムを止めて再開できること。"""
    ticker = "import time\nwhile 1: print('py', flush=True); time.sleep(.02)"
    script = f"""
$PY -c "{ticker}" & print ext $!
trap 'print got USR1' USR1
print pid $$; while :; do print zsh; sleep 0.02; done
"""
    with Peer(exe, script) as peer:
        targets = {
            "zsh": int(peer.wait_line("pid ")),
            "py": int(peer.wait_line("ext ")),
        }
        peer.adopt(targets["py"])
        peer.wait_line("py")
        for name, pid in targets.items():

            def count():
                return peer.lines().count(name)

            check(send(exe, "kill -STOP $1; print $?", pid), "0")
            time.sleep(0.2)
            stopped = count()
            time.sleep(0.4)
            check(count(), stopped)
            check(send(exe, "kill -0 $1; print $?", pid), "0")
            if name == "zsh":
                check(send(exe, "kill -USR1 $1; print $?", pid), "0")
            check(send(exe, "kill -CONT $1; print $?", pid), "0")
            until(lambda: count() > stopped, f"{name} が再開しない")
        peer.wait_line("got USR1")
        check(send(exe, "kill -TERM $1; print $?", targets["py"]), "0")


def test_signal_process_group_in_other_session(exe: Path) -> None:
    """別の端末のプロセスグループ全体へ送れること。"""
    script = """
setopt monitor
{ ( trap 'print a TERM; exit' TERM; print ready >&2; while :; do sleep 0.02; done ) |
  ( trap 'cat; print b TERM; exit' TERM; print ready >&2; while :; do sleep 0.02; done ) } &
print pgid $!
wait
"""
    with Peer(exe, script) as peer:
        until(lambda: peer.lines().count("ready") >= 2, "ジョブが始まらない")
        pgid = int(peer.wait_line("pgid "))
        check(send(exe, "kill -0 -- -$1; print $?", pgid), "0")
        check(send(exe, "( kill -TERM -- -$1; print $? )", pgid), "0")
        until(lambda: {"a TERM", "b TERM"} <= set(peer.lines()), "全員には届かない")
        peer.proc.wait(10)
        check(
            send(exe, "kill -0 -- -$1", pgid).split(":")[-1].strip(), "no such process"
        )


SLEEPER = "import subprocess,sys,os,time;p=subprocess.Popen([sys.executable,'-c','import time;time.sleep(60)']);print('inner',os.getpid(),p.pid,flush=True);time.sleep(60)"


def test_exec_wrapper_takes_program_along(exe: Path) -> None:
    """exec した zsh や $! を止めると、中身のプログラムとその子も止まること。入れ物だけの強制終了でも同じ。"""
    scripts = {
        "exec": "print pid $$; exec $PY -c $SLEEPER",
        "background": "$PY -c $SLEEPER & print pid $!; wait",
        "nested": "$ZSH_EXE -fc 'print pid $$; exec $PY -c $SLEEPER'; :",
    }
    killers = {
        "kill": lambda pid: check(send(exe, "kill $1; print $?", pid), "0"),
        "taskkill": lambda pid: check(terminate(identify(pid)), True),
    }
    for how, script in scripts.items():
        for tool, killer in killers.items():
            with Peer(exe, script, SLEEPER=SLEEPER) as peer:
                inner = [int(p) for p in peer.wait_line("inner ").split()]
                pid = int(peer.wait_line("pid "))
                programs = peer.adopt(pid, *inner)
                check([alive(p) for p in programs], [True] * 3)
                killer(pid)

                def left():
                    return [p for p in programs if alive(p)]

                until(lambda: not left(), f"{how} を {tool} で止めても残る", 5)


def test_killed_shell_keeps_its_jobs(exe: Path) -> None:
    """入れ子の zsh が強制終了されても、kill -9 と同じくその zsh が起動したジョブは残ること。"""
    script = "$ZSH_EXE -fc '$PY -c \"import time;time.sleep(60)\" & print job $!; print pid $$; while :; do sleep 0.02; done'; print end; sleep 5"
    with Peer(exe, script) as peer:
        job = int(peer.wait_line("job "))
        program, shell = peer.adopt(job, int(peer.wait_line("pid ")))
        terminate(shell)
        peer.wait_line("end")
        time.sleep(0.5)
        check(alive(program), True)
        check(send(exe, "kill $1; print $?", job), "0")
        until(lambda: not alive(program), "ジョブが止まらない")


def test_killed_orphan_is_not_alive(exe: Path) -> None:
    """親を失ったジョブが強制終了されたら、同じ端末からも別の端末からも「居ない」と分かること。"""
    script = """
( ( while :; do sleep 0.02; done ) & print orphan $! )
zmodload zsh/zselect
until [[ -e $LOG.go ]]; do zselect -t 2; done
kill -0 ${"$(<$LOG)"##* } 2>/dev/null; print same $?
sleep 5
"""
    with Peer(exe, script) as peer:
        pid = int(peer.wait_line("orphan "))
        check(send(exe, "kill -0 $1; print $?", pid), "0")
        terminate(*peer.adopt(pid))
        Path(f"{peer.log}.go").touch()
        check(peer.wait_line("same "), "1")
        check(send(exe, "kill -0 $1", pid).split(":")[-1].strip(), "no such process")


def test_unreachable_session_is_an_error(exe: Path) -> None:
    """シグナルを伝えられない相手 (Broker を失った zsh) では、trap を飛ばして殺さず失敗すること。"""
    with Peer(exe, DAEMON.replace("sleep 0.02", ":")) as peer:
        peer.wait_line("pid ")
        windows_broker.kill_broker(peer.process)
        reply = send(exe, "kill -HUP $1; print $?; kill -0 $1; print $?", peer.pid)
        check(reply.split("\n")[:2], ["1", "0"])
        check("failed: function not implemented" in reply, True)
        check(peer.proc.poll(), None)
        check(send(exe, "kill -KILL $1; print $?", peer.pid), "0")
        check(peer.proc.wait(10), 137)


def test_lower_privilege_is_refused(exe: Path) -> None:
    """権限の低い zsh から送ったシグナルは、存在確認も含めて権限エラーになり、相手に影響しないこと。"""
    script = "for s in 0 USR1 TERM KILL; do kill -$s $1; print $?; done; ( kill -HUP $1; print $? )"
    with Peer(exe, DAEMON) as peer, work_dir() as work:
        peer.wait_line("pid ")
        out = Path(work, "out")
        run_with_low_integrity([str(exe), "-fc", script, "low", str(peer.pid)], out)
        text = out.read_text("utf-8")
        check((text.count("not permitted"), text.count("1\n")), (5, 5))
        time.sleep(0.2)
        check((peer.proc.poll(), [s for s in peer.lines() if "got" in s]), (None, []))


def test_disowned_jobs_survive_terminal_close(exe: Path) -> None:
    """端末を閉じても disown したジョブが動き続け、コマンドを起動でき、別の端末から止められること。"""
    from conpty import K32, Session

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        log = Path(work, "log").as_posix()
        env = os.environ | {"PY": Path(sys.executable).as_posix(), "LOG": log}
        env |= {
            "FREE": "import ctypes,time;ctypes.windll.kernel32.FreeConsole();time.sleep(60)"
        }
        loop = "( trap 'print bye >> $LOG; exit' TERM; while :; do $PY -c 'print(1)' > $LOG.n; print tick >> $LOG; done ) &!"
        s = Session(str(exe), ["-f", "-i"], env=env, cwd=work)
        s.wait(r"[%#]\s", 20)
        shell = identify(s.pid)
        s.send(f"{loop}; print loop=$!; $PY -c $FREE &!\r")
        s.wait(r"loop=\d+", 20)
        s.send("print free=$!\r")
        s.wait(r"free=\d+", 20)
        pids = [int(re.search(rf"{k}=(\d+)", s.text())[1]) for k in ("loop", "free")]
        jobs = [identify_program(p, shell.born) for p in pids]

        def ticks():
            return (
                Path(log).read_text("utf-8").count("tick") if Path(log).exists() else 0
            )

        try:
            until(lambda: ticks() > 0, "ループが始まらない")
            time.sleep(0.5)
            # 残るジョブが端末への接続を持つため、出力の読み取り側はジョブが終わるまで閉じられない
            K32.ClosePseudoConsole(s._pc)
            s._pc = None
            check(s.exit_code() is None, False)
            before = ticks()
            until(
                lambda: ticks() > before + 2, "端末を閉じた後にコマンドを起動できない"
            )
            check([alive(p) for p in jobs], [True, True])
            check(send(exe, "kill $1 $2; print $?", *pids), "0")
            until(lambda: not any(map(alive, jobs)), "別の端末から止められない")
            check(Path(log).read_text("utf-8").endswith("bye\n"), True)
        finally:
            for job in jobs:
                terminate(job)
            s.close()


SESSION_LOOP = """
trap 'print bye >> $LOG; exit' TERM
print pid=$$ >> $LOG
while :; do $PY -c 'print(1)' > $LOG.n; print tick >> $LOG; done
"""


def read_log(path: Path) -> str:
    return path.read_text("utf-8") if path.exists() else ""


def session_leader(log: Path) -> int:
    """SESSION_LOOP が動き出すのを待ち、記録された PID を返す。"""
    until(lambda: "tick" in read_log(log), "setsid したループが始まらない")
    return int(re.search(r"pid=(\d+)", read_log(log))[1])


def check_still_working(log: Path) -> None:
    before = read_log(log).count("tick")
    until(
        lambda: read_log(log).count("tick") > before + 2,
        "setsid したループがコマンドを起動できない",
    )


def test_setsid_survives_terminal_close(exe: Path) -> None:
    """setsid で起動した zsh が、端末を閉じても動き続け、コマンドを起動でき、別の端末から止められること。"""
    from conpty import K32, Session

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        prompt_log, script_log = Path(work, "prompt"), Path(work, "script")
        exec_log = Path(work, "exec")
        logs = (prompt_log, script_log, exec_log)
        Path(work, "loop.zsh").write_text(SESSION_LOOP, "utf-8", newline="\n")
        Path(work, "outer.zsh").write_text(
            f"LOG={script_log.as_posix()} setsid $ZSH -f loop.zsh; print finished=$?",
            "utf-8",
            newline="\n",
        )
        # exec で setsid になった入れ子の zsh は、端末を閉じた通知を OS から直接受け取る
        nested = f"LOG={exec_log.as_posix()} $ZSH -fc 'exec setsid $ZSH -f loop.zsh'"
        Path(work, "nested.zsh").write_text(
            nested + "; print finished=$?", "utf-8", newline="\n"
        )
        env = os.environ | {
            "PY": Path(sys.executable).as_posix(),
            "ZSH": exe.as_posix(),
            "LOG": prompt_log.as_posix(),
        }
        s = Session(str(exe), ["-f", "-i"], env=env, cwd=work)
        jobs = []
        try:
            s.wait(r"[%#]\s", 20)
            # プロンプトからはすぐに戻り、背景のスクリプトの中では終わるまで待つ
            s.send("setsid $ZSH -f loop.zsh; print returned=$?\r")
            check(s.wait(r"returned=0", 20), True)
            s.send("$ZSH -f outer.zsh &!\r")
            s.send("$ZSH -f nested.zsh\r")
            pids = [session_leader(log) for log in logs]
            jobs = [identify(pid) for pid in pids]
            check("finished=" in s.text(), False)
            K32.ClosePseudoConsole(s._pc)
            s._pc = None
            check(s.exit_code() is None, False)
            for log in logs:
                check_still_working(log)
            check(send(exe, "kill $1 $2 $3; print $?", *pids), "0")
            until(lambda: not any(map(alive, jobs)), "別の端末から止められない")
            for log in logs:
                check(read_log(log).endswith("bye\n"), True)
        finally:
            for job in jobs:
                terminate(job)
            s.close()


def test_setsid_survives_headless_kill(exe: Path) -> None:
    """--headless の zsh が強制終了されると子孫も終わるが、setsid で始めたものは、待っている場合も残ること。"""
    for option in ("-f", ""):
        check_survives_headless_kill(exe, option)


def check_survives_headless_kill(exe: Path, option: str) -> None:
    with work_dir() as work:
        log = Path(work, "log")
        Path(work, "loop.zsh").write_text(SESSION_LOOP, "utf-8", newline="\n")
        env = {"PY": Path(sys.executable).as_posix(), "ZSH": exe.as_posix()}
        env |= {"LOG": log.as_posix()}
        starter = subprocess.Popen(
            [
                str(exe),
                "--headless",
                "-fc",
                f"setsid {option} $ZSH -f loop.zsh; sleep 60",
            ],
            cwd=work,
            env=os.environ | env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            creationflags=NO_WINDOW,
        )
        job = None
        try:
            pid = session_leader(log)
            job = identify(pid)
            starter.kill()
            starter.wait(10)
            check_still_working(log)
            check(send(exe, "kill $1; print $?", pid), "0")
            until(lambda: not alive(job), "setsid したループが止まらない")
        finally:
            starter.kill()
            if job:
                terminate(job)


def test_setsid_kill_takes_program_along(exe: Path) -> None:
    """待っている setsid を kill -9 すると、新しいセッションで動くプログラムも残らないこと。"""
    with work_dir() as work:
        script = r"""cd $D; setsid $PY -c "$P" & p=$!; while [[ ! -s pid ]] sleep 0.05
        kill -9 $p; wait $p; print $? $(<pid)"""
        program = (
            "import os,time;open('pid','w').write(str(os.getpid()));time.sleep(60)"
        )
        done = zsh(exe, "-fc", script, D=work, P=program)
        code, pid = done.stdout.split()
        check(code, "137")
        until(lambda: identify(int(pid)) is None, "プログラムが残っている")


def test_setsid_keeps_limits(exe: Path) -> None:
    """ulimit の上限が、新しいセッションのプログラムにも効くこと。"""
    script = """(ulimit -v 200000; setsid $PY -c 'bytearray(400 << 20)' 2>/dev/null; print $?)
    (ulimit -v 200000; setsid $ZSH -fc "$PY -c 'bytearray(400 << 20)'" 2>/dev/null; print $?)
    setsid $PY -c 'bytearray(400 << 20)'; print $?"""
    done = zsh(exe, "-fc", script, ZSH=exe.as_posix())
    check(done.stdout.split(), ["1", "1", "0"])


def broker_of(pid: int) -> int:
    """setsid で始めたセッションの Broker の PID を返す。"""
    table = shmdump.open_table(pid)
    try:
        return table.broker_pid
    finally:
        shmdump.close_table(table)


def test_setsid_without_brokers(exe: Path) -> None:
    """どちらの Broker が強制終了されても、待っている setsid へのシグナルがコマンドに届くこと。"""
    program = "import os,time;print(os.getpid(),flush=True);time.sleep(60)"
    cases = (
        (True, "KILL", ""),
        (False, "TERM", ""),
        # CPU 時間の上限があると、終了の待ち方が変わる
        (False, "TERM", "ulimit -t 100; "),
    )
    for owner, sig, limit in cases:
        with work_dir() as work:
            script = (
                limit
                + r"""cd $D; setsid $PY -c "$P" > pid & print $! $$ > waiter
            read x; $PY -c pass; kill -$1 $!; wait $!; print $?"""
            )
            starter = subprocess.Popen(
                [str(exe), "-fc", script, "zsh", sig],
                env=os.environ
                | {"PY": Path(sys.executable).as_posix(), "D": work, "P": program},
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                creationflags=NO_WINDOW,
            )
            inner = None
            try:
                until(
                    lambda: read_log(Path(work, "pid")).strip(),
                    "プログラムが始まらない",
                )
                inner = identify(int(read_log(Path(work, "pid"))))
                shell = int(read_log(Path(work, "waiter")).split()[1])
                session = shell if owner else session_root_of(inner.pid)
                broker = identify(broker_of(session))
                check(terminate(broker), True)
                until(lambda: not alive(broker), "Broker が終わらない")
                out, _ = starter.communicate(b"\n", timeout=20)
                check(out.split(), [b"137" if owner else b"143"])
                until(lambda: not alive(inner), "プログラムが残っている")
            finally:
                starter.kill()
                if inner:
                    terminate(inner)


def test_setsid_without_broker_in_shell(exe: Path) -> None:
    """新しいセッションの zsh が外部コマンドを使わずに待っている間に Broker が落ちても、シグナルが届くこと。"""
    with work_dir() as work:
        body = """zmodload zsh/zselect; trap 'print term; exit 5' TERM; print $$ > leader
        while :; do zselect -t 100; done"""
        Path(work, "lead.zsh").write_text(body, "utf-8", newline="\n")
        script = "cd $D; setsid $ZSH -f lead.zsh & read x; kill $!; wait $!; print $?"
        starter = subprocess.Popen(
            [str(exe), "-fc", script],
            env=os.environ | {"ZSH": exe.as_posix(), "D": work},
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            creationflags=NO_WINDOW,
        )
        leader = None
        try:
            log = Path(work, "leader")
            until(lambda: read_log(log).endswith("\n"), "スクリプトが始まらない")
            leader = identify(int(read_log(log)))
            broker = identify(broker_of(leader.pid))
            check(terminate(broker), True)
            until(lambda: not alive(broker), "Broker が終わらない")
            out, _ = starter.communicate(b"\n", timeout=20)
            check(out.split(), [b"term", b"5"])
        finally:
            starter.kill()
            if leader:
                terminate(leader)


def test_stopped_setsid_keeps_command(exe: Path) -> None:
    """待っている setsid を STOP したままスクリプトが終わっても、コマンドに HUP が届かないこと。"""
    with work_dir() as work:
        script = r"""cd $D
        setsid $ZSH -fc "trap 'print hup > r; exit' HUP; print up > up; sleep 1; print done > r" & p=$!
        while [[ ! -s up ]] sleep 0.05; kill -STOP $p; sleep 0.1"""
        zsh(exe, "-fc", script, D=work, ZSH=exe.as_posix())
        result = Path(work, "r")
        until(lambda: read_log(result).endswith("\n"), "コマンドが終わらない")
        check(read_log(result), "done\n")


def session_root_of(program: int) -> int:
    """プログラムを動かしている、setsid の新しいセッションの代表の PID を返す。"""
    for entry in shmdump.live_zsh():
        if "--winzsh-session" not in (entry["CommandLine"] or ""):
            continue
        table = shmdump.open_table(entry["ProcessId"])
        if not table:
            continue
        found = any(s.win32_exec_pid == program for s in shmdump.slots_of(table))
        shmdump.close_table(table)
        if found:
            return entry["ProcessId"]
    raise AssertionError("setsid のセッションが見つからない")


def test_setsid_has_no_terminal_anywhere(exe: Path) -> None:
    """間に別のプログラムを挟んだ zsh も、標準入出力を閉じて始めた zsh も、見えないコンソールで入力を待たないこと。"""
    with work_dir() as work:
        body = "{ : < /dev/tty } 2>/dev/null; print tty=$?"
        Path(work, "t.zsh").write_text(body, "utf-8", newline="\n")
        script = r"""cd $D; setsid cmd.exe /c "$ZSH -f t.zsh"
        setsid $PY -c 'import subprocess,sys;subprocess.run(sys.argv[1:])' $ZSH -f t.zsh
        cmd.exe /c "$ZSH -f t.zsh"
        setsid $ZSH -fc '[[ -t 0 || -t 1 ]]; print tty=$? > r; read x; print eof=$? >> r' <&- >&-; print "$(<r)" """
        script = script.replace("$ZSH -f t", "zsh.exe -f t")
        done = zsh(
            exe,
            "-fc",
            script,
            D=work,
            ZSH=exe.as_posix(),
            PATH=f"{exe.parent};{os.environ['PATH']}",
        )
        check(done.stdout.split(), ["tty=1", "tty=1", "tty=0", "tty=1", "eof=1"])


def test_setsid_has_no_terminal_after_leader(exe: Path) -> None:
    """setsid で始めたプログラムが先に終わっても、残った子から起動した zsh が、見えないコンソールを端末とみなさないこと。"""
    with work_dir() as work:
        body = "{ : < /dev/tty } 2>/dev/null; print tty=$? > r"
        Path(work, "t.zsh").write_text(body, "utf-8", newline="\n")
        child = "import subprocess,sys,time;time.sleep(1);subprocess.run(sys.argv[1:])"
        leader = "import subprocess,sys;subprocess.Popen([sys.executable,'-c',*sys.argv[1:]])"
        script = 'cd $D; setsid $PY -c "$L" "$C" zsh.exe -f t.zsh; print $?'
        path = f"{exe.parent};{os.environ['PATH']}"
        done = zsh(exe, "-fc", script, D=work, L=leader, C=child, PATH=path)
        check(done.stdout.split(), ["0"])
        result = Path(work, "r")
        until(lambda: result.exists() and read_log(result), "zsh が始まらない")
        check(read_log(result), "tty=1\n")


def test_setsid_passes_environment_as_is(exe: Path) -> None:
    """unset した HOME などが、setsid の先で復活しないこと。"""
    show = "import os;print([os.environ.get(n) for n in ('HOME','TERM','USER')])"
    script = 'unset HOME TERM USER LOGNAME; $PY -c "$S"; setsid $PY -c "$S"'
    done = zsh(exe, "-fc", script, S=show)
    direct, through = done.stdout.splitlines()
    check(through, direct)


def test_setsid_from_terminal_has_no_console(exe: Path) -> None:
    """端末につながった標準入出力は新しいセッションに渡らず、入力は EOF になり、待ち続けないこと。"""
    from conpty import Session

    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        body = "read x; print eof=$? > r; [[ -t 0 || -t 1 || -t 2 ]]; print tty=$? >> r"
        Path(work, "body.zsh").write_text(body, "utf-8", newline="\n")
        env = os.environ | {"ZSH": exe.as_posix()}
        s = Session(str(exe), ["-f", "-i"], env=env, cwd=work)
        try:
            s.wait(r"[%#]\s", 20)
            s.send("setsid -w $ZSH -f body.zsh; print waited=$?; print r=$(<r)\r")
            check(s.wait(r"r=eof=1\s+tty=1", 20), True)
            check("waited=0" in s.text(), True)
        finally:
            s.close()


def test_helper_stops_only_the_same_process(exe: Path) -> None:
    """検査の補助が、PID が同じでも作成時刻や実行ファイルの違うプロセスを止めないこと。"""
    with Peer(exe, "sleep 30 & print pid $$; wait") as peer:
        peer.wait_line("pid ")
        real = peer.process
        others = [
            dataclasses.replace(real, born=real.born - 1),
            dataclasses.replace(real, image=sys.executable),
        ]
        check([alive(p) or terminate(p) for p in others], [False, False])
        check([descendants(p) for p in others], [[], []])
        check(all(p.born >= real.born for p in descendants(real)), True)
        check(peer.proc.poll(), None)
        check((terminate(real), peer.proc.wait(10)), (True, 1))
    try:
        identify_program(os.getpid(), identify(os.getpid()).born + 1)
    except AssertionError:
        return
    raise AssertionError("検査より前に作られたプロセスを受け入れた")


def test_broker_restart(exe: Path) -> None:
    """Spawn Broker が落ちても、起動し直して外部コマンドを使い続けられること。"""
    for part in windows_broker.CHECKS:
        run_part(part, exe)


def test_pipe_names_and_access(exe: Path) -> None:
    """パイプに推測できる名前を付けず、別の利用者に開かせないこと。"""
    for part in windows_pipes.CHECKS:
        run_part(part, exe)


def test_console_shutdown_events(exe: Path) -> None:
    """端末のクローズ・ログオフ・シャットダウンの通知が trap へ届くこと。"""
    for part in windows_close.CHECKS:
        run_part(part, exe)


def test_clipboard(exe: Path) -> None:
    """/dev/clipboard (tests/windows_clipboard.py を、利用者のクリップボードから隔離して動かす)。"""
    code, out = windows_clipboard.run_all(exe)
    print(out, end="")
    check(code, 0)


def run_script(module: ModuleType, exe: Path) -> None:
    """別ファイルの検査をまとめて動かし、失敗したときはその出力を添えて報告する。"""
    done = subprocess.run(
        [sys.executable, str(Path(module.__file__)), str(exe)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
        creationflags=NO_WINDOW,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    for line in done.stdout.splitlines():
        if line.startswith("SKIP"):
            print(line)


def test_basic_features(exe: Path) -> None:
    """デバイス、ネットワーク上のパス、シバン、FD の引き継ぎ (tests/windows_basics.py)。"""
    run_script(windows_basics, exe)


def test_folder_watch(exe: Path) -> None:
    """zsh/win/watch (tests/windows_watch.py)。"""
    run_script(windows_watch, exe)


def test_program_signals(exe: Path) -> None:
    """外部プログラムへの INT・HUP・TERM (tests/windows_notify.py)。"""
    run_script(windows_notify, exe)


def test_fifo_files(exe: Path) -> None:
    """mkfifo で作る FIFO (tests/windows_mkfifo.py)。"""
    run_script(windows_mkfifo, exe)


def test_file_operations(exe: Path) -> None:
    """リンク・読み取り専用・名前の扱い (tests/windows_files.py)。"""
    run_script(windows_files, exe)


def test_poll_and_zpty(exe: Path) -> None:
    """poll と select による待機と、zpty (tests/windows_poll.py)。"""
    run_script(windows_poll, exe)


def test_history_file(exe: Path) -> None:
    """履歴ファイルの読み書き (tests/windows_history.py)。"""
    run_script(windows_history, exe)


def test_process_substitution(exe: Path) -> None:
    """プロセス置換の名前の渡し方と、開かれ方 (tests/windows_procsub.py)。"""
    run_script(windows_procsub, exe)


def test_trace_log(exe: Path) -> None:
    """WINZSH_TRACE (tests/windows_trace.py)。"""
    run_script(windows_trace, exe)


# 使われなかった <(...) の終了、USR1、送信元の終了が重なると、溜めたシグナルを処理する瞬間に次が届きやすい
QUEUED_SIGNALS = """
zmodload zsh/zselect zsh/datetime
once() {
  local got=0 n=0
  : <(print unread)
  repeat $1 :
  trap '(( got++ ))' USR1
  ( kill -USR1 $$ ) &
  while (( ! got )); do
    zselect -t 1; (( ++n < 500 )) || { print "$i 回目の USR1 が消えた"; exit 1 }
  done
  wait; trap - USR1
}
i=0; end=$(( EPOCHREALTIME + 15 ))
while (( EPOCHREALTIME < end )); do (( i++ )); once $(( RANDOM % 60 )); done
"""


@contextlib.contextmanager
def few_cpus(count: int):
    """この間に起動するプロセスを、先頭の count 個の CPU だけで動かす。"""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.GetCurrentProcess.restype = ctypes.wintypes.HANDLE
    size, handle = ctypes.c_size_t, ctypes.wintypes.HANDLE
    pointer = ctypes.POINTER(size)
    kernel32.GetProcessAffinityMask.argtypes = [handle, pointer, pointer]
    kernel32.SetProcessAffinityMask.argtypes = [handle, size]
    me, before, system = kernel32.GetCurrentProcess(), size(), size()
    kernel32.GetProcessAffinityMask(me, ctypes.byref(before), ctypes.byref(system))
    allowed = [bit for bit in range(64) if before.value >> bit & 1][:count]
    kernel32.SetProcessAffinityMask(me, sum(1 << bit for bit in allowed))
    try:
        yield
    finally:
        kernel32.SetProcessAffinityMask(me, before.value)


def test_queued_signals_are_not_lost(exe: Path) -> None:
    """続けて届いたシグナルが 1 つも消えないこと。

    まれにしか起きないため、CPU を奪い合う状態で並べて繰り返す。
    """
    with few_cpus(4), ThreadPoolExecutor(8) as pool:
        runs = list(pool.map(lambda _: zsh(exe, "-fc", QUEUED_SIGNALS), range(8)))
    check([r.stdout + r.stderr for r in runs if r.returncode], [])


def test_output_ends_with_shell(exe: Path) -> None:
    """切り離したジョブが残っていても、zsh の出力を読む側に EOF が届くこと。"""
    ping = "C:/Windows/System32/ping.exe -n 6 127.0.0.1"
    for job in ("(zselect -t 500)", ping, f"zsh -fc {shlex.quote(ping + ';:')}"):
        started = time.monotonic()
        script = f"zmodload zsh/zselect; {job} </dev/null >/dev/null 2>&1 &!"
        check(zsh(exe, "-fc", script).returncode, 0)
        check(time.monotonic() - started < 3, True)


def test_wait_on_reused_pid(exe: Path) -> None:
    """回収済みの子と同じ PID が再び使われたとき、wait が新しい子の終了状態を返すこと。"""
    script = """
typeset -A seen; integer reused
while (( reused < 5 && SECONDS < 25 )); do
  want=$(( RANDOM % 100 + 1 )); (exit $want) & pid=$!
  if (( ${+seen[$pid]} )); then
    wait $pid; got=$?; (( got == want )) || print "期待 $want 実際 $got"; (( ++reused )); unset "seen[$pid]"
  else
    wait; seen[$pid]=1
  fi
done
print $reused
"""
    # スレッドの番号も PID と同じ表から割り当てられる。大量に作って、PID が一巡するのを早める
    stop = threading.Event()

    def churn() -> None:
        while not stop.is_set():
            threading.Thread(target=int).start()

    thread = threading.Thread(target=churn)
    thread.start()
    try:
        check(zsh(exe, "-fc", script).stdout, "5\n")
    finally:
        stop.set()
        thread.join()


# 開かない stat と開く stat で、同じ結果になるべき操作。書き込み用に開いたままの変更や、置き換えの直後も含める
STAT_SCRIPT = r"""
zmodload zsh/stat; zmodload -F zsh/files b:zf_ln b:zf_mv b:zf_rm b:zf_mkdir b:zf_rmdir
show() {
  local f
  for f; do
    zstat -H st -- $f 2>/dev/null && print -r -- "$f ${(kv)st[(I)(mode|size|nlink|uid)]}" || print -r -- "$f 無し"
    zstat -L -H st -- $f 2>/dev/null && print -r -- "  L ${(kv)st[(I)(mode|size|nlink)]}"
    [[ -e $f ]] && print -n e; [[ -f $f ]] && print -n f; [[ -d $f ]] && print -n d; [[ -x $f ]] && print -n x
    [[ -s $f ]] && print -n s; [[ -w $f ]] && print -n w; [[ -h $f ]] && print -n h; [[ -b $f ]] && print -n b; print
  done
}
work() {
  zf_mkdir -p tree/sub/日本 tree/.dot; print '#!/bin/sh' > tree/script; print text > tree/plain; : > tree/empty.zsh
  print MZ > tree/tool.exe; print x > tree/sub/日本/a.c; zf_ln tree/plain tree/hard
  zf_ln -s sub tree/dirlink; zf_ln -s plain tree/link; zf_ln -s nowhere tree/broken; zf_ln -s loop tree/loop
  show tree tree/ tree/*(ND) tree/tool tree/none tree/none/x tree/plain/ tree/plain/x . / /dev/null C:/ C: tree/dirlink/日本/a.c
  print A **/*(DN); print B **/*(/N); print C **/*(.N); print D **/*(*N); print E **/*(@N); print F **/*(-@N)
  { print G ***/*(N); } 2>/dev/null; print H **/*(xN) - **/*(^xN); print I **/*(TN); print J **/*(-/N) - **/*(-.N); print K tree/*(L0N)
  print L tree/*(Nl2) - tree/*(N.,*) - tree/*(N/F) - tree/*(N/^F); setopt marktypes 2>/dev/null; setopt markdirs; print M **/*(N)
  unsetopt markdirs
  # 変更の直後
  exec {fd}>>tree/plain; print more >&$fd; show tree/plain tree/hard; exec {fd}>&-
  print '#!' > tree/plain; show tree/plain tree/hard; print no > tree/plain; show tree/plain
  zf_rm tree/link; show tree/link; zf_ln -s script tree/link; show tree/link
  zf_rm tree/hard; show tree/plain; zf_mv tree/script tree/plain; show tree/plain tree/script
  zf_rm tree/empty.zsh; zf_mkdir tree/empty.zsh; show tree/empty.zsh; print N **/*(/N)
  cmd.exe /d /c 'echo out> tree\\ext & attrib +r tree\\tool.exe'; show tree/ext tree/tool.exe
  cmd.exe /d /c 'attrib -r tree\\tool.exe & del tree\\ext & rmdir tree\\empty.zsh'; show tree/ext tree/empty.zsh
  zstat -H a tree/plain; exec {fd}<tree/plain; zstat -f $fd -H b; exec {fd}<&-
  for k in device inode nlink size mtime ctime; do [[ $a[$k] = $b[$k] ]] || print 不一致 $k $a[$k] $b[$k]; done
  [[ tree/plain -ef tree/./plain && ! tree/plain -ef tree/tool.exe ]] || print 不一致 ef
}
case $WHERE in
  root) work;; sub) (work);; pipe) work | while read -r l; do print -r -- $l; done;; subst) print -r -- "$(work)";;
esac
"""


def test_stat_without_open(exe: Path) -> None:
    """ファイルを開かない stat が、開いて調べる従来の stat と同じ結果になること (親・サブシェル・パイプの中)。"""
    outputs = []
    for where in ("root", "sub", "pipe", "subst"):
        for legacy in ({}, {"WINZSH_NO_STAT_BY_NAME": "1"}):
            with work_dir() as work:
                script = Path(work, "s.zsh")
                script.write_text(STAT_SCRIPT, "utf-8", newline="\n")
                body = f"cd {shlex.quote(Path(work).as_posix())} && . ./s.zsh"
                done = zsh(exe, "-fc", body, WHERE=where, **legacy)
            check(done.stderr, "")
            check([line for line in done.stdout.splitlines() if "不一致" in line], [])
            outputs.append(done.stdout.replace("  L", "L"))
    check(outputs[0].splitlines()[-2], "tree/empty.zsh 無し")
    for other in outputs[1:]:
        for got, want in zip(other.splitlines(), outputs[0].splitlines()):
            check(got, want)


def test_first_command_waits_for_broker(exe: Path) -> None:
    """起動直後に、サブシェル・パイプ・背景・入れ子の zsh から外部コマンドを使えること。"""
    bodies = {
        "cmd.exe /c echo a": ["a"],
        "(cmd.exe /c echo b)": ["b"],
        "x=$(cmd.exe /c echo c); print $x": ["c"],
        "cmd.exe /c echo d | { read x; print $x; }": ["d"],
        "cmd.exe /c echo e & wait $!; print $?": ["e", "0"],
        "{ cmd.exe /c echo f & cmd.exe /c echo f & cmd.exe /c echo f & wait; }": ["f"]
        * 3,
        'zsh -fc "(cmd.exe /c echo g)"': ["g"],
        "cmd.exe /c ping -n 30 127.0.0.1 >/dev/null & kill $!; wait $!; print $?": [
            "143"
        ],
    }
    for body, want in bodies.items():
        script = f'zsh() {{ {shlex.quote(exe.as_posix())} "$@" }}; {body}'
        for _ in range(5):
            check((body, zsh(exe, "-fc", script).stdout.split()), (body, want))


def test_relative_command_after_cd(exe: Path) -> None:
    """cd した先から、相対パスで外部プログラムを起動できること。同名の別ファイルを起動しないこと。"""
    system32 = Path(os.environ["SYSTEMROOT"], "System32")
    with work_dir() as work:
        sub = Path(work, "a", "b")
        sub.mkdir(parents=True)
        shutil.copy2(system32 / "hostname.exe", sub / "tool.exe")
        shutil.copy2(system32 / "whoami.exe", Path(work, "tool.exe"))
        want = subprocess.run(
            [str(sub / "tool.exe")], capture_output=True, text=True
        ).stdout.split()
        steps = "./tool; ./tool.exe; ../b/tool; x=$(./tool); print $x; (cd ..; b/tool)"
        body = f"cd {shlex.quote(Path(work).as_posix())}; cd a/b; {steps}"
        done = zsh(exe, "-fc", body)
        check(done.stdout.split(), want * 5)
        started = subprocess.run(
            [str(exe), "-fc", "cd a/b; ./tool"],
            cwd=work,
            capture_output=True,
            text=True,
            creationflags=NO_WINDOW,
        )
        check(started.stdout.split(), want)


def test_inherited_pwd_spelling(exe: Path) -> None:
    """PWD や HOME がどの書き方で渡されても、$PWD が C:/ の形になり、cd .. が 1 つ上へ移ること。"""
    script = "print -r -- $PWD; print -P %~; cd ..; print -r -- $PWD; $PY -c "
    script += "'import os; print(os.getcwd()); print(os.environ[\"PWD\"])'"
    with work_dir() as work:
        base = Path(work).resolve()
        place = base / "home" / "p"
        place.mkdir(parents=True)
        drive, rest = place.as_posix().split(":", 1)
        spellings = [str(place), str(place) + "\\", place.as_posix(), str(base)]
        spellings += [f"/{drive.lower()}{rest}", f"{drive.lower()}:{rest}"]
        parent = place.parent.as_posix()
        for pwd in spellings:
            env = os.environ | {"PWD": pwd, "HOME": f"/{drive.lower()}{rest}/none"}
            done = run_with_env(exe, place, script, env)
            here = place.as_posix() + "/" * pwd.endswith("\\")
            want = [here, here, parent, str(place.parent), parent]
            check((pwd, done), (pwd, want))
        env = os.environ | {"HOME": f"/{drive.lower()}{rest}"}
        done = run_with_env(exe, place, "print -r -- $PWD; print -P %~", env)
        check(done, [place.as_posix(), "~"])


def test_home_on_missing_drive(exe: Path) -> None:
    """無いドライブを /z/... の形で指す HOME を、別のドライブのパスに書き換えないこと。"""
    used = ctypes.windll.kernel32.GetLogicalDrives()
    free = [chr(ord("a") + i) for i in range(26) if not used >> i & 1]
    if not free:
        print("    (空いているドライブ文字が無いため省略)")
        return
    home = f"/{free[-1]}/none"
    done = run_with_env(exe, ROOT, "print -r -- $HOME", os.environ | {"HOME": home})
    check(done, [home])


def run_with_env(
    exe: Path, folder: Path, script: str, env: dict[str, str]
) -> list[str]:
    done = subprocess.run(
        [str(exe), "-fc", script],
        cwd=folder,
        env=env | {"PY": Path(sys.executable).as_posix()},
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=30,
        creationflags=NO_WINDOW,
    )
    return done.stdout.splitlines()


def test_prompt_at_drive_root(exe: Path) -> None:
    """ドライブの直下でも、場所を切り詰めるプロンプトの書式が空にならないこと。"""
    script = "cd $1; print -rP -- '%c %C %. %1~ %1/ %2~ %~'"
    for place, short, two in (
        ("C:/", "C:/", "C:/"),
        ("C:/Windows", "Windows", "C:/Windows"),
    ):
        done = zsh(exe, "-fc", script, "zsh", place)
        check(done.stdout.split(), [short] * 5 + [two, place])
    check(zsh(exe, "-fc", "cd C:/; print -P %-1~").stdout, "C:/\n")


def test_restricted_by_name(exe: Path) -> None:
    """r で始まる名前で起動すると、制限付きモードになること。"""
    script = "print $options[restricted]; cd / && print moved"
    for name, want in (
        ("rzsh", "on"),
        ("-rzsh", "on"),
        ("C:\\bin\\rzsh.exe", "on"),
        ("zsh", "off"),
    ):
        done = subprocess.run(
            [name, "-fc", script],
            executable=str(exe),
            capture_output=True,
            text=True,
            timeout=30,
            creationflags=NO_WINDOW,
        )
        moved = ["moved"] if want == "off" else []
        check((name, done.stdout.split()), (name, [want, *moved]))
    with work_dir() as work:
        # 台本の名前は、制限とは関係しない
        Path(work, "run").write_text("#!/bin/zsh -f\nprint $options[restricted]\n")
        body = f"cd {shlex.quote(Path(work).as_posix())}; ./run; {shlex.quote(exe.as_posix())} -f run"
        check(zsh(exe, "-fc", body).stdout.split(), ["off", "off"])


def test_command_lookup(exe: Path) -> None:
    """PATH の検索が、どの形のコマンドも見つけ、無い名前を無いと答えること。置いた直後のものも見つけること。"""
    program = Path(os.environ["SYSTEMROOT"], "System32", "hostname.exe")
    script = """path=($WORK $path); w() { print -r -- ${$(whence -p -- $1):-none} }
for name in tool only batch script text 'odd?' folder miss 'mi*' tool.; do w $name; done
w /usr/bin/env; w late; print '#!/bin/sh' > $WORK/late; w late; rm $WORK/late; w late"""
    with work_dir() as work:
        folder = Path(work).resolve()
        shutil.copy(program, folder / "tool.exe")
        shutil.copy(program, folder / "only.com")
        (folder / "batch.cmd").write_text("@echo off\n")
        (folder / "script").write_text("#!/bin/sh\n")
        (folder / "text").write_text("plain\n")
        (folder / "folder").mkdir()
        # zsh は、使えない文字を私用領域の文字に置き換えて保存する
        (folder / "odd\uf03f").write_text("#!/bin/sh\n")
        script = "zmodload -F zsh/files b:rm\n" + script
        done = zsh(exe, "-fc", script, WORK=folder.as_posix())
    base = folder.as_posix() + "/"
    found = [base + name for name in ("tool", "only", "batch", "script")]
    want = [*found, "none", base + "odd?", "none", "none", "none"]
    lines = done.stdout.splitlines()
    check(lines[:9], want)
    check(lines[10:], ["/usr/bin/env", "none", base + "late", "none"])


def test_command_in_unlistable_folder(exe: Path) -> None:
    """一覧を禁止したフォルダでも、開けるコマンドは見つかること。"""
    program = Path(os.environ["SYSTEMROOT"], "System32", "hostname.exe")
    user = f"{os.environ['USERDOMAIN']}\\{os.environ['USERNAME']}"
    with work_dir() as work:
        folder = Path(work, "closed")
        folder.mkdir()
        shutil.copy(program, folder / "tool.exe")
        change = ["icacls", str(folder)]
        deny = [*change, "/deny", f"{user}:(RD)"]
        subprocess.run(deny, check=True, capture_output=True)
        try:
            script = "path=($WORK $path); whence -p tool"
            done = zsh(exe, "-fc", script, WORK=folder.as_posix())
        finally:
            subprocess.run([*change, "/remove:d", user], capture_output=True)
        check(done.stdout, folder.as_posix() + "/tool\n")


def test_backported_fixes(exe: Path) -> None:
    """本家の master から先取りした修正。Linux の zsh 5.9.1 でも起きるため、突き合わせの検査には置けない。"""
    for script, want in (
        ("functions[f]='print 出力'; functions[g]=$functions[f]; f; g", "出力 出力"),
        ("functions=(f 'print 漢字'); f", "漢字"),
        ("( : | : & (print last) ); print $?", "last 0"),
        ("x=$( : | : & (print last) ); print $? $x", "0 last"),
        (
            f"{shlex.quote(exe.as_posix())} -fc ': | : & (print last)'; print $?",
            "last 0",
        ),
        (
            "typeset -T V v=(a b a); f() { local -i v=1; typeset -gU V }; f; print $v",
            "a b",
        ),
        (
            "f() { local -h path=x; typeset -gU PATH }; PATH=/a:/b:/a; f; print $PATH",
            "/a:/b",
        ),
    ):
        done = zsh(exe, "-fc", script)
        check((script, done.stdout.split()), (script, want.split()))


def test_cwd_is_free_after_exit(exe: Path) -> None:
    """zsh が終わった直後に、作業フォルダを消せること。"""
    for _ in range(20):
        work = tempfile.mkdtemp()
        subprocess.run([str(exe), "-fc", ":"], cwd=work, creationflags=NO_WINDOW)
        try:
            os.rmdir(work)
        except OSError as err:
            raise AssertionError(err) from err


def test_cwd_is_free_after_subshell(exe: Path) -> None:
    """サブシェルが終わった直後に、その作業フォルダを親が消せること。"""
    script = """zmodload -m -F zsh/files 'b:zf_*'
repeat 40; do
  zf_mkdir d; (cd d); zf_rm -r d || sleep 0.1
  zf_mkdir -p d; (cd d; print x | cat >/dev/null); zf_rm -r d || sleep 0.1
done"""
    with work_dir() as work:
        done = zsh(exe, "-fc", f"cd {shlex.quote(Path(work).as_posix())}\n{script}")
    check(done.stderr, "")


def test_tools_hand_over_to_external(exe: Path) -> None:
    """小道具が、対応しない指定・command・disable のとき、同名の外部コマンドを実行すること。"""
    body = """path=($PWD $path)
tee --unknown </dev/null; command tee 1 </dev/null; disable tee; tee 2 </dev/null; enable tee
print -r -- in | tee; (tee --unknown </dev/null) | cat
path=(); flock --unknown; print rc=$?"""
    with work_dir() as work:
        Path(work, "tee.cmd").write_text("@echo external %*\r\n", "utf-8")
        done = zsh(exe, "-fc", f"cd {shlex.quote(Path(work).as_posix())}\n{body}")
    lines = [line.rstrip() for line in done.stdout.splitlines()]
    check(
        lines,
        ["external --unknown", "external 1", "external 2", "in", "external --unknown"]
        + ["rc=64"],
    )
    check("flock" in done.stderr, True)


def test_timeout_of_windows_and_gnu(exe: Path) -> None:
    """timeout が、GNU の書き方では時間を限り、Windows の書き方では timeout.exe を実行すること。"""
    body = """timeout '/?' >/dev/null; print $?
timeout /t 0 >/dev/null 2>&1; print $?
timeout 0.3 $PY -c 'import time; time.sleep(20)'; print $?
(timeout 0.3 $PY -c 'import time; time.sleep(20)'; print $?) | cat
timeout 9 $PY -c 'raise SystemExit(7)'; print $?"""
    windows = subprocess.run(
        ["timeout.exe", "/t", "0"],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        creationflags=NO_WINDOW,
    )
    done = zsh(exe, "-fc", body)
    check(done.stdout.split(), ["0", str(windows.returncode), "124", "124", "7"])


# 動いている間、引数のファイルに書き続ける。止め損ねても、しばらくすると終わる
HEARTBEAT = """
import sys, time
for _ in range(200):
    with open(sys.argv[1], "a") as file: file.write(".")
    time.sleep(0.05)
"""


def test_timeout_stops_programs_of_nested_zsh(exe: Path) -> None:
    """時間切れで、入れ子の zsh や bash が起動した外部プログラムも止まり、呼び出し元と、同じパイプラインの相手は残ること。"""
    timed = "timeout 1 $ZSH_EXE -f"
    cases = {
        "script": ("", f"{timed} job.zsh"),
        "job of its own": ("", f"setopt monitor; {timed} job.zsh"),
        "pipeline": ("", f"{timed} job.zsh | {{ cat; print -n 'peer '; }}"),
        "substitution": ("", f"x=$({timed} job.zsh)"),
        "with lock": (
            "",
            f"zmodload zsh/system; zsystem flock job.zsh; {timed} job.zsh",
        ),
        "background job": ("&; wait", f"{timed} job.zsh"),
        "deeper": ("", f"{timed} -c '$ZSH_EXE -f job.zsh; :'"),
        "killed": ("", "timeout -s KILL 1 $ZSH_EXE -f job.zsh"),
        # MSYS は、許されていれば子を Job の外で起動する。zsh の表にも載らないため、シグナルが届かない
        "bash": ("", 'timeout 1 $SH -c "$SH_JOB"'),
        "bash in zsh": ("", f'{timed} -c "$ZSH_JOB"'),
        "bash in another session": ("", 'timeout 1 $SH -c "$OUTER_JOB"'),
    }
    for name, (suffix, line) in cases.items():
        with work_dir() as work:
            beat = Path(work, "beat")
            # 出力先を手放させ、止め損ねたプログラムの終了を待たずに調べる
            job = f'$PY -c "$HEARTBEAT" beat >/dev/null 2>&1 {suffix}\nprint never >> beat'
            Path(work, "job.zsh").write_text(job, "utf-8", newline="\n")
            env = {
                "HEARTBEAT": HEARTBEAT,
                "ZSH_EXE": exe.as_posix(),
                "SH": (test_compat.find_msys_bin() / "sh.exe").as_posix(),
                "SH_JOB": '"$PY" -c "$HEARTBEAT" beat >/dev/null 2>&1; echo never >> beat',
                "ZSH_JOB": '$SH -c "$SH_JOB"; print never >> beat',
                "OUTER_JOB": '"$ZSH_EXE" -fc "$ZSH_JOB"; echo never >> beat',
            }
            place = shlex.quote(Path(work).as_posix())
            done = zsh(exe, "-fc", f"cd {place}\n{line}\nprint alive", **env)
            seen = beat.read_text("utf-8")
            time.sleep(0.4)
            check((name, seen.strip("."), len(seen) > 0), (name, "", True))
            check((name, beat.stat().st_size), (name, len(seen)))
        want = ["peer", "alive"] if name == "pipeline" else ["alive"]
        check((name, done.stdout.split()), (name, want))


def test_timeout_foreground(exe: Path) -> None:
    """--foreground では、GNU と同じくコマンドだけにシグナルを送ること。"""
    with work_dir() as work:
        beat = Path(work, "beat")
        script = """cd $WORK; timeout --foreground 1 $ZSH_EXE -fc '$PY -c "$HEARTBEAT" beat; :'"""
        env = {
            "HEARTBEAT": HEARTBEAT.replace("200", "50"),
            "WORK": Path(work).as_posix(),
        }
        zsh(exe, "-fc", script, ZSH_EXE=exe.as_posix(), **env)
        until(lambda: beat.stat().st_size == 50, "残った外部プログラムの終了")


def test_soak_notices_broker_restart(exe: Path) -> None:
    """高負荷の検査が、途中で Broker が落ちて起動し直されたことを失敗にすること。"""
    worker = soak.Worker(exe, 1, "external", "")
    load = threading.Thread(target=worker.run, args=(time.monotonic() + 8, 0.1))
    load.start()
    try:
        until(lambda: worker.broker_pid or worker.failures, "最初の測定")
        check(worker.failures, [])
        terminate_in_job(worker.job, worker.broker_pid)
    finally:
        load.join()
        worker.close()
    check(any("起動し直された" in text for text in worker.failures), True)


def terminate_in_job(job: soak.Job, pid: int) -> None:
    """ハンドルを開いてから Job の一員であることを確かめ、そのプロセスを強制終了する。"""
    handle = soak.K32.OpenProcess(0x1001, False, pid)
    member = ctypes.wintypes.BOOL()
    soak.K32.IsProcessInJob(
        ctypes.wintypes.HANDLE(handle),
        ctypes.wintypes.HANDLE(job.handle),
        ctypes.byref(member),
    )
    if member.value:
        soak.K32.TerminateProcess(ctypes.wintypes.HANDLE(handle), 1)
    soak.K32.CloseHandle(handle)
    check(member.value, 1)


def test_flock_and_zsystem_exclude_each_other(exe: Path) -> None:
    """flock と zsystem flock が互いを排除すること。効かない解除を成功と報告しないこと。"""
    body = """zmodload zsh/system
: >lock; exec 8<>lock 9<>lock
(zsystem flock lock; print held; sleep 1) | { read x; flock -n 9; print $?; cat; }
(flock 9; print held; sleep 1) | { read x; zsystem flock -t 0 lock; print $?; cat; }
flock 8; flock -n 9; print $?; (flock -u 8) 2>/dev/null; print $?; flock -n 9; print $?
flock -u 8; flock -n 9; print $?"""
    with work_dir() as work:
        done = zsh(exe, "-fc", f"cd {shlex.quote(Path(work).as_posix())}\n{body}")
    check(done.stdout.split(), ["1", "1", "1", "65", "1", "0"])


def test_pgrep_of_native_programs(exe: Path) -> None:
    """pgrep / pidof が .exe の有無を問わずに名前を照合し、$! と同じ番号を返すこと。"""
    body = """cd $WORK; cp $PY_BASE $NAME.exe
./$NAME.exe -c 'import time; time.sleep(20)' &
sleep 0.5; print $!
pgrep -x $NAME; pgrep -x $NAME.exe; pidof $NAME; pgrep -P $$ $NAME; (pgrep $NAME) | cat
pkill -x $NAME; print $?; wait $!; pgrep $NAME; print $?"""
    base = Path(sys.base_prefix)
    name = f"wzt{os.getpid()}"
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        done = zsh(
            exe,
            "-fc",
            body,
            WORK=Path(work).as_posix(),
            NAME=name,
            PY_BASE=(base / "python.exe").as_posix(),
            PYTHONHOME=str(base),
            PATH=str(base) + os.pathsep + os.environ["PATH"],
        )
    words = done.stdout.split()
    check(words, [words[0]] * 6 + ["0", "1"])


def test_pgrep_ignores_dead_parent(exe: Path) -> None:
    """終わった親の番号では何も選ばず、動いている親の番号では、外部プログラムが起動した子も選ぶこと。

    Windows では、終わった親の番号が別のプロセスに割り当てられ、無関係なものが子に見えることがある。
    割り当ては思いどおりに起こせないため、番号の持ち主がいない場合だけを確かめる。
    """
    start = """import os,subprocess,sys,time
child = subprocess.Popen([sys.executable, "-c", "import time;time.sleep(60)"],
    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    creationflags=subprocess.CREATE_NO_WINDOW)
print(os.getpid(), child.pid, flush=True)
time.sleep(float(sys.argv[1]))
"""
    # 見えないコンソールの conhost.exe も、親の子になることがある
    select = "pgrep -P $PARENT python; print $?"
    for seconds in ("0", "60"):
        since = time.time_ns() // 100 + 116444736000000000 - 10**7
        starter = subprocess.Popen(
            [sys.executable, "-c", start, seconds],
            stdout=subprocess.PIPE,
            text=True,
            creationflags=NO_WINDOW,
        )
        parent, child = starter.stdout.readline().split()
        running = [identify_program(int(child), since)]
        try:
            if seconds == "0":
                until(lambda: identify(int(parent)) is None, "親の終了")
                expected = ["1"]
            else:
                running.append(identify_program(int(parent), since))
                expected = [child, "0"]
            done = zsh(exe, "-fc", select, PARENT=parent)
            check(done.stdout.split(), expected)
        finally:
            for process in running:
                terminate(process)
            starter.wait(10)
            starter.stdout.close()


def test_start_with_pipe_in_use(exe: Path) -> None:
    """他のプロセスが読み取り待ちをしているパイプを継承しても、起動が止まらないこと。"""
    reader, writer = os.pipe()
    waiting = subprocess.Popen(
        [sys.executable, "-c", "import sys; sys.stdin.buffer.raw.read(1)"],
        stdin=reader,
        creationflags=NO_WINDOW,
    )
    time.sleep(0.7)
    try:
        done = subprocess.run(
            [str(exe), "-fc", "print ok"],
            stdin=reader,
            capture_output=True,
            timeout=10,
            creationflags=NO_WINDOW,
        )
        check(done.stdout.strip(), b"ok")
        # zsh から起動した zsh は、親から端末の情報を引き継ぐ別の経路を通る
        nested = subprocess.run(
            [str(exe), "-fc", f"'{exe.as_posix()}' -fc 'print nested'; :"],
            stdin=reader,
            capture_output=True,
            timeout=10,
            creationflags=NO_WINDOW,
        )
        check(nested.stdout.strip(), b"nested")
    finally:
        os.write(writer, b"x")
        waiting.wait(10)
        os.close(reader)
        os.close(writer)


def test_msys_device_arguments(exe: Path) -> None:
    """MSYS 製プログラムへ渡した /dev/null の FD が、NUL という名前の実ファイルにならないこと。"""
    tee = test_compat.find_msys_bin() / "tee.exe"
    with work_dir() as work:
        done = subprocess.run(
            [str(exe), "-fc", f"print x | '{tee.as_posix()}' /dev/fd/3 3>/dev/null"],
            cwd=work,
            capture_output=True,
            timeout=30,
            creationflags=NO_WINDOW,
        )
        check((done.returncode, done.stdout.strip()), (0, b"x"))
        check(os.listdir(work), [])


def test_null_device_argument(exe: Path) -> None:
    """引数の /dev/null が、MSYS 製にはそのまま、ネイティブ製には NUL として渡り、どちらも実ファイルを作らないこと。"""
    script = r"""cd $D; print x | $BIN/tee.exe /dev/null; print st=$?
    $BIN/printf.exe '%s\n' /dev/null; $BIN/sh.exe -c 'echo y > "$1"; echo "$1"' sh /dev/null
    $PY -c $W /dev/null; $PY -c 'import sys;print(sys.argv[1])' /dev/null
    print left *(N); $BIN/rm.exe -f ./*(N)
    """
    with work_dir() as work:
        msys = test_compat.find_msys_bin().as_posix()
        done = zsh(exe, "-fc", script, D=work, BIN=msys, W=WRITE_ARG)
        expected = "x st=0 /dev/null /dev/null NUL left"
        check((done.stdout.split(), done.stderr), (expected.split(), ""))


def test_stopped_job_ends_with_shell(exe: Path) -> None:
    """止めた子を残して終わると、同じグループの子も、再開して終わること。"""
    script = "ping -n 30 127.0.0.1 >/dev/null & sleep 0.5; kill -STOP $!; print $!"
    pid = zsh(exe, "-fc", script).stdout.strip()
    time.sleep(1)
    alive = zsh(exe, "-fc", f"kill -0 {int(pid)} 2>/dev/null; print $?").stdout.strip()
    check(int(alive), 1)


def test_subshell_with_stopped_job(exe: Path) -> None:
    """サブシェルが止めた子を残して終わっても、同じグループの親は続くこと。"""
    script = (
        "( ping -n 30 127.0.0.1 >/dev/null & sleep 0.5; kill -STOP $! ); print alive"
    )
    check(zsh(exe, "-fc", script).stdout.strip(), "alive")


def test_logged_on_users(exe: Path) -> None:
    """log が、ログオン中の利用者をサブシェルの中でも示すこと。一覧が変わらない限り、プロンプトでは何も出さないこと。"""
    expected = [f"{user} logged on" for user in logged_on_users()]
    setup = "WATCH=all WATCHFMT='%n %l %a'"
    for script in ("log", "(log)", "print -r -- $(log)"):
        done = zsh(exe, "-fc", f"{setup}; {script}")
        check((sorted(done.stdout.splitlines()), done.stderr), (expected, ""))
    lines = f"PS1= LOGCHECK=-1 {setup}\n" + "print quiet\n" * 3
    done = zsh_stdin(exe, lines)
    check(done.stdout.split(), ["quiet"] * 3)


def test_attribute_names(exe: Path) -> None:
    """zsh/attr が、不正な UTF-8 の名前を別の名前に変えずに拒むこと。大文字と小文字だけが違う名前は同じ属性になること。"""
    script = """zmodload zsh/attr; print body > f
zsetattr f $'\\xff' x; print $?; zlistattr f
zsetattr f Tag one; zsetattr f tag two; zgetattr f Tag; zlistattr f"""
    with work_dir() as work:
        done = zsh(exe, "-fc", f"cd -- {shlex.quote(Path(work).as_posix())}; {script}")
    check(done.stdout.split(), ["1", "two", "Tag"])
    check("illegal byte sequence" in done.stderr, True)


def test_names_are_shared_with_msys(exe: Path) -> None:
    """使えない文字を含む名前が、Git Bash と同じ形で保存され、互いに元の名前で読めること。"""
    env = os.environ | {"PATH": f"{test_compat.find_msys_bin()};{os.environ['PATH']}"}
    marks = '":*?<>|\t\n\x01'
    with work_dir() as work:
        script = f'cd -- {shlex.quote(Path(work).as_posix())}; print -r z > $Z; bash -c \'cat "$Z"; echo m > "$M"\'; print -r -- $(<$M)'
        done = zsh(exe, "-fc", script, **env, Z=f"z{marks}", M=f"m{marks}")
        stored = "".join(chr(0xF000 + ord(c)) for c in marks)
        check(done.stdout.split(), ["z", "m"])
        check(sorted(os.listdir(work)), [f"m{stored}", f"z{stored}"])


def test_drive_like_names(exe: Path) -> None:
    """ "c:memo" のような名前は一覧で元へ戻さず、一覧の結果を渡しても別のファイルを消さないこと。"""
    script = """print keep > memo; print x > ./c:memo; [[ -e ./c:memo ]] && print made
for f in c*; do rm -- $f; done; print -r -- *"""
    path = f"{test_compat.find_msys_bin()};{os.environ['PATH']}"
    with work_dir() as work:
        done = zsh(
            exe,
            "-fc",
            f"cd -- {shlex.quote(Path(work).as_posix())}; {script}",
            PATH=path,
        )
    check(done.stdout.split(), ["made", "memo"])


def test_streams_need_verbatim_path(exe: Path) -> None:
    r"""「ファイル名:ストリーム名」は 1 つの名前とみなし、\\?\ で始まるパスではストリームを指すこと。"""
    with work_dir() as work:
        file = Path(work, "file")
        file.write_text("body")
        script = f"cd -- {shlex.quote(Path(work).as_posix())}; print -r name > file:tag; print -r stream > $S; print -r -- $(<file:tag) $(<$S)"
        done = zsh(exe, "-fc", script, S=f"\\\\?\\{file}:tag")
        check(done.stdout.split(), ["name", "stream"])
        check(Path(f"{file}:tag").read_text().strip(), "stream")
        check(sorted(os.listdir(work)), ["file", "file\uf03atag"])


def test_verbatim_listing_keeps_stored_names(exe: Path) -> None:
    r"""\\\\?\\ で始まるフォルダの一覧から消しても、別のファイルのストリームを消さないこと。"""
    with work_dir() as work:
        Path(work, "file").write_text("body")
        Path(f"{work}\\file:tag").write_text("stream")
        Path(work, "file\uf03atag").write_text("junk")
        script = "zmodload zsh/files; for f in $V/file?*; do zf_rm -- $f; done"
        zsh(exe, "-fc", script, V=f"\\\\?\\{Path(work).resolve()}")
        check(os.listdir(work), ["file"])
        check(Path(f"{work}\\file:tag").read_text(), "stream")


def test_device_names_with_colon(exe: Path) -> None:
    """コロンを付けたデバイス名 (NUL: など) へ書いても、ファイルができないこと。"""
    with work_dir() as work:
        script = f"cd -- {shlex.quote(Path(work).as_posix())}; print x > NUL:; print $?; print x > nul:; print x > com9:"
        check(zsh(exe, "-fc", script).stdout.split(), ["0"])
        check(os.listdir(work), [])


READ_LINES = r"""
zmodload zsh/system zsh/zselect
rest() { local x; sysread x; print -r -- "rest=${(q)x}" }
print -l a b c d > f
{ read x; print $x; rest } < f
{ read x; ( read y; print $x $y ); read z; print $z; rest } < f
cat f | { read x; ( read y; print $x $y ); read z; print $z; rest }
print -rn -- $'one\\\ntwo\nthree' | { read x; print $x; read x; print $? $x }
{ print -n ab; zselect -t 5; print -n c; zselect -t 5; print d } | { read x; print $x; rest }
{ print -r -- ${(l:4095::x:)}; print -r -- ${(l:4096::y:)}; print -r -- ${(l:4094::z:)}あ; print end } > b
while read -r l; do print -r -- $#l ${l[-1]}; done < b
cat b | while read -r l; do print -r -- $#l ${l[-1]}; done
print -rn -- 'aあbあc' | { read -d あ x; print $x; rest }
print -rn -- $'p q\0r\0' | { read -rd '' x y; print $x $y; read -t 1 -rd '' x; print $x }
exec 5<f; read -u5 x; read -u5 -A y; print $x $y; rest <&5; exec 5<&-
TRAPUSR1() { read inner; print inner=$inner }
{ print l1; print l2; print l3; zselect -t 30; print l4 } | {
  read x; kill -USR1 $sysparams[pid]; read y; read z; print $x $y $z
}
"""
READ_RESULTS = r"""a
rest=b$'\n'c$'\n'd$'\n'
a b
c
rest=d$'\n'
a b
c
rest=d$'\n'
onetwo
1 three
abcd
rest=''
4095 x
4096 y
4095 あ
3 d
4095 x
4096 y
4095 あ
3 d
a
rest=bあc
p q
r
a b
rest=c$'\n'd$'\n'
inner=l2
l1 l3 l4
"""


def test_read_stops_after_line(exe: Path) -> None:
    """read が 1 行分だけを消費し、残りを次の読み手へ渡すこと。まとめて読んでいることが、結果に現れないこと。"""
    with work_dir() as work:
        done = in_dir(exe, work, READ_LINES)
    check((done.stderr, done.stdout), ("", READ_RESULTS))


def test_read_is_fast(exe: Path) -> None:
    """read が、1 バイトごとに OS を呼ばないこと。混雑の影響を除くため、最も速い回で判断する。"""
    script = """
zmodload zsh/datetime; print -rn -- ${(l:1000000::x:)} > f
repeat 5 { s=$EPOCHREALTIME; read -rd '' x < f; print $(( (EPOCHREALTIME - s) * 1000 )) $#x }
repeat 5 { cat f | { s=$EPOCHREALTIME; read -rd '' x; print $(( (EPOCHREALTIME - s) * 1000 )) $#x } }
"""
    with work_dir() as work:
        lines = [x.split() for x in in_dir(exe, work, script).stdout.splitlines()]
    check([size for _, size in lines], ["1000000"] * 10)
    for part in (lines[:5], lines[5:]):
        fastest = min(float(ms) for ms, _ in part)
        assert fastest < 250, f"{fastest} ミリ秒"


def test_command_output_at_buffer_edge(exe: Path) -> None:
    """読み取りの境目に CR LF や複数バイトの文字があっても、出力を正しく取り込むこと。"""
    script = r"""
for n in {4090..4097}; do
  print -rn -- ${(l:n::x:)}$'\r\n'あ${(l:n::y:)}い$'\r\n' > f
  want=${(l:n::x:)}$'\n'あ${(l:n::y:)}い
  [[ $(<f) == $want && "$(cat f)" == $want ]] || print "違う: $n"
done
print done
"""
    with work_dir() as work:
        check(in_dir(exe, work, script).stdout, "done\n")


def test_bare_redirection_shows_file(exe: Path) -> None:
    """コマンドの無い < file が、日本語の行を落とさず、改行も変えずに中身を出すこと。cat という関数は動かさないこと。"""
    text = "日本語の内容\nhello\n1日本語\n"
    script = """
show() { read x; print "own $x" }
cat() { print wrapped; for f; < $f }
{ < ja.txt; print $?; cat ja.txt; unfunction cat; READNULLCMD=show; < ja.txt } > out
"""
    with work_dir() as work:
        Path(work, "ja.txt").write_text(text, "utf-8", newline="\n")
        in_dir(exe, work, script)
        out = Path(work, "out").read_bytes().decode()
    check(out, f"{text}0\nwrapped\n{text}own 日本語の内容\n")


def test_print_into_variable(exe: Path) -> None:
    """print と printf の -v、-z、-s が、一時ファイルに頼らず、値をそのまま受け取ること。"""
    script = r"""
TMPPREFIX=/no/such/dir/zsh; x=old; printf -v x '%05d' 5; print $? $x
printf -v x '%s' $'a\0b\r\n\x1a\r'; print -r -- $#x ${(q)x}
f() { local y; printf -v y '<%s>' in; print -v z -- $y; (( ${#y} * 7 )) }; functions -M f 0 0
printf -v x 'n=%d %s' 'f()' end; print -r -- $x $z
print -v x -r -- ${(l:1048576::あ:)}; print $#x ${x[-1]}
print -v x -C 2 a b c d; print -r -- ${(q)x}
typeset -a a; printf -v a '<%f>' nan 1 -inf 2; print -r -- $a
printf -v x '%z' 1 2>/dev/null; print -r -- $? ${(q)x}
print -z 'from stack'; read -z x; print $x; print -s 'from history'; print $history[$HISTCMD]
print still
"""
    expected = r"""0 00005
7 a$'\0'b$'\r'$'\n'$'\032'$'\r'
n=28 end <in>
1048576 あ
a\ \ c$'\n'b\ \ d$'\n'
<nan> <1.000000> <-inf> <2.000000>
1 a\ \ c$'\n'b\ \ d$'\n'
from stack
from history
still
"""
    done = zsh(exe, "-fc", script)
    check((done.stderr, done.stdout), ("", expected))


def test_symbols_in_tmp_arguments(exe: Path) -> None:
    """/tmp/ で始まる引数は実際のパスへ直すが、中の記号は置き換えずに渡すこと。"""
    done = zsh(exe, "-fc", "$PY -X utf8 -c $SHOW '/tmp/*.a:b?'", SHOW=SHOW_ARGS)
    check(json.loads(done.stdout)[0].rpartition("/")[2], "*.a:b?")


def test_drive_arguments(exe: Path) -> None:
    """/c/... の引数は、手元に実在するパスだけが、Windows 製のプログラムへ C:/... で渡ること。文章は変わらないこと。"""
    with work_dir() as work:
        here = Path(work).resolve().as_posix()
        drive, rest = here[0], here[2:]
        mounted = f"/{drive.lower()}{rest}"
        Path(work, "a b").touch()
        found = [f"{mounted}/a b", f"{mounted}/new", f"{mounted}/", f"{mounted}/*.txt"]
        kept = [
            f"/{drive}",
            f"/{drive}/",
            f"/{drive}/{{print}}",
            f"/{drive}/wz-no-such/name",
            f"/{drive}/,/d/p",
            f"//{drive}{rest}",
            f"{mounted}:/data",
            f"{mounted}/a:{mounted}/b",
            f"--file={mounted}/new",
            f"s{mounted}/x/",
            f"{mounted}/a|b",
            f"{mounted}/<a>",
            f'{mounted}/a "b"',
            f"{mounted}/new を直す\n\n詳細",
        ]
        words = " ".join(map(shlex.quote, found + kept))
        done = zsh(exe, "-fc", f"$PY -X utf8 -c $SHOW {words}", SHOW=SHOW_ARGS)
        changed = [here[:2] + name[2:] for name in found]
        check(json.loads(done.stdout), changed + kept)

        batch = Path(work, "show.cmd")
        batch.write_text("@echo %~1\r\n", newline="")
        script = "$BIN/printf.exe '%s\\n' $F; $BATCH $F; cmd /c echo $F; $ZSH_EXE -fc 'print -r -- $1' x $F"
        done = zsh(
            exe,
            "-fc",
            script,
            BIN=test_compat.find_msys_bin().as_posix(),
            F=f"{mounted}/new",
            BATCH=batch.as_posix(),
            ZSH_EXE=exe.as_posix(),
        )
        native = f"{here}/new".replace("/", "\\")
        expected = [f"{mounted}/new", native, f"{mounted}/new", f"{mounted}/new"]
        check(done.stdout.split(), expected)


def test_drive_command_path(exe: Path) -> None:
    """/c/... と /tmp/... の形で起動したプログラムが、自分の場所を正しく受け取ること。付けた名前は変わらないこと。"""

    def mounted(path: Path) -> str:
        return f"/{path.drive[0].lower()}{path.as_posix()[2:]}"

    def normal(path: str) -> str:
        return os.path.normcase(path).removesuffix(".exe")

    python = Path(sys._base_executable)
    bash = test_compat.find_msys_bin() / "bash.exe"
    show = "import sys;print(sys.orig_argv[0])"
    script = """$PYTHON -c $SHOW; ${PYTHON%.exe} -c $SHOW; $BASH_EXE -c '/usr/bin/cygpath -w "$0"'
(exec -a /c/given/name $PYTHON -c $SHOW); cp $PYTHON /tmp/show.exe; /tmp/show -c $SHOW"""
    with work_dir() as work:
        env = {"TMP": work, "TEMP": work, "PYTHONHOME": str(python.parent)}
        done = zsh(
            exe,
            "-fc",
            script,
            PYTHON=mounted(python),
            BASH_EXE=mounted(bash),
            SHOW=show,
            PATH=str(python.parent) + os.pathsep + os.environ["PATH"],
            **env,
        )
        found = list(map(normal, done.stdout.splitlines()))
        expected = [python, python, bash, r"\c\given\name", Path(work, "show")]
        check(found, [normal(str(path)) for path in expected])


def test_absent_drive_argument_is_kept(exe: Path) -> None:
    """実在しないドライブの形をした引数は、変えずに渡ること。"""
    absent = [c for c in "zyxwvutsrqponm" if not os.path.exists(f"{c}:\\")]
    if not absent:
        print("SKIP 空いているドライブ名が無い")
        return
    arg = f"/{absent[0]}/a/b"
    done = zsh(exe, "-fc", f"$PY -c $SHOW {arg}", SHOW=SHOW_ARGS)
    check(json.loads(done.stdout), [arg])


def test_time_includes_grandchildren(exe: Path) -> None:
    """外部プログラムが起動した子の CPU 時間が、time と REPORTTIME に含まれること。"""
    burn = "import time\nwhile time.process_time() < 1.5: pass\n"
    script = """TIMEFMT='%U %S'; cd -- "$WORK"
    time cmd /c "$PY" burn.py
    REPORTTIME=1; $PY -c 'import subprocess,sys;subprocess.run([sys.executable, "burn.py"])'
    :  # 最後のコマンドは zsh と置き換わり、報告が出ないため、後ろに 1 つ置く
    """
    with work_dir() as work:
        Path(work, "burn.py").write_text(burn)
        done = zsh(exe, "-fc", script, WORK=Path(work).as_posix())
    reports = done.stderr.splitlines()
    check(len(reports), 2)
    for report in reports:
        used = sum(float(word.rstrip("s")) for word in report.split())
        check((report, used >= 1.4), (report, True))


def test_times_shows_children(exe: Path) -> None:
    """times の 2 行目に、待ち終えたサブシェルと外部プログラムの CPU 時間が出ること。"""
    script = """( $PY -c 'import time
while time.process_time() < 0.5: pass' ); times
$PY -c 'import time
while time.process_time() < 0.5: pass'; times"""
    lines = zsh(exe, "-fc", script).stdout.splitlines()
    check(len(lines), 4)
    used = [
        sum(float(word.partition("m")[2].rstrip("s")) for word in line.split())
        for line in (lines[1], lines[3])
    ]
    check((used, used[0] >= 0.45, used[1] >= 0.95), (used, True, True))


def test_time_reports_memory(exe: Path) -> None:
    """TIMEFMT の %M に、子に任せた分も含む最大メモリが出て、REPORTMEMORY も働くこと。ほかの項目も数字になること。"""
    script = """TIMEFMT='mem %M'; hog() { $PY -c 'x=bytearray(200*1024*1024)' }
    time $PY -c 'x=bytearray(200*1024*1024)'
    time cmd /c "$PY" -c 'x=bytearray(200*1024*1024)'
    time ( hog; : )
    REPORTMEMORY=150000; $PY -c 'x=bytearray(200*1024*1024)'; $PY -c ''
    unset REPORTMEMORY
    TIMEFMT='rest %W %X %D %K %F %R %I %O %r %s %k %w %c'; time $PY -c ''
    """
    reports = zsh(exe, "-fc", script).stderr.splitlines()
    check([line.split()[0] for line in reports], ["mem"] * 4 + ["rest"])
    for report in reports[:4]:
        used = int(report.split()[1])
        check((report, 200 * 1024 <= used < 400 * 1024), (report, True))
    values = reports[4].split()[1:]
    check((values, len(values), all(v.isdigit() for v in values)), (values, 13, True))


def long_paths_enabled() -> bool:
    """Windows の設定で、260 文字以上のパスが許可されているか。"""
    key = r"SYSTEM\CurrentControlSet\Control\FileSystem"
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, key) as opened:
        try:
            return winreg.QueryValueEx(opened, "LongPathsEnabled")[0] == 1
        except FileNotFoundError:
            return False


@contextlib.contextmanager
def long_dir(length: int):
    """絶対パスがちょうど length 文字になるフォルダを作る。"""
    with work_dir() as work:
        base = str(Path(work).resolve())
        path = base + "\\long"
        while length - len(path) > 100:
            path += "\\" + "d" * 60
        path += "\\" + "e" * (length - len(path) - 1)
        os.makedirs("\\\\?\\" + path)
        try:
            yield path
        finally:
            shutil.rmtree("\\\\?\\" + base + "\\long", ignore_errors=True)


def in_dir(exe: Path, folder: str, script: str, **env: str):
    path = f"{test_compat.find_msys_bin()};{os.environ['PATH']}"
    return zsh(
        exe, "-fc", f"cd -- $WORK || exit; {script}", WORK=folder, PATH=path, **env
    )


def test_long_cwd_boundary(exe: Path) -> None:
    """Windows 製のプログラムが、作業場所が 258 文字なら動き、259 文字なら理由を示して断られること。"""
    for length, status in ((258, "0"), (259, "127")):
        with long_dir(length) as folder:
            script = "print $#PWD; $PY -c 'import os;print(len(os.getcwd()))'; print $?"
            done = in_dir(exe, folder, script)
            ran = [str(length)] if status == "0" else []
            check(done.stdout.split(), [str(length), *ran, status])
            check("can't start Windows programs" in done.stderr, status != "0")


def test_long_cwd_programs(exe: Path) -> None:
    """長いフォルダの中で、MSYS 製のプログラム・zsh 自身・それらのスクリプトが、その場所で動くこと。"""
    script = """print hi > a; command cat a; (print sub $(<a)); print cs $(command ls)
sh -c 'cat a; printf "[%s]" "$@"; exit 7' x 'a b' 'q"' '*' '\\'; print " $?"
$ZSH_EXE -fc 'print $#PWD $(<a) ${WINZSH_CWD-unset}'
print '#!/bin/bash\ncat a; echo "$1"' > s; ./s 'x y'
print "#!$ZSH_EXE -f\nprint \\$#PWD \\$1" > z; ./z 'x y'
command cat < a | command cat; command sleep 9 & kill $!; wait $!; print $?"""
    with long_dir(400) as folder:
        done = in_dir(exe, folder, script, ZSH_EXE=exe.as_posix())
        lines = ["hi", "sub hi", "cs a", "hi", '[a b][q"][*][\\] 7', "400 hi unset"]
        lines += ["hi", "x y", "400 x y", "hi", "143"]
        check(done.stdout.splitlines(), lines)


def test_long_install_path(exe: Path) -> None:
    """zsh.exe のパスが 260 文字に近くても、付属の関数が見つかること。"""
    for length in (244, 245, 252, 259):
        with long_dir(length - len("\\bin\\zsh.exe")) as folder:
            place = Path(f"\\\\?\\{folder}")
            functions = place / "share/zsh/functions"
            functions.mkdir(parents=True)
            (functions / "sample").write_text("print found\n")
            (place / "bin").mkdir()
            shutil.copy(exe, place / "bin/zsh.exe")
            copied = Path(folder, "bin", "zsh.exe")
            check(len(str(copied)), length)
            done = zsh(copied, "-fc", "autoload -Uz sample; sample")
            check((length, done.stdout), (length, "found\n"))


def test_long_cwd_through_shim(exe: Path) -> None:
    """長いフォルダの中で、別のパスから指した同じ zsh は動き、別の zsh.exe は断られること。"""
    with long_dir(400) as folder, work_dir() as bin_dir:
        shim = Path(bin_dir, "zsh.exe")
        shutil.copy(shutil.which("where.exe"), shim)
        script = "$SHIM -fc 'print $#PWD'; print $?"
        check(in_dir(exe, folder, script, SHIM=shim.as_posix()).stdout, "127\n")
        Path(bin_dir, "zsh.shim").write_text(f'path = "{exe}"\n')
        check(in_dir(exe, folder, script, SHIM=shim.as_posix()).stdout, "400\n0\n")


def test_long_program_path(exe: Path) -> None:
    """260 文字以上の場所にある exe とバッチファイルを、短い作業場所から起動できること。"""
    with long_dir(400) as folder:
        shutil.copy(shutil.which("where.exe"), f"\\\\?\\{folder}\\w.exe")
        Path(f"\\\\?\\{folder}\\b.cmd").write_text("@echo bat %1\n")
        script = (
            "$D/w.exe cmd.exe >/dev/null; print $?; $D/b.cmd x; path=($D $path); b y"
        )
        done = zsh(exe, "-fc", script, D=Path(folder).as_posix())
        check(done.stdout.split(), ["0", "bat", "x", "bat", "y"])


def test_long_cwd_signals(exe: Path) -> None:
    """長いフォルダで動く MSYS 製のプログラムの本体に、停止・再開・終了と CPU 時間の上限が効くこと。"""
    script = """zmodload zsh/zselect; size() { local text=$(<log); print $#text }
for sig in TERM KILL; do
  rm -f log; command perl -e '$|=1; for (1..400) { print "x"; select(undef,undef,undef,.05) }' > log & pid=$!
  until [[ -e log ]] && (( $(size) )); do zselect -t 5; done
  kill -STOP $pid; zselect -t 30; a=$(size); zselect -t 50; [[ $a = "$(size)" ]] && print stopped
  kill -CONT $pid; zselect -t 50; [[ $a = "$(size)" ]] || print resumed
  kill -$sig $pid; wait $pid; print $?; a=$(size); zselect -t 50; [[ $a = "$(size)" ]] && print ended
done
(ulimit -t 1; bash -c 'while :; do :; done'); print $?"""
    with long_dir(400) as folder:
        words = in_dir(exe, folder, script).stdout.split()
        expected = [["stopped", "resumed", code, "ended"] for code in ("143", "137")]
        check(words, [*sum(expected, []), "152"])


def test_long_cwd_refusal_is_final(exe: Path) -> None:
    """Windows 製のプログラムを断った後に、PATH の後ろにある同名の MSYS 製を動かさないこと。"""
    with long_dir(400) as folder, work_dir() as bin_dir:
        shutil.copy(shutil.which("where.exe"), Path(bin_dir, "cat.exe"))
        Path(bin_dir, "tac.cmd").write_text("@echo bat\n")
        Path(bin_dir, "ls").write_text("#!/usr/bin/env python\n", newline="\n")
        script = """print secret > a; path=($BIN $path); rehash; for c in cat tac ls; do command $c a; print $?; done
cat() { print function }; cat; cd /; path=($path[2,-1]); print x | command cat"""
        done = in_dir(exe, folder, script, BIN=Path(bin_dir).as_posix())
        check(done.stdout.split(), ["127", "127", "127", "function", "x"])


def test_long_cwd_git_launcher(exe: Path) -> None:
    """長いフォルダでも、Git の bin/bash.exe が付属の道具を PATH の先頭に加えること。"""
    git = Path(test_compat.find_msys_bin()).parent.parent
    script = "path=(/c/Windows/System32); $GIT/bin/bash.exe -c 'type sort sed; echo $MSYSTEM'"
    with long_dir(400) as folder, work_dir() as short:
        long_result = in_dir(exe, folder, script, GIT=git.as_posix(), MSYSTEM="")
        short_result = in_dir(exe, short, script, GIT=git.as_posix(), MSYSTEM="")
        check("/usr/bin/sed" in long_result.stdout, True)
        check(long_result.stdout.splitlines()[:2], short_result.stdout.splitlines()[:2])


def test_long_cwd_replaced_shell(exe: Path) -> None:
    """動作中に zsh.exe が差し替えられたら、別の場所で動かさずに断ること。"""
    with long_dir(400) as folder, work_dir() as bin_dir:
        own = Path(bin_dir, "zsh.exe")
        shutil.copy(exe, own)
        script = "$OWN -fc 'print same'; mv $OWN $OWN.old; cp $OWN.old $OWN; $OWN -fc 'print other'; print $?"
        done = in_dir(own, folder, script, OWN=own.as_posix())
        check(done.stdout.split(), ["same", "127"])


def test_append_to_msys(exe: Path) -> None:
    """MSYS 製のプログラムの出力を >> で追記でき、zsh と Windows 製の出力とも順番どおりに並ぶこと。"""
    script = """print hello > x; print old > o
{ print a; command cat x; cmd.exe /c echo native; command cat x; print z } >> o
sh -c 'cat x; cat missing 2>&1 | wc -l; echo err >&2' >> o 2>&1
exec 4>>o; command cat x >&4; exec 4>&-
print $(<o); rm o; print $? $(ls)"""
    with work_dir() as work:
        done = in_dir(exe, work, f"ls() {{ command ls }}; {script}")
        words = "old a hello native hello z hello 1 err hello 0 x".split()
        check(done.stdout.split(), words)
        check(done.stderr, "")


def test_append_through_nested_shell(exe: Path) -> None:
    """追記の FD を受け継いだ子の zsh からも、FD 3 以降を含めて MSYS 製の出力を追記できること。"""
    script = """print hello > x; print old > o
$ZSH_EXE -fc 'print one; command cat x; $ZSH_EXE -fc "command cat x; print two"' >> o
$ZSH_EXE -fc 'command cat x >&3; print three >&3' 3>> o; print $(<o)"""
    with work_dir() as work:
        done = in_dir(exe, work, script, ZSH_EXE=exe.as_posix())
        check(done.stdout.split(), "old one hello hello two hello three".split())


def test_append_handle_from_other_parent(exe: Path) -> None:
    """親が追記専用のハンドルを標準出力に渡しても、MSYS 製の出力を追記できること。"""
    create = ctypes.WinDLL("kernel32", use_last_error=True).CreateFileW
    create.restype = ctypes.c_void_p
    minimal, node_and_rust = 0x120104, 0x120114
    for access in (minimal, node_and_rust):
        check_append_from_parent(exe, create, access)


def check_append_from_parent(exe: Path, create, access: int) -> None:
    with work_dir() as work:
        Path(work, "o").write_text("old\n")
        Path(work, "x").write_text("hello\n")
        handle = create(str(Path(work, "o")), access, 7, None, 3, 0x80, None)
        with open(msvcrt.open_osfhandle(handle, os.O_APPEND), "w") as out:
            path = f"{test_compat.find_msys_bin()};{os.environ['PATH']}"
            script = "print one; command cat x; print two; command cat x"
            subprocess.run(
                [exe, "-fc", script],
                cwd=work,
                stdout=out,
                stderr=out,
                env={**os.environ, "PATH": path},
                timeout=60,
            )
        check(Path(work, "o").read_text().split(), "old one hello two hello".split())


def test_append_in_parallel(exe: Path) -> None:
    """同じ >> を受け継いだ MSYS 製のプログラムが同時に書いても、行が消えず、混ざらないこと。"""
    script = """for i in {1..2000}; do print 0123456789abcde; done > big
for i in {1..6}; do command cat big & done >> o; wait
lines=(${(f)"$(<o)"}); print $#lines ${(u)lines}"""
    with work_dir() as work:
        done = in_dir(exe, work, script)
        check(done.stdout.split(), ["12000", "0123456789abcde"])


def test_append_while_msys_writes(exe: Path) -> None:
    """MSYS 製が書いている間に、zsh が書いたり別の MSYS 製を起動したりしても、行が消えないこと。"""
    script = """{ sh -c 'for i in {1..5000}; do echo 0123456789abcde; done' & for i in {1..15000}; do print z; done; wait } >> o
{ sh -c 'for i in {1..20000}; do echo 0123456789abcde; done' & repeat 15 command true; wait } >> p
for f in o p; do lines=(${(f)"$(<$f)"}); print $#lines ${(ou)lines}; done"""
    with work_dir() as work:
        done = in_dir(exe, work, script)
        check(
            done.stdout.split(), "20000 0123456789abcde z 20000 0123456789abcde".split()
        )


def test_append_both_streams(exe: Path) -> None:
    """標準出力と標準エラー出力を別々の >> で同じファイルへ向けても、順番どおりに残ること。"""
    script = """print old > o; sh -c 'echo a; echo b >&2; echo c; echo d >&2' >> o 2>> o; print $(<o)"""
    with work_dir() as work:
        check(in_dir(exe, work, script).stdout.split(), "old a b c d".split())


def test_append_to_foreign_shell(exe: Path) -> None:
    """zsh.exe という名前の別のプログラムへ >> で渡しても、先頭を上書きさせないこと。"""
    with work_dir() as work:
        msys = Path(test_compat.find_msys_bin())
        shutil.copy(msys / "bash.exe", Path(work, "zsh.exe"))
        script = "print 0123456789 > o; ./zsh.exe -c 'echo new' >> o; print $(<o)"
        check(in_dir(exe, work, script).stdout.split(), ["0123456789", "new"])


def test_append_with_read_write_fd(exe: Path) -> None:
    """同じファイルへの追記の FD が複数あり、権限が違っていても、子の zsh が先頭を上書きしないこと。"""
    script = """zmodload zsh/system; print old > o; exec 4>>o; sysopen -rwa -u 5 o
$ZSH_EXE -fc 'print new >&5; command echo msys >&5'; print $(<o)"""
    with work_dir() as work:
        done = in_dir(exe, work, script, ZSH_EXE=exe.as_posix())
        check(done.stdout.split(), ["old", "new", "msys"])


def test_append_after_truncation(exe: Path) -> None:
    """追記の FD を開いたままファイルを切り詰めても、次の出力が先頭から始まること。"""
    script = "exec 3>>o; repeat 2 command echo old >&3; : > o; command echo new >&3"
    with work_dir() as work:
        in_dir(exe, work, script)
        check(Path(work, "o").read_bytes(), b"new\n")


def test_append_beside_native(exe: Path) -> None:
    """Windows 製のプログラムと MSYS 製のプログラムが同時に書いても、互いの行が消えないこと。"""
    # Python は起動するときに、共有している書き込みの位置を読んで書き戻す。その間に書かれた行は上書きされるため、
    # 起動が済んでから書き始める
    code = "import os\\nopen('ready', 'w').close()\\nfor _ in range(5000): os.write(1, b'z\\\\n')"
    script = f"""{{ sh -c 'until [ -e ready ]; do :; done; for i in {{1..30000}}; do echo 0123456789abcde; done' & $PY -c $'{code.replace("'", chr(92) + "'")}'; wait }} >> o
lines=(${{(f)"$(<o)"}}); print $#lines ${{(ou)lines}}"""
    with work_dir() as work:
        done = in_dir(exe, work, script)
        check(done.stdout.split(), ["35000", "0123456789abcde", "z"])


def test_append_git_with_hook(exe: Path) -> None:
    """git の出力を >> で追記でき、フックの表示が、標準出力と標準エラー出力のどちらでも失われないこと。"""
    # 利用者の設定 (常駐する監視やフック) の影響を受けないようにする
    script = """export GIT_CONFIG_GLOBAL=$PWD/none GIT_CONFIG_NOSYSTEM=1
git init -q .; git config user.name t; git config user.email t@example.invalid
git config core.hooksPath hooks; mkdir hooks; print old > o; print old > p
print -l '#!/bin/sh' 'echo hook-out; echo hook-err >&2' > hooks/pre-commit
print one; git commit -q --allow-empty -m first >> o; print $?
git commit --allow-empty -m second >> p 2>&1; print $?
git log --format=%s >> p; print end >> p; print -r -- $(<o) / $(<p)"""
    with work_dir() as work:
        done = in_dir(exe, work, script)
        # git の記録は読み取り専用で、そのままでは後片付けで消せない
        for file in Path(work, ".git", "objects").rglob("*"):
            file.chmod(0o777)
        lines = done.stdout.splitlines()
        check(lines[:3], ["one", "0", "0"])
        first, second = lines[3].split(" / ")
        check(first.split()[0], "old")
        words = second.split()
        check(words[:3], ["old", "hook-out", "hook-err"])
        check(words[-3:], ["second", "first", "end"])


def test_append_only_permission(exe: Path) -> None:
    """追記だけが許されたファイルへ、zsh の組み込みと Windows 製のプログラムが追記できること。"""
    script = "print one >> o; print $?; cmd.exe /c echo two >> o; print $?; print x > o; print $?"
    with work_dir() as work:
        file = Path(work, "o")
        file.write_text("old\n")
        user = f"{os.environ['USERDOMAIN']}\\{os.environ['USERNAME']}"
        subprocess.run(
            ["icacls", file, "/deny", f"{user}:(WD)"], check=True, capture_output=True
        )
        check(in_dir(exe, work, script).stdout.split(), ["0", "0", "1"])
        check(file.read_text().split(), ["old", "one", "two"])


def test_long_glob_keeps_cwd(exe: Path) -> None:
    """4096 バイトを超えるパスを検索しても、全て見つかり、作業場所が変わらないこと。"""
    with long_dir(120) as folder:
        path = folder + "\\top"
        os.makedirs("\\\\?\\" + path)
        for _ in range(12):
            path += "\\" + "あ" * 150
            os.mkdir("\\\\?\\" + path)
            Path("\\\\?\\" + path, "f").write_text("")
        script = """a=$(pwd -P); x=(top/**/f(N)); print $#x; [[ $a = $(pwd -P) ]] && print same
x=($PWD/top/**/f(N)); print $#x; [[ $a = $(pwd -P) ]] && print same"""
        check(in_dir(exe, folder, script).stdout.split(), ["12", "same"] * 2)


def test_glob_ignoring_case_from_drive(exe: Path) -> None:
    """大文字と小文字を区別しない照合でも、/c/ で始まるパスを C:/ と同じように探すこと。"""
    root = Path(os.environ["SystemRoot"]).as_posix()
    for head in (root[:2], f"/{root[0].lower()}"):
        script = f"setopt extendedglob; print -r -- (#i){head}{root[2:].swapcase()}/system32/WHOAM?.exe"
        done = zsh(exe, "-fc", script)
        expected = f"{head}{root[2:]}/system32/whoami.exe\n"
        check((done.stdout.lower(), done.stderr), (expected.lower(), ""))


def test_oversized_names_are_refused(exe: Path) -> None:
    """扱える長さを超える名前を、途中で切った別の名前とみなさないこと。"""
    script = """zmodload zsh/files; print keep > a; long=./${(l:4094::/:)}a
for f in $long{,/b} /tmp/$long $PWD/$long; do print x > $f; zf_rm $f; [[ -e $f ]]; cd $f && print moved; done 2>/dev/null
cd /${(l:5000::x:)} 2>/dev/null && print moved; : < //./pipe/${(l:300::x:)} && print opened
$PY -c 'import sys;print(len(sys.argv[1])>5000)' /tmp/${(l:5000::x:)}
print -r -- $(<a) *"""
    with work_dir() as work:
        done = zsh(exe, "-fc", f"cd -- {shlex.quote(Path(work).as_posix())}; {script}")
        check(done.stdout.split(), ["True", "keep", "a"])


def run_in(exe: Path, work: str, script: str, *args: str, **env: str) -> list[str]:
    """work へ移って台本を実行し、標準出力と標準エラー出力の行を順に返す。"""
    body = f"cd -- {shlex.quote(Path(work).as_posix())} || exit; {script}"
    done = zsh(exe, "-fc", body, "zsh", *args, **env)
    return done.stdout.splitlines() + done.stderr.splitlines()


def test_modifiers_of_missing_paths(exe: Path) -> None:
    r"""まだ無い C:\... のパスでも :A と :P がすぐに答えを返し、元の値も変わらないこと。"""
    # 環境変数の綴り (C:\WINDOWS) は、実際のフォルダの名前と大文字・小文字が違うことがある
    root = str(Path(os.environ["SystemRoot"]).resolve())
    drive = Path(root).drive
    cases = {
        rf"{root}\nope.txt": Path(root, "nope.txt").as_posix(),
        rf"{root}\nope\a\b": Path(root, "nope/a/b").as_posix(),
        rf"{Path(root).as_posix()}/nope\a": Path(root, "nope/a").as_posix(),
        rf"{drive}\nope\q": f"{drive}/nope/q",
        rf"{drive}\nope\..\q": f"{drive}/q",
        rf"/{drive[0].lower()}/nope/q": f"{drive}/nope/q",
        r"\nope": "/nope",
        r"\nope\a": "/nope/a",
    }
    script = "x=$1 y=($1); print -r -- ${x:A} ${y:A} $x $y"
    for path, want in cases.items():
        done = zsh(exe, "-fc", script, "zsh", path, timeout=10)
        check(done.stdout.split(), [want, want, path, path])
        if ".." not in path:
            done = zsh(exe, "-fc", "x=$1; print -r -- ${x:P}", "zsh", path, timeout=10)
            check(done.stdout.split(), [want])
    script = "setopt chaselinks; HOME=$1; print -r -- $HOME"
    done = zsh(exe, "-fc", script, "zsh", rf"{drive}\nope\q", timeout=10)
    check(Path(done.stdout.strip()), Path(drive, "/nope/q"))


def test_modifiers_keep_history_quotes(exe: Path) -> None:
    r"""履歴の語の「\ 」は空白を表すため、まだ無いパスに :A を付けても '/' に変えないこと。"""
    for modifier in ("A", "P"):
        lines = f': C:/nope\\ dir/x\nprint -r -- "!:1:{modifier}"\n'
        check(zsh_stdin(exe, lines).stdout.split("\n")[0], r"C:/nope\ dir/x")


def test_modifiers_keep_history_backslashes(exe: Path) -> None:
    r"""履歴の語の「\\\\」は 1 つの区切りを表すため、:A と :P を付けても、まだ無い部分で「\\」が減らないこと。"""
    # 環境変数の綴り (C:\WINDOWS) は、実際のフォルダの名前と大文字・小文字が違うことがある
    root = str(Path(os.environ["SystemRoot"]).resolve())
    folder = Path(root).as_posix()
    drive = Path(root).drive
    cases = {
        rf"{root}\nope.txt": rf"{folder}\nope.txt",
        rf"{root}\nope\x": rf"{folder}\nope\x",
        rf"{drive}\nope\x": rf"{drive}\nope\x",
    }
    for path, want in cases.items():
        word = path.replace("\\", "\\\\")
        for modifier in ("A", "P"):
            # 引用符があってもなくても、「\\」は 1 つの「\」としてコマンドへ渡る
            for use in (f"!:1:{modifier}", f'"!:1:{modifier}"'):
                lines = f": {word}\nprint -r -- {use}\n"
                got = zsh_stdin(exe, lines).stdout.split("\n")[0]
                check((path, use, got), (path, use, want))


def test_named_folder_spellings(exe: Path) -> None:
    r"""/c/dir や C:\dir と書いて登録したフォルダも %~ で短くなり、登録した値は書いたまま残ること。"""
    with work_dir() as work:
        folder = Path(work).resolve() / "漢字"
        Path(folder, "sub").mkdir(parents=True)
        path = folder.as_posix()
        drive, rest = path[0].lower(), path[2:]
        same = [path, f"/{drive}{rest}", str(folder), f"{drive}:{rest}"]
        script = r"""hash -d w=$D; cd ~w/sub; print -rP '%~ %1~ %(4~.long.short)'
print -rD -- $PWD; print -r -- ${(D)PWD}; dirs; [[ ~w == $D && $nameddirs[w] == $D ]]; print $?
unhash -d w; HOME=$D; print -rP '%~'; print -r -- $HOME"""
        script = f"zmodload zsh/parameter; {script}"
        for value in same:
            shown = zsh(exe, "-fc", script, D=value).stdout.splitlines()
            want = ["~w/sub sub short"] + ["~w/sub"] * 3 + ["0", "~/sub", value]
            check((value, shown), (value, want))
    script = (
        r"hash -d t=/tmp r=/; cd /tmp; print -rP '%~'; HOME=/; cd C:/; print -rP '%~'"
    )
    check(zsh(exe, "-fc", script).stdout.split(), ["~t", "C:/"])


def test_named_folder_in_japanese(exe: Path) -> None:
    """日本語のフォルダを指す変数を ~変数 と書いたとき、何度使っても同じ場所になり、%~ が短くなること。"""
    lines = """cd ~D; print -P '1 %~'; cd ..; cd ~D; print -P '2 %~'
[[ ~D == $D ]]; print 3 $?; D+=/x; [[ ~D == $D ]]; print 4 $?
setopt auto_name_dirs; E=$F; cd ~E; print -P '5 %~'
"""
    for name in ("漢字", "あ", "plain"):
        with work_dir() as work:
            folder = Path(work).resolve() / name
            folder.mkdir()
            path = folder.as_posix()
            head = f"D={shlex.quote(path)} F={shlex.quote(path)}\n"
            done = zsh_stdin(exe, head + lines)
            want = ["1 ~D", "2 ~D", "3 0", "4 0", "5 ~E"]
            check((name, done.stdout.splitlines()), (name, want))


def test_absolute_modifier_with_mixed_separators(exe: Path) -> None:
    r"""「\」と「/」が混じったパスに「..」があっても、:a が正しい場所を返すこと。「..」が無ければ「\」は残る。"""
    cases = {
        r"C:/p\q/../r": "C:/p/r",
        r"C:\p\q/../r": "C:/p/r",
        r"C:\p\q\s/../..": "C:/p",
        r"\\s\h\a/../b": "//s/h/b",
        r"\\s\h/../b": "//s/h/b",
        r"C:\p/q..\r": r"C:\p/q..\r",
        r"C:\p\.../q": r"C:\p\.../q",
        r"C:\p//q": r"C:\p/q",
    }
    script = "for x; do y=($x); print -r -- ${x:a} ${y:a} $x; done"
    done = zsh(exe, "-fc", script, "zsh", *cases)
    check(
        done.stdout.splitlines(),
        [f"{want} {want} {path}" for path, want in cases.items()],
    )


def test_network_path_modifiers(exe: Path) -> None:
    """:a が //server/share を根として扱うこと。文字列だけを見るため、接続できなくてもよい。"""
    cases = {
        "//no-such.invalid/share/a/../b": "//no-such.invalid/share/b",
        "//no-such.invalid/share/../../b": "//no-such.invalid/share/b",
        "//no-such.invalid/share/../b": "//no-such.invalid/share/b",
        "//no-such.invalid/share//a/./b/": "//no-such.invalid/share/a/b",
        "//no-such.invalid/share": "//no-such.invalid/share",
        "///a/b": "/a/b",
        "/../b": "/b",
        "/a/../../b": "/b",
        "/..": "/",
        "C:/../b": "C:/b",
        "//": "/",
    }
    script = "for x; do print -r -- ${x:a}; done"
    done = zsh(exe, "-fc", script, "zsh", *cases)
    check(done.stdout.splitlines(), list(cases.values()))


def test_modifiers_on_network_share(exe: Path) -> None:
    """ネットワークのフォルダの中で、:a と :A が開けるパスを返すこと。まだ無いファイルでも同じ。"""
    with work_dir() as work:
        folder = Path(work).resolve().as_posix()
        share = f"//localhost/{folder.replace(':', '$', 1)}"
        if not os.path.exists(share):
            print("SKIP test_modifiers_on_network_share: 管理用の共有が見えない")
            return
        Path(work, "lib.zsh").write_text("print loaded\n", newline="\n")
        body = "source ${0:A:h}/lib.zsh; print -r -- ${0:A:h}\n"
        Path(work, "main.zsh").write_text(body, newline="\n")
        done = zsh(exe, "-f", f"{share}/main.zsh")
        check(done.stdout.splitlines(), ["loaded", share])
        script = """f=lib.zsh n=nope/x; print -r -- $PWD ${f:a} ${f:A} ${f:P} l*(:a) l*(:A)
print -r -- ${n:a} ${n:A} ${n:P}"""
        want = [" ".join([share] + [f"{share}/lib.zsh"] * 5)]
        want += [" ".join([f"{share}/nope/x"] * 3)]
        done = zsh(exe, "-fc", f"cd -- $S; {script}", S=share)
        check(done.stdout.splitlines(), want)
        missing = "//localhost/no-such-share/a/b"
        done = zsh(exe, "-fc", "print -r -- ${S:A} ${S:P}", S=missing)
        check(done.stdout.split(), [missing] * 2)
        root = "/".join(share.split("/")[:4])
        done = zsh(exe, "-fc", "print -r -- ${S:P}", S=f"{root}/../../..")
        check(done.stdout.split(), [root])


def test_cd_through_mounted_drive(exe: Path) -> None:
    r"""CDPATH や変数が /c/... や C:\... の形でも、移動した先の $PWD は C:/... になること。"""
    with work_dir() as work:
        folder = Path(work).resolve()
        mounted = f"/{folder.drive[0].lower()}{folder.as_posix()[2:]}"
        names = ["plain", "日本", "あい", "メモ"]
        for name in names:
            Path(work, "top", name).mkdir(parents=True)
        for name in names:
            want = f"{folder.as_posix()}/top/{name}"
            tries = [
                "cd $M/top/$N",
                "CDPATH=/c/no-such-dir:$M/top:/tmp; cd $N",
                "cdpath=($W'\\top'); cd $N",
                "setopt cdablevars; v=$M/top; cd v/$N",
                "setopt cdablevars; v=$W'\\top\\'$N; cd v",
                "setopt chaselinks; CDPATH=$M/top; cd $N",
                "CDPATH=$M; pushd top/$N",
                "cd $M/top/$N/no-such-dir 2>/dev/null; cd ./top/$N",
            ]
            for line in tries:
                script = f"{line} >/dev/null; print -r -- $PWD"
                got = run_in(exe, str(folder), script, M=mounted, W=str(folder), N=name)
                check((line, got), (line, [want]))
            script = "cd $M/top/$N/no-such-dir"
            got = run_in(exe, str(folder), script, M=mounted, N=name)
            error = "zsh:cd:1: no such file or directory: "
            check(got, [f"{error}{want}/no-such-dir"])


def test_autoload_backslash_path(exe: Path) -> None:
    r"""autoload に C:\... の形のパスを渡しても、関数を読み込めること。無いパスで落ちないこと。"""
    with work_dir() as work:
        folder = Path(work).resolve()
        Path(work, "ff").write_text("print loaded\n", newline="\n")
        script = "autoload -Uz -- $F; ff; autoload -Uz -- $F; ff; print -r -- $functions_source[ff]"
        done = zsh(exe, "-fc", script, F=rf"{folder}\ff")
        check(done.stdout.splitlines(), ["loaded"] * 2 + [f"{folder.as_posix()}/ff"])
    for path in (r"C:\nope\ff", r"\ff"):
        done = zsh(exe, "-fc", "autoload -Uz -- $F; print $?", F=path)
        check(done.stdout.split(), ["0"])


def test_autoload_from_japanese_folder(exe: Path) -> None:
    """日本語のフォルダの関数で、$functions_source と $funcsourcetrace が実際のパスになること。"""
    body = 'print -r -- "$functions_source[ff]" "${funcsourcetrace[1]%:*}"\n'
    # {} の後の ff は、fpath、絶対パス、-r で探しておく場合、.zwc の順に読み込む
    scripts = ("fpath=($F)", "autoload -Uz $F/ff", "fpath=($F); autoload -r ff")
    scripts += ("zcompile -U $F/ff; zf_rm $F/ff; fpath=($F)",)
    for name in ("漢字", "a漢b", "あ"):
        for script in scripts:
            with work_dir() as work:
                folder = Path(work).resolve() / name
                folder.mkdir()
                Path(folder, "ff").write_text(body, "utf-8", newline="\n")
                script = (
                    f"zmodload zsh/files; {script}; autoload -Uz ff; ff; whence -v ff"
                )
                done = zsh(exe, "-fc", script, F=folder.as_posix())
                path = f"{folder.as_posix()}/ff"
                want = f"{path} {path}\nff is a shell function from {path}\n"
                check(
                    (name, script, done.stdout, done.stderr), (name, script, want, "")
                )


def test_command_output_keeps_lone_cr(exe: Path) -> None:
    r"""コマンドの出力の CR LF は LF にするが、LF を伴わない CR は残すこと。"""
    script = r"""printf 'f\r' > f
CR=$(printf '\r'); line=$'hello\r'; print -r -- ${(qqqq)${line%$CR}}
for x in "$(printf 'a\r')" "$(printf 'a\r\r\n')" "`printf '\r'`" "$(<f)" "$(printf 'a\r\nb\r\n')" "$(cmd.exe /c echo hi)"; do
print -r -- ${(qqqq)x}; done"""
    want = [r"$'hello'", r"$'a\r'", r"$'a\r'", r"$'\r'", r"$'f\r'", r"$'a\nb'", "$'hi'"]
    with work_dir() as work:
        check(run_in(exe, work, script), want)


def test_zcompile_of_crlf_files(exe: Path) -> None:
    """CR LF の台本や関数を zcompile しても、そのまま読み込んだときと同じ結果になること。"""
    files = {
        "simple.zsh": "echo simple\nx='a\nb'; print -r -- ${(qqqq)x}\n",
        "block.zsh": "if true; then\n  echo block\nfi\n",
        "func": "if true; then\n  echo func\nfi\n",
    }
    script = """zcompile -U func; zcompile simple.zsh; zcompile block.zsh; print $? *.zwc
source ./simple.zsh; source ./block.zsh; fpath=($PWD); autoload -Uz func; func"""
    want = ["0 block.zsh.zwc func.zwc simple.zsh.zwc"]
    want += ["simple", r"$'a\nb'", "block", "func"]
    with work_dir() as work:
        for name, text in files.items():
            Path(work, name).write_text(text, newline="\r\n")
        check(run_in(exe, work, script), want)


def test_crlf_at_buffer_boundary(exe: Path) -> None:
    """CR LF の台本で、行の長さが読み込みの区切り (8191 バイト) と重なっても、値に CR が付かないこと。"""
    lengths = [n + d for n in (8191, 16382) for d in (-3, -2, -1, 0, 1)]
    text = "".join(f"x={'a' * (n - 2)}\nprint ${{#x}} ${{x[-1]}}\n" for n in lengths)
    with work_dir() as work:
        script = Path(work, "long.zsh")
        script.write_text(text, newline="\r\n")
        done = zsh(exe, "-f", script.as_posix())
    check(done.stdout.splitlines(), [f"{n - 2} a" for n in lengths])


def test_functions_accept_drive_paths(exe: Path) -> None:
    """付属関数が、C:/ で始まるパスも絶対パスとして扱うこと。"""
    with work_dir() as work:
        script = "mkdir -p a/b c; autoload -Uz relative; relative $PWD/a/b $PWD/c"
        done = in_dir(exe, work, script)
        check((done.stdout, done.stderr), ("../a/b\n", ""))


def test_vcs_info_accepts_drive_paths(exe: Path) -> None:
    """vcs_info の command に指定した C:/ で始まるパスを、使えるコマンドと認めること。"""
    script = (
        "autoload -Uz VCS_INFO_check_com; "
        "for c in $(whence -p whoami) whoami C:/missing/whoami; do VCS_INFO_check_com $c; print $?; done"
    )
    done = zsh(exe, "-fc", script)
    check((done.stdout, done.stderr), ("0\n0\n1\n", ""))


def test_calendar_starts_without_files(exe: Path) -> None:
    """予定のファイルがまだ無くても calendar_add と calendar -d が使え、ロックのファイルを残さないこと。"""
    with work_dir() as home:
        script = (
            "zmodload -F zsh/files b:rm b:mv; autoload -Uz calendar calendar_add; "
            "calendar_add '2030/01/02 10:00 Dentist' && calendar -d 2029/12/31 2030/01/05"
        )
        done = zsh(exe, "-fc", script, HOME=home, ZDOTDIR=home)
        check((done.returncode, done.stderr), (0, ""))
        check("Dentist" in done.stdout, True)
        check(sorted(os.listdir(home)), ["calendar", "calendar.old"])


def test_command_table_has_no_data_files(exe: Path) -> None:
    """DLL などの実行できないファイルをコマンドの表に入れず、拡張子付きの名前は残すこと。"""
    with work_dir() as work:
        for name in ("a.dll", "b.DAT", "c.exe", "d.cmd", "e.py", "f.dll.exe", "dll"):
            Path(work, name).write_bytes(b"")
        done = in_dir(exe, work, "path=($PWD); print -r -- ${(ok)commands}")
        names = "c c.exe d d.cmd dll e.py f.dll f.dll.exe".split()
        check(done.stdout.split(), names)


def test_run_help_shows_builtins(exe: Path) -> None:
    """man も PAGER も無くても、run-help が付属の説明を表示すること。"""
    system = str(Path(os.environ["SystemRoot"], "System32"))
    script = r"autoload -Uz run-help; \run-help pwd; \run-help -l"
    for pager in ("", "more.com"):
        done = zsh(exe, "-fc", script, PATH=system, PAGER=pager, HELPDIR="")
        check(done.stdout.split("\n")[0].rstrip("\r"), "pwd [ -rLP ]")
        check(("colon" in done.stdout, done.stderr), (True, ""))


def test_compinit_without_external_commands(exe: Path) -> None:
    """mv などの外部コマンドが無くても、compinit が結果を保存し、次の起動で使えること。"""
    with work_dir() as home:
        system = str(Path(os.environ["SystemRoot"], "System32"))
        script = "autoload -Uz compinit; compinit -u; print $+_comps[ls]"
        for _ in range(2):
            done = zsh(exe, "-fc", script, PATH=system, HOME=home, ZDOTDIR=home)
            check((done.stdout, done.stderr), ("1\n", ""))
            check(os.listdir(home), [".zcompdump"])


def test_completion_locale(exe: Path) -> None:
    """補完が外部コマンドを呼ぶ前に、locale を起動せずに文字の扱いを決めること。"""
    script = (
        "locale() { print -u2 started }; unset LANG LC_ALL LC_CTYPE; "
        'eval "$SETTING"; autoload -Uz _comp_locale; _comp_locale; '
        'x=日本; print -r -- $LC_CTYPE $LANG "$LC_ALL" $#x'
    )
    for setting, expected in (
        ("", "C.UTF-8 C  2\n"),
        ("LANG=ja_JP.UTF-8", "ja_JP.UTF-8 C  2\n"),
        ("LANG=ja_JP.UTF-8 LC_ALL=C", "C C  6\n"),
    ):
        done = zsh(exe, "-fc", script, SETTING=setting)
        check((setting, done.stdout, done.stderr), (setting, expected, ""))


def test_every_timezone_is_known(exe: Path) -> None:
    """表にある地域名をすべて引けること。引けない名前と読めない規則は UTC になるため、略称で見分ける。"""
    table = (ROOT / "win32/src/timezone_table.h").read_text("utf-8")
    zones = re.findall(r'\{"([^"]+)", "([^"]+)"\}', table)
    names = [name for name, rule in zones if not rule.startswith("UTC")]
    script = """zmodload zsh/datetime; export TZ
        for TZ; do strftime -s abbreviation %Z 0; [[ $abbreviation != UTC ]] || print -r -- $TZ; done
        print $#"""
    check(zsh(exe, "-fc", script, "zsh", *names).stdout.split(), [str(len(names))])
    check(len(names) > 500, True)


def test_empty_timezone_is_utc(exe: Path) -> None:
    """export していない空の TZ も、strftime では UTC になること。"""
    script = "zmodload zsh/datetime; unset TZ; TZ=; strftime '%H %Z' 0"
    check(zsh(exe, "-fc", script).stdout, "00 UTC\n")


def test_unprintable_time_in_history(exe: Path) -> None:
    """日付にできない大きな時刻が履歴や予定にあっても、その時刻だけを省いて一覧を出すこと。"""
    script = """zmodload zsh/sched; HISTSIZE=10
        print -rl -- ': 1720000000123456789:0;echo a' ': 1720000000:0;echo b' > history; fc -R history
        for option in -lf -lE -ld -li; do fc $option 1; done; sched +100000000000000000 echo c; sched"""
    with work_dir() as work:
        done = zsh(exe, "-fc", f"cd -- {shlex.quote(Path(work).as_posix())}; {script}")
    lines = [line.split() for line in done.stdout.splitlines()]
    check(lines[0:8:2], [["1", "echo", "a"]] * 4)
    check([line[-2:] for line in lines[1:8:2]], [["echo", "b"]] * 4)
    check(all(len(line) > 3 for line in lines[1:8:2]), True)
    check(lines[8:], [["1", "echo", "c"]])


def test_schedule_after_2038(exe: Path) -> None:
    """2038 年以降の予定が、過去の時刻に化けて、すぐに実行されないこと。+700000:00 は約 80 年後である。"""
    script = """zmodload zsh/sched; sched +700000:00 echo ran; sched 9000000000 echo ran
        print ${zsh_scheduled_events%%:*}; sched"""
    lines = zsh(exe, "-fc", script).stdout.splitlines()
    relative, absolute = map(int, lines[0].split())
    check(abs(relative - time.time() - 700000 * 3600) < 60, True)
    check(absolute, 9000000000)
    check([line.split()[-2:] for line in lines[1:]], [["echo", "ran"]] * 2)


def character_class(exe: Path, text: str, name: str) -> str:
    """text のうち、[[:name:]] に一致する文字だけを返す。"""
    script = f"x={shlex.quote(text)}; print -rn -- ${{x//[^[:{name}:]]/}}"
    return zsh(exe, "-fc", script).stdout


def test_character_width(exe: Path) -> None:
    """桁の計算が Linux と端末の表示に合うこと。"""
    groups = {
        # 重なる文字と書式文字。\u3099 は濁点、\ufe0f は絵文字の指定である
        "0": "\u0301\u3099\u200d\ufe0f",
        # 幅があいまいな文字、アイコンフォントの私用領域、1 桁で表示される絵文字、インド系の母音記号
        "1": "aé→○─◯₿\ue0b0\U000f0001🗑🖥\u093e\u00ad",
        # 新しい絵文字、令和、新しい漢字。国旗を作る文字は、Linux では 1 桁だが conhost に合わせる
        "2": "あ😀🥺🧡🫠㋿鿖𰻞\U0001f1ef",
    }
    for width, characters in groups.items():
        script = "for c in ${(s::)1}; do print -rn -- ${(m)#c}; done"
        done = zsh(exe, "-fc", script, "zsh", characters)
        check(done.stdout, width * len(characters))
    done = zsh(
        exe,
        "-fc",
        "print -r -- ${(q)1} ${(V)1}; print -P '%8>..>🥺🥺🥺🥺🥺%>>|'",
        "zsh",
        "🥺",
    )
    check(done.stdout, "🥺 🥺\n🥺🥺🥺..|\n")


def test_character_classes(exe: Path) -> None:
    """記号、英字、空白の分類が Linux と同じであること。"""
    symbols, letters = "→★●€①「」※＋±〒🥺\ue0b0", "aéあ漢𰻞ªᅡ\u093e٣"
    marks, spaces, no_break = "\u0301\u3099", " \t\u3000\u2003", "\u00a0\u2007\u202f"
    unassigned = "\u0378"
    text = symbols + letters + marks + spaces + no_break + unassigned
    expected = {
        "punct": symbols + marks + no_break,
        "alpha": letters,
        "alnum": letters,
        "graph": symbols + letters + marks + no_break,
        "print": symbols + letters + marks + " \u3000\u2003" + no_break,
        "space": spaces,
        "blank": spaces,
        "cntrl": "\t",
    }
    for name, wanted in expected.items():
        check(character_class(exe, text, name), wanted)
    check(character_class(exe, "aAßǅªⅣΣ", "lower"), "aßǅª")
    check(character_class(exe, "aAßǅªⅣΣ", "upper"), "AǅⅣΣ")
    done = zsh(exe, "-fc", "print -r -- ${(U):-éǆᾀ} ${(L):-ÉΣᾈ}")
    check(done.stdout, "ÉǄᾈ éσᾀ\n")


def test_terminal_abilities(exe: Path) -> None:
    """行編集の表示を崩す能力を、行編集に見せないこと。"""
    script = """zmodload zsh/termcap zsh/terminfo
print -r -- ${+termcap[dc]} ${+termcap[ic]} ${+terminfo[ich1]} ${(V)terminfo[dch1]} ${(V)termcap[DC]} ${+termcap[IC]}"""
    done = zsh(exe, "-fc", script, TERM="xterm-256color")
    check(done.stdout, "0 0 0 ^[[P ^[[%p1%dP 1\n")


def test_regex_extensions(exe: Path) -> None:
    """glibc には無いが以前から =~ で使えた書き方が、引き続き使えること (Linux と同じ部分は shell_regex.zsh)。"""
    script = r"""t() { [[ $1 =~ $2 ]] && print -r -- "$MATCH" || print no }
t v12 '\d+'; t 12v '\D'; t $'a\tb' 'a\tb'; t $'a\nb' 'a\nb'; t a-_b '[a-z-_]+'
t 漢字かなカナ '[ぁ-ん]+'; t カ '^[あ-ん]$'; t É '^[à-þ]$'; unsetopt case_match; t É '^[à-þ]$'"""
    expected = ["12", "v", "a\tb", "a", "b", "a-_b", "かな", "no", "no", "É"]
    check(zsh(exe, "-fc", script, LC_ALL="C.UTF-8").stdout.split("\n")[:-1], expected)


def test_build_scripts(exe: Path) -> None:
    """PCRE2 の取得、リソースの変換、cmake への指定、配布用の zip の作成、設置 (tests/windows_build.py)。"""
    for part in windows_build.CHECKS:
        run_part(part, exe)


def test_terminfo_of_dumb_terminal(exe: Path) -> None:
    """TERM=dumb では、使えない項目が "no" という値にならず、無い項目として扱われること。"""
    script = """zmodload zsh/terminfo
print $+terminfo[smkx]:$terminfo[kcuu1]:$+terminfo[kLFT5]:$+terminfo[zzz]:$terminfo[am]:$terminfo[bw]
print ${(V)terminfo[cr]}${(V)terminfo[bel]}; echoti smkx 2>/dev/null; print $?"""
    done = zsh(exe, "-fc", script, TERM="dumb")
    check(done.stdout, "0::0:0:yes:no\n^M^G\n1\n")


def test_terminfo_values(exe: Path) -> None:
    """修飾キー付きのキーや罫線などの項目が、ncurses の xterm-256color と同じ値になること。"""
    expected = {
        "kLFT5": "^[[1;5D",
        "kDC3": "^[[3;3~",
        "kRIT": "^[[1;2C",
        "kHOM": "^[[1;2H",
        "kf13": "^[[1;2P",
        "kf32": "^[[19;5~",
        "kf63": "^[[1;4R",
        "smacs": "^[(0",
        "sgr0": "^[(B^[[m",
        "rmam": "^[[?7l",
        "Se": "^[[2 q",
        "kLFT8": "",
        "kf64": "",
    }
    script = """zmodload zsh/terminfo zsh/termcap; for k; do print -r -- ${(V)terminfo[$k]}; done
print ${(V)termcap[me]} ${(V)termcap[#4]} ${${(k)terminfo}[(I)kLFT5]}
for a in '0 1 0 0 0 1' '1' '0 0 1 0 0 0 0 0 1'; do print -r -- ${(V)"$(echoti sgr $=a)"}; done
print -r -- ${(V)"$(echoti rep 65 5)"}"""
    done = zsh(exe, "-fc", script, "zsh", *expected, TERM="xterm-256color")
    lines = done.stdout.splitlines()
    check(dict(zip(expected, lines)), expected)
    sgr = ["^[(B^[[0;1;4m", "^[(B^[[0;7m", "^[(0^[[0;7m"]
    check(lines[len(expected) :], ["^[[m ^[[1;2D 0", *sgr, "A^[[4b"])


def test_select_from_pipe(exe: Path) -> None:
    """パイプから読む select が、入力を待つ間に届いた TERM ですぐに終わり、残りの入力も失わないこと。"""
    script = """print 'q\n2' | { select x in a b; do print -r -- "[$REPLY]"; break; done 2>/dev/null; read y; print $y }
zsh -fc 'select x in a b; do :; done' < <(sleep 20) 2>/dev/null & sleep 1; kill -TERM $!; wait $!; print $? $((SECONDS < 10))"""
    done = zsh(exe, "-fc", script, PATH=f"{exe.parent}{os.pathsep}{os.environ['PATH']}")
    check(done.stdout.split(), ["[q]", "2", "143", "1"])


def test_interactive_shell_on_hidden_console(exe: Path) -> None:
    """画面を出さずに起動した対話モードの zsh が、標準入力からコマンドを読むこと。ジョブ制御は残ること。"""
    done = zsh_stdin(exe, "echo hi\necho $options[monitor]\nexit 5\n", "-fi")
    check((done.stdout, done.returncode), ("hi\non\n", 5))


def zsh_stdin(exe: Path, lines: str, *options: str) -> subprocess.CompletedProcess:
    """対話モードの zsh に、標準入力から行を渡す。options を省けば、端末から読まないよう行編集を無効にする。"""
    return subprocess.run(
        [str(exe), *(options or ("-fi", "+Z"))],
        input=lines,
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=30,
        creationflags=NO_WINDOW,
    )


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    ensure_offscreen()
    exe, failed = Path(args.exe).resolve(), 0
    for name, test in list(globals().items()):
        if not (name.startswith("test_") and callable(test)) or args.k not in name:
            continue
        if skipped(__file__, name):
            continue
        if "_long_" in name and not long_paths_enabled():
            print(f"SKIP {name}: 長いパスを許可する Windows の設定が無効")
            continue
        try:
            test(exe)
            print(f"PASS {name}")
        except (AssertionError, ValueError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {name}: {err}")
    print(f"失敗 {failed} 件")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
