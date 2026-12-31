#!/usr/bin/env python3
"""ソケットを使うモジュール (zsh/net/tcp、zsh/zftp) を、外部のプログラムとの間で検査する。

zsh 同士の振る舞いは tests/compat/net_*.zsh が Linux と突き合わせる。待ち受けは 127.0.0.1 と ::1 に限る。

使い方:
    python tests/test_network.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import socket
import subprocess
import sys
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from peer import work_dir

from ftp_server import FtpServer
from skips import skipped

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
PRELUDE = "zmodload zsh/net/tcp zsh/system zsh/zselect; "
HTTP_SERVER = r"""
ztcp -l $PORT || exit 1; l=$REPLY; print ready
while ztcp -a $l; do
  fd=$REPLY
  ( read -ru $fd method target rest
    while read -ru $fd h && [[ $h != $'\r' ]] do :; done
    body="$method $target"
    print -nru $fd "HTTP/1.0 200 OK"$'\r\n'"Content-Length: ${#body}"$'\r\n\r\n'"$body" ) &
  ztcp -c $fd
done
"""
EXTERNAL = r"""
zmodload zsh/net/tcp; ztcp 127.0.0.1 $PORT; fd=$REPLY
$PY -c 'import sys; print("py:" + sys.stdin.readline().strip())' <&$fd >&$fd
cmd.exe /d /c "echo from cmd" >&$fd
( $PY -c 'import socket, msvcrt
s = socket.socket(fileno=msvcrt.get_osfhandle(0))
s.sendall(b"winsock:" + s.recv(99)); s.close()' <&$fd )
$ZSH_ARGZERO -fc 'read x; print "nested:$x"; [[ -S /dev/stdin ]]; print $?' <&$fd >&$fd
"""


def environment(**extra: str) -> dict[str, str]:
    base = {"WINZSH_LISTEN_ADDRESS": "127.0.0.1", "PY": Path(sys.executable).as_posix()}
    return os.environ | base | extra


def start(exe: Path, script: str, **env: str) -> subprocess.Popen:
    return subprocess.Popen(
        [str(exe), "-fc", script],
        env=environment(**env),
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        creationflags=NO_WINDOW,
    )


def run(exe: Path, script: str, timeout: float = 30, **env: str) -> str:
    proc = start(exe, script, **env)
    try:
        return proc.communicate(timeout=timeout)[0]
    finally:
        proc.kill()


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def free_port() -> int:
    with socket.create_server(("127.0.0.1", 0)) as probe:
        return probe.getsockname()[1]


def test_http_server_in_zsh(exe: Path) -> None:
    """接続ごとに fork する zsh だけの HTTP サーバーが、同時の要求すべてに答えること。"""
    port = free_port()
    server = start(exe, PRELUDE + HTTP_SERVER, PORT=str(port))
    try:
        check(server.stdout.readline(), "ready\n")

        def get(i: int) -> str:
            url = f"http://127.0.0.1:{port}/{i}"
            return urllib.request.urlopen(url, timeout=10).read().decode()

        with ThreadPoolExecutor(20) as pool:
            check(list(pool.map(get, range(200))), [f"GET /{i}" for i in range(200)])
    finally:
        server.kill()


def test_external_programs(exe: Path) -> None:
    """ソケットを、ネイティブ製のプログラムの標準入出力としてそのまま渡せること。"""
    with socket.create_server(("127.0.0.1", 0)) as listener:
        proc = start(exe, EXTERNAL, PORT=str(listener.getsockname()[1]))
        conn, _ = listener.accept()
        with conn, conn.makefile("rb") as lines:
            replies = []
            for text in ("one", "two", "three"):
                conn.sendall(text.encode() + b"\n")
                count = 2 if text != "two" else 1
                replies += [lines.readline().decode().strip() for _ in range(count)]
            check(lines.read(), b"")
        check(proc.communicate(timeout=10)[0], "")
    check(replies, ["py:one", "from cmd", "winsock:two", "nested:three", "0"])


def test_refused_connection_is_immediate(exe: Path) -> None:
    """同じ機械で待ち受けが無いとき、Windows 既定の約 2 秒の再試行をせずに失敗すること。"""
    began = time.monotonic()
    out = run(exe, PRELUDE + "ztcp 127.0.0.1 $PORT; print $?", PORT=str(free_port()))
    check(out.split(": ")[-1], "connection refused\n1\n")
    if time.monotonic() - began > 1.5:
        raise AssertionError(f"{time.monotonic() - began:.1f} 秒かかった")


def test_listen_address(exe: Path) -> None:
    """WINZSH_LISTEN_ADDRESS の誤りを、黙って別のアドレスに読み替えないこと。"""
    port = str(free_port())
    for bad in ("localhost", "192.0.2.1"):
        out = run(
            exe,
            "zmodload zsh/net/tcp; ztcp -l $PORT; print $?",
            PORT=port,
            WINZSH_LISTEN_ADDRESS=bad,
        )
        check(out.split(": ")[-1], "cannot assign requested address\n1\n")


def zftp(
    exe: Path, server: FtpServer, work: str, script: str, host: str = "127.0.0.1"
) -> str:
    head = "zmodload zsh/zftp; cd $WORK; zftp open $HOST:$PORT user pass || exit; "
    return run(exe, head + script, HOST=host, PORT=str(server.port), WORK=work)


def test_zftp_transfer(exe: Path) -> None:
    """IPv4 / IPv6、受動 / 能動の接続で、一覧・取得・送信が壊れずに行えること。"""
    content = bytes(range(256)) * 2000
    script = (
        'print $ZFTP_HOST $ZFTP_USER $ZFTP_PWD; zftp binary; zftp ls | tr -d "\\r"; '
        "zftp get big.bin > got.bin; zftp put up.bin < got.bin; print $? $ZFTP_CODE; "
        "( zftp get big.bin | cksum ); zftp close; print $?"
    )
    for host, prefs, used in (
        ("127.0.0.1", "PS", "PASV"),
        ("127.0.0.1", "S", "PORT"),
        ("[::1]", "PS", "EPSV"),
    ):
        with (
            work_dir() as root,
            work_dir() as work,
        ):
            Path(root, "big.bin").write_bytes(content)
            with FtpServer(Path(root), host.strip("[]")) as server:
                out = zftp(exe, server, work, f"ZFTP_PREFS={prefs}; {script}", host)
            check(Path(work, "got.bin").read_bytes() == content, True)
            check(Path(root, "up.bin").read_bytes() == content, True)
            check(used in server.log, True)
            lines = out.splitlines()
            check(lines[:3], [f"{host.strip('[]')} user /", "big.bin", "0 226"])
            check(lines[3].split()[1:], [str(len(content))])
            check(lines[4:], ["0"])


def test_zftp_timeout(exe: Path) -> None:
    """応答しないサーバーを、ZFTP_TMOUT の秒数で諦めること。"""
    with work_dir() as root, FtpServer(Path(root)) as server:
        began = time.monotonic()
        out = zftp(exe, server, root, "ZFTP_TMOUT=1; zftp quote NOOP; print $?")
        check(out, "zsh:zftp:1: timeout getting response\n1\n")
        check(time.monotonic() - began < 4, True)


def test_signals_do_not_break_sockets(exe: Path) -> None:
    """trap を設定したシグナルを受け続けても、接続と、待たない確認が「interrupt」で失敗しないこと。"""
    loop = """
zmodload zsh/net/socket; cd $WORK; hits=0; TRAPUSR1() { (( ++hits )) }
zsocket -l ./s.sock; l=$REPLY; ztcp -l $PORT; t=$REPLY
( trap - USR1; repeat 100 { zselect -t 2; kill -USR1 $$ } 2>/dev/null ) &
until (( hits >= 60 )); do
  zsocket ./s.sock; fd=$REPLY; zsocket -a $l; exec {fd}>&- {REPLY}>&-
  repeat 20 { ztcp -t -a $t; zsocket -t -a $l }
done
print reached
"""
    with work_dir() as work:
        env = {"WORK": Path(work).as_posix(), "PORT": str(free_port())}
        for _ in range(2):
            check(run(exe, PRELUDE + loop, 60, **env), "reached\n")
            Path(work, "s.sock").unlink()


def test_connect_from_trap(exe: Path) -> None:
    """接続を待つ間に動いた trap が別の接続をしても、どちらも成功すること。"""
    script = """
zmodload zsh/net/socket; cd $WORK; hits=0
meet() {
  local REPLY fd; zsocket ./s.sock || print failed; fd=$REPLY
  zsocket -a $l; exec {fd}>&- {REPLY}>&-
}
TRAPUSR1() { meet; (( ++hits )) }
zsocket -l ./s.sock; l=$REPLY
( trap - USR1; repeat 100 { zselect -t 2; kill -USR1 $$ } 2>/dev/null ) &
until (( hits >= 60 )); do meet; done
print reached
"""
    with work_dir() as work:
        check(run(exe, PRELUDE + script, 60, WORK=Path(work).as_posix()), "reached\n")


def test_unix_socket_names(exe: Path) -> None:
    """日本語を含むパスで、待ち受けと接続ができ、エラーにも同じ名前が出ること。"""
    script = """
zmodload zsh/net/socket; cd $WORK; mkdir 日本
for name in ./ユ日本.sock ./日本/x.sock 日本/ー.sock; do
  zsocket -v -l $name; l=$REPLY; [[ -S $name ]]; print $?
  zsocket $name; fd=$REPLY; zsocket -a $l; print -u $fd hi; read -u $REPLY x; print $x
  exec {fd}>&- {REPLY}>&- {l}>&-
done
zsocket -l ./無い日本/x.sock; zsocket ./無い日本.sock
zsocket -l ./${(l:120::日:)}
"""
    with work_dir() as work:
        out = run(exe, PRELUDE + script, WORK=Path(work).as_posix())
    lines = [line.split(" listener is on fd")[0] for line in out.splitlines()]
    names = ("./ユ日本.sock", "./日本/x.sock", "日本/ー.sock")
    check(lines[:9], [text for name in names for text in (name, "0", "hi")])
    assert "could not bind to ./無い日本/x.sock: " in lines[9], lines[9]
    assert "connection failed: no such file or directory" in lines[10], lines[10]
    assert "socket path too long: 362 > 107" in lines[11], lines[11]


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
        if skipped(__file__, name):
            continue
        try:
            test(exe)
            print(f"PASS {name}")
        except (AssertionError, IndexError, OSError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {name}: {err}")
    print(f"失敗 {failed} 件")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
