#!/usr/bin/env python3
"""ConPTY 上の対話 zsh を台本どおりに操作し、普段使いの機能を検査する。

HOME と ZDOTDIR は build/interactive に隔離し、利用者の設定・履歴には触れない。

使い方:
    python tests/test_interactive.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import ctypes
import dataclasses
import itertools
import os
import re
import shutil
import socket
import sys
import threading
import time
import traceback
from collections.abc import Callable
from pathlib import Path

from conpty import Session
from offscreen import ensure_offscreen
from peer import identify, starved, until
from screen import Modes, Screen, read_modes, read_screen
from skips import skipped

ROOT = Path(__file__).resolve().parent.parent
AREA = ROOT / "build" / "interactive"
# 古い conhost は、描き直すときに行末の空白を省く
PROMPT = r"PROMPT>\s"
SYNCHRONIZE = 0x00100000
PYTHON = f"'{Path(sys.executable).as_posix()}'"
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


def enter(s: Session, line: str, pattern: str) -> None:
    """行を実行し、プロンプトへ戻る前の出力を待つ。"""
    s.mark()
    s.send(line + "\r")
    expect(s, pattern)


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


def count_lost_interrupts(s: Session, line: str, delays: list[float]) -> int:
    """line を動かして Ctrl-C を 1 回押すことを繰り返し、それだけでは止まらなかった回数を返す。"""
    lost = 0
    for delay in delays:
        s.mark()
        s.send(line + "\r")
        time.sleep(delay)
        s.mark()
        s.send("\x03")
        while not s.wait("PROMPT>", 1.5):
            lost += 1
            assert lost < 8, f"止まらない: {line}: {s.text()[-300:]!r}"
            print(
                f"    取りこぼし: {delay * 1000:.2f} ミリ秒後に押した。画面: {s.raw()[-200:]!r}"
            )
            s.send("\x03")
    return lost


def allowed_losses() -> int:
    """14 回のうち、取りこぼしを許す回数。

    Windows 11 24H2 より前の conhost は、終わりかけのプログラムに通知を送れないと、残りのプロセスへ送るのをやめる。
    短いプログラムを繰り返すループでは、その瞬間に当たることがある。zsh の側からは防げない。
    """
    return 2 if sys.getwindowsversion().build < 26100 else 0


def test_ctrl_c_always_stops_loops(s: Session) -> None:
    """短いプログラムやサブシェルを繰り返すループが、どの瞬間の Ctrl-C でも 1 回で止まること。"""
    exit_now = "C:/Windows/System32/cmd.exe /c exit"
    ping = "C:/Windows/System32/PING.EXE -n 2 127.0.0.1"
    loops = [
        f"while :; do {exit_now}; done",
        f"while :; do {exit_now} | {exit_now}; done",
        f"while :; do {exit_now} | {ping} >/dev/null; done",
        f"while :; do x=$({exit_now}); done",
        "while :; do (:); done",
        f"( while :; do {exit_now}; done )",
        f"f() {{ while :; do {exit_now}; done }}; f",
    ]
    for line in loops:
        lost = count_lost_interrupts(s, line, [0.2 + i * 0.0037 for i in range(14)])
        assert lost <= allowed_losses(), f"{lost} 回取りこぼした: {line}"


def test_ctrl_c_right_after_start(s: Session) -> None:
    """Enter の直後から起動が済むまでのどの瞬間の Ctrl-C でも、長く動くプログラムが止まること。"""
    ping = "C:/Windows/System32/PING.EXE -n 20 127.0.0.1"
    for line, times in ((f"{ping} >/dev/null", 140), (f"x=$({ping})", 60)):
        lost = count_lost_interrupts(s, line, [i * 0.00025 for i in range(times)])
        assert lost == 0, f"{lost} 回取りこぼした: {line}"


def test_ctrl_c_discards_typed_line(s: Session) -> None:
    """読み終える前に Ctrl-C を押した行の続きが、次の行のコマンドとして動かないこと。"""
    s.mark()
    for _ in range(10):
        s.send("true " + "a" * 60 + "\r\x03")
        time.sleep(0.2)
    assert not s.wait("not found", 0.5), s.text()[-300:]
    run(s, "print still-$((40 + 2))", "still-42")


def test_ctrl_c_with_traps(s: Session) -> None:
    """繰り返しの最中の Ctrl-C で、無視・捕捉・中断のそれぞれの指定が守られること。捕捉は 1 回押すごとに 1 度だけ動く。"""
    body = "C:/Windows/System32/cmd.exe /c exit"
    # 回数で区切ると、速い PC では押し終わる前に終わってしまう
    loop = f"typeset -F SECONDS; stop=$((SECONDS + 4)); while (( SECONDS < stop )) {{ {body} }}; print end=$((n))\r"
    run(s, "trap '' INT; print set", r"\nset")
    s.mark()
    s.send(loop)
    for i in range(10):
        time.sleep(0.21 + i * 0.007)
        s.send("\x03")
    expect(s, rf"\nend=0\b.*{PROMPT}", 20)

    run(s, "n=0; trap '(( n++ )); print HIT$n.' INT; print set", r"\nset")
    s.mark()
    s.send(loop.replace("+ 4", "+ 8"))
    time.sleep(0.3)
    for i in range(10):
        time.sleep(i * 0.02)
        s.send("\x03")
        # 処理される前に次を押すと 1 回にまとまるため、trap が動くのを待ってから押す
        expect(s, rf"HIT{i + 1}\.", 5)
    expect(s, rf"\nend=10\b.*{PROMPT}", 20)

    run(s, "trap 'print CAUGHT; return 1' INT; print set", r"\nset")
    s.mark()
    s.send(f"while :; do {body}; done\r")
    time.sleep(0.3)
    s.send("\x03")
    expect(s, r"CAUGHT.*" + PROMPT, 3)


def test_ctrl_c_with_resumed_job(s: Session) -> None:
    """止めてから bg で再開したプログラムが Ctrl-C で終わっても、前面への次の Ctrl-C が捨てられないこと。"""
    for _ in range(2):
        enter(s, "ping -n 60 127.0.0.1 >/dev/null; print woke", "ping")
        time.sleep(1)
        s.mark()
        s.send("\x1a")
        expect(s, "suspended.*" + PROMPT)
        run(s, "bg >/dev/null; print resumed", r"\nresumed")
        enter(
            s,
            "(n=0; trap '(( n++ ))' INT; print RE''ADY; typeset -F SECONDS; "
            "stop=$(( SECONDS + 1.5 )); while (( SECONDS < stop )) { : }; print count=$n)",
            "READY",
        )
        time.sleep(0.3)
        s.send("\x03")
        time.sleep(0.1)
        s.send("\x03")
        expect(s, r"\ncount=2\b.*" + PROMPT)


def test_handled_ctrl_c_keeps_status(s: Session) -> None:
    """Ctrl-C を自分で処理して終わるプログラムの終了コードが、起動した直後でも、そのまま伝わること。"""
    script = AREA / "handled.py"
    script.write_text(
        "import sys, time\n"
        "try:\n    print('READY', flush=True); time.sleep(20)\n"
        "except KeyboardInterrupt:\n    sys.exit(7)\n",
        encoding="utf-8",
    )
    small = ROOT / "build" / "bin" / "test_cleanup_on_interrupt.exe"
    for command in (f"{PYTHON} {script.as_posix()}", small.as_posix()):
        for delay in (0, 0.05, 0.1, 0.15, 0.6) * 2:
            enter(s, f"{command}; print st=$?", "READY")
            time.sleep(delay)
            s.send("\x03")
            expect(s, r"\nst=7.*" + PROMPT)


def test_handled_ctrl_c_after_late_notice(s: Session) -> None:
    """PC が混んで zsh への通知だけが遅れても、プログラムが処理し終えた Ctrl-C で、続きのコマンドを取り消さないこと。"""
    small = ROOT / "build" / "bin" / "test_cleanup_on_interrupt.exe"
    run(s, "zmodload zsh/zselect; print ok", "\nok")
    for _ in range(3):
        enter(s, f"{small.as_posix()}; st=$?; zselect -t 50; print st=$st", "READY")
        time.sleep(0.2)
        with starved(identify(s.pid)):
            s.send("\x03")
            time.sleep(0.7)
        expect(s, r"\nst=7.*" + PROMPT)


def test_ctrl_c_spares_gui_program(s: Session) -> None:
    """Ctrl-C を受け取らない GUI のプログラムを強制終了せず、後始末まで動かすこと。"""
    lock = AREA / "gui.lock"
    script = AREA / "gui.py"
    script.write_text(
        f"import os, time\nopen({lock.as_posix()!r}, 'w').close()\n"
        f"try:\n    time.sleep(2)\nfinally:\n    os.unlink({lock.as_posix()!r})\n",
        encoding="utf-8",
    )
    program = Path(sys.executable).with_name("pythonw.exe").as_posix()
    for delay in (0, 1):
        s.mark()
        s.send(f"'{program}' {script.as_posix()}; print st=$?\r")
        until(lock.exists, "GUI のプログラムが始まらない")
        time.sleep(delay)
        s.send("\x03")
        expect(s, PROMPT)
        until(lambda: not lock.exists(), "後始末の前に強制終了された", 5)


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


def test_console_as_fd_argument(s: Session) -> None:
    """ネイティブ製プログラムが、端末を /dev/stdout や /dev/stdin として開けること。"""
    python = f"'{Path(sys.executable).as_posix()}'"
    code = 'import sys;open(sys.argv[1],"w").write("opened_%d\\n"%(40+2))'
    run(s, f"{python} -c '{code}' /dev/stdout", r"opened_42")
    code = 'import sys;print("got_"+open(sys.argv[1]).readline().strip()[::-1])'
    s.mark()
    s.send(f"{python} -c '{code}' /dev/stdin\r")
    time.sleep(1)
    s.send("abc\r")
    expect(s, r"got_cba.*" + PROMPT)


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


def keep_completed_line(s: Session) -> None:
    """Ctrl-X Ctrl-S で、行の内容を実行せずに変数 COMPLETED へ取るようにする。画面では長い行が折り返されるため。"""
    widget = "_keep() { COMPLETED=$BUFFER; BUFFER= }; zle -N _keep"
    run(s, f"{widget}; bindkey '^X^S' _keep; print OK", r"\nOK")


def expect_completed(s: Session, line: str, expected: str) -> None:
    s.send(line + "\t\x18\x13")
    run(s, f"[[ $COMPLETED == {expected!r} ]]; print rc=$?", r"\nrc=0")


def test_completion_of_drive_paths(s: Session) -> None:
    keep_completed_line(s)
    run(s, "cdpath=(~); print OK", r"\nOK")
    work = (AREA / "work").as_posix()
    for folder in (work, f"/{work[0].lower()}{work[2:]}"):
        expect_completed(s, f"cat {folder}/alpha_o", f"cat {folder}/alpha_one/")
        expect_completed(s, f"cd {folder}/alpha_o", f"cd {folder}/alpha_one/")
        expect_completed(s, f'cat "{folder}/alpha_o', f'cat "{folder}/alpha_one/')
        # 途中のフォルダの名前は省略できる
        short = folder.removesuffix("/work") + "/wor/alpha_o"
        expect_completed(s, f"cat {short}", f"cat {folder}/alpha_one/")


def test_completion_of_drive_paths_ignoring_case(s: Session) -> None:
    """大文字と小文字を区別しない設定でも、/c/ で始まるパスを補完すること。"""
    keep_completed_line(s)
    run(s, "setopt nocaseglob; print OK", r"\nOK")
    work = (AREA / "work").as_posix()
    for folder in (work, f"/{work[0].lower()}{work[2:]}"):
        expect_completed(s, f"cat {folder}/alpha_o", f"cat {folder}/alpha_one/")


def test_completion_of_one_letter_folder(s: Session) -> None:
    """/U/Pub の U は、そのドライブが無ければ、これまでどおりフォルダ名の省略とみなすこと。"""
    if Path("U:/").exists():
        return
    keep_completed_line(s)
    run(s, "cd ${SystemDrive:-$SYSTEMDRIVE}/; print OK", r"\nOK")
    expect_completed(s, "cat /U/Pub", "cat /Users/Public/")


def test_completion_of_parent_directory(s: Session) -> None:
    run(s, "mkdir -p side_a && cd alpha_one && print OK", r"\nOK")
    s.mark()
    s.send("cd ../side_\t")
    expect(s, "side_a/")
    s.send("\r")
    run(s, "print -r -- at=${PWD:t}; cd ~/work", r"\nat=side_a")


def test_completion_of_process_ids(s: Session) -> None:
    """kill の補完が、MSYS の番号ではなく、kill が受け付ける番号を入れること。"""
    program = AREA / "winzsh_target.exe"
    shutil.copy(Path(os.environ["SystemRoot"], "System32", "PING.EXE"), program)
    keep_completed_line(s)
    run(s, "~/winzsh_target -n 60 127.0.0.1 >/dev/null & print OK", r"\nOK")
    # 起動の途中は、まだこの名前で一覧に出ない
    listed = '"$(builtin pgrep -l winzsh_target)" == *"$! winzsh_target"*'
    wait = f"until [[ {listed} ]] {{ zselect -t 5 }}"
    run(s, f"zmodload zsh/zselect; {wait}; print LISTED", r"\nLISTED", 30)
    # 名前の大文字と小文字は区別しない
    for word in ("winzsh_tar", "WINZSH_tar"):
        s.send(f"kill {word}\t\x18\x13")
        run(s, "print rc=$(( ${COMPLETED#kill } != $! ))", r"\nrc=0")
    s.send("pidof winzsh_tar\t\x18\x13")
    run(s, "print -r -- ${COMPLETED}end", r"\npidof winzsh_target end")
    run(s, "kill $!; print OK", r"\nOK")


def test_completion_of_command_names(s: Session) -> None:
    """拡張子の有無だけが違う名前を重ねて出さず、1 つに決まること。拡張子を打ち始めれば、それも補完すること。"""
    keep_completed_line(s)
    expect_completed(s, "whoam", "whoami ")
    expect_completed(s, "whoami.e", "whoami.exe ")


def test_completion_for_command_with_suffix(s: Session) -> None:
    """git.exe のように拡張子を付けても、付けないときと同じ補完関数を使うこと。"""
    keep_completed_line(s)
    run(s, "_probe() { compadd found }; compdef _probe winzsh_probe; print OK", r"\nOK")
    for name in ("winzsh_probe", "winzsh_probe.exe", '"C:/a b/winzsh_probe.CMD"'):
        expect_completed(s, f"{name} f", f"{name} found ")
    # 拡張子付きの名前で登録されていれば、それを使う
    run(s, "_own() { compadd first }; compdef _own winzsh_probe.exe; print OK", r"\nOK")
    expect_completed(s, "winzsh_probe.exe f", "winzsh_probe.exe first ")


def test_completion_of_drives_does_not_connect(s: Session) -> None:
    """scp などの C:/ を、C というホストとみなして ssh で接続しないこと。"""
    keep_completed_line(s)
    run(s, "ssh() { print -r -- $* >> ~/connected }; print OK", r"\nOK")
    work = (AREA / "work").as_posix()
    for command in ("scp", "rsync", "git clone"):
        line = f"{command} {work}/alpha_o"
        expect_completed(s, line, f"{command} {work}/alpha_one/")
    check_connection = "[[ -e ~/connected ]]; print connected=$?"
    run(s, check_connection, r"\nconnected=1")
    expect_completed(s, "scp example:/x", "scp example:/x")
    run(s, check_connection, r"\nconnected=0")


def test_completion_of_network_names(s: Session) -> None:
    """ホスト名とポートを Windows のファイルから取ること。グループの一覧が無くても、エラーを出さないこと。"""
    etc = AREA / "windows/System32/drivers/etc"
    etc.mkdir(parents=True)
    hosts = "# comment\r\n127.0.0.1  winzsh-one alias\r\n::1\twinzsh-two # note\r\n"
    (etc / "hosts").write_text(hosts, "utf-8", newline="")
    (etc / "services").write_text("# comment\nwinzshd  9/tcp\n", "utf-8")
    keep_completed_line(s)
    for kind in ("hosts", "ports", "groups"):
        body = f"local SYSTEMROOT=~/windows; _{kind}"
        define = f"_try_{kind}() {{ {body} }}; compdef _try_{kind} try_{kind}"
        run(s, f"{define}; print OK", r"\nOK")
    expect_completed(s, "try_hosts winzsh-o", "try_hosts winzsh-one ")
    expect_completed(s, "try_hosts winzsh-t", "try_hosts winzsh-two ")
    expect_completed(s, "try_ports winz", "try_ports winzshd ")
    s.mark()
    s.send("try_groups x\t\x18\x13print -r -- kept=$COMPLETED\r")
    expect(s, r"\nkept=try_groups x")
    assert "no such file" not in s.text(), s.text()[-600:]


def test_completion_of_npm(s: Session) -> None:
    """npm は、Windows では Git Bash の中と判断したときだけ補完に応じるため、そう見せて呼ぶこと。"""
    keep_completed_line(s)
    script = "_npm_completion() { compadd run-$MSYSTEM }"
    npm = f"[[ $MSYSTEM = MINGW64 ]] && print -r '{script}'"
    run(s, f"npm() {{ {npm} }}; hash npm=$ZSH_ARGZERO; print OK", r"\nOK")
    for _ in range(2):
        expect_completed(s, "npm run", "npm run-MINGW64 ")
    run(s, "print rc=$+MSYSTEM", r"\nrc=0")


def test_ctrl_space_and_ctrl_j(s: Session) -> None:
    """Ctrl-Space (NUL) と Ctrl-J が、Enter と区別された独立のキーとして届くこと。"""
    run(s, "w() { BUFFER='' ; zle -M KEY=${(qqqq)KEYS}. }; zle -N w", "")
    run(s, "bindkey '^@' w; bindkey '^[^@' w; print set=$((1+1))", r"\nset=2")
    s.send("abc")
    for keys, name in (("\0", r"\0"), ("\x1b\0", r"\033\0")):
        s.mark()
        s.send(keys)
        expect(s, re.escape(f"KEY=$'{name}'."))
    # Ctrl だけの押下を知らせる形を受け取るのは、新しい conhost に限る
    if sys.getwindowsversion().build >= 20348:
        s.mark()
        s.send("\x1b[17;29;0;1;8;1_")
        assert not s.wait("KEY=", 0.5), s.text()
        s.send("\x1b[32;57;32;1;8;1_")
        expect(s, "KEY=")
    # 割り当てを変えなければ、Ctrl-J も行を確定する
    s.mark()
    s.send("print plain=$((40+2))\n")
    expect(s, r"\nplain=42.*" + PROMPT)
    run(s, "bindkey '^J' w; print set=$((1+2))", r"\nset=3")
    s.mark()
    s.send("print NOT_RUN\n")
    expect(s, re.escape(r"KEY=$'\n'."))
    s.mark()
    s.send("read -k1 x; print got=${(V)x}.\r")
    time.sleep(0.5)
    s.send("\0")
    expect(s, r"got=\^@\..*" + PROMPT)
    s.mark()
    s.send("read x; print got=${(V)x}.\r")
    time.sleep(0.5)
    s.send("a\0b\r")
    expect(s, r"got=a\^@b\..*" + PROMPT)


def write_script(name: str, body: str) -> None:
    (AREA / "work" / name).write_text(body, encoding="utf-8", newline="\n")


SELECT = """\
print READY
select x in aa bb quit; do
  case $REPLY in (3|q) print BYE; break;; (*) print -r -- "GOT${(qqqq)REPLY}=$x.";; esac
