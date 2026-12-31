#!/usr/bin/env python3
"""docs/recipes.md の例を文書から取り出して動かし、書いてあるとおりに動くことを確かめる。

例の直前に <!-- test: 名前 --> と書き、ここに同じ名前の test_ 関数を置く。どちらかが欠けていれば失敗とする。

使い方:
    python tests/test_recipes.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import os
import re
import shlex
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

from conpty import K32, Session
from offscreen import ensure_offscreen
from peer import until
from skips import skipped
from test_compat import find_msys_bin
from windows_clipboard import make_png, sample_pixel

ROOT = Path(__file__).resolve().parent.parent
DOCUMENT = ROOT / "docs" / "recipes.md"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
BLOCK = re.compile(r"(?:<!-- test: (\w+) -->\n)?```zsh\n(.*?)```", re.S)


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


# 動いている間、環境変数 BEAT のファイルに書き続ける。止め損ねても、しばらくすると終わる
HEARTBEAT = """
import os, time
for _ in range(200):
    with open(os.environ["BEAT"], "a") as file: file.write(".")
    time.sleep(0.05)
"""


class Recipe:
    """取り出した例 1 つと、それを動かす作業フォルダ。"""

    def __init__(self, exe: Path, name: str, code: str, work: str) -> None:
        self.exe, self.name, self.work = exe, name, Path(work)
        self.path(f"{name}.zsh").write_text(code, "utf-8", newline="\n")

    def path(self, name: str) -> Path:
        return self.work / name

    def write(self, name: str, text: str) -> None:
        self.path(name).write_text(text, "utf-8", newline="\n")

    def read(self, name: str) -> str:
        path = self.path(name)
        return path.read_text("utf-8") if path.exists() else ""

    def environment(self, extra: dict[str, str]) -> dict[str, str]:
        base = {k: v for k, v in os.environ.items() if not k.startswith("WINZSH_TRACE")}
        paths = [self.exe.parent, Path(sys.executable).parent, find_msys_bin()]
        path = os.pathsep.join([*map(str, paths), base["PATH"]])
        home = {"HOME": self.work.as_posix(), "WINZSH_LISTEN_ADDRESS": "127.0.0.1"}
        return base | {"PATH": path, "PYTHONUTF8": "1"} | home | extra

    def start(self, *args: str, **env: str) -> subprocess.Popen:
        return subprocess.Popen(
            [str(self.exe), "-f", *args],
            cwd=self.work,
            env=self.environment(env),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            creationflags=NO_WINDOW,
        )

    def run(self, script: str, **env: str) -> str:
        """例を読み込んだ後に script を続けて実行し、出力を返す。"""
        process = self.start("-c", f". ./{self.name}.zsh\n{script}", **env)
        try:
            return process.communicate(timeout=40)[0]
        finally:
            process.kill()

    def command(self, *args: str) -> tuple[int, str]:
        """例を、引数付きのスクリプトとして実行する。"""
        process = self.start(f"{self.name}.zsh", *args)
        # 常駐するプロセスが出力先を握っていないことも、ここで終わることで確かめられる
        out = process.communicate(timeout=20)[0]
        return process.returncode, out


# 外部コマンドを使う常駐の処理。検査が途中で失敗しても残り続けないよう、時間が経てば自分で終わる
DAEMON_CONFIG = """interval=1
work() { (( SECONDS < 90 )) || exit; cmd.exe /d /c "echo external"; log "仕事をした" }
"""


def test_daemon(r: Recipe) -> None:
    stopped = (1, "止まっている\n")
    for word in ("status", "stop", "reload", "rotate"):
        check(r.command(word), stopped)
    check(r.command()[0], 2)
    log = Path(".mydaemon/log").as_posix()
    check(r.command("start"), (0, ""))
    try:
        until(lambda: "仕事をした" in r.read(log), "起動")
        check(r.command("status"), (0, "動いている\n"))
        check(r.command("start"), (1, "既に動いている\n"))
        code, out = r.command("run")
        check((code, out.split(" ")[-1]), (1, "既に動いている\n"))
        r.write(".mydaemon/config", "interval=1\n")
        r.command("reload")
        until(lambda: "interval=1\n" in r.read(log), "設定の再読み込み")
        until(lambda: r.read(log).count("仕事をした") > 3, "新しい間隔での動作")
        check(r.command("rotate"), (0, ""))
        until(lambda: "ログを開き直した" in r.read(log), "ログの切り替え")
        until(lambda: "仕事をした" in r.read(log), "切り替え後の書き込み")
        assert "起動" not in r.read(log) and "interval=60" in r.read(log + ".1")
    finally:
        r.command("stop")
    until(lambda: "終了した" in r.read(log), "後始末")
    until(lambda: not r.path(".mydaemon/pid").exists(), "PID ファイルの削除")
    check(r.command("status"), stopped)
    check_daemon_ignores_stale_pid(r)
    check_daemon_survives_terminal(r)


def check_daemon_ignores_stale_pid(r: Recipe) -> None:
    """残った PID ファイルの番号を無関係なプログラムが使っていても、そのプログラムを止めないこと。"""
    stranger = subprocess.Popen(
        [sys.executable, "-c", "import time; time.sleep(60)"], creationflags=NO_WINDOW
    )
    try:
        r.write(".mydaemon/pid", f"{stranger.pid}\n")
        for word in ("status", "stop", "reload"):
            check(r.command(word), (1, "止まっている\n"))
        check(stranger.poll(), None)
    finally:
        stranger.kill()


def check_daemon_survives_terminal(r: Recipe) -> None:
    """端末を閉じた後も、外部コマンドの起動を含めて動き続け、別の端末から止められること。"""
    log = Path(".mydaemon/log").as_posix()
    r.write(".mydaemon/config", DAEMON_CONFIG)
    r.write(log, "")
    terminal = Session(str(r.exe), ["-f", "-i"], env=r.environment({}), cwd=str(r.work))
    try:
        terminal.wait(r"[%#]\s", 20)
        terminal.send("zsh -f daemon.zsh start\r")
        until(lambda: "external" in r.read(log), "端末からの起動")
        K32.ClosePseudoConsole(terminal._pc)
        terminal._pc = None
        time.sleep(6)  # OS は、端末と一緒に終わるプロセスを 5 秒以内に終わらせる
        before = r.read(log).count("external")
        until(lambda: r.read(log).count("external") > before + 1, "閉じた後の動作")
        check(r.command("status"), (0, "動いている\n"))
    finally:
        r.command("stop")
        terminal.close()
    until(lambda: "終了した" in r.read(log), "閉じた後の後始末")


def test_supervise(r: Recipe) -> None:
    script = "zselect() { print sleep $(( $2 / 100 )) }; n=0; f() { (( ++n == 4 )) || return $n }; supervise f; print $? $n"
    want = "".join(
        f"終了コード {n}。{d} 秒後に起動し直す\nsleep {d}\n"
        for n, d in ((1, 1), (2, 2), (3, 4))
    )
    check(r.run(script), want + "0 4\n")


def test_timestamp(r: Recipe) -> None:
    r.run("print one; cmd.exe /d /c 'echo two'; print -u2 three; print -n last")
    until(lambda: r.read("app.log").count("\n") == 4, "4 行の記録")
    words = re.findall(r"^\d\d:\d\d:\d\d (\w+)$", r.read("app.log"), re.M)
    check(words, ["one", "two", "three", "last"])


def test_parallel_zargs(r: Recipe) -> None:
    for n in range(10):
        r.write(f"{n}.txt", "x" * n)
    check(r.run(""), "")
    for n in range(10):
        check(r.read(f"{n}.txt.size").split(), [f"{n}.txt:", str(n)])


def test_parallel_status(r: Recipe) -> None:
    for name, text in (("a", "OK"), ("b", "NG"), ("c", "OK"), ("d", "NG")):
        r.write(f"{name}.txt", text)
    lines = sorted(r.run("").splitlines())
    check(lines, ["失敗 (1): b.txt", "失敗 (1): d.txt"])


def test_coproc(r: Recipe) -> None:
    check(r.run("ask 日本語; print -r -- $REPLY"), "HELLO\nWORLD\n日本語\n")
    # 相手が終わった後の問い合わせは、前の答えを返さずに失敗する
    ended = "trap '' PIPE; kill $!; wait $! 2>/dev/null; ask x || print failed"
    check(r.run(ended).splitlines()[-1], "failed")


def test_coproc_queue(r: Recipe) -> None:
    check(r.run(""), "1: 1\n2: 4\n3: 9\n")


def free_port() -> str:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return str(probe.getsockname()[1])


def test_http_server(r: Recipe) -> None:
    port = free_port()
    # 何も指定しなければ、同じ機械からの接続だけを受け付ける
    server = r.start("http_server.zsh", port, WINZSH_LISTEN_ADDRESS="")
    try:

        def fetch(path: str) -> str:
            url = f"http://127.0.0.1:{port}{path}"
            with urllib.request.urlopen(url, timeout=10) as answer:
                return answer.read().decode()

        def ready() -> bool:
            try:
                return bool(fetch("/"))
            except ConnectionRefusedError:
                return False
            except OSError as err:
                if isinstance(getattr(err, "reason", None), ConnectionRefusedError):
                    return False
                raise

        until(ready, "待ち受け")
        # 何も送ってこない接続があっても、ほかの接続を待たせない
        with socket.create_connection(("127.0.0.1", int(port))):
            check(fetch("/a"), "GET /a を受け取りました\n")
            check(fetch("/b"), "GET /b を受け取りました\n")
    finally:
        server.kill()


def test_tcp_client(r: Recipe) -> None:
    from http.server import BaseHTTPRequestHandler, HTTPServer
    from threading import Thread

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            self.send_response(200)
            self.end_headers()
            self.wfile.write(f"path={self.path}".encode())

        def log_message(self, *_: object) -> None:
            pass

    with HTTPServer(("127.0.0.1", 0), Handler) as server:
        Thread(target=server.serve_forever, daemon=True).start()
        lines = r.run(f"get 127.0.0.1 {server.server_port} /x").splitlines()
        server.shutdown()
    check((lines[0], lines[-1]), ("HTTP/1.0 200 OK", "path=/x"))


def test_watch_run(r: Recipe) -> None:
    for folder in ("src/sub", "src/build"):
        r.path(folder).mkdir(parents=True)
    process = r.start("-c", "make() { print made >> made.log }; . ./watch_run.zsh")
    try:
        for count, name in enumerate(("a.c", "sub/b.h"), 1):

            def touched() -> bool:
                r.write(f"src/{name}", str(time.monotonic()))
                time.sleep(0.4)
                return r.read("made.log").count("made") >= count

            until(touched, f"{name} の変更での実行")
        time.sleep(0.5)
        before = r.read("made.log")
        r.write("src/build/c.c", "x")
        r.write("src/d.txt", "x")
        time.sleep(0.7)
        check(r.read("made.log"), before)
    finally:
        process.kill()


def test_watch_inbox(r: Recipe) -> None:
    r.path("inbox").mkdir()
    r.write("inbox/old.csv", "1\n")
    process = r.start("watch_inbox.zsh")

    def done(name: str) -> list[str]:
        return [p.read_text() for p in sorted(r.path("done").glob(f"*-{name}"))]

    try:
        until(lambda: done("old.csv"), "監視前からのファイル")
        r.write("inbox/new.csv", "1\n2\n")
        r.write("inbox/other.txt", "x")
        until(lambda: done("new.csv"), "新しいファイル")
        r.write("work.tmp", "1\n")
        r.path("work.tmp").rename(r.path("inbox/moved.csv"))
        until(lambda: done("moved.csv"), "移してきたファイル")
        r.write("inbox/new.csv", "3\n")
        until(lambda: len(done("new.csv")) == 2, "同じ名前のファイル")
        check(done("new.csv"), ["1\n2\n", "3\n"])
        check(sorted(p.name for p in r.path("inbox").iterdir()), ["other.txt"])
    finally:
        process.kill()
    check(
        re.findall(r"処理: (\S+) \(\s*(\d+) 行\)", process.stdout.read()),
        [("old.csv", "1"), ("new.csv", "2"), ("moved.csv", "1"), ("new.csv", "1")],
    )
    check_failed_file_stays(r)


def check_failed_file_stays(r: Recipe) -> None:
    """処理に失敗したファイルが、処理済みの場所へ移らないこと。"""
    r.write("inbox/bad.csv", "1\n")
    script = r.read("watch_inbox.zsh")
    failing = re.sub(r"process_file\(\) \{.*", "process_file() { return 1 }", script)
    r.write("failing.zsh", failing.split("while zfswatch")[0])
    r.start("failing.zsh").communicate(timeout=20)
    check(r.path("inbox/bad.csv").exists(), True)


def test_clipboard_text(r: Recipe) -> None:
    show = 'print -r -- "$(</dev/clipboard)"'
    script = f"""
