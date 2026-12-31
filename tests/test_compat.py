#!/usr/bin/env python3
"""常駐・FD 操作・引数渡しなどの台本を実行し、Linux の zsh で記録した出力と突き合わせる。

台本は tests/compat/<名前>.zsh、期待する出力は同じ場所の <名前>.out に置く。
未対応の項目は tests/compat/known_failures.json に理由を記し、解消したら IMPROVED と表示する。
そこに載せた台本は、出力の違いを調べない。動いている機能を一緒に載せないよう、台本を小さく分ける。
台本が使う sed や awk は、git と同じ場所にある MSYS2 製のものを使う。

使い方:
    python tests/test_compat.py [zsh.exe のパス] [-k 部分一致] [-j 並列数]
    python tests/test_compat.py --record [-k 部分一致]   # WSL の zsh で期待する出力を記録し直す
"""

from __future__ import annotations

import argparse
import difflib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from offscreen import ensure_offscreen
from peer import identify, terminate_tree
from skips import skipped

ROOT = Path(__file__).resolve().parent.parent
CASES = ROOT / "tests" / "compat"
KNOWN = CASES / "known_failures.json"
TIMEOUT = 40
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def find_msys_bin() -> Path:
    """Git for Windows 付属の usr/bin を返す。"""
    result = subprocess.run(["git", "--exec-path"], capture_output=True, text=True)
    for parent in Path(result.stdout.strip()).parents:
        if (parent / "usr" / "bin" / "sed.exe").exists():
            return parent / "usr" / "bin"
    raise SystemExit("Git for Windows の usr/bin が見つからない")


def isolated_env(exe: Path, home: Path, msys: Path) -> dict[str, str]:
    """利用者の設定に左右されない環境変数を作る。台本の中の zsh も、検査対象のものを使わせる。"""
    env = {k: v for k, v in os.environ.items() if not k.startswith(("LC_", "MSYS"))}
    env.pop("TERM", None)
    env.pop("WINZSH_SHM_NAME", None)
    path = os.pathsep.join(
        [str(exe.parent), str(msys), str(Path(sys.executable).parent), env["PATH"]]
    )
    return env | {
        "PATH": path,
        "HOME": home.as_posix(),
        "LANG": "C.UTF-8",
        "TZ": "Asia/Tokyo",
    }


def decode(raw: bytes) -> str:
    return raw.decode("utf-8", "replace").replace("\r\n", "\n")


def run_case(exe: Path, case: Path, msys: Path) -> tuple[str, bool]:
    """台本を空の作業フォルダで実行する。標準出力と標準エラー出力を合わせたものと、終了コード 0 で終わったかを返す。"""
    work = Path(tempfile.mkdtemp(prefix="winzsh-compat-"))
    out = work.with_suffix(".log")
    try:
        # 孫プロセスが出力を握っていても待ち続けないよう、パイプではなくファイルで受け取る
        with open(out, "wb") as sink:
            proc = subprocess.Popen(
                [str(exe), "-f", case.as_posix()],
                cwd=work,
                env=isolated_env(exe, work, msys),
                stdin=subprocess.DEVNULL,
                stdout=sink,
                stderr=subprocess.STDOUT,
                creationflags=NO_WINDOW,
            )
            try:
                proc.wait(TIMEOUT)
            except subprocess.TimeoutExpired:
                terminate_tree(identify(proc.pid))
                return "TIMEOUT\n", False
        return decode(out.read_bytes()), proc.returncode == 0
    finally:
        shutil.rmtree(work, ignore_errors=True)
        try:
            out.unlink()
        except OSError:
            pass


# 記録に使う隔離環境。/home と /mnt を空のメモリ上のフォルダで覆い、台本が利用者のファイルに触れられないようにする。
# 覆ったフォルダは終了と共に無くなるため、後片付けで消すものは無い
RECORD_SCRIPT = r"""
set -e
for dir in /home /mnt /tmp; do mount -t tmpfs tmpfs "$dir"; done
[ -z "$(ls -A /home)$(ls -A /mnt)" ] || exit 9
mkdir /tmp/work
cd /tmp/work
cat > /tmp/case.zsh
HOME=/tmp/work LANG=C.UTF-8 exec timeout 30 zsh -f /tmp/case.zsh 2>&1 </dev/null
"""


def record_case(case: Path) -> str:
    """WSL の zsh で台本を実行し、出力を返す。隔離環境を作れなければ止まる。"""
    done = subprocess.run(
        [
            "wsl",
            "-e",
            "sh",
            "-lc",
            f"exec unshare -Urm sh -c {shlex.quote(RECORD_SCRIPT)}",
        ],
        input=case.read_bytes().replace(b"\r\n", b"\n"),
        capture_output=True,
        timeout=TIMEOUT,
    )
    if done.returncode in (9, 124) or done.stderr:
        raise SystemExit(
            f"{case.name} を記録できない: {done.stderr.decode('utf-8', 'replace')}"
        )
    return decode(done.stdout)


def report(
    name: str, expected: str, actual: str, completed: bool, known: dict[str, str]
) -> bool:
    """結果を 1 件表示し、新規の失敗であれば True を返す。

    既知の失敗でも、時間切れや異常終了は別の問題なので、新規の失敗とする。
    """
    if actual == expected:
        print(f"{'IMPROVED' if name in known else 'PASS'} {name}")
        return False
    if name in known and completed:
        print(f"KNOWN {name}: {known[name]}")
        return False
    print(f"FAIL {name}")
    lines = difflib.unified_diff(
        expected.splitlines(), actual.splitlines(), "Linux", "win-zsh", lineterm=""
    )
    for line in list(lines)[:40]:
        print("    " + line)
    return True


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument(
        "-k", default="", help="名前にこの文字列を含む台本だけを実行する"
    )
    parser.add_argument("-j", type=int, default=6, help="並列数")
    parser.add_argument("--record", action="store_true", help="WSL で期待値を記録する")
    args = parser.parse_args()
    if not args.record:
        ensure_offscreen()

    cases = [c for c in sorted(CASES.glob("*.zsh")) if args.k in c.stem]
    if not args.record:
        cases = [c for c in cases if not skipped(__file__, c.stem)]
    with ThreadPoolExecutor(args.j) as pool:
        if args.record:
            for case, text in zip(cases, pool.map(record_case, cases)):
                case.with_suffix(".out").write_text(text, "utf-8", newline="\n")
                print(f"記録した: {case.stem}")
            return 0
        exe, msys = Path(args.exe).resolve(), find_msys_bin()
        known = json.loads(KNOWN.read_text("utf-8"))
        outputs = pool.map(lambda c: run_case(exe, c, msys), cases)
        failed = 0
        for case, (actual, completed) in zip(cases, outputs):
            expected = case.with_suffix(".out").read_text("utf-8")
            failed += report(case.stem, expected, actual, completed, known)
    print(f"失敗 {failed} 件 / 全 {len(cases)} 件")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