done
print END=$?
"""


def test_select_in_script(s: Session) -> None:
    """スクリプトの select で、答えに余分な文字が付かず、Ctrl-D と Ctrl-C が Linux と同じく効くこと。"""
    write_script("select.zsh", SELECT)
    write_script(
        "job.zsh", f"({PING} -n 2 127.0.0.1 >/dev/null; print JOB) &\n{SELECT}"
    )
    trap = "TRAPINT() { print TRAPPED; return $((128+$1)) }\n"
    write_script("trap.zsh", trap + SELECT)
    enter(s, "zsh -f select.zsh; print outer=$?", r"\?# ")
    s.send("2\r")
    expect(s, re.escape("GOT$'2'=bb."))
    s.send("あ\r")
    expect(s, re.escape("GOT$'あ'=."))
    s.send("q\r")
    expect(s, r"BYE\s+END=0\s+outer=0.*" + PROMPT)
    enter(s, "zsh -f select.zsh; print outer=$?", r"\?# ")
    s.send("\x04")
    expect(s, r"END=0\s+outer=0.*" + PROMPT)
    # 背景のジョブが終わっても、入力待ちは続く
    enter(s, "zsh -f job.zsh; print outer=$?", r"\?# .*JOB")
    s.send("1\r3\r")
    expect(s, re.escape("GOT$'1'=aa.") + r".*BYE\s+END=0\s+outer=0.*" + PROMPT)
    for name in ("select.zsh", "trap.zsh"):
        enter(s, f"zsh -f {name}", r"\?# ")
        s.send("\x03")
        expect(s, PROMPT)
        assert "END" not in s.text(), s.text()
        assert s.text().count("TRAPPED") == (name == "trap.zsh"), s.text()
        run(s, "print st=$?", r"\nst=130")


def test_select_without_zle(s: Session) -> None:
    """行編集を切った対話シェルと zpty の中でも、select の答えと Ctrl-D が正しく届くこと。"""
    write_script("select.zsh", SELECT)
    s.send("unsetopt zle\r")
    time.sleep(0.5)
    enter(s, "source ./select.zsh", r"READY.*\?# ")
    s.send("2\r")
    expect(s, re.escape("GOT$'2'=bb."))
    s.send("\x04")
    expect(s, r"END=0.*" + PROMPT)
    run(s, "setopt zle; print zle=$((40+2))", r"\nzle=42")
    run(s, "zmodload zsh/zpty; zpty p zsh -f select.zsh; print up=$?", r"\nup=0")
    run(s, "zpty -r p o '*[?]# '; zpty -w p 2; print w=$?", r"\nw=0")
    run(s, "zpty -r p o '*[?]# '; zpty -wn p $'\\x04'; print w=$?", r"\nw=0")
    run(s, "zpty -r p o '*END*'; print pty=$?; zpty -d p", r"\npty=0")


def test_zftp_reads_from_terminal(s: Session) -> None:
    """zftp が端末でたずねた答えに余分な文字が付かず、Ctrl-C の後の文字も失われないこと。"""
    run(s, "zmodload zsh/zftp; print loaded=$?", r"\nloaded=0")
    enter(s, "zftp params h '?' p", "User:")
    s.send("Bob\r")
    expect(s, PROMPT)
    run(s, 'print -r -- ${(qqqq)${(@f)"$(zftp params)"}[2]}.', re.escape("$'Bob'."))
    enter(s, "zftp params h '?' p", "User:")
    s.send("\x03")
    expect(s, PROMPT)
    run(s, "print after=$((40+2))", r"\nafter=42")
    # スクリプトでも、入力を隠して 1 行を読み、設定を元へ戻す
    write_script(
        "ftp.zsh",
        "zmodload zsh/zftp; zftp params h u '?'; x=$(zftp params); print GOT=${#${(f)x}[3]}.\n"
        "read y; print Y=$y.\n",
    )
    enter(s, "zsh -f ftp.zsh", "Password:")
    time.sleep(0.3)
    s.send("SECRET\r")
    expect(s, r"GOT=6\.")
    s.send("shown\r")
    expect(s, r"shown\s+Y=shown\..*" + PROMPT)
    assert "SECRET" not in s.text(), s.text()


def test_rm_asks_on_terminal(s: Session) -> None:
    """zsh/files の rm -i が 1 件ずつたずね、Ctrl-C で終わること。"""
    write_script(
        "rm.zsh",
        "zmodload zsh/files; : > ask1 > ask2 > ask3; rm -i ask1 ask2 ask3; print END=$?\n",
    )
    enter(s, "zsh -f rm.zsh; print -r -- LEFT ask*(N)", "ask1")
    s.send("y\r")
    expect(s, "ask2")
    s.send("n\r")
    expect(s, "ask3")
    s.send("y\r")
    expect(s, r"END=0\s+LEFT ask2\s.*" + PROMPT)
    enter(s, "zsh -f rm.zsh", "ask1")
    s.send("\x03")
    expect(s, PROMPT)
    assert "END" not in s.text(), s.text()


def test_long_list_asks_first(s: Session) -> None:
    """画面に収まらない候補では、一覧を出す前にたずね、答えの文字が行に入らないこと。"""
    run(s, "_many() { compadd {1..300}cand }; compdef _many many", "")
    s.send("many \t")
    expect(s, "do you wish to see all 300 possibilities")
    s.send("n")
    time.sleep(0.3)
    s.send("\x01print -r -- 'at=<\x05>'\r")
    expect(s, r"\nat=<many >.*" + PROMPT)
    s.mark()
    s.send("many \t")
    expect(s, "do you wish to see all 300 possibilities")
    s.send("y")
    expect(s, "299cand")
    s.send("\x15")
    run(s, "print ok=$((40+2))", r"\nok=42")


def test_rm_star_ignores_typeahead(s: Session) -> None:
    """前のコマンドの間に打った y が、rm * の確認に答えてしまわないこと。"""
    work = AREA / "work" / "precious"
    work.mkdir()
    for name in ("one", "two", "three"):
        (work / name).write_bytes(b"")
    run(s, "cd precious; print in=${PWD:t}", r"\nin=precious")
    for typed in ("y", "yyyあ\x1b[Ay"):
        s.mark()
        s.send(f"{PING} -n 3 127.0.0.1; rm *\r")
        expect(s, "127.0.0.1.*127.0.0.1")
        s.send(typed)
        expect(s, r"sure you want to delete all 3 files.*\[yn\]\? ")
        time.sleep(0.5)
        assert len(list(work.iterdir())) == 3, "先に打った文字で消えた"
        s.mark()
        s.send("n")
        expect(s, PROMPT)
        run(s, "print left=$#", r"\nleft=0")
    assert len(list(work.iterdir())) == 3


def test_pending_counts_typeahead(s: Session) -> None:
    """ウィジェットの間に打った分が $PENDING に現れ、数えるだけでは失われないこと。"""
    run(s, "zmodload zsh/zselect; print loaded=$?", r"\nloaded=0")
    body = "zle -M STARTED; zle -R; zselect -t 150; pending=$PENDING; zle -M DONE"
    start_widget(s, body)
    expect(s, "STARTED")
    s.send("abcあ")
    expect(s, "DONE")
    expect(s, "abcあ")
    s.send("\x15")
    run(s, "print pending=$pending", r"\npending=6")


def test_menu_selection(s: Session) -> None:
    s.mark()
    s.send("cd alpha_\t\t")
    expect(s, r"alpha_one.*alpha_two")
    s.send("\t\r\r")
    time.sleep(0.6)
    run(s, "print -r -- at=${PWD:t}; cd ~/work", r"\nat=alpha_(one|two)")


def line_after(s: Session, keys: str, pause: float = 0.6) -> str:
    """行を空にしてから keys を打ち、編集中の行の内容を返す。"""
    s.send("\x15")
    time.sleep(0.1)
    s.send(keys)
    time.sleep(pause)
    s.mark()
    s.send("\x18b")
    expect(s, r"LINE<.*>ENDLINE")
    return re.search(r"LINE<(.*)>ENDLINE", s.text(), re.S)[1]


def show_line_with_key(s: Session) -> None:
    """編集中の行を表示するキー (Ctrl-X b) を加える。"""
    run(s, 'show() { zle -M "LINE<$BUFFER>END""LINE" }; print a$((1+1))', r"\na2")
    run(s, "zle -N show; bindkey '^Xb' show; print b$((1+1))", r"\nb2")


def test_undo_after_paste(s: Session) -> None:
    """bracketed-paste-magic で貼り付けた後、貼り付けの前に打った文字まで元に戻せること。"""
    show_line_with_key(s)
    magic = "autoload -Uz bracketed-paste-magic; zle -N bracketed-paste"
    run(s, f"{magic} bracketed-paste-magic; print c$((1+1))", r"\nc2")
    s.mark()
    s.send("abc ")
    time.sleep(0.3)
    s.send("\x1b[200~hello \x1b[201~")
    expect(s, "abc hello")
    for _ in range(5):
        s.send("\x1f")
        time.sleep(0.1)
    run(s, "print alive", r"\nalive")


def test_history_after_pop_in_widget(s: Session) -> None:
    """行編集の外で fc -p した履歴をウィジェットの中で fc -P で戻しても、同じ行で履歴をたどれること。"""
    show_line_with_key(s)
    run(s, "print one$((1+1))", r"\none2")
    run(s, "print two$((1+1))", r"\ntwo2")
    run(s, "pop() { fc -P }; zle -N pop; bindkey '^Xp' pop; print c$((1+1))", r"\nc2")
    run(s, "fc -p ~/other_history; print d$((1+1))", r"\nd2")
    line = line_after(s, "abc\x18p" + "\x1b[A" * 3)
    assert line == "print one$((1+1))", line


def test_unbound_keys_are_ignored(s: Session) -> None:
    """割り当ての無いキーを押しても、制御文字の残りが行に入らないこと。続きの文字は入ること。"""
    show_line_with_key(s)
    page_up, f5, ctrl_delete = "\x1b[5~", "\x1b[15~", "\x1b[3;5~"
    shift_delete, alt_right, shift_f5 = "\x1b[3;2~", "\x1b[1;3C", "\x1b[15;2~"
    for key in (page_up, f5, ctrl_delete, shift_delete, alt_right, shift_f5):
        line = line_after(s, "ab" + key + "日c", 0.3)
        assert line == "ab日c", f"{key!r}: {line!r}"
    assert line_after(s, "ab\x1b[D-", 0.3) == "a-b", "割り当てのあるキーが効かない"


def prepare_spaced_names(s: Session) -> None:
    folder = AREA / "spaced" / "a b c"
    folder.mkdir(parents=True, exist_ok=True)
    for name in ("a b c", "d e f"):
        (folder / name).touch()
    show_line_with_key(s)
    run(s, "cd ~/spaced; print c$((1+1))", r"\nc2")


def test_brace_completion_after_spaces(s: Session) -> None:
    """空白を含むフォルダの後で波かっこを使って補完しても、行が壊れず、続きも補完できること。"""
    prepare_spaced_names(s)
    s.send("ls a\\ b\\ c/{\t")
    expect(s, r"a\\ b\\ c +d\\ e\\ f")
    assert line_after(s, "ls a\\ b\\ c/{\t") == "ls a\\ b\\ c/{"
    line = line_after(s, "ls a\\ b\\ c/{a\\ b\\ c,d\t")
    assert line.startswith("ls a\\ b\\ c/{a\\ b\\ c,d\\ e\\ f"), line


def test_completion_inside_nested_quotes(s: Session) -> None:
    """trap の引数の中で、単一引用符の中に \\ があっても、補完でシェルが落ちないこと。"""
    prepare_spaced_names(s)
    for typed, expected in (
        (r"""trap "cat 'C:\Users\x' zz""", r"""trap "cat 'C:\Users\x' zz"""),
        (r"""trap "grep 'a\.b\.c' zz""", r"""trap "grep 'a\.b\.c' zz"""),
        (r"""trap "cat 'C:\Users\x' a""", r"""trap "cat 'C:\\Users\\x' a\\ b\\ c/"""),
        (r"""trap "cat C:\\x a""", r"""trap "cat C:\\x a\\ b\\ c/"""),
    ):
        line = line_after(s, typed + "\t", 1)
        assert line == expected, f"{typed}: {line}"
    s.send("\x15")
    run(s, "print alive", r"\nalive")