print -l b a b '' > /dev/clipboard; sort_clipboard; {show}
edit_clipboard sed s/a/x/; {show}
edit_clipboard no-such-command 2>/dev/null; print $?; {show}
print -r -- $PWD/clipboard_text.zsh > /dev/clipboard/files
sort_clipboard 2>/dev/null; print $?; edit_clipboard cat 2>/dev/null; print $?
[[ -n "$(</dev/clipboard/files)" ]] && print kept
"""
    want = ["a", "b", "x", "b", "127", "x", "b", "1", "1", "kept"]
    check(r.run(script).splitlines(), want)
    # Windows 付属の sort が動く PATH でも、内容を失わない
    windows = f"{r.exe.parent};{os.environ['SystemRoot']}\\System32"
    script = f"print -l b a > /dev/clipboard; edit_clipboard sort -u; {show}; sort_clipboard; {show}"
    out = r.run(script, PATH=windows).splitlines()
    check(out[-4:], ["b", "a", "a", "b"])


def test_clipboard_image(r: Recipe) -> None:
    image = make_png(4, 3, sample_pixel)
    r.path("in.png").write_bytes(image)
    r.write("old.png", "old")
    out = r.run(
        "print x > /dev/clipboard; save_shot no.png; save_shot old.png; copy_image none.png 2>/dev/null; "
        "print -r -- $(</dev/clipboard); copy_image in.png; save_shot out.png; save_shot"
    )
    lines = out.splitlines()
    check(lines[:4], ["画像を保存できない"] * 2 + ["x", "out.png"])
    check((r.path("no.png").exists(), r.read("old.png")), (False, "old"))
    check(r.path("out.png").read_bytes(), image)
    check(r.path(lines[4]).read_bytes(), image)


def test_clipboard_files(r: Recipe) -> None:
    for name in ("a.pdf", "日本 語.pdf", "c.txt"):
        r.write(name, "x")
    out = r.run("cat < /dev/clipboard/files")
    check([Path(p).name for p in out.splitlines()], ["a.pdf", "日本 語.pdf"])


def test_clipboard_formats(r: Recipe) -> None:
    image = make_png(2, 2, sample_pixel)
    r.path("in.png").write_bytes(image)
    out = r.run(
        "print text > /dev/clipboard; paste_any; print -r -- $PWD/in.png > /dev/clipboard/files; paste_any;"
        "cat in.png > /dev/clipboard/png; paste_any"
    ).splitlines()
    check(
        (out[0], Path(out[1]).name, out[2]),
        ("text", "in.png", "画像を pasted.png に保存した"),
    )
    check(r.path("pasted.png").read_bytes(), image)


def test_cron_lock(r: Recipe) -> None:
    r.write("job.zsh", "print x >> ran; while [[ ! -f finish ]]; do sleep 0.1; done")
    env = {"TEMP": str(r.work), "TMP": str(r.work)}
    first = r.start("cron_lock.zsh", **env)
    try:
        until(lambda: r.read("ran"), "1 つ目の開始")
        second = r.start("cron_lock.zsh", **env)
        check((second.communicate(timeout=10)[0], second.returncode), ("", 0))
        check(r.read("ran"), "x\n")
        r.write("finish", "")
        check((first.communicate(timeout=10)[0], first.returncode), ("", 0))
    finally:
        first.kill()
    r.start("cron_lock.zsh", **env).communicate(timeout=10)
    check(r.read("ran"), "x\nx\n")
    check_cron_time_limit(r, env)


def check_cron_time_limit(r: Recipe, env: dict[str, str]) -> None:
    """打ち切ったときに、外部プログラムも止まること。別のフォルダから呼んでも job.zsh が見つかること。"""
    r.write("job.zsh", f"python -c {shlex.quote(HEARTBEAT)}; print never")
    code = r.read("cron_lock.zsh")
    assert "timeout -k 10 600 " in code
    r.write("cron_lock.zsh", code.replace("-k 10 600", "-k 1 2"))
    beat = r.path("beat")
    r.path("elsewhere").mkdir()
    script = "cd elsewhere; zsh -f ../cron_lock.zsh; print $?"
    done = r.start("-c", script, BEAT=str(beat), **env)
    check(done.communicate(timeout=20)[0], "124\n")
    before = beat.stat().st_size
    assert before, "job.zsh の外部プログラムが動いていない"
    time.sleep(0.5)
    check(beat.stat().st_size, before)


def test_atomic_write(r: Recipe) -> None:
    script = """
