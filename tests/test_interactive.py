#!/usr/bin/env python3
"""ConPTY 上の対話 zsh を台本どおりに操作し、普段使いの機能を検査する。

HOME と ZDOTDIR は build/interactive に隔離し、利用者の設定・履歴には触れない。

使い方:
    python tests/test_interactive.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
import time
import traceback
from pathlib import Path

from conpty import Session

ROOT = Path(__file__).resolve().parent.parent
AREA = ROOT / "build" / "interactive"
PROMPT = r"PROMPT> "
RC = """\
PROMPT='PROMPT> '; RPROMPT='<RP>'
HISTFILE=$HOME/history; HISTSIZE=1000; SAVEHIST=1000
setopt share_history interactive_comments
bindkey -e
autoload -Uz compinit && compinit -u -d $HOME/zcompdump
zstyle ':completion:*' menu select
stty -ixon
print RC_DONE
"""


def prepare_area() -> None:
    shutil.rmtree(AREA, ignore_errors=True)
    for name in ("alpha_one", "alpha_two", "日本語 フォルダ"):
        (AREA / "work" / name).mkdir(parents=True)
    (AREA / ".zshrc").write_text(RC, encoding="utf-8", newline="\n")


def start(exe: str) -> Session:
    env = dict(os.environ, HOME=AREA.as_posix(), ZDOTDIR=AREA.as_posix())
    for name in ("MSYSTEM", "LANG", "LC_ALL", "LC_CTYPE", "TERM", "HISTFILE"):
        env.pop(name, None)
    session = Session(exe, ["-i"], env=env, cwd=str(AREA / "work"))
    assert session.wait("RC_DONE.*" + PROMPT, 60), (
        "起動できない: " + session.text()[-500:]
    )
    time.sleep(0.3)
    return session


def expect(s: Session, pattern: str, timeout: float = 10) -> None:
    if not s.wait(pattern, timeout):
        raise AssertionError(f"/{pattern}/ が現れない: {s.text()[-600:]!r}")


def run(s: Session, line: str, pattern: str, timeout: float = 15) -> None:
    s.mark()
    s.send(line + "\r")
    expect(s, pattern + r".*" + PROMPT, timeout)


def find_msys_sleep() -> Path | None:
    """Git for Windows 付属の sleep を、git の場所と scoop の既定の場所から探す。"""
    git = shutil.which("git")
    roots = list(Path(git).resolve().parents) if git else []
    roots.append(Path.home() / "scoop" / "apps" / "git" / "current")
    candidates = (root / "usr" / "bin" / "sleep.exe" for root in roots)
    return next((path for path in candidates if path.exists()), None)


def test_startup_is_clean(s: Session) -> None:
    assert not re.search("not found|error|bad ", s.text()), s.text()
    assert "<RP>" in s.text(), "RPROMPT が無い"


def test_ctrl_c_clears_line(s: Session) -> None:
    s.send("print SHOULD_NOT_RUN")
    time.sleep(0.3)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT)
    run(s, "print st=$?", r"\nst=130")


def test_ctrl_c_kills_native_command(s: Session) -> None:
    s.send("ping -n 30 127.0.0.1\r")
    expect(s, "127.0.0.1.*127.0.0.1")
    time.sleep(1.2)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT, 5)
    run(s, "print alive", r"\nalive")


def test_read_silent_hides_input(s: Session) -> None:
    for command in ('read -s "pw?Pass: "', "read -rs pw", "read -sk6 pw"):
        s.mark()
        s.send(command + "; print; print got=${(L)pw}\r")
        time.sleep(0.5)
        s.send("SECRET" + ("" if "k6" in command else "\r"))
        expect(s, r"got=secret.*" + PROMPT)
        assert "SECRET" not in s.text(), f"{command} の入力が画面に出た"
    s.mark()
    s.send("print VISIBLE_AGAIN")
    expect(s, "VISIBLE_AGAIN")


def test_ctrl_c_discards_typeahead(s: Session) -> None:
    run(s, "slow() { sleep 0.3; zle self-insert }; zle -N slow; bindkey q slow", "")
    s.send("qwerty")
    time.sleep(0.1)
    s.send("\x03")
    time.sleep(1)
    run(s, "print -r -- 'clean line'", r"\nclean line")


def test_ctrl_c_status_of_msys_command(s: Session) -> None:
    sleep = find_msys_sleep()
    if not sleep:
        print("(MSYS 製の sleep が無いため、次の項目は検査していない)")
        return
    s.send(f"'{sleep.as_posix()}' 30\r")
    time.sleep(1.5)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT)
    run(s, "print rc=$?", r"\nrc=130")


def test_incremental_search(s: Session) -> None:
    run(s, "print needle_$((40+2))", "needle_42")
    run(s, "print other", r"\nother")
    s.mark()
    s.send("\x12")
    expect(s, "bck-i-search")
    s.send("needle")
    time.sleep(0.4)
    s.send("\r")
    expect(s, r"needle_42.*" + PROMPT)


def test_unicode_editing(s: Session) -> None:
    s.mark()
    s.send("print -r -- 日本語😀X")
    time.sleep(0.3)
    s.send("\x7f\x7f語 | tr a a; x=あいう; print $#x\r")
    expect(s, r"\n日本語語.*\n3.*" + PROMPT)


def test_completion_of_command_and_path(s: Session) -> None:
    s.mark()
    s.send("cd alpha_o\t")
    expect(s, "alpha_one/")
    s.send("\r")
    run(s, "print -r -- ${PWD:t}; cd ..", r"\nalpha_one")
    s.mark()
    s.send("cd 日\t\r")
    time.sleep(0.6)
    run(s, "print -r -- ${PWD:t}; cd ..", r"\n日本語 フォルダ")


def test_menu_selection(s: Session) -> None:
    s.mark()
    s.send("cd alpha_\t\t")
    expect(s, r"alpha_one.*alpha_two")
    s.send("\t\r\r")
    time.sleep(0.6)
    run(s, "print -r -- at=${PWD:t}; cd ~/work", r"\nat=alpha_(one|two)")


def test_git_option_completion(s: Session) -> None:
    s.mark()
    s.send("git che\t")
    expect(s, "checkout", 20)
    s.send("\x15")
    run(s, "print ok", r"\nok")


def test_job_control(s: Session) -> None:
    s.send("ping -n 60 127.0.0.1\r")
    expect(s, "127.0.0.1.*127.0.0.1")
    time.sleep(1.2)
    s.mark()
    s.send("\x1a")
    expect(s, "suspended.*" + PROMPT)
    run(s, "jobs", "suspended")
    run(s, "bg >/dev/null; kill %1; wait; print waited", "waited")
    run(s, "ping -n 2 127.0.0.1 >/dev/null &", r"\[\d\]")
    s.mark()
    expect(s, r"\[\d\].*done", 10)


def test_closed_stdin_command_substitution(s: Session) -> None:
    script = (ROOT / "tests/repro/closed_stdin_on_console.zsh").as_posix()
    run(s, f"zsh -f {script}", "開 0 閉 0.*親で閉 0", 90)


def test_nested_shell(s: Session) -> None:
    s.mark()
    s.send("zsh -f\r")
    expect(s, r"\n\S+% ")
    s.mark()
    s.send("print nested=$SHLVL; exit 7\r")
    expect(s, r"nested=\d+.*" + PROMPT)
    run(s, "print code=$?", r"\ncode=7")


def test_zpty(s: Session) -> None:
    run(
        s,
        "zmodload zsh/zpty; zpty p 'read x; print got=$x'; zpty -w p hey; "
        "zpty -r p l $'*got=*\\n'; print -r -- ${(q)l}; zpty -d p",
        "got=hey",
        20,
    )


def test_fullscreen_program(s: Session) -> None:
    if not shutil.which("nvim"):
        print("    (nvim が無いため省略)")
        return
    s.mark()
    s.send("nvim -u NONE -i NONE edited.txt\r")
    time.sleep(2)
    s.send("ihello from nvim\x1b")
    time.sleep(0.5)
    s.send(":wq\r")
    expect(s, PROMPT + r"\s*$|" + PROMPT, 10)
    run(s, 'print -r -- "<$(<edited.txt)>"', "<hello from nvim>")
    s.mark()
    s.send("print abc\x1b[D\x1b[D\x1b[DZ\r")
    expect(s, r"\nZabc")


def test_resize(s: Session) -> None:
    s.resize(70, 20)
    time.sleep(0.5)
    run(s, "print $COLUMNS x $LINES", "70 x 20")
    s.resize(120, 40)
    time.sleep(0.5)
    run(s, "print $COLUMNS x $LINES", "120 x 40")


def test_exit_with_history(s: Session) -> None:
    run(s, "print last_line", r"\nlast_line")
    s.send("exit 3\r")
    assert s.exit_code(10) == 3, "終了コードが違う"
    text = (AREA / "history").read_bytes()
    assert b"print last_line" in text, "履歴ファイルに残っていない"


def test_history_replaced_while_locked(s: Session) -> None:
    """普段の設定 (ロックあり、共有あり) で終了しても、履歴ファイルの置き換えに失敗しないこと。"""
    run(s, "setopt hist_fcntl_lock share_history extended_history", "")
    run(s, "HISTFILE=$HOME/locked_history", "")
    for word in ("first", "second"):
        run(s, f"print {word}_entry", rf"\n{word}_entry")
    run(s, "fc -W && print saved", r"\nsaved")
    s.mark()
    s.send("exit\r")
    assert s.exit_code(10) == 0, "終了コードが違う"
    assert "rename" not in s.text(), s.text()[-300:]
    assert not (AREA / "locked_history.new").exists(), "作業ファイルが残っている"
    text = (AREA / "locked_history").read_bytes()
    assert b"first_entry" in text and b"second_entry" in text, "履歴が欠けている"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("exe", nargs="?", default=str(ROOT / "build" / "bin" / "zsh.exe"))
    ap.add_argument("-k", default="")
    args = ap.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    prepare_area()
    os.environ["PATH"] = (
        str(Path(args.exe).resolve().parent) + os.pathsep + os.environ["PATH"]
    )
    failed = 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        try:
            with start(str(Path(args.exe).resolve())) as session:
                test(session)
            print(f"PASS {name}")
        except AssertionError as err:
            failed += 1
            print(f"FAIL {name}: {err}")
        except OSError:
            failed += 1
            print(f"FAIL {name}\n{traceback.format_exc()}")
    print(f"失敗 {failed} 件")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