def test_completion_inside_nested_word(s: Session) -> None:
    """入れ子の引用符の中で、単語の途中から補完しても、補完関数に正しい単語が渡り、行も壊れないこと。"""
    prepare_spaced_names(s)
    body = 'compset -q; got="$PREFIX|$SUFFIX|$words[CURRENT]"; compadd -U -- ZZ'
    run(s, f"setopt complete_in_word; _q() {{ {body} }}; print d$((1+1))", r"\nd2")
    show = """show() { zle -M "LINE<$got $BUFFER>END""LINE" }"""
    run(s, f"compdef _q qq; {show}; print e$((1+1))", r"\ne2")
    # カーソルの前と後、補完後の行。a と b が、カーソルの両側の文字になる
    for before, after, word, line in (
        ("cat a", r"b'c\d'", r"a|b'c\d'|ab'c\d'", "cat ZZ"),
        ("cat a", r"b\\\\c", r"a|b\\c|ab\\c", "cat ZZ"),
        (r"cat 'C:\U' a", "b", "a|b|ab", r"cat 'C:\\U' ZZ"),
        (r"cat a\\\\b", r"c\\\\d x\\\\y", r"a\\b|c\\d|a\\bc\\d", r"cat ZZ x\\\\y"),
    ):
        keys = f'qq "{before}{after}"' + "\x1b[D" * (len(after) + 1) + "\t"
        got = line_after(s, keys, 1)
        assert got == f'{word} qq "{line}"', f"{before}|{after}: {got}"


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


PING = "C:/Windows/System32/PING.EXE"


def press_during_ping(s: Session, before: str, key: str, pattern: str) -> None:
    """入力を読まないプログラムの実行中に before を打ってから key を押し、pattern が現れるのを待つ。"""
    s.mark()
    s.send(f"{PING} -n 60 127.0.0.1\r")
    expect(s, "127.0.0.1.*127.0.0.1")
    s.send(before)
    time.sleep(0.2)
    s.mark()
    s.send(key)
    expect(s, pattern + ".*" + PROMPT)


def test_ctrl_z_after_other_keys(s: Session) -> None:
    """実行中に別のキーを打った後や、ウィンドウを切り替えた後でも、Ctrl-Z で止まること。"""
    for before in ("", "\r", "x", "\x1b[O\x1b[I", "\x1b[A", "long line " * 60):
        press_during_ping(s, before, "\x1a", "suspended")
        run(s, "kill -9 %1; wait; print again=$((40+2))", r"\nagain=42")
    # 押さなければ、打った文字は次のプロンプトに残る
    s.mark()
    s.send(f"{PING} -n 3 127.0.0.1\r")
    expect(s, "127.0.0.1.*127.0.0.1")
    s.send("print kept=$((40+2))\r")
    expect(s, r"\nkept=42.*" + PROMPT)


def test_ctrl_z_in_nested_shell(s: Session) -> None:
    """外側と内側の zsh が同じキーを見ていても、内側のジョブが毎回止まり、後ろに打った行も失われないこと。"""
    s.mark()
    s.send("PROMPT='PROMPT> ' RPROMPT='<RP>' zsh -f\r")
    expect(s, r"\n.*" + PROMPT)
    for _ in range(10):
        press_during_ping(s, "", "\x1aprint next=$((40+2))\r", r"suspended.*\nnext=42")
        run(s, "kill -9 %1; wait; print again=$((40+3))", r"\nagain=43")


def run_under_python(*command: str) -> str:
    """コマンドを、別のプログラム (python) を間に挟んで動かす行を返す。

    古い conhost は行の終わりの空白を出力しない。プロンプトの後の空白を待てるよう、右のプロンプトも付ける。
    """
    words = ", ".join(f'"{word}"' for word in command)
    code = f"import subprocess; subprocess.run([{words}])"
    return f"PROMPT='PROMPT> ' RPROMPT='<RP>' {PYTHON} -c '{code}'"


def test_terminal_keys_in_shell_under_program(s: Session) -> None:
    """別のプログラムを挟んで起動した対話 zsh の中で、Ctrl-\\ と Ctrl-Z が、毎回その中のジョブだけに届くこと。"""
    s.mark()
    s.send(run_under_python("zsh", "-f") + "\r")
    expect(s, r"\n.*" + PROMPT)
    run(s, "level=in''ner", "")
    for _ in range(8):
        press_during_ping(s, "", "\x1c", "quit")
        run(s, "print st=$? $level", r"\nst=131 inner")
        press_during_ping(s, "", "\x1a", "suspended")
        run(s, "print st=$? $level", r"\nst=148 inner")
        run(s, "kill -9 %1; wait; print again=$((40+2))", r"\nagain=42")


def test_terminal_keys_reach_program_running_shell(s: Session) -> None:
    """プログラムがジョブ制御をしない zsh を動かしている間は、Ctrl-Z と Ctrl-\\ が全体に届くこと。"""
    for option in ("-fc", "-fic"):
        for key, message in (("\x1a", "suspended"), ("\x1c", "quit")):
            enter(
                s,
                run_under_python("zsh", option, f"{PING} -n 60 127.0.0.1"),
                "127.0.0.1.*127.0.0.1.*127.0.0.1",
            )
            s.mark()
            s.send(key)
            expect(s, message + ".*" + PROMPT)
            run(s, "kill -9 %1 2>/dev/null; wait; print again=$((40+2))", "again=42")


def test_ctrl_backslash_quits(s: Session) -> None:
    """Ctrl-C で終わらない相手も、Ctrl-\\ で終わらせられること。プロンプトと read では、対話シェルは終わらない。"""
    press_during_ping(s, "x", "\x1c", "quit")
    run(s, "print st=$?", r"\nst=131")
    s.mark()
    s.send("( trap '' INT; print go$((1+1)); while :; do :; done )\r")
    expect(s, "go2")
    s.send("\x03")
    time.sleep(0.3)
    s.mark()
    s.send("\x1c")
    expect(s, "quit.*" + PROMPT)
    run(s, "print st=$?", r"\nst=131")
    s.mark()
    s.send("( print go$((1+1)); read x; print NOT_REACHED )\r")
    expect(s, "go2")
    time.sleep(0.3)
    s.mark()
    s.send("abc\x1c")
    expect(s, "quit.*" + PROMPT)
    s.mark()
    s.send("\x1c")
    run(s, "print alive=$((40+2))", r"\nalive=42")


def test_suspend_in_noninteractive_shell(s: Session) -> None:
    """ジョブ制御をしない zsh の suspend が、自分を止め、fg で続きから動くこと。"""
    s.mark()
    s.send("zsh -fc 'suspend; print resumed=$((40+2)); exit 3'\r")
    expect(s, "suspended.*" + PROMPT)
    assert "resumed=42" not in s.text()
    enter(s, "fg", "resumed=42.*" + PROMPT)
    run(s, "print st=$?", r"\nst=3")


def test_closed_stdin_command_substitution(s: Session) -> None:
    script = (ROOT / "tests/repro/closed_stdin_on_console.zsh").as_posix()
    run(s, f"zsh -f {script}", "開 0 閉 0.*親で閉 0", 90)


