#!/usr/bin/env python3
"""互換層の追跡ログ (環境変数 WINZSH_TRACE) を検査する。

使い方:
    python tests/windows_trace.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import re
import shlex
import subprocess
import sys
from pathlib import Path

from peer import work_dir

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
LINE = re.compile(
    r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{6}Z (\d+) ([a-z-]+)((?: [a-z_0-9]+=(?:(?:,?\"(?:[^\"\\]|\\.)*\")+|\S*))*)"
)


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def run(exe: Path, work: str, script: str, **env: str) -> subprocess.CompletedProcess:
    path = f"{exe.parent}{os.pathsep}{os.environ['PATH']}"
    return subprocess.run(
        [str(exe), "-fc", script],
        cwd=work,
        env=os.environ | {"PATH": path} | env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
        creationflags=NO_WINDOW,
    )


def parse(log: Path) -> list[tuple[int, str, str]]:
    """全行が決まった書式であることを確かめ、(PID, 操作, 項目) の一覧にする。"""
    events = []
    assert log.exists(), "ログが作られていない"
    text = log.read_text("utf-8")
    assert text.endswith("\n"), text[-200:]
    for line in text.splitlines():
        found = LINE.fullmatch(line)
        assert found, f"書式が崩れている: {line!r}"
        events.append((int(found[1]), found[2], found[3].strip()))
    return events


def trace(
    exe: Path, script: str, **env: str
) -> tuple[list[tuple[int, str, str]], str, str]:
    """script を追跡付きで実行し、(記録、標準出力、ログの全文) を返す。"""
    with work_dir() as work:
        done = run(exe, work, script, WINZSH_TRACE="trace.log", **env)
        check(done.stderr, "")
        log = Path(work, "trace.log")
        return parse(log), done.stdout, log.read_text("utf-8")


def test_disabled_by_default(exe: Path) -> None:
    with work_dir() as work:
        env = {k: v for k, v in os.environ.items() if not k.startswith("WINZSH_TRACE")}
        subprocess.run(
            [str(exe), "-fc", "(:)"], cwd=work, env=env, creationflags=NO_WINDOW
        )
        check(os.listdir(work), [])


def test_records_calls(exe: Path) -> None:
    """fork・exec・wait・kill・シグナル・パイプ・open が、呼び出した PID とともに残ること。"""
    script = """
print $$; (exit 3); print x | read y; cmd.exe /c 'exit 4'
trap : USR1; kill -USR1 $$; (while :; do :; done) & kill $!; wait $!; print x > made; { : < none/file } 2>/dev/null
"""
    events, out, _ = trace(exe, script)
    shell = int(out.split()[0])
    mine = [(event, rest) for pid, event, rest in events if pid == shell]
    child = next(rest.split("=")[1] for event, rest in mine if event == "fork")
    assert (int(child), "forked", f"parent={shell}") in events, events
    assert (int(child), "exit", "code=3") in events, events
    for want in (
        ("wait", f"pid={child} exit=3"),
        ("kill", f"target={shell} sig=USR1 result=0"),
        ("signal", "sig=USR1 action=handler"),
        ("open", 'path="none/file" mode=read result=-1'),
        ("open", 'path="made" mode=write,create,truncate result='),
        ("pipe", "read="),
    ):
        assert any(e == want[0] and want[1] in r for e, r in mine), (want, mine)
    assert any(e == "wait" and r.endswith(" signal=TERM") for e, r in mine), mine
    rest = [(event, text) for _, event, text in events]
    assert any(e == "exec" and "cmd.exe" in r and "argc=3" in r for e, r in rest), rest
    assert any(e == "exec-end" and "win32_code=0x4" in r for e, r in rest), rest


def test_arguments_are_opt_in(exe: Path) -> None:
    """秘密を含みうる引数と環境変数は、既定では残さないこと。"""
    script = "TOKEN=secret-env cmd.exe /c 'rem secret-arg'"
    check("secret" in trace(exe, script)[2], False)
    text = trace(exe, script, WINZSH_TRACE_ARGS="1")[2]
    check(("secret-arg" in text, "secret-env" in text), (True, False))


def test_lines_never_mix(exe: Path) -> None:
    """多数のプロセスが同時に書いても、改行を含む名前を開いても、1 件が 1 行に収まること。"""
    script = """
: > x; for i in {1..24}; do ( for j in {1..150}; do : < x; done; { : < $'a\\nb"c' } 2>/dev/null ) & done; wait
"""
    events, _, text = trace(exe, script)
    check(text.count(r'path="a\x0ab\"c"'), 24)
    # 24 個の子が、それぞれ 150 回ずつ開いた分に欠けが無いこと
    check(
        sum(e == "open" and r.startswith('path="x" mode=read ') for _, e, r in events),
        24 * 150,
    )


def test_nested_shell_after_cd(exe: Path) -> None:
    """相対パスで指定しても、別のフォルダから起動した zsh が同じファイルへ書くこと。"""
    events, _, _ = trace(exe, "mkdir sub; cd sub; zsh -fc 'exit 5'; print -l *(N)")
    check(
        [r.split()[-1] for _, e, r in events if e == "start"], ["nested=0", "nested=1"]
    )


def test_terminal_settings(exe: Path) -> None:
    """端末の設定の変更が残ること。"""
    script = """
