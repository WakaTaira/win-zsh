#!/usr/bin/env python3
"""poll() と select() による待機 (shim_fd.c) と、zpty の擬似端末 (shim_pty.c) のうち、Linux との差が出やすい所を検査する。

使い方:
    python tests/windows_poll.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import statistics
import subprocess
import sys
from pathlib import Path

from peer import work_dir
from windows_mkfifo import check, output, start

ROOT = Path(__file__).resolve().parent.parent


def run(exe: Path, script: str) -> list[str]:
    with work_dir() as work:
        return output(start(exe, work, script), 60)


def test_answers_arrive_quickly(exe: Path) -> None:
    """FD を待つ処理が、相手の返事に続いてすぐ戻ること。OS の通常の待機に頼ると、毎回 15.6 ミリ秒かかる。"""
    script = """
zmodload zsh/datetime zsh/zselect
coproc { while read -r l; do print -r -- $l; done }; exec {fd}<&p
timed() { local s=$EPOCHREALTIME; eval $1; print $(( (EPOCHREALTIME - s) * 1000 )) }
repeat 60 timed 'print -p x; read -t 5 -u $fd l'
repeat 60 timed 'print -p x; zselect -r $fd; read -u $fd l'
kill $!
"""
    times = [float(line) for line in run(exe, script)]
    check(len(times), 120)
    for part in (times[:60], times[60:]):
        assert statistics.median(part) < 10, f"中央値 {statistics.median(part)} ミリ秒"


def test_short_timeouts(exe: Path) -> None:
    """短い時間切れが、指定より早くも、大きく遅くもならないこと。混雑の影響を除くため、短い方から 5 番目で判断する。"""
    script = """
zmodload zsh/datetime zsh/zselect
exec 5< <(zselect -t 500)
repeat 20 { s=$EPOCHREALTIME; zselect -t 2 -r 5; print $(( (EPOCHREALTIME - s) * 1000 )) }
kill $! 2>/dev/null
"""
    times = sorted(map(float, run(exe, script)))
    assert times[0] > 19.9 and times[4] < 29, f"{times} ミリ秒"


def test_very_long_timeouts(exe: Path) -> None:
    """約 25 日を超える時間を指定しても、時間切れにならずに入力を待つこと。"""
    script = """
zmodload zsh/zselect
for t in 2147484 2592000 4294968; do { read -t $t x; print $? $x } < <(zselect -t 80; print hi); done
for t in 214748365 429496730; do zselect -t 80 | { zselect -t $t -r 0; print $? $reply }; done
"""
    check(run(exe, script), ["0 hi"] * 3 + ["0 -r 0"] * 2)


def test_many_fds(exe: Path) -> None:
    """256 個を超える FD を待つとき、最後の FD の入力にも気付くこと。"""
    script = """
zmodload zsh/zselect
mkfifo p; exec {first}<>p; fds=($first)
repeat 299 { exec {fd}<&$first; fds+=($fd) }
exec {last}< <(print hi)
zselect -t 500 -r $fds $last; print $? $(( reply[2] == last )) $#reply
"""
    check(run(exe, script), ["0 1 2"])


def test_print_to_read_only_fd(exe: Path) -> None:
    """読み取り用の FD への print が、出力の長さによらず失敗すること。書ける FD への出力は失敗しないこと。"""
    script = """