def test_nested_shell(s: Session) -> None:
    s.mark()
    s.send("zsh -f\r")
    # 画面全体の描き直しと重なると、改行の代わりに空白で行が埋められて届く。古い conhost は行末の空白を省く
    expect(s, r"[\n\r ]\S+%\s")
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
    s.send("nvim -n -u NONE -i NONE edited.txt\r")
    # 起動の途中で送ったキーは失われることがあるため、画面の変化を見てから次を送る
    expect(s, r"edited\.txt\s+0,0-1", 20)
    s.send("i")
    expect(s, "INSERT")
    s.send("hello from nvim\x1b")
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


def test_watch_in_zle(s: Session) -> None:
    """入力の途中でも、監視 FD への zle -F が変更を受け取り、入力中の行が残ること。"""
    lines = (
        "zmodload zsh/win/watch zsh/zselect; mkdir -p watched; zfswatch -v wfd watched",
        "on_watch() { zfswatch -u $1; zle -I; print -r -- GOT $reply[1,2] }",
        "zle -F $wfd on_watch; ( zselect -t 150; : > watched/new ) &!; print SET",
    )
    for line in lines[:2]:
        run(s, line, "")
    run(s, lines[2], "SET")
    s.mark()
    s.send("print typed")
    expect(s, "GOT create watched/new.*" + PROMPT + "print typed")
    s.send("\r")
    expect(s, r"\ntyped.*" + PROMPT)
    run(s, "zle -F $wfd; zfswatch -c $wfd; print DONE$?", "DONE0")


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


def test_trapalrm_while_idle(s: Session) -> None:
    """放置している間、TMOUT 秒ごとに TRAPALRM が発火すること。"""
    s.mark()
    s.send("TRAPALRM() { print -n AL; print RM; }; TMOUT=1\r")
    expect(s, "ALRM.*ALRM", 8)


def test_zle_watches_reused_fd(s: Session) -> None:
    """zle -F の関数の中で FD を閉じ、同じ番号で次の監視を始めても、打鍵を待たずに通知が届くこと。

    zsh-autocomplete のように、処理が終わるたびに次の処理を始めるプラグインが頼る動作である。
    """
    for line in (
        "zmodload zsh/system zsh/zselect; watch() { exec 7< <(eval $1); zle -F 7 $2 }",
        "first() { sysread -i 7 c; zle -F 7; exec 7<&-; watch $next second }",
        "second() { zle -I; if sysread -i 7 c; then print GOT $c; else print END; zle -F 7; exec 7<&-; fi }",
    ):
        run(s, line, "")
    for text, pattern in (("", "END"), ("print data", "GOT data.*END")):
        run(s, f"next='zselect -t 20; {text}'; print SET", r"\nSET")
        s.mark()
        s.send("watch 'zselect -t 20' first\r")
        expect(s, pattern + ".*" + PROMPT)


def test_ctrl_c_stops_zpty_write(s: Session) -> None:
    """読まないコマンドへの zpty -w を、Ctrl-C で止められること。"""
    run(
        s,
        "zmodload zsh/zpty zsh/zselect; zpty p 'zselect -t 6000'; print SET",
        r"\nSET",
    )
    s.mark()
    s.send("print START; zpty -w p ${(l:300000::x:)}\r")
    expect(s, r"\nSTART")
    time.sleep(0.5)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT, 5)
    run(s, "zpty -d p; print alive", r"\nalive")


def test_bare_redirection_in_terminal(s: Session) -> None:
    """端末での < file が、短い日本語のファイルを、キーを待たずに表示すること。"""
    if not (shutil.which("less") or shutil.which("cat")):
        print("SKIP: less も cat も無い")
        return
    run(s, "unset LESS; print -l 日本語の内容 hello > ja.txt; print SET", r"\nSET")
    run(s, "< ja.txt", "日本語の内容.*hello")


def test_zle_watches_socket(s: Session) -> None:
    """プロンプトで待っている間にソケットへ届いたデータを、zle -F の関数が受け取ること。"""
    with socket.create_server(("127.0.0.1", 0)) as listener:
        port = listener.getsockname()[1]
        run(
            s,
            f"zmodload zsh/net/tcp && ztcp 127.0.0.1 {port} && fd=$REPLY; print c=$?",
            "c=0",
        )
        conn, _ = listener.accept()
        with conn:
            run(
                s,
                'got() { read -ru $1 x; zle -I; print "got <$x>"; }; zle -F $fd got; print w=$?',
                "w=0",
            )
            for text in ("first", "second"):
                s.mark()
                conn.sendall(text.encode() + b"\n")
                expect(s, f"got <{text}>.*" + PROMPT)
        run(s, "zle -F $fd; ztcp -c $fd; print d=$?", "d=0")


def test_tmout_logs_out(s: Session) -> None:
    """TRAPALRM が無ければ、TMOUT 秒の放置で終了すること (14 は SIGALRM の番号)。"""
    s.send("TMOUT=1\r")
    assert s.exit_code(10) == 14, "TMOUT でログアウトしない"


def check_hidden(s: Session, typed: str) -> None:
    """直前の enter() からここまでの画面に、打った文字が出ていないことを確かめる。"""
    if typed in s.text():
        raise AssertionError(f"隠したはずの入力が画面に出た: {s.text()[-300:]!r}")


def test_stty_controls_echo(s: Session) -> None:
    """stty -echo が、サブシェルからでも、続く read と外部プログラムの入力を隠すこと。"""
    enter(s, "stty -echo; print A${:-1}; read x; stty echo; print got=${#x}", r"A1")
    s.send("hidden1\r")
    expect(s, r"got=7")
    check_hidden(s, "hidden1")
    line = "saved=$(stty -g); (stty -echo); print A${:-2}; read x; stty $saved"
    enter(s, line + "; print got=${#x}", r"A2")
    s.send("hidden2\r")
    expect(s, r"got=7")
    check_hidden(s, "hidden2")
    python = Path(sys.executable).as_posix()
    enter(s, f"stty -echo; {python} -c 'print(len(input(chr(62))))'; stty echo", r"\n>")
    s.send("hidden3\r")
    # 古い conhost は、隠した入力の改行を表示しない
    expect(s, r"[\n>]7")
    check_hidden(s, "hidden3")
    enter(s, "stty | grep echo; print shown=$?; read x", r"shown=1")
    s.send("visible\r")
    expect(s, r"visible")


def test_stty_in_environment(s: Session) -> None:
    """変数 STTY の設定が、そのコマンドの間だけ効くこと。"""
    enter(s, 'STTY=-echo zsh -fc "print A\\${:-3}; read x; print got=\\$#x"', r"A3")
    s.send("hidden\r")
    expect(s, r"got=6")
    check_hidden(s, "hidden")
    run(s, "stty | grep -c -- -echo", r"\n0")


def test_stty_rejects_what_console_cannot_do(s: Session) -> None:
    """コンソールでは変えられない設定を、成功と報告しないこと。"""
    run(s, "stty cols 50; print rc=$?", r"not supported.*rc=1")
    run(s, "stty intr ^X; print rc=$?", r"not supported.*rc=1")


def test_stty_in_zpty(s: Session) -> None:
    """zpty の中では、割り込みの文字や大きさも変えられること。"""
    run(s, "zmodload zsh/zpty; zpty -b p zsh -f; sleep 1; print up", r"\nup")
    run(
        s,
        "zpty -w p 'stty intr ^X cols 33; stty -a | tr -d \"\\n\"; print'; print sent",
        r"\nsent",
    )
    # 打った行の表示には一致しないよう、判定は終了コードの数字で受け取る
    run(
        s,
        "zpty -r -m p o '*columns*intr = *;*'; "
        "[[ $o = *'columns 33;'*'intr = ^X;'* ]]; print ok=$?",
        r"\nok=0",
    )
    run(s, "zpty -d p; print done", r"\ndone")


def test_ctrl_d_ends_input(s: Session) -> None:
    """行頭の Ctrl-D が、Enter を待たずに入力を終わらせること。"""
    enter(s, "print A${:-4}; tee; print rc=$?", r"A4")
    s.send("typed\r")
    expect(s, r"typed\s+typed")
    s.send("\x04")
    expect(s, r"rc=0")


def test_ctrl_c_stops_tools(s: Session) -> None:
    """Ctrl-C が、timeout と tee の並びを子ごと止めること。"""
    python = Path(sys.executable).as_posix()
    line = f"timeout 60 {python} -c 'import time; print(8, flush=True); time.sleep(60)'"
    for command in (line, f"{line} | tee"):
        enter(s, command, r"\n8")
        began = time.time()
        s.send("\x03")
        expect(s, r"PROMPT> ")
        if time.time() - began > 5:
            raise AssertionError("Ctrl-C からプロンプトまでに 5 秒以上かかった")
        run(s, "print rc=$pipestatus[1]", r"rc=130")


def interrupt_when_started(s: Session, line: str) -> None:
    """line を実行し、コマンドが started に書いたら Ctrl-C を押す。setsid のコマンドの出力は端末に出ないためである。"""
    started = AREA / "work" / "started"
    started.write_bytes(b"")
    s.mark()
    s.send(line + "\r")
    until(lambda: started.stat().st_size > 0, f"{line}: コマンドが始まらない")
    s.mark()
    s.send("\x03")
    expect(s, r"PROMPT> ")


def test_ctrl_c_ends_loop_of_nested_timeout(s: Session) -> None:
    """timeout の中の timeout や setsid を繰り返すループが、Ctrl-C 1 回で終わること。"""
    python = Path(sys.executable).as_posix()
    code = "import time; print(8, flush=True); time.sleep(20)"
    outers = ("timeout 60", "timeout --foreground 60")
    for outer, inner in itertools.product(outers, ("timeout 50", "setsid")):
        command = f"{outer} {inner} {python} -c '{code}' > started"
        interrupt_when_started(
            s, f"for i in 1 2 3; do print it$i; {command}; done; print en${{:-d}}"
        )
        if s.wait(r"it2|end", 1):
            raise AssertionError(f"{outer} {inner}: Ctrl-C の後もループが続いた")


def test_handled_ctrl_c_keeps_status_under_timeout(s: Session) -> None:
    """コマンドが Ctrl-C を自分で処理して返した終了コードを、timeout が変えないこと。"""
    body = "TRAPINT() { exit 5 }; print ${:-8}; repeat 60 sleep 0.2"
    s.command(f"body='{body}'", PROMPT)
    for command in ("timeout 60", "timeout 60 timeout 50", "timeout 60 setsid"):
        interrupt_when_started(s, f'{command} zsh -fc "$body" > started')
        run(s, "print rc=$?", r"rc=5")


def test_ctrl_c_reaches_program_ignoring_console(s: Session) -> None:
    """入力が端末でない Git Bash 製のプログラムも、timeout の下で Ctrl-C により終わること。"""
    for command in ("sleep 30 | timeout 60 sleep 40", "timeout 60 sleep 40 </dev/null"):
        s.mark()
        s.send(f"{command}\r")
        time.sleep(1)
        s.send("\x03")
        expect(s, r"PROMPT> ", 5)
        run(s, "print rc=$?", r"rc=130")


def test_ctrl_c_reaches_program_in_bash_once(s: Session) -> None:
    """timeout の下の bash が起動したネイティブ製のプログラムへ、1 回の Ctrl-C が 1 度だけ届くこと。"""
    code = (
        r"import signal, time\nseen = []\n"
        r"signal.signal(signal.SIGINT, lambda *_: seen.append(1))\n"
        r"print(8, flush=True)\nwhile not seen: time.sleep(0.05)\n"
        r"time.sleep(1); print(chr(67) * 3, len(seen))"
    )
    s.command(f"export code=$'{code}'", PROMPT)
    command = f"timeout 60 bash -c '{Path(sys.executable).as_posix()} -c \"$code\"; :'"
    for line in (command, f"print | {command}"):
        enter(s, line, r"\n8")
        s.send("\x03")
        expect(s, r"CCC 1\s")
        expect(s, PROMPT)


def test_ctrl_c_reaches_stopped_program_under_timeout(s: Session) -> None:
    """timeout の下で止まっているプログラムも、Ctrl-C で再開して終わること。"""
    enter(s, "timeout 60 zsh -fc 'print ${:-8}; kill -STOP $$'", r"\n8")
    time.sleep(0.3)
    s.send("\x03")
    expect(s, r"PROMPT> ", 5)


def test_ctrl_c_lets_program_under_timeout_clean_up(s: Session) -> None:
    """スクリプトの timeout の下で、入れ子の zsh が起動したプログラムが、Ctrl-C を自分で受けて後始末できること。"""
    python = Path(sys.executable).as_posix()
    code = r"import time\ntry: print(8, flush=True); time.sleep(60)\nfinally: time.sleep(0.3); print(chr(67)*3)"
    s.command(f"export code=$'{code}'", PROMPT)
    enter(
        s,
        f"zsh -fc 'timeout 60 zsh -fc \"{python} -c \\$code; :\"; :'",
        r"\n8",
    )
    s.send("\x03")
    expect(s, r"CCC")