lines() { print -l $1 {1..500} }; fail() { print half; return 3 }
print 0 > f; ( for i in {1..30}; do write_atomically f lines $i; done ) & pid=$!
while kill -0 $pid 2>/dev/null; do n=$(wc -l < f); (( n == 1 || n == 501 )) || print "途中が見えた: $n"; done
wait $pid; write_atomically f fail; print $?; head -n 1 f; print -l *.new.*(N)
"""
    check(r.run(script).split(), ["1", "30"])


def test_windows_terminal(r: Recipe) -> None:
    """今のフォルダが \\ 区切りで届き、終了コードはコマンドを実行した後にだけ付くこと。ほかの端末では何も出さないこと。"""
    script = """
[[ -n $precmd_functions ]] || { print none; exit }
cd C:/Windows/System32; $precmd_functions; $preexec_functions; (exit 3); $precmd_functions; $precmd_functions
"""
    prompt = '\x1b]9;9;"C:\\Windows\\System32"\x1b\\\x1b]133;A\x1b\\'
    ran = "\x1b]133;C\x1b\\\x1b]133;D;3\x1b\\"
    check(r.run(script, WT_SESSION="x", TERM_PROGRAM=""), prompt + ran + prompt * 2)
    check(r.run(script, WT_SESSION="", TERM_PROGRAM=""), "none\n")
    check(r.run(script, WT_SESSION="x", TERM_PROGRAM="vscode"), "none\n")


def test_startup_trace(r: Recipe) -> None:
    # 最初のプロンプトの前に動くものも、2 回目の実行で前回の記録が混ざらないことも確かめる
    r.write(".zshrc", "cmd.exe /d /c rem\nprecmd() { cmd.exe /d /c rem; exit }\n")
    # 利用者の .zshrc を読ませるため、例の中の zsh には -f を付けない
    for _ in range(2):
        out = r.run("")
        check(len(re.findall(r' exec path="[^"]*cmd\.exe" ', out)), 2)


def test_cached_init(r: Recipe) -> None:
    """2 回目は保存した内容を使い、.zshrc かツールが新しくなると作り直すこと。"""
    r.write(".zshrc", "")
    r.write("tool.cmd", "@echo x>>count\n@echo loaded=ok\n")
    script = """
