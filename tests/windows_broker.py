"""Spawn Broker が落ちたときの起動し直しの検査 (test_windows.py から呼ぶ)。

Broker は、シグナルの中継用に作るパイプの名前 (winzsh-kill-<PID>) で見分ける。
"""

from __future__ import annotations

import os
import subprocess
import sys
import time
from pathlib import Path

from peer import (
    NO_WINDOW,
    Peer,
    Process,
    alive,
    descendants,
    identify,
    terminate,
    until,
)

# 検査側と台本が合図をやり取りする関数。外部コマンドには頼らない
SYNC = """
zmodload zsh/zselect zsh/system
cmd=/c/Windows/System32/cmd.exe
await() { until [[ -e $LOG.$1 ]]; do zselect -t 1; done }
"""
# 自分と子の PID を報告して待つプログラム
TREE = (
    "import subprocess,sys,time,os;"
    "p=subprocess.Popen([sys.executable,'-c','import time;time.sleep(60)']);"
    # 同じファイルへ追記する他のプログラムの行と混ざらないよう、1 回で書き込む
    "os.write(1,b'inner %d %d\\n'%(os.getpid(),p.pid));time.sleep(60)"
)


def brokers(root: Process) -> list[Process]:
    """root のセッションの Broker。root と同じ zsh.exe で動く子孫に限る。"""
    pipes = set(os.listdir(r"\\.\pipe"))
    return [
        p
        for p in descendants(root)
        if p.image == root.image and f"winzsh-kill-{p.pid}" in pipes
    ]


def kill_broker(root: Process) -> Process:
    until(lambda: brokers(root), "Broker が居ない")
    victim = brokers(root)[0]
    terminate(victim)
    until(lambda: not alive(victim), "Broker が止まらない")
    return victim


def signal(peer: Peer, name: str) -> None:
    Path(f"{peer.log}.{name}").touch()


def equal(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def check_next_commands(exe: Path) -> None:
    """落ちた後の最初の起動が、どの階層の zsh からでも成功すること。Broker は 1 つだけになること。"""
    bodies = {
        "$cmd /c echo a": "a",
        "( $cmd /c echo b )": "b",
        "x=$($cmd /c echo c); print ${x%$'\\r'}": "c",
        "$cmd /c echo d | { read x; print $x }": "d",
        "$cmd /c exit 5 & wait $!; print st $?": "st 5",
        "{ $cmd /c echo e & $cmd /c echo e & $cmd /c echo e & wait }": "e e e",
        "$ZSH_EXE -fc '( $0 /c echo f ); $0 /c exit 6' $cmd; print st $?": "f st 6",
        "( ( ( $cmd /c echo g ) ) )": "g",
        "print x | { $cmd /c echo h; $cmd /c exit 3 }; print st $?": "h st 3",
    }
    steps = "".join(
        f"await {i}; {{ {body} }} > $LOG.out{i} 2>&1; print done {i}\n"
        for i, body in enumerate(bodies)
    )
    with Peer(exe, SYNC + "$cmd /c exit; print ready\n" + steps + "await end") as peer:
        peer.wait_line("ready")
        for i, (body, want) in enumerate(bodies.items()):
            kill_broker(peer.process)
            signal(peer, str(i))
            peer.wait_line(f"done {i}")
            got = Path(f"{peer.log}.out{i}").read_text("utf-8").split()
            equal((body, " ".join(got), len(brokers(peer.process))), (body, want, 1))
        last = brokers(peer.process)[0]
        signal(peer, "end")
        peer.proc.wait(10)
        until(lambda: not alive(last), "zsh が終わっても Broker が残る")


def check_requests_in_flight(exe: Path) -> None:
    """多数の起動が進行中に何度落ちても、どのコマンドもちょうど 1 回だけ実行されること。"""
    script = """
for w in 1 2 3 4; do
    ( for i in {1..80}; do
        $cmd /c "echo $w-$i" >> $LOG.out$w; (( $? )) && print failed $w-$i $?
      done ) &
done
wait; print end
"""
    with Peer(exe, SYNC + script) as peer:

        def progress() -> int:
            logs = [Path(f"{peer.log}.out{w}") for w in range(1, 5)]
            return sum(p.stat().st_size for p in logs if p.exists())

        killed = 0
        deadline = time.monotonic() + 60
        while "end" not in peer.lines() and time.monotonic() < deadline:
            # 起動し直した直後ばかりを止めると、混んだ PC では 1 つも起動できずに終わる。進んだのを見てから止める
            done = progress()
            for victim in brokers(peer.process):
                killed += terminate(victim)
            while progress() == done and "end" not in peer.lines():
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.005)
            time.sleep(0.007 * (killed % 7))
        lines = peer.lines()
        equal([s for s in lines if s != "end"], [])
        for w in range(1, 5):
            got = Path(f"{peer.log}.out{w}").read_text("utf-8").split()
            equal(got, [f"{w}-{i}" for i in range(1, 81)])
        if killed < 5:
            raise AssertionError(f"Broker を {killed} 回しか止められていない")