def test_trap_runs_while_reading_line(s: Session) -> None:
    """行の途中まで打った read の待機中に trap が走り、打ちかけの行が残ること。"""
    s.mark()
    s.send(
        "trap 'print TRAPPED' USR1; { sleep 1; kill -USR1 $$ } &!; read x; print -r -- got=$x\r"
    )
    time.sleep(0.4)
    s.send("途中")
    # 新しい conhost は全角文字を書き直すため、同じ文字が続けて届くことがある
    expect(s, r"\nTRAPPED|中TRAPPED", 5)
    s.send("まで\r")
    expect(s, r"\ngot=途中まで.*" + PROMPT)


def test_read_timeout_with_partial_line(s: Session) -> None:
    """行の途中まで打っても read -t が時間切れになり、打った分は次に読む側へ渡ること。"""
    s.mark()
    s.send("read -t 1 x; print rc=$?; read y; print -r -- got=$y\r")
    time.sleep(0.4)
    s.send("abc")
    expect(s, r"rc=1", 4)
    s.send("def\r")
    expect(s, r"\ngot=abcdef.*" + PROMPT)
    s.mark()
    s.send("( read -t 1 x; print rc=$? ); read y; print -r -- got=$y\r")
    time.sleep(0.4)
    s.send("日本")
    expect(s, r"rc=1", 4)
    s.send("語\r")
    expect(s, r"\ngot=日本語.*" + PROMPT)


def test_typing_while_line_is_handed_over(s: Session) -> None:
    """打ちかけの行を子から次に読む側へ渡している最中に打っても、文字の順序が変わらないこと。"""
    keys = "abcdefghijklmnopqrstuvwxyz" * 3
    for _ in range(12):
        s.mark()
        s.send(
            "print go; repeat 8 ( read -t 0.05 x ); print rea''dy; read y; print -r -- got=$y.\r"
        )
        expect(s, r"\ngo")
        for key in keys:
            s.send(key)
            time.sleep(0.004)
        expect(s, "ready")
        s.send("\r")
        expect(s, rf"got={keys}\..*" + PROMPT)


LEFT, RIGHT, HOME, END, DELETE = "\x1b[D", "\x1b[C", "\x1b[H", "\x1b[F", "\x1b[3~"
LINE_EDITS = {
    "a日😀b\x7f\x7f\x7fz": "az",
    "日語" + LEFT + "本": "日本語",
    "bcx" + HOME + "a" + END + "\x7fd": "abcd",
    "xabc" + HOME + DELETE + RIGHT + "-": "a-bc",
    "消す\x15one two\x17three": "one three",
    "x" * 130 + "日本\x7f\x7f\x7f" + LEFT * 128 + "Y": "xY" + "x" * 128,
}


def send_in_pieces(s: Session, keys: str) -> None:
    """キーの並びの途中で切れないよう、小分けに送る。古い conhost は 256 バイトごとに読み、境目の並びを別のキーと解釈する。"""
    units = re.findall(r"\x1b\[\d*[~A-Z]|.", keys, re.DOTALL)
    for i in range(0, len(units), 40):
        s.send("".join(units[i : i + 40]))
        time.sleep(0.03)


def test_line_editing_in_read(s: Session) -> None:
    """read での行編集 (後退・挿入・カーソル移動・行の消去)。折り返しをまたぐ場合を含む。"""
    for keys, expected in LINE_EDITS.items():
        s.mark()
        s.send('read -r x; print -r -- "<$x>"\r')
        time.sleep(0.3)
        send_in_pieces(s, keys)
        time.sleep(0.2)
        s.send("\r")

        def flat():
            return re.sub(r"\s", "", s.text())

        deadline = time.monotonic() + 5
        want = "<" + re.sub(r"\s", "", expected) + ">"
        while want not in flat() and time.monotonic() < deadline:
            time.sleep(0.05)
        assert want in flat(), f"{keys!r}: {s.text()[-300:]!r}"
        expect(s, PROMPT + r"\s*(<RP>)?\s*$")


def test_echo_erases_wide_characters(s: Session) -> None:
    """全角文字と絵文字を消すとき、カーソルが 2 桁ずつ戻ること。"""
    s.mark()
    s.send("read 'x?GO:'\r")
    expect(s, "GO:$")
    s.mark()
    s.send("日😀")
    expect(s, "日😀")
    s.mark()
    s.send("\x7f\x7f")
    time.sleep(0.4)
    assert re.search(r"\x1b\[\d+;4H|\r\x1b\[3C", s.raw()), (
        f"プロンプトの直後へ戻らない: {s.raw()!r}"
    )
    s.send("\r")


def wait_screen(
    s: Session, wanted: Callable[[Screen], bool], timeout: float = 10
) -> Screen:
    """実際の画面が wanted を満たすまで待ち、その画面を返す。"""
    deadline = time.monotonic() + timeout
    while not wanted(screen := read_screen(s.pid)):
        assert time.monotonic() < deadline, f"画面が違う: {screen}"
    return screen


def expect_line(s: Session, wanted: str) -> None:
    """カーソルのある行が、右プロンプトを除いて wanted になるまで待つ。"""
    wait_screen(s, lambda x: x.current().removesuffix("<RP>").rstrip() == wanted)


def test_delete_inside_wide_text(s: Session) -> None:
    """全角文字の並びの途中で消しても、離れた場所の文字が画面から消えないこと。"""
    # 右プロンプトがあると、zsh は文字を詰めずに行の残りを書き直す
    run(s, "RPROMPT=", "")
    s.send("cd ~/ドキュメント/仕事/資料")
    expect_line(s, "PROMPT> cd ~/ドキュメント/仕事/資料")
    s.send("\x01" + "\x06" * 5)
    s.send("\x04")
    expect_line(s, "PROMPT> cd ~/キュメント/仕事/資料")
    # 画面が正しければ、書き直しても変わらない
    s.send("\x0c")
    expect_line(s, "PROMPT> cd ~/キュメント/仕事/資料")


def test_recent_characters_in_line(s: Session) -> None:
    """2017 年以降に加わった文字も、番号ではなく文字のまま表示すること。"""
    s.mark()
    s.send("print a🥺b🫠c㋿d₿e")
    expect(s, "a🥺b🫠c㋿d₿e")


def test_narrow_emoji_keep_prompt(s: Session) -> None:
    """1 桁で表示される絵文字を含む行を消しても、プロンプトが残ること。"""
    s.mark()
    s.send("echo 🗑 🖨 abcdef")
    expect(s, "abcdef")
    s.send("\x15")
    expect_line(s, "PROMPT>")
    s.send("ls")
    expect_line(s, "PROMPT> ls")


def test_emoji_prompt_position(s: Session) -> None:
    """新しい絵文字をプロンプトに使っても、入力の始まる位置がずれないこと。"""
    s.mark()
    s.send("PROMPT='🥺🥺> '\r")
    expect(s, "🥺🥺> .*<RP>")
    wait_screen(s, lambda x: x.column == len("🥺🥺> ") + 2)


def test_menu_search_keeps_heading(s: Session) -> None:
    """補完メニューの中で検索しても、一覧の見出しが欠けないこと。"""
    run(
        s,
        "mkdir menu; cd menu; touch n{01..40}; zstyle ':completion:*' format '-- %d --'",
        "",
    )
    s.mark()
    s.send("cat n\t\t")
    expect(s, "-- file --.*n40")
    s.send("\x123")
    screen = wait_screen(
        s, lambda x: any(line.endswith("isearch backward: 3") for line in x.lines)
    )
    assert "-- file --" in screen.lines, screen


def test_escape_clears_line_of_read(s: Session) -> None:
    s.mark()
    s.send("read x; print -r -- got=$x\r")
    time.sleep(0.3)
    # 続けて送ると Alt + 文字と解釈されるため、間を空ける
    for keys in ("取消", "\x1b", "残り\r"):
        s.send(keys)
        time.sleep(0.3)
    expect(s, r"\ngot=残り.*" + PROMPT)


def test_eof_in_read(s: Session) -> None:
    s.mark()
    s.send("read x; print rc=$?\r")
    time.sleep(0.3)
    s.send("\x04")
    expect(s, r"rc=1.*" + PROMPT)


def test_ctrl_c_discards_partial_line_of_read(s: Session) -> None:
    # 打った行の表示とは違う文字が、実行したときだけ出るようにする
    s.send("read x; print NOT_${:-REACHED}\r")
    time.sleep(0.4)
    s.send("half")
    time.sleep(0.3)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT)
    assert "NOT_REACHED" not in s.text(), s.text()
    run(s, "print -r -- 'clean line'", r"\nclean line")
    assert "NOT_REACHED" not in s.text(), s.text()


def test_large_paste_to_read(s: Session) -> None:
    """数千文字の貼り付けが欠けないこと。"""
    s.mark()
    s.send("read -r x; read -r y; print -r -- len=$#x/$#y\r")
    time.sleep(0.3)
    s.send("日本語abc" * 800 + "\r" + "z" * 5000 + "\r")
    expect(s, r"len=4800/5000.*" + PROMPT, 20)


def test_tmout_ignores_program_run_from_widget(s: Session) -> None:
    """ZLE ウィジェットから起動したプログラムを TMOUT 秒より長く使っても、ログアウトしないこと。"""
    python = Path(sys.executable).as_posix()
    wait = f"'{python}' -c 'import time; time.sleep(4)' </dev/tty"
    run(
        s,
        f"w() {{ {wait}; v=$({wait}); BUFFER='print BACK_$((6*7))' }}; zle -N w; bindkey '^G' w",
        "",
    )
    run(s, "TMOUT=2; print armed", r"\narmed")
    s.send("\x07")
    time.sleep(8.5)
    s.mark()
    s.send("\r")
    expect(s, "BACK_42", 5)
    assert s.exit_code(8) == 14, "放置してもログアウトしない"


def test_win32_input_mode_is_reset(s: Session) -> None:
    """TUI が win32-input-mode を残して終わっても、キー入力が文字の列にならないこと。"""
    run(s, PYTHON + r""" -c 'print("\x1b[?9001h" + "LE" + "FT")'""", "LEFT")
    s.send("\x1b[17;29;0;1;8;1_\x1b[17;29;0;0;0;1_")
    run(s, "print clean=$((40+2))", r"\nclean=42")
    assert "8;1_" not in s.text(), s.text()
    # read -q は端末を行単位でない設定のままにするため、別の経路で解除される
    s.mark()
    s.send(r"read -q '?ok ' && print -n '\e[?9001h'" + "\r")
    expect(s, "\nok")  # Windows 10 の端末は行末の空白を送ってこない
    s.send("y")
    expect(s, PROMPT)
    time.sleep(0.5)
    run(s, "print again=$((40+3))", r"\nagain=43")


def test_ctrl_c_after_read_key(s: Session) -> None:
    """read -q などが端末を 1 文字ずつの入力にした後のプログラムにも、Ctrl-C が効くこと。"""
    ping = "ping -n 30 127.0.0.1"
    for line in (
        f"read -q; {ping}",
        f"(read -q); {ping}",
        f"read -q; zsh -fc '{ping}; :'",
        f"read -q; stty -echo; stty echo; {ping}",
        f"stty -icanon; read -k1; {ping}; stty sane",
    ):
        s.mark()
        s.send(line + "\r")
        time.sleep(1)
        s.send("y")
        expect(s, "127.0.0.1.*127.0.0.1")
        time.sleep(1.2)
        s.mark()
        s.send("\x03")
        expect(s, PROMPT, 5)
        run(s, "stty sane; print ok", r"\nok")


def test_trap_during_read_key(s: Session) -> None:
    """read -k の待機中に、トラップが外部プログラムを起動しても、1 文字で戻ること。"""
    whoami = "C:/Windows/System32/whoami.exe >/dev/null"
    run(s, f"trap '{whoami}; print TRAPPED' INT; print set=$((1+1))", r"\nset=2")
    s.mark()
    s.send("read -k1 x; print got=$x\r")
    time.sleep(0.7)
    s.send("\x03")
    expect(s, "TRAPPED")
    s.send("a")
    expect(s, "got=a.*" + PROMPT, 5)
    run(s, "trap - INT; print reset=$((1+1))", r"\nreset=2")