path=($PWD $path); once() { source_cached tool tool.cmd init; print "$loaded $(wc -l < count)" }
once; once; sleep 1.1; : >> .zshrc; touch .zshrc; once; sleep 1.1; touch tool.shim; once; source_cached none no-such-tool; print $?
"""
    check(r.run(script).split(), ["ok", "1", "ok", "1", "ok", "2", "ok", "3", "1"])


def test_p10k_ssh(r: Recipe) -> None:
    show = 'print "[$P9K_SSH]"'
    check(r.run(show, SSH_CLIENT="", SSH_TTY="", SSH_CONNECTION=""), "[0]\n")
    check(r.run(show, SSH_CONNECTION="192.0.2.1 1 192.0.2.2 22"), "[]\n")


def test_p10k_instant_prompt(r: Recipe) -> None:
    """powerlevel10k v1.20.0 と同じ書き方の関数が、期待どおりに書き換わること。"""
    recipe = r.read(f"{r.name}.zsh")
    r.write(
        f"{r.name}.zsh",
        """_p9k_dump_instant_prompt() {
  print -r -- '() { local pwd=${(%):-%/}
  [[ $pwd == /* ]] || return
  if (( 1 )); then
    command stty -icanon 2>/dev/null
  fi
  print ok }'
  : aliased
}
alias :="print changed"
"""
        + recipe,
    )
    script = """
[[ $functions[_p9k_dump_instant_prompt] == *changed* ]] && print alias
text=$(_p9k_dump_instant_prompt); print -r -- $text | grep -c stty
eval $text; cd /; eval $text; [[ C: == (/|[A-Za-z]:/)* ]] || print no
"""
    check(r.run(script).split(), ["0", "ok", "ok", "no"])


def test_p10k_gitstatus(r: Recipe) -> None:
    """付属の設定が変数を消した後に読み込めば、関数の中からでも効くこと。"""
    unset = "() { emulate -L zsh -o extended_glob; unset -m 'POWERLEVEL9K_*' }"
    script = (
        f"{unset}; () {{ . ./{r.name}.zsh }}; print $POWERLEVEL9K_DISABLE_GITSTATUS"
    )
    check(r.run(script), "true\n")


def test_zinit_bin_dir(r: Recipe) -> None:
    """どのドライブでも /c/... の形になり、同じフォルダを指すこと。/ で始まるパスでは何もしないこと。"""
    recipe = f"unset ZINIT; . ./{r.name}.zsh; print -r -- $ZINIT[BIN_DIR]"
    script = f"""ZINIT_HOME=D:/a/b; {recipe}; ZINIT_HOME=/c/a; {recipe}
ZINIT_HOME=$PWD; {recipe} >/dev/null; [[ $ZINIT[BIN_DIR] == /?/* && $ZINIT[BIN_DIR] -ef $PWD ]] && print same"""
    check(r.run(script), "/d/a/b\n\nsame\n")


def test_tools_without_cygpath(r: Recipe) -> None:
    """cygpath が無い PATH で、starship と zoxide の出力と同じ書き方の初期化コードが動くこと。"""
    prompt = f"PROMPT='$(''{sys.executable}'' -c \"print(6 * 7)\")'\n"
    r.write("starship.init", prompt)
    r.write(
        "zoxide.init",
        """__zoxide_pwd() { \\command cygpath -w "$(\\builtin pwd -L)" }
chpwd_functions+=(__zoxide_hook)
__zoxide_hook() { print -r -- "add $(__zoxide_pwd)" }
""",
    )
    tools = 'starship() { print -r -- $(<starship.init) }; zoxide() { print -r -- "$(<zoxide.init)" }'
    script = (
        f"{tools}; . ./{r.name}.zsh; setopt promptsubst; print -rP -- $PROMPT; cd sub"
    )
    r.path("sub").mkdir()
    system = str(Path(os.environ["SystemRoot"], "System32"))
    out = r.start("-c", script, PATH=system).communicate(timeout=40)[0]
    check(out.splitlines(), ["42", f"add {r.path('sub').as_posix()}"])


def test_trace(r: Recipe) -> None:
    r.write("job.zsh", "cmd.exe /d /c 'exit 3'; exit 5")
    out = r.run("")
    assert re.search(r' exec path="[^"]*cmd\.exe" ', out), out
    assert " exit code=3\n" in out and " exit code=5\n" in out, out


def load_recipes() -> dict[str, str]:
    text = DOCUMENT.read_text("utf-8")
    blocks = BLOCK.findall(text)
    check(sum(1 for name, _ in blocks if not name), 0)
    names = [name for name, _ in blocks]
    check(sorted(names), sorted(n[5:] for n in globals() if n.startswith("test_")))
    return dict(blocks)


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    ensure_offscreen()
    exe, failed = Path(args.exe).resolve(), 0
    for name, code in load_recipes().items():
        if args.k not in name or skipped(__file__, name):
            continue
        try:
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
                globals()[f"test_{name}"](Recipe(exe, name, code, work))
            print(f"PASS {name}")
        except (AssertionError, OSError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {name}: {err}")
    print(f"失敗 {failed} 件")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