def check_running_programs(exe: Path) -> None:
    """既に動いていた外部プログラムは落ちず、終了コードを受け取れ、子孫ごと止められること。"""
    script = """
$PY -c 'import sys,time;time.sleep(1.5);sys.exit(7)' & slow=$!
$PY -c $TREE & tree=$!
$PY -c $TREE & forced=$!
print pids $slow $tree $forced; await go
$cmd /c echo next; kill $tree; wait $tree; print tree $?
wait $slow; print slow $?
wait $forced; print forced $?
"""
    with Peer(exe, SYNC + script, TREE=TREE) as peer:
        slow, tree, forced = map(int, peer.wait_line("pids ").split())

        def inner() -> list[list[str]]:
            return [s.split()[1:] for s in peer.lines() if s.startswith("inner")]

        try:
            until(lambda: len(inner()) == 2, "プログラムが始まらない")
        except AssertionError as err:
            running = [(p.pid, Path(p.image).name) for p in descendants(peer.process)]
            raise AssertionError(f"{err}: {peer.lines()} {running}") from None
        programs = peer.adopt(*(int(p) for pair in inner() for p in pair))
        forced = peer.adopt(slow, tree, forced)[-1]
        kill_broker(peer.process)
        time.sleep(0.2)
        equal([alive(p) for p in programs], [True] * 4)
        signal(peer, "go")
        equal(peer.wait_line("tree "), "143")
        equal(peer.wait_line("slow "), "7")
        until(lambda: sum(map(alive, programs)) == 2, "kill が孫へ届かない", 5)
        # 入れ物だけが強制終了されたときに中身を止める見張りも、引き継がれている
        terminate(forced)
        until(lambda: not any(map(alive, programs)), "入れ物を止めても中身が残る", 5)


def check_sockets(exe: Path) -> None:
    """待ち受け中のソケットは、落ちた後も接続を受け付け、新しいソケットも作れること。"""
    script = """
zmodload zsh/net/socket
zsocket -l $LOG.sock; server=$REPLY; print ready; await go
zsocket $LOG.sock; client=$REPLY
zsocket -a $server; peer=$REPLY
print -u $client hello; read -u $peer line; print got $line
await again
zsocket $LOG.sock && print second $?
"""
    with Peer(exe, SYNC + script) as peer:
        peer.wait_line("ready")
        kill_broker(peer.process)
        signal(peer, "go")
        equal(peer.wait_line("got "), "hello")
        kill_broker(peer.process)
        signal(peer, "again")
        equal(peer.wait_line("second "), "0")


def check_starter_under_exec(exe: Path) -> None:
    """代表のシェルが exec で外部プログラムに置き換わっていても、残るサブシェルが起動を続けられること。"""
    script = "( print ready; await go; $cmd /c echo sub ) & exec $PY -c $TREE"
    with Peer(exe, SYNC + script, TREE=TREE) as peer:
        peer.wait_line("ready")
        peer.adopt(*map(int, peer.wait_line("inner ").split()))
        kill_broker(peer.process)
        signal(peer, "go")
        peer.wait_line("sub")


def check_limited_requester(exe: Path) -> None:
    """メモリを制限された入れ子の zsh が最初に気付いても、その上限が他のコマンドへ及ばないこと。"""
    script = """
( ulimit -HSv 300000; $ZSH_EXE -fc 'print ready
  until [[ -e $LOG.go ]]; do :; done; $0 /c echo limited' $cmd )
$PY -c 'bytearray(600 << 20); print("large")'
"""
    with Peer(exe, SYNC + script) as peer:
        peer.wait_line("ready")
        kill_broker(peer.process)
        signal(peer, "go")
        peer.wait_line("limited")
        peer.wait_line("large")


def check_low_priority_starter(exe: Path) -> None:
    """優先度を下げた zsh が起動し直しても、以後のプログラムの優先度は下がらないこと。"""
    script = """
$cmd /c exit; setopt bgnice
$ZSH_EXE -fc 'print ready; until [[ -e $LOG.go ]]; do :; done; exec $0 /c echo nested' $cmd &
wait; unsetopt bgnice
$PY -c $PRIORITY; ( $PY -c $PRIORITY ); print end
"""
    priority = (
        "import ctypes as c;k=c.windll.kernel32;k.GetCurrentProcess.restype=c.c_void_p;"
        "print('priority',k.GetPriorityClass(c.c_void_p(k.GetCurrentProcess())))"
    )
    with Peer(exe, SYNC + script, PRIORITY=priority) as peer:
        peer.wait_line("ready")
        kill_broker(peer.process)
        signal(peer, "go")
        peer.wait_line("end")
        normal = f"priority {subprocess.NORMAL_PRIORITY_CLASS}"
        got = [s for s in peer.lines() if s.startswith("priority")]
        equal(got, [normal] * 2)