def test_tui_in_widget_keeps_win32_input(s: Session) -> None:
    """ウィジェットの TUI が動いている間に、同じパイプラインの別の子が終わっても、キーの形式が変わらないこと。"""
    code = """
import ctypes, sys, time
k = ctypes.windll.kernel32
k.CreateFileW.restype = ctypes.c_void_p
h = ctypes.c_void_p(k.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None))
old, n, buf = ctypes.c_ulong(), ctypes.c_ulong(), ctypes.create_string_buffer(200)
k.GetConsoleMode(h, ctypes.byref(old))
k.SetConsoleMode(h, 0x208)
out = open("CONOUT$", "w")
print("\\x1b[?9001hBEGIN", file=out, flush=True)
time.sleep(2)
print("READY", file=out, flush=True)
k.ReadConsoleA(h, buf, 100, ctypes.byref(n), None)
print("\\x1b[?9001lINPUT", repr(buf.raw[:n.value]), file=out, flush=True)
k.SetConsoleMode(h, old)
"""
    script = AREA / "win32_input.py"
    script.write_text(code, encoding="utf-8")
    tui = f"{{ zselect -t 100; print a }} | {PYTHON} '{script.as_posix()}'"
    run(
        s,
        f"zmodload zsh/zselect; w() {{ {tui} }}; zle -N w; bindkey '^T' w; print set=$((1+1))",
        r"\nset=2",
    )
    s.mark()
    s.send("\x14")
    expect(s, "READY")
    s.send("a")
    if "\x1b[?9001h" in s.raw():
        # 新しい conhost は指定を端末へそのまま伝え、キーの形式は端末が決める。途中で解除されていないことを見る
        expect(s, "INPUT b'")
        running = s.raw().partition("BEGIN")[2].partition("READY")[0]
        assert "\x1b[?9001l" not in running, repr(running)
        return
    # Windows 10 に付属の端末は win32-input-mode を持たず、キーは常に文字のまま届く
    supported = sys.getwindowsversion().build >= 20348
    expect(s, r"INPUT b'\\x1b\[65;" if supported else "INPUT b'a'")


def test_win32_input_mode_with_daemon(s: Session) -> None:
    """常駐プロセスがいても、ウィジェットの TUI が残した win32-input-mode を解除すること。"""
    tui = PYTHON + r""" -c 'open("CONOUT$", "w").write("\x1b[?9001h")'"""
    run(s, f"w() {{ x=$({tui}); zle -M FINISHED }}; print set=$((1+1))", r"\nset=2")
    run(s, "zle -N w; bindkey '^T' w; print set=$((1+2))", r"\nset=3")
    ping = "C:/Windows/System32/ping.exe -n 30 127.0.0.1 >/dev/null"
    daemon = f"f() {{ setopt localoptions nomonitor; {ping} & }}; f"
    run(s, f"{daemon}; print set=$((2+2))", r"\nset=4")
    s.mark()
    s.send("\x14")
    expect(s, "FINISHED")
    s.send("print clean=$((40+2))\r")
    expect(s, r"\nclean=42.*" + PROMPT)
    assert ";1_" not in s.text(), s.text()
    run(s, "kill $!; print set=$((2+3))", r"\nset=5")


def test_ctrl_c_after_exec_in_trap(s: Session) -> None:
    """入力待ちの間に動いたトラップが zsh を起動し直した後も、read -q の後の Ctrl-C が効くこと。"""
    exe = Path(shutil.which("zsh")).as_posix()
    run(s, f"TRAPUSR1() {{ exec '{exe}' -i }}; print set=$((1+1))", r"\nset=2")
    s.mark()
    s.send("(zmodload zsh/zselect; zselect -t 70; kill -USR1 $$) &!\r")
    expect(s, PROMPT + ".*" + PROMPT)
    time.sleep(1)
    run(s, "stty sane; print again=$((40+2))", r"\nagain=42")
    s.mark()
    s.send("read -q; ping -n 30 127.0.0.1\r")
    time.sleep(1)
    s.send("y")
    expect(s, "127.0.0.1.*127.0.0.1")
    time.sleep(1.2)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT, 5)


def test_stopped_child_of_substitution(s: Session) -> None:
    """コマンド置換が停止中の子を残して終わっても、対話シェルは終わらないこと。"""
    stop = "ping -n 30 127.0.0.1 >/dev/null & sleep 0.5; kill -STOP $!"
    run(s, f"x=$({stop}; print r); print alive=$x", r"\nalive=r")


def test_ctrl_c_after_background_msys_command(s: Session) -> None:
    """ZLE の編集中に起動した MSYS 製プログラムが終わった後も、Ctrl-C が効くこと。"""
    sleep = find_msys_sleep()
    if not sleep:
        return
    path = f"'{sleep.as_posix()}'"
    run(s, f"{path} 0.6 &", r"\[\d\]")
    s.mark()
    s.send(f"{path} 1; ping -n 30 127.0.0.1\r")
    expect(s, "127.0.0.1.*127.0.0.1")
    time.sleep(1.2)
    s.mark()
    s.send("\x03")
    expect(s, PROMPT, 5)


def test_ctrl_z_in_read_of_subshell(s: Session) -> None:
    """入力を待つサブシェルを止められ、残したまま終わっても端末がすぐ閉じること。"""
    s.send("(read x; print got=$x)\r")
    time.sleep(1)
    s.mark()
    s.send("\x1a")
    expect(s, "suspended.*" + PROMPT)
    enter(s, "fg", "continued")
    s.send("abc\r")
    expect(s, r"got=abc.*" + PROMPT)
    s.send("(read x)\r")
    time.sleep(1)
    s.mark()
    s.send("\x1a")
    expect(s, "suspended.*" + PROMPT)
    begin = time.monotonic()
    s.send("exit\r")
    expect(s, "suspended jobs.*" + PROMPT)
    s.send("exit\r")
    s.exit_code(8)
    s.close()
    assert time.monotonic() - begin < 10, "停止中の子が残り、端末が閉じない"


def test_ctrl_z_in_read_of_shell(s: Session) -> None:
    """止められない最上位の read で、Ctrl-Z が打ちかけの行だけを捨て、続きが失われないこと。"""
    line = 'print A${:-1}; read x; print -r -- "got=${(qqqq)x} st=$?"'
    for keys, value in (
        ("\x1aaaa\r", "aaa"),
        ("ab\x1acd\r", "cd"),
        ("\x16\x1acd\r", r"\032cd"),
    ):
        enter(s, line, "A1")
        s.send(keys)
        expect(s, re.escape(f"got=$'{value}' st=0") + ".*" + PROMPT)
    s.send("unsetopt zle\r")
    time.sleep(0.5)
    s.send("\x1a")
    time.sleep(0.3)
    run(s, "print alive=$((40+2))", r"\nalive=42")


def test_closed_stdio_stays_closed_in_child_zsh(s: Session) -> None:
    """<&- や >&- で閉じた標準入出力が、子の zsh で端末につながり直さないこと。"""
    write_script("closed.zsh", "#!/bin/zsh -f\nprint HID''DEN; print -u2 AFTER=$?\n")
    for command in (
        'zsh -fc \'print HID""DEN; print -u2 AF""TER\' >&-',
        'zsh -fc \'print -u2 HID""DEN; print AF""TER\' 2>&-',
        "./closed.zsh >&-",
        "(exec >&-; exec zsh ./closed.zsh)",
    ):
        s.mark()
        s.send(command + "\r")
        expect(s, "AFTER.*" + PROMPT)
        assert "HIDDEN" not in s.text(), s.text()
    run(s, "zsh -fc 'read x; print rc=$?' <&-", r"\nrc=1")


def test_background_stty_is_refused(s: Session) -> None:
    """背景のジョブが、編集中の端末の設定を変えられないこと。"""
    s.send("{ sleep 1; stty sane 2>/dev/null; } &!\r")
    time.sleep(0.5)
    s.mark()
    s.send("print he")
    time.sleep(1.5)
    s.send("llX\x7fo\r")
    expect(s, r"\nhello.*" + PROMPT)


def test_background_read_stops(s: Session) -> None:
    """背景のジョブが端末から読もうとすると止まり、プロンプトに打った行を取らないこと。fg で戻せば読めること。"""
    for body, keys in (
        ("read x", "word\r"),
        ("read -s x", "word\r"),
        ("read x </dev/tty", "word\r"),
        ("repeat 4 { read -k1 k; x+=$k }", "word"),
    ):
        for job in (f"( {body}; print got=$x. )", f"zsh -fc '{body}; print got=$x.'"):
            s.mark()
            s.send(job + " &\r")
            expect(s, r"suspended \(tty (in|out)put\)")
            for i in range(3):
                run(s, f"print line{i}=$((40+{i}))", rf"\nline{i}=4{i}")
            enter(s, "fg", "continued")
            time.sleep(0.3)
            s.send(keys)
            expect(s, r"got=word\..*" + PROMPT)
    # 止まれないジョブは、Linux と同じく読み取りに失敗する
    s.mark()
    s.send("( trap '' TTIN; read x </dev/tty; print rc=$? ) &\r")
    expect(s, "rc=1")


def test_stopped_reader_does_not_delay_close(s: Session) -> None:
    """端末から読もうとして止まった背景の zsh がいても、端末がすぐに閉じること。"""
    s.send("zsh -fc 'setopt monitor; (read x)' &\r")
    time.sleep(0.5)
    s.send("zsh -fc 'read x' &\r")
    expect(s, "suspended")
    begin = time.monotonic()
    s.close()
    assert time.monotonic() - begin < 3, "端末が閉じるまで待たされる"


def test_foreground_read_is_not_stopped(s: Session) -> None:
    """ジョブ制御で前面を移している途中や、代わりに読むだけの子の read が、止まらないこと。"""
    show = PYTHON + " -c 'import sys; print(open(sys.argv[1]).read())'"
    for line in (
        "y=$(read x </dev/tty; print got=$x); print $y",
        "print a | while read f; do read x </dev/tty; print got=$x; done",
        "print a | ( read x </dev/tty; print got=$x )",
        "( read x </dev/tty; print got=$x ) | while read y; do print $y; done",
        "zsh -fc 'y=$(read x; print got=$x); print $y'",
        f"{show} <(read x </dev/tty; print got=$x)",
        "zsh -f <(print 'read x </dev/tty; print got=$x')",
    ):
        s.mark()
        s.send(line + "\r")
        time.sleep(1)
        s.send("word\r")
        expect(s, r"got=word.*" + PROMPT)
    run(s, "w() { read -k1 x; zle -M GOT=$x. }; zle -N w; bindkey '^T' w", "")
    s.mark()
    s.send("\x14")
    time.sleep(0.5)
    s.send("a")
    expect(s, r"GOT=a\.")


def test_read_in_script_with_monitor(s: Session) -> None:
    """setopt monitor を使うスクリプトの子が、別のグループにいても、端末から読めること。"""
    read = "read x </dev/tty; print got=$x."
    scripts = (
        "setopt monitor; ( read x; print got=$x. ); print end=$?",
        f"setopt monitor; f() {{ {read} }}; f | cat; print end=$?",
        f"setopt monitor; print a | ( {read} ); print end=$?",
        "setopt monitor; zsh -f ./read_key.zsh; print end=$?",
    )
    write_script("read_key.zsh", "read -k1 x; read -s y; print got=$x$y.\n")
    # パイプラインの途中のスクリプトは、monitor を有効にした時点で自分だけのグループへ移る
    for line in (f"zsh -fc '{scripts[0]}'", f"print a | zsh -fc '{scripts[2]}'"):
        s.mark()
        s.send(line + "\r")
        time.sleep(1)
        s.send("word\r")
        expect(s, r"got=word\..*end=0.*" + PROMPT)
    # 止めた後と背景では、プロンプトに打った行を取らず、fg で戻せば読める
    for tail, key in (("", "\x1a"), (" &", "")):
        s.send(f"zsh -fc '{scripts[0]}'{tail}\r")
        time.sleep(1)
        s.mark()
        s.send(key)
        if key:
            expect(s, "suspended.*" + PROMPT)
        for i in range(3):
            run(s, f"print line{i}=$((40+{i}))", rf"\nline{i}=4{i}")
        enter(s, "fg", "continued|running")
        time.sleep(0.3)
        s.send("word\r")
        expect(s, r"got=word\..*end=0.*" + PROMPT)
    env = dict(os.environ, HOME=AREA.as_posix(), ZDOTDIR=AREA.as_posix())
    zsh = shutil.which("zsh")
    for script in scripts:
        with Session(zsh, ["-fc", script], env=env, cwd=str(AREA / "work")) as top:
            time.sleep(1)
            top.send("word\r")
            expect(top, r"got=word\..*end=0")


def test_programs_keep_their_console_mode(s: Session) -> None:
    """fzf のように端末の設定を変えたプログラムの動作中に、同じジョブの別のプログラムが設定を戻さないこと。"""
    code = """
import ctypes, subprocess, sys, time
k = ctypes.windll.kernel32
WHOAMI = "C:/Windows/System32/whoami.exe"
k.CreateFileW.restype = ctypes.c_void_p
h = ctypes.c_void_p(k.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None))
old, now = ctypes.c_ulong(), ctypes.c_ulong()
k.GetConsoleMode(h, ctypes.byref(old))
k.SetConsoleMode(h, 0x208)
if len(sys.argv) > 1:
    subprocess.Popen([sys.argv[1], "-fc", WHOAMI + " >/dev/null; print -n"], stdin=subprocess.DEVNULL)
seen = set()
end = time.time() + 2.5
while time.time() < end:
    k.GetConsoleMode(h, ctypes.byref(now))
    seen.add(now.value)
    time.sleep(0.01)
k.SetConsoleMode(h, old)
print("KEPT" if seen == {0x208} else "BROKEN", [hex(v) for v in seen])
"""
    script = AREA / "raw.py"
    script.write_text(code, encoding="utf-8")
    tui = f"{PYTHON} '{script.as_posix()}'"
    whoami = "C:/Windows/System32/whoami.exe"
    # cmd.exe と MSYS 製のプログラムは自分でも設定を変えるため、変えないものだけで調べる
    feeder = f"{{ repeat 12 {{ {whoami} >/dev/null; zselect -t 10 }} }}"
    run(s, f"zmodload zsh/zselect; {feeder} | {tui}", "KEPT")
    run(s, f"{tui} '{Path(shutil.which('zsh')).as_posix()}'", "KEPT")