zmodload zsh/zpty; zpty t 'stty -echo; print done'; zpty -r t line '*done*'; zpty -d t
"""
    events, _, _ = trace(exe, script)
    settings = [r for _, e, r in events if e == "tcsetattr"]
    assert any("echo=0" in r and "result=0" in r for r in settings), events


def heads_read(exe: Path, script: str) -> list[str]:
    """script の中で、実行できるかを調べるために先頭を読まれたファイルの名前。"""
    events, _, _ = trace(exe, script)
    return sorted(Path(r[6:-1]).name for _, e, r in events if e == "read-head")


def test_files_are_not_read_needlessly(exe: Path) -> None:
    """実行ビットが結果に影響しない場面で、ファイルを 1 つずつ読まないこと。

    読むとウイルス対策ソフトの検査が入り、compinit のように多数のファイルを調べる処理が数秒かかる。
    """
    make = "mkdir d; print '# x' > d/a; print '# x' > d/b; "
    for quals in ("u0", "^u0u1000", "g0", "f:o+w:", "f:u-w:", "w", "=", "s", "p"):
        check((quals, heads_read(exe, f"{make}x=(d/*(N{quals}))")), (quals, []))
    for quals in ("*", "x", "X", "f:u+x:", "f:o-x:", "f=644", "u0,x"):
        check((quals, heads_read(exe, f"{make}x=(d/*(N{quals}))")[:1]), (quals, ["a"]))
    # 関数の読み込みと source は、更新時刻を比べるだけで足りる
    check(heads_read(exe, f"{make}fpath=($PWD/d); autoload -U a; whence x; a"), [])
    check(heads_read(exe, f"{make}x() :; . d/a"), [])


def test_unfetched_files_are_not_read(exe: Path) -> None:
    """手元に中身が無いファイル (OneDrive の「オンラインのみ」など) を、一覧や属性の表示のために読まないこと。

    読むと取得が始まる。ここでは、同じ扱いになるオフラインの属性を付けて確かめる。
    """
    make = "print '#!/bin/sh' > a.pdf; print '#!/bin/sh' > tool; print MZ > b.exe; attrib +o a.pdf; attrib +o tool; attrib +o b.exe; "
    make += "zmodload zsh/stat; "
    for legacy in ({}, {"WINZSH_NO_STAT_BY_NAME": "1"}):
        script = "[[ -x a.pdf ]]; print $?; zstat +size a.pdf; print -r -- *(N*); print -rl -- *.pdf(T)"
        events, out, _ = trace(exe, make + script, **legacy)
        check([r for _, e, r in events if e == "read-head"], [])
        check(out.splitlines(), ["1", "10", "b.exe", "a.pdf "])
    # コマンドとして探すときは、これから実行するため、取得してでも調べる
    _, out, _ = trace(exe, f"{make}path=($PWD); whence -w tool; whence -w a.pdf none")
    check(out.splitlines(), ["tool: command", "a.pdf: command", "none: none"])


def test_history_lock_is_a_file(exe: Path) -> None:
    """履歴のロックに普通のファイルを使うこと。シンボリックリンクは、開発者モードか管理者権限が無いと作れない。"""
    script = f"{shlex.quote(exe.as_posix())} -fic 'HISTFILE=h SAVEHIST=9; print -s a; fc -W'; print $(<h)"
    events, out, _ = trace(exe, script)
    check(out.split(), ["a"])
    locks = [r for _, e, r in events if e == "open" and 'h.LOCK"' in r]
    check([("exclusive" in r, "error=" in r) for r in locks], [(True, False)])


def test_long_path_is_written_whole(exe: Path) -> None:
    """日本語の長いパスも、途中で切れたり余計な文字が続いたりしないこと。"""
    with work_dir() as work:
        folder = Path("\\\\?\\" + str(Path(work).resolve()), *["あ" * 110] * 3)
        folder.mkdir(parents=True)
        target = folder / "x"
        target.write_text("# x", "utf-8")
        events, _, _ = trace(exe, "[[ -x $LONG ]]; :", LONG=str(target))
    found = [r for _, e, r in events if e == "read-head"]
    check([r.count("あ") for r in found], [330])
    assert found[0].endswith('x"'), found


def test_compinit_does_not_read_every_file(exe: Path) -> None:
    script = "autoload -Uz compinit; compinit -d $PWD/dump; print -n > trace.log; compinit -d $PWD/dump"
    check(heads_read(exe, script), [])


def test_unwritable_file_is_reported(exe: Path) -> None:
    """記録できないときは、その旨を伝えて普段どおり動くこと。"""
    with work_dir() as work:
        done = run(exe, work, "print ok", WINZSH_TRACE="no/such/folder.log")
        check(done.stdout, "ok\n")
        assert "WINZSH_TRACE" in done.stderr, done.stderr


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
            print(f"PASS trace {name}")
        except (AssertionError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL trace {name}: {err}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