def check_busy_starter(exe: Path) -> None:
    """代表のシェルが長い計算で応じられない間は、サブシェルが待ち続けること。待つ間もシグナルで止められること。"""
    script = """
( print sub $sysparams[pid]; await go; $cmd /c echo done ) &
( print other $sysparams[pid]; await go; $cmd /c echo bad ) & other=$!
( await go; zselect -t 100; kill -TERM $other ) &
$cmd /c exit; print ready; await calc; print busy
for (( start = SECONDS; SECONDS - start < 12; )) { }
wait $other; print st $?; wait
"""
    with Peer(exe, SYNC + script) as peer:
        peer.wait_line("ready")
        peer.wait_line("sub ")
        peer.wait_line("other ")
        kill_broker(peer.process)
        # 代表が計算に入る前にサブシェルが頼むと、すぐに応じられてしまう
        signal(peer, "calc")
        peer.wait_line("busy")
        signal(peer, "go")
        peer.wait_line("done", 25)
        equal(peer.wait_line("st "), "143")
        equal("bad" in peer.lines(), False)


def check_without_starter(exe: Path) -> None:
    """起動し直せる zsh が残っていなければ、待ち続けずに失敗すること。"""
    script = """
( print pid $sysparams[pid]; await go; $cmd /c echo bad; print st $? ) &!
await end
"""
    with Peer(exe, SYNC + script) as peer:
        peer.adopt(int(peer.wait_line("pid ")))
        until(lambda: brokers(peer.process), "Broker が居ない")
        broker = brokers(peer.process)[0]
        signal(peer, "end")
        peer.proc.wait(10)
        survived = alive(broker)
        terminate(broker)
        until(lambda: not alive(broker), "Broker が止まらない")
        signal(peer, "go")
        equal((survived, peer.wait_line("st ", 5) == "0"), (True, False))


def check_headless_lifetime(exe: Path) -> None:
    """--headless では、起動し直した Broker とその子も、本体の強制終了と一緒に終わること。"""
    script = "$cmd /c exit; print ready; await go; $PY -c $TREE & wait"
    with Peer(exe, SYNC + script, TREE=TREE) as holder:
        # holder は台本の置き場所と後片付けのために使い、検査の対象は --headless で起動し直したものにする
        path = Path(holder.log.parent, "peer.zsh")
        log = Path(holder.log.parent, "headless")
        env = os.environ | {"LOG": log.as_posix(), "TREE": TREE}
        env |= {"PY": Path(sys.executable).as_posix()}
        with open(log, "wb") as sink:
            proc = subprocess.Popen(
                [str(exe), "--headless", "-f", path.as_posix()],
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=sink,
                creationflags=NO_WINDOW,
            )
        try:
            holder.log, root = log, identify(proc.pid)
            holder.wait_line("ready")
            kill_broker(root)
            signal(holder, "go")
            programs = holder.adopt(*map(int, holder.wait_line("inner ").split()))
            everyone = descendants(root) + programs
        finally:
            proc.kill()
        until(lambda: not any(map(alive, everyone)), "強制終了しても子孫が残る", 5)


def check_interactive(exe: Path) -> None:
    """対話シェルでも次のコマンドが成功し、起動し直した後も Ctrl-C が効くこと。"""
    from conpty import Session

    env = os.environ | {"CMD": "/c/Windows/System32/cmd.exe"}
    with Session(str(exe), ["-f", "-i"], env=env) as s:
        s.wait(r"[%#]\s", 20)
        s.command("$CMD /c echo first", r"[%#]\s")
        kill_broker(identify(s.pid))
        equal("\nsecond" in s.command("$CMD /c echo second", r"[%#]\s"), True)
        s.mark()
        s.send("$CMD /c ping -n 30 127.0.0.1\r")
        equal(s.wait("Reply|127.0.0.1.*127.0.0.1", 10), True)
        s.send("\x03")
        time.sleep(0.3)
        s.mark()
        s.send("print status=$?\r")
        equal(s.wait("status=130", 10), True)


def check_interactive_stop(exe: Path) -> None:
    """前面のプログラムやサブシェルを動かす間に Broker が落ちても、Ctrl-Z でプロンプトへ戻れること。"""
    from conpty import Session

    env = os.environ | {"PY": Path(sys.executable).as_posix()}
    env |= {"UP": "import time;print('U'+'P',flush=True);time.sleep(60)"}
    for line in ("$PY -c $UP", "( $PY -c $UP; : )", "$ZSH_EXE -fc '$PY -c $UP; :'"):
        env["ZSH_EXE"] = exe.as_posix()
        with Session(str(exe), ["-f", "-i"], env=env) as s:
            s.wait(r"[%#]\s", 20)
            s.mark()
            s.send(line + "\r")
            equal((line, s.wait("UP", 10)), (line, True))
            kill_broker(identify(s.pid))
            s.mark()
            s.send("\x1a")
            equal((line, s.wait(r"suspended[\s\S]*[%#]\s", 10)), (line, True))
            s.mark()
            s.send("print status=$?; kill -9 %1\r")
            equal((line, s.wait("status=148", 10)), (line, True))
            s.wait("killed", 5)


CHECKS = [
    check_next_commands,
    check_requests_in_flight,
    check_running_programs,
    check_sockets,
    check_starter_under_exec,
    check_limited_requester,
    check_low_priority_starter,
    check_busy_starter,
    check_without_starter,
    check_headless_lifetime,
    check_interactive,
    check_interactive_stop,
]