def start_widget(s: Session, body: str) -> None:
    """body を実行するウィジェットを作り、打ちかけの行がある状態で起動する。"""
    s.send("\x15")
    run(s, f"w() {{ {body}; print -r -- WIDGET_END }}; print set=$((1+1))", r"\nset=2")
    run(s, "zle -N w; bindkey '^T' w; print bound=$((1+1))", r"\nbound=2")
    s.mark()
    s.send("print LEFT\x14")


def test_ctrl_c_in_widget(s: Session) -> None:
    """zle -I を呼ばないウィジェットの中でも、Linux と同じく Ctrl-C で処理が止まり、打ちかけの行が消えること。"""
    ping = "C:/Windows/System32/ping.exe -n 30 127.0.0.1 >/dev/null"
    run(s, "zmodload zsh/zselect; print loaded=$((1+1))", r"\nloaded=2")
    for body in (
        ping,
        f"x=$({ping})",
        f"{ping} | {ping}",
        f"zsh -fc '{ping}; :'",
        "while :; do :; done",
        "zselect -t 3000",
        "x=$(while :; do :; done)",
    ):
        start_widget(s, body)
        time.sleep(1.2)
        s.send("typed")
        time.sleep(0.2)
        s.send("\x03")
        time.sleep(0.3)
        s.send("print after=$((6*7))\r")
        expect(s, r"after=42.*" + PROMPT, 5)
        assert "WIDGET_END" not in s.text(), (body, s.text())


def test_ctrl_c_in_widget_respects_stty(s: Session) -> None:
    """stty -isig で Ctrl-C を無効にしていれば、ウィジェットの中でも止まらないこと。"""
    run(s, "stty -isig; print set=$((1+1))", r"\nset=2")
    start_widget(s, "C:/Windows/System32/ping.exe -n 4 127.0.0.1 >/dev/null")
    time.sleep(1)
    s.send("\x03")
    expect(s, "WIDGET_END", 8)


# 端末の入力モードを自分で選び、その間の設定の変化を報告する。引数 1 は選ぶ設定 (0 なら変えない)
MODE_WATCHER = """
import ctypes, sys, time
k = ctypes.windll.kernel32
k.CreateFileW.restype = ctypes.c_void_p
h = ctypes.c_void_p(k.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None))
old, now = ctypes.c_ulong(), ctypes.c_ulong()
k.GetConsoleMode(h, ctypes.byref(old))
chosen = int(sys.argv[1], 16)
if chosen:
    k.SetConsoleMode(h, chosen)
seen = set()
end = time.time() + 2.5
while time.time() < end:
    k.GetConsoleMode(h, ctypes.byref(now))
    seen.add(now.value)
    time.sleep(0.005)
if chosen:
    k.SetConsoleMode(h, old)
kept = seen == {chosen} if chosen else not any(v & 1 for v in seen)
open("CONOUT$", "w").write(("KEPT" if kept else "BROKEN") + str([hex(v) for v in seen]))
"""


def test_program_in_widget_keeps_console_mode(s: Session) -> None:
    """ウィジェットの fzf などが選んだ端末の設定を、同じパイプラインの別のプログラムやループ、背景のジョブの終了が変えないこと。"""
    script = AREA / "watch_mode.py"
    script.write_text(MODE_WATCHER, encoding="utf-8")
    tui = f"{PYTHON} '{script.as_posix()}' 208"
    whoami = "C:/Windows/System32/whoami.exe >/dev/null"
    run(s, "zmodload zsh/zselect; print loaded=$((1+1))", r"\nloaded=2")
    for body in (
        f"{{ repeat 12 {{ {whoami}; zselect -t 10 }} }} | {tui}",
        f"{tui} | while read -r x; do :; done",
        f"{tui} | {{ local i; for ((i = 0; i < 300000; i++)); do :; done; cat }}",
        f"{{ zselect -t 100 }} &! {tui}",
    ):
        start_widget(s, body)
        expect(s, "KEPT.*WIDGET_END", 20)


def test_ctrl_c_at_prompt_is_a_key(s: Session) -> None:
    """ウィジェットが外部プログラムを使った後も、編集中の Ctrl-C は、zsh を起動した側へ届く設定にならないこと。"""
    script = AREA / "watch_mode.py"
    script.write_text(MODE_WATCHER, encoding="utf-8")
    start_widget(s, "C:/Windows/System32/whoami.exe >/dev/null; zle -M DONE")
    expect(s, "DONE")
    s.send("\x03")
    expect(s, PROMPT)
    s.mark()
    s.send(f"{{ zselect -t 50; {PYTHON} '{script.as_posix()}' 0 }} 2>/dev/null &!\r")
    expect(s, PROMPT)
    time.sleep(0.2)
    s.send("abc")
    expect(s, "KEPT|BROKEN")
    assert "KEPT" in s.text(), s.text()


def test_explicit_raw_mode_reaches_programs(s: Session) -> None:
    """stty や STTY で行単位の入力をやめたとき、外部プログラムが 1 文字で読めること。"""
    reader = PYTHON + " -c 'import os; print(\"ONE\", repr(os.read(0, 1)))'"
    for line in (
        f"stty -icanon -echo; {reader}; stty sane",
        f"STTY='-icanon -echo' {reader}",
    ):
        s.mark()
        s.send(line + "\r")
        time.sleep(1.5)
        s.send("a")
        expect(s, "ONE b'a'.*" + PROMPT)


def test_close_while_forking(s: Session) -> None:
    """fork を繰り返している最中に端末を閉じても、子が残って閉じられなくなることが無いこと。"""
    s.send("while :; do print a | tee >/dev/null; done\r")
    time.sleep(1.5)
    closer = threading.Thread(target=s.close, daemon=True)
    closer.start()
    closer.join(15)
    assert not closer.is_alive(), "端末が閉じない"


def test_read_takes_over_echoed_keys(s: Session) -> None:
    """read -k の余りを次の read が受け取るとき、画面へ二重に出さないこと。"""
    s.send("print A${:-1}; read -k1 x; read y; print -r -- got=$x/$y\r")
    expect(s, "A1")
    time.sleep(0.5)
    s.mark()
    s.send("abc\r")
    expect(s, r"got=a/bc.*" + PROMPT)
    assert s.text().count("bc") == 2, s.text()


def test_console_mode_after_exec(s: Session) -> None:
    """最上位の zsh が別の zsh を exec しても、終了時に呼び出し元のコンソール設定へ戻ること。"""
    code = """
import ctypes, subprocess, sys
k = ctypes.windll.kernel32
def mode():
    h = open("CONIN$", "r+b", buffering=0)
    import msvcrt
    v = ctypes.c_ulong()
    k.GetConsoleMode(ctypes.c_void_p(msvcrt.get_osfhandle(h.fileno())), ctypes.byref(v))
    return v.value
before = mode()
subprocess.call([sys.argv[1], "-fc", "stty -echo; exec zsh -fc exit"])
print("SAME" if mode() == before else "CHANGED", flush=True)
"""
    script = AREA / "mode.py"
    script.write_text(code, encoding="utf-8")
    env = {k: v for k, v in os.environ.items() if k != "WINZSH_SHM_NAME"}
    zsh = shutil.which("zsh")
    with Session(sys.executable, [str(script), zsh], env=env, cwd=str(AREA)) as outer:
        expect(outer, "SAME", 20)


# 端末の設定を変え、元へ戻さずに終わる。引数は「どの設定=16 進の値」
MODE_LEAVER = """
import ctypes, sys
k = ctypes.windll.kernel32
k.CreateFileW.restype = ctypes.c_void_p
for name, _, value in (arg.partition("=") for arg in sys.argv[1:]):
    h = ctypes.c_void_p(k.CreateFileW(name, 0xC0000000, 3, None, 3, 0, None))
    k.SetConsoleMode(h, int(value, 16))
"""


def leaver(*settings: str) -> str:
    """端末の設定を変えたまま終わるプログラムの、コマンド行。"""
    script = AREA / "leave_mode.py"
    script.write_text(MODE_LEAVER, encoding="utf-8")
    return " ".join([PYTHON, f"'{script.as_posix()}'", *(f"'{s}'" for s in settings)])


def console_modes(s: Session) -> Modes:
    """端末の設定。マウスでの選択など、利用者がウィンドウごとに選ぶもの (0xE0) は除く。"""
    modes = read_modes(s.pid)
    return dataclasses.replace(modes, input=modes.input & ~0xE0)


def settled_modes(s: Session, wanted: Modes | None = None) -> Modes:
    """端末の設定を読む。wanted があれば、その設定になるまで少し待つ。"""
    modes = console_modes(s)
    deadline = time.monotonic() + 5
    while wanted and modes != wanted and time.monotonic() < deadline:
        time.sleep(0.1)
        modes = console_modes(s)
    return modes


def expect_editing_keys(s: Session) -> None:
    """Alt-b が単語を戻り、2 行の貼り付けが、実行されずに編集中の行へ入ること。"""
    s.send("\x15")
    s.mark()
    s.send("print one two\x1bbX\r")
    expect(s, r"\none Xtwo.*" + PROMPT)
    s.mark()
    s.send("\x1b[200~print PA${:-1}\rprint PA${:-2}\x1b[201~")
    time.sleep(0.7)
    assert "PA1" not in s.text(), f"貼り付けただけで実行された: {s.text()!r}"
    s.send("\r")
    expect(s, r"\nPA1.*\nPA2.*" + PROMPT)


# zsh を起動し、その zsh が動き始めたら終わる。引数 2 があれば、代わりに待ち続ける
ZSH_STARTER = """
import os, subprocess, sys, time
wait = "print $$ >|pid; mv pid started; until [[ -e go ]]; do zselect -t 5; done"
line = "zmodload zsh/zselect; zmodload -F zsh/files b:mv; " + wait
subprocess.Popen([sys.argv[1], "-fc", line], stdin=subprocess.DEVNULL)
while not os.path.exists("started"):
    time.sleep(0.02)
if len(sys.argv) > 2:
    time.sleep(60)
"""


def start_waiting_zsh(s: Session, tail: str) -> tuple[Path, int]:
    """Python を挟んで、合図を待つ zsh を裏に残す。合図のファイルと、その zsh の PID を返す。"""
    area = AREA / "late"
    area.mkdir(exist_ok=True)
    for name in ("started", "go"):
        (area / name).unlink(missing_ok=True)
    script = AREA / "start_zsh.py"
    script.write_text(ZSH_STARTER, encoding="utf-8")
    zsh = Path(shutil.which("zsh")).as_posix()
    line = f"{PYTHON} '{script.as_posix()}' '{zsh}' {tail}"
    run(s, f"cd '{area.as_posix()}'; {line}; print left=$((1+1))", r"\nleft=2")
    until((area / "started").exists, "zsh が動き始めない", 20)
    return area / "go", int((area / "started").read_text())


def finish_waiting_zsh(go: Path, pid: int) -> None:
    kernel32 = ctypes.WinDLL("kernel32")
    kernel32.OpenProcess.restype = ctypes.c_void_p
    process = ctypes.c_void_p(kernel32.OpenProcess(SYNCHRONIZE, False, pid))
    assert process.value, "待っているはずの zsh が無い"
    go.touch()
    ended = kernel32.WaitForSingleObject(process, 20000) == 0
    kernel32.CloseHandle(process)
    assert ended, "zsh が終わらない"


def test_ctrl_c_after_late_zsh(s: Session) -> None:
    """裏で動いていた zsh が、前面のプログラムの動作中に終わっても、Ctrl-C が効くこと。"""
    go, pid = start_waiting_zsh(s, "wait &!")
    enter(s, "ping -n 30 127.0.0.1", "127.0.0.1.*127.0.0.1")
    before = console_modes(s)
    finish_waiting_zsh(go, pid)
    assert console_modes(s) == before, (before, console_modes(s))
    s.mark()
    s.send("\x03")
    expect(s, PROMPT, 5)


def test_editing_after_late_zsh(s: Session) -> None:
    """前面のプログラムが残した zsh が、プロンプトへ戻った後に終わっても、編集中の設定が変わらないこと。"""
    before = console_modes(s)
    go, pid = start_waiting_zsh(s, "")
    settled_modes(s, before)
    finish_waiting_zsh(go, pid)
    assert console_modes(s) == before, (before, console_modes(s))
    expect_editing_keys(s)