print x > f; exec 5<f 6<>f 7</dev/null; exec 8<&5
for fd in 5 7 8; do for n in 10 9000; do print -rn -u $fd -- ${(l:n::y:)} 2>/dev/null; print $?; done; done
print -rn -u6 -- ${(l:9000::y:)}; print $? $(( ${#$(<f)} ))
exec 9> >(read -r l; print got $l); print -u9 pipe; exec 9>&-; wait
print data | print -u0 no 2>/dev/null; print $?
"""
    check(run(exe, script), ["1"] * 6 + ["0 9000", "got pipe", "1"])


def test_zpty_large_output(exe: Path) -> None:
    """zpty の大量の出力を、溜まった量によらない速さで、終わりまで欠けずに読めること。"""
    script = """
zmodload zsh/zpty zsh/datetime
for ((i = 1; i <= 20000; i++)); do text+=$i:${(l:44::x:)}$'\\n'; done
zpty p 'print -rn -- $text'
n=0; start=$EPOCHREALTIME
while zpty -r p l; do (( ++n )); [[ $l == $n:x##$'\\r\\n' ]] || print "$n 行目が違う: $l"; done
print $n; (( EPOCHREALTIME - start < 10 )) || print $(( EPOCHREALTIME - start )) 秒
"""
    check(run(exe, "setopt extended_glob\n" + script), ["20000"])


def test_zpty_makes_writer_wait(exe: Path) -> None:
    """読まれない出力を取り込み続けず、中のコマンドを待たせること。待たせた後も、残りをすべて受け取れること。"""
    script = """
zmodload zsh/zpty zsh/zselect
zpty p 'print start; repeat 3000 { print -rn -- ${(l:1000::x:)} }; print; : > finished; print end'
zpty -r p l; zselect -t 100; [[ -e finished ]] && print "待たずに書き終えた"
zpty -r p l; print -r -- $#l; zpty -r p l; print -r -- ${l%$'\\r\\n'}
"""
    # zpty -r が 1 度に返すのは 1MB まで。残りを読み進める
    script = script.replace(
        "zpty -r p l; print -r -- $#l;",
        "n=0; until zpty -r p l; (( n += $#l )); [[ $l == *$'\\n' ]]; do :; done; print $n;",
        1,
    )
    check(run(exe, script), ["3000002", "end"])


def test_zpty_echo_follows_output(exe: Path) -> None:
    """入力のエコーが、それより前に中のコマンドが書いた出力の後に並ぶこと。"""
    script = """
zmodload zsh/zpty zsh/zselect
zpty -e p 'repeat 1000 { print -r -- ${(l:30::x:)} }; : > written; read x; print got=$x'
until [[ -e written ]]; do zselect -t 1; done
zpty -w p key
n=0; while zpty -r p l && [[ $l == x* ]]; do (( ++n )); done
print $n ${l%$'\\r\\n'}; zpty -r p l; print ${l%$'\\r\\n'}
"""
    check(run(exe, script), ["1000 key", "got=key"])


def test_zpty_write_to_busy_command(exe: Path) -> None:
    """読まないコマンドへの zpty -w が、-b ならすぐに戻り、そうでなければ trap を動かせること。"""
    script = """
zmodload zsh/zpty zsh/zselect zsh/system
text=${(l:300000::x:)}
zpty -b p 'zselect -t 6000'; zpty -w p $text; print $?; zpty -d p
zpty p 'stty -icanon -echo; print ready; until [[ -e go ]]; do zselect -t 1; done; while sysread x; do :; done'
zpty -r p l; TRAPUSR1() { print trap; : > go }
( zselect -t 30; kill -USR1 $$ ) & zpty -w p $text; print $?
"""
    check(run(exe, script), ["1", "trap", "0"])


def test_zpty_write_resumes_after_signals(exe: Path) -> None:
    """何も出力しない相手が読み始める前に trap が 2 回動いても、書き込みを続けて終えること。trap の return では止まること。"""
    # シグナルを送るサブシェルは、終わったときの SIGCHLD で書き込みを起こさないよう、最後まで残す
    script = """
zmodload zsh/zpty zsh/zselect zsh/system
text=${(l:200000::x:)}
zpty p 'stty -icanon -echo; print ready; until [[ -e go ]]; do zselect -t 1; done
  while sysread x; do (( n += $#x )); (( n > 200000 )) && print $n; done'
zpty -r p l; TRAPUSR1() { print trap $(( ++hits )) }
( for i in 1 2; do zselect -t 30; kill -USR1 $$; done; zselect -t 50; : > go; zselect -t 2000 ) &
zpty -w p $text; print $?; kill $!; zpty -r p l; print ${l%$'\\r\\n'}
f() { trap 'return 3' USR2; zpty -w q $text; print "続けて動いた" }
zpty q 'stty -icanon -echo; print ready; zselect -t 2000'; zpty -r q l
( zselect -t 30; kill -USR2 $$; zselect -t 2000 ) & f || print stopped; kill $!; zpty -d
"""
    check(run(exe, script), ["trap 1", "trap 2", "0", "200001", "stopped"])


def test_zpty_write_survives_signals(exe: Path) -> None:
    """書き込みの途中でシグナルを処理しても、相手に届く内容とエコーが、欠けも重なりもしないこと。"""
    script = """
zmodload zsh/zpty zsh/zselect zsh/system
for ((i = 1; i <= 4000; i++)); do text+=$i:${(l:70::x:)}$'\\n'; done
print -rn -- $text > want; TRAPUSR1() { (( ++hits )) }
reader='zselect -t 100; while sysread -s 5000 b; do
  print -rn -- "$b"; (( ++n < 40 )) && zselect -t 1; [[ $b == *END* ]] && break
done > got; print; print DONE'
for mode in 'icanon echo' '-icanon -echo'; do
  hits=0 seen=
  zpty p "stty $mode; print ready; $reader"; until zpty -r p l; [[ $l == ready* ]]; do :; done
  ( repeat 60 { zselect -t 2; kill -USR1 $$ } ) & zpty -wn p $text; print $? $(( hits > 5 )); zpty -w p END
  while zpty -r p l && [[ $l != DONE* ]]; do seen+=${l%$'\\r\\n'}$'\\n'; done
  [[ $(<got) == $(<want)$'\\n'END ]] && print same
  [[ $mode == -* || $seen == $text* ]] && print echoed
  zpty -d p; wait
done
"""
    check(run(exe, script), ["0 1", "same", "echoed"] * 2)


# 中のコマンドは端末に触れず、待つだけのものにする。端末を読み書きすれば、切断に自分で気付ける
OWNER = """
zmodload zsh/zpty zsh/system zsh/zselect
hold() {
  zpty a 'trap "print HUP >> log; exit" HUP; print $$ $sysparams[pid] > a.pid; while :; do zselect -t 10; done'
  zpty b 'print $sysparams[pid] > b.pid; zselect -t 3000; print survived >> log'
  until [[ -s a.pid && -s b.pid ]]; do zselect -t 1; done
  eval $1
}
report() {
  local pid=$(<b.pid); repeat 500 { kill -0 $pid 2>/dev/null || [[ ! -s log ]] || break; zselect -t 1 }
  repeat 500 { [[ -s log ]] && ! kill -0 $pid 2>/dev/null && break; zselect -t 1 }
  zselect -t 10; print -r -- $1: $(<log) $(kill -0 $pid 2>/dev/null && print alive)
  : > log; : > a.pid; : > b.pid
}
"""


def test_zpty_hangs_up_with_owner(exe: Path) -> None:
    """マスターを持つ zsh がどのように終わっても、中のコマンドへ HUP が 1 回だけ届くこと。"""
    script = """
for sig in TERM KILL HUP; do
  ( hold ': > ready; while :; do zselect -t 100; done' ) & until [[ -e ready ]]; do zselect -t 1; done
  kill -$sig $!; wait $! 2>/dev/null; zf_rm ready; report $sig
done
( hold 'kill -KILL $sysparams[pid]' ); report self
( hold 'exec $ZSH -fc "zmodload zsh/zselect; zselect -t 300"' ); report exec
hold 'zpty -d a b'; report delete
"""
    script = f"ZSH={exe.as_posix()}; zmodload -F zsh/files b:zf_rm; {OWNER}{script}"
    names = ("TERM", "KILL", "HUP", "self", "exec", "delete")
    check(run(exe, script), [f"{name}: HUP" for name in names])


def test_zpty_hangs_up_with_session(exe: Path) -> None:
    """別の端末から zsh を強制終了したときも、その zpty の中のコマンドへ HUP が届くこと。"""
    for sig in ("TERM", "KILL"):
        with work_dir() as work:
            hold = "hold ': > ready; while :; do zselect -t 100; done'"
            owner = start(exe, work, OWNER + hold)
            wait = "until [[ -e ready ]]; do zselect -t 1; done; "
            done = output(
                start(exe, work, f"{OWNER}{wait}kill -{sig} {owner.pid}; report {sig}")
            )
            output(owner)
            check(done, [f"{sig}: HUP"])


def test_zpty_delete_hangs_up_once(exe: Path) -> None:
    """zpty -d で、中の HUP の trap が 2 回動かないこと。"""
    script = """
zmodload zsh/zpty zsh/zselect zsh/system
for i in {1..30}; do
  zpty p "trap 'print HUP >> log.$i' HUP; print ready; zselect -t 500; zselect -t 20; : > done.$i"
  zpty -r p l '*ready*'; zpty -d p
done
until [[ -e done.30 ]]; do zselect -t 5; done; zselect -t 20
for i in {1..30}; do hups=(${(f)"$(<log.$i)"}); print $#hups; done
"""
    check(run(exe, script), ["1"] * 30)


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
        except (AssertionError, OSError, ValueError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {name}: {err}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