# 端末の設定を put() で変え、get() で読む。後ろに続きをつないで使う
CONSOLE_SETTINGS = """
import ctypes, subprocess, sys
k = ctypes.windll.kernel32
k.CreateFileW.restype = ctypes.c_void_p
con = [ctypes.c_void_p(k.CreateFileW(n, 0xC0000000, 3, None, 3, 0, None)) for n in ("CONIN$", "CONOUT$")]
def put(modes, page):
    for h, mode in zip(con, modes):
        k.SetConsoleMode(h, mode)
    k.SetConsoleCP(page), k.SetConsoleOutputCP(page)
def get():
    now = ctypes.c_ulong(), ctypes.c_ulong()
    for h, mode in zip(con, now):
        k.GetConsoleMode(h, ctypes.byref(mode))
    return [mode.value for mode in now], k.GetConsoleCP(), k.GetConsoleOutputCP()
def report(name, wanted):
    now = get()
    print(name, "SAME" if now == wanted else f"CHANGED {wanted} {now}", flush=True)
put((0x1F7, 3), 437)
started = get()
"""


def settings_script(name: str, body: str) -> str:
    """端末の設定を調べる Python の台本を作り、起動する zsh を引数に付けたコマンド行を返す。"""
    script = AREA / name
    script.write_text(CONSOLE_SETTINGS + body, encoding="utf-8")
    zsh = Path(shutil.which("zsh")).as_posix()
    return f"{PYTHON} '{script.as_posix()}' '{zsh}'"


def test_zsh_leaves_settings_of_others(s: Session) -> None:
    """zsh が、自分の変えた設定を終了時に戻し、その間に他のプログラムが変えた設定は戻さないこと。"""
    body = """
def check(name, line, change=None):
    put((0x1F7, 3), 437)
    p = subprocess.Popen([sys.argv[1], "-fc", line + "; read x"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    p.stdout.read(1)
    if change:
        put(*change)
    wanted = get() if change else started
    p.communicate(b"go")
    report(name, wanted)
check("first", "stty -echo </dev/tty; print S")
check("second", "print S", ((0x208, 5), 932))
check("third", "stty -echo </dev/tty; print S", ((0x208, 5), 932))
check("fourth", "stty -icanon </dev/tty; print S", ((0x208, 5), 932))
"""
    run(s, settings_script("leave_others.py", body), "fourth (SAME|CHANGED)")
    assert "CHANGED" not in s.text(), s.text()


def test_script_returns_settings_after_cmd(s: Session) -> None:
    """台本の中の cmd.exe が入力の設定を足して残しても、stty で変えた分は、終了時に元へ戻ること。"""
    body = """
def check(name, line):
    put((0x1F7, 3), 437)
    subprocess.call([sys.argv[1], "-fc", line], stdout=subprocess.DEVNULL)
    report(name, started)
check("first", "stty -icanon -echo; cmd.exe /c ver")
check("second", "stty -icanon -echo; cmd.exe /c ver; kill -INT $$")
check("third", "stty -echo; exec cmd.exe /c ver")
"""
    run(s, settings_script("after_cmd.py", body), "third (SAME|CHANGED)")
    assert "CHANGED" not in s.text(), s.text()


def test_interactive_zsh_returns_settings(s: Session) -> None:
    """対話の zsh は、中で動かしたプログラムが設定を変えて残しても、終了時に起動した側の設定へ戻すこと。"""
    body = """
subprocess.call([sys.argv[1], "-fi"])
report("returned", started)
"""
    enter(s, settings_script("return_settings.py", body), r"%\s")
    s.mark()
    s.send("chcp.com 932; print set$((1+1))\r")
    expect(s, r"\nset2.*%\s")
    s.send(f"exec {leaver('CONIN$=7', 'CONOUT$=1')}\r")
    expect(s, "returned (SAME|CHANGED).*" + PROMPT)
    assert "CHANGED" not in s.text(), s.text()


def test_editing_after_program_in_widget(s: Session) -> None:
    """nvim のように、ウィジェットのプログラムが端末の設定を変えて終わっても、編集を続けられること。"""
    before = console_modes(s)
    start_widget(s, leaver("CONIN$=7", "CONOUT$=1") + "; zle -M DONE")
    expect(s, "DONE")
    assert settled_modes(s, before) == before, (before, console_modes(s))
    expect_editing_keys(s)


def test_editing_after_background_cmd(s: Session) -> None:
    """背景の cmd.exe が編集中に入力の設定を変えても、元へ戻ること。戻らないと Ctrl-C が起動した側へ届く。"""
    before = console_modes(s)
    mark = AREA / "cmd_ended"
    # &! で切り離すと、終わったことが表示されず、行の描き直しで設定が戻ることもない
    job = f"{{ cmd.exe /c 'ping -n 2 127.0.0.1 >nul'; : >'{mark.as_posix()}' }}"
    run(s, f"{job} &!; print left=$((1+1))", r"\nleft=2")
    until(mark.exists, "cmd.exe が終わらない", 20)
    assert settled_modes(s, before) == before, (before, console_modes(s))


def test_editing_while_background_job_runs(s: Session) -> None:
    """背景のプログラムが端末の設定を変え、ジョブがまだ続いていても、編集中の設定へ戻ること。"""
    before = console_modes(s)
    mark = AREA / "mode_left"
    left = f": >'{mark.as_posix()}'; {PYTHON} -c 'import time; time.sleep(60)'"
    for program in (leaver("CONIN$=7", "CONOUT$=1"), "cmd.exe /c ver >/dev/null"):
        mark.unlink(missing_ok=True)
        run(s, f"{{ {program}; {left}; : }} &; print left=$((1+1))", r"\nleft=2")
        until(mark.exists, "背景のプログラムが終わらない", 20)
        assert settled_modes(s, before) == before, (before, console_modes(s))
        expect_editing_keys(s)
        run(s, "kill %%; wait; print ended=$((1+1))", r"\nended=2")


def test_output_after_mode_is_left(s: Session) -> None:
    """プログラムが出力の設定を変えて終わっても、折り返しと色が次の出力から効くこと。"""
    run(s, "precmd() { print -P '%F{green}~/proj%f' }", "~/proj")
    for mode in ("4", "3", "0"):
        run(s, leaver("CONOUT$=" + mode), "~/proj")
        shown = "\n".join(read_screen(s.pid).lines)
        assert "[32m" not in shown and "[1m" not in shown, (mode, shown)
        run(s, "print -n NOEOL${:-1}", "NOEOL1")
        line = "print ${(l:130::x:):-}END"
        run(s, f"{leaver('CONOUT$=' + mode)}; {line}", "x{120}")
        shown = "".join(read_screen(s.pid).lines)
        assert "NOEOL1" in shown and "x" * 130 + "END" in shown, (mode, shown)


def test_japanese_after_code_page_is_changed(s: Session) -> None:
    """プログラムがコードページを変えて残しても、zsh の表示が化けず、選んだコードページも保たれること。"""
    for change in ("chcp.com 932", "print $(chcp.com 437)"):
        page = change.rstrip(")").split()[-1]
        run(s, change, page)
        run(s, "print -r -- '日本語テスト'${:-1}", r"日本語テスト'.*\n日本語テスト1")
        run(s, "chcp.com", page)
    # 1 文字が 2 回に分けて書かれても、1 文字として出る。文字にならない列は、置き換えて出す
    run(s, r"print -n '\xf0\x9f'; print -n '\x98'; print '\x80'OK", "\n\U0001f600OK")
    run(s, r"print A'\xe6'B'\xff'C", "\nA\ufffdB\ufffdC")
    # 一度に書く量の境目で、文字が割れない
    run(s, "x=${(l:9000::あ:)}; clear; print -rn -- $x; print END", "あEND")
    assert s.text().count("あ") >= 9000 and "\ufffd" not in s.text()


def start_as_new_user(exe: str, home: Path) -> Session:
    env = dict(os.environ, HOME=home.as_posix(), ZDOTDIR=home.as_posix())
    # 案内が、Windows に無い cat や sed に頼らずに設定を書けることも確かめる
    env["PATH"] = str(Path(os.environ["SystemRoot"], "System32"))
    return Session(exe, ["-i"], env=env, cwd=str(home))


def test_new_user_is_guided(s: Session) -> None:
    """設定ファイルが無ければ最初の設定の案内が始まり、選んだ内容が .zshrc に入ること。"""
    exe, home = os.environ["WINZSH_TESTED_EXE"], AREA / "new_user"
    home.mkdir()
    with start_as_new_user(exe, home) as new:
        expect(new, "configuration function for new users.*in parentheses ---", 30)
        new.send("q")
        enter(new, "print READY", r"\nREADY")
        assert os.listdir(home) == [], os.listdir(home)
    with start_as_new_user(exe, home) as new:
        expect(new, "in parentheses ---", 30)
        for key, shown in (
            ("1", r"\(1\)  Configure settings for history.*in parentheses ---"),
            ("1", "History configuration.*in parentheses ---"),
            ("0", "Unsaved changes.*in parentheses ---"),
            ("0", "The function will not be run in future"),
        ):
            new.mark()
            new.send(key)
            expect(new, shown, 30)
        assert "command not found" not in new.text(), new.text()[-600:]
    assert "HISTSIZE=1000\n" in (home / ".zshrc").read_text("utf-8")
    with start_as_new_user(exe, home) as new:
        enter(new, "print READY", r"\nREADY")
        assert "new users" not in new.text(), new.text()[-600:]


def follow_guide(s: Session, steps: tuple[tuple[str, str], ...]) -> None:
    """キーを順に送り、そのたびに期待する表示を待つ。"""
    for key, shown in steps:
        s.mark()
        s.send(key)
        expect(s, shown, 30)
        assert "command not found" not in s.text(), s.text()[-600:]


def test_new_user_can_edit_again(s: Session) -> None:
    """案内での値の編集と、やり直し (-f) と compinstall での保存が、前の設定と利用者の行を保つこと。"""
    exe, home = os.environ["WINZSH_TESTED_EXE"], AREA / "edited_user"
    home.mkdir()
    rc = home / ".zshrc"
    menu = r".*in parentheses ---"
    main_menu = r"\(1\)  Configure settings for history" + menu
    save = (("0", "Unsaved changes" + menu), ("0", "Copied old"))
    again = "autoload -Uz zsh-newuser-install; zsh-newuser-install -f\r"
    with start_as_new_user(exe, home) as new:
        expect(new, "in parentheses ---", 30)
        follow_guide(
            new,
            (
                ("1", main_menu),
                ("1", "History configuration" + menu),
                ("1", "HISTSIZE> 1000"),
                ("\x152000\r", "HISTSIZE=2000" + menu),
                ("0", "Unsaved changes" + menu),
                ("4", "Common shell options" + menu),
                ("1", "Type a key ---"),
                ("s", "setopt autocd" + menu),
                ("0", "Unsaved changes" + menu),
                ("0", "The function will not be run in future"),
            ),
        )
    rc.write_text(f"alias a='b  c'\n\n{rc.read_text('utf-8')}# \\n %d 後\n", "utf-8")
    with start_as_new_user(exe, home) as new:
        enter(new, "print READY", r"\nREADY")
        edit = (
            ("1", r"HISTSIZE=2000 *\(saved\)" + menu),
            ("1", "HISTSIZE> 2000"),
            ("\x153000\r", "HISTSIZE=3000" + menu),
        )
        follow_guide(new, ((again, main_menu), *edit, *save))
        # 2 回目は、前に加えた区間を置き換える
        for _ in range(2):
            follow_guide(
                new,
                (
                    ("autoload -Uz compinstall; compinstall\r", "file> "),
                    ("\r", "Hit newline"),
                    ("\r", "Hit newline"),
                    ("\r", "main menu.*Hit choice ---"),
                    ("0", "Save new settings to"),
                    ("y", "Successfully added.*immediate use"),
                    ("n", r"[%#] "),
                ),
            )
    text = rc.read_text("utf-8")
    assert text.startswith("alias a='b  c'\n\n# Lines configured by"), text
    assert "HISTSIZE=3000\nSAVEHIST=1000\nsetopt autocd\n# End of" in text, text
    assert "# \\n %d 後\n" in text, text
    for mark in ("# Lines configured by", "# End of lines conf", "\ncompinit\n"):
        assert text.count(mark) == 1, text


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("exe", nargs="?", default=str(ROOT / "build" / "bin" / "zsh.exe"))
    ap.add_argument("-k", default="")
    args = ap.parse_args()
    ensure_offscreen()
    sys.stdout.reconfigure(encoding="utf-8")
    prepare_area()
    os.environ["WINZSH_TESTED_EXE"] = str(Path(args.exe).resolve())
    os.environ["PATH"] = (
        str(Path(args.exe).resolve().parent) + os.pathsep + os.environ["PATH"]
    )
    failed = 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        if skipped(__file__, name):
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
