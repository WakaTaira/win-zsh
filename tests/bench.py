#!/usr/bin/env python3
"""普段使いで体感に効く操作の所要時間を測り、中央値と散らばりを表示する。

複数の zsh.exe を渡すと交互に実行して比べる。負荷の波が片方だけに乗ることを避けるためである。
散らばりは四分位範囲で、値はすべてミリ秒。合否は判定しない。

使い方:
    python tests/bench.py [zsh.exe のパス ...] [-k 部分一致] [-r 周回数]
"""

from __future__ import annotations

import argparse
import os
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
SYSTEM32 = Path(os.environ["SYSTEMROOT"], "System32").as_posix()
SUFFIXES = (".c", ".h", ".md", ".py", ".ts", ".json", ".zsh", "")

# 名前: (準備, 測る処理)。準備はプロセスごとに 1 回だけ行い、時間に含めない
CASES = {
    "**/* の列挙": ("", "x=(**/*)"),
    "**/*(/) フォルダだけ": ("", "x=(**/*(/))"),
    "**/*(.) ファイルだけ": ("", "x=(**/*(.))"),
    "**/*(.om) 更新順": ("", "x=(**/*(.om))"),
    "**/*(-@) 切れたリンク": ("", "x=(**/*(N-@))"),
    "**/*(*) 実行可能": ("", "x=(**/*(N*))"),
    "[[ -e ]] 1000 回": ("f=(d1/*)", "repeat 25 for i in $f; do [[ -e $i ]]; done"),
    "[[ -f ]] 1000 回": ("f=(d1/*)", "repeat 25 for i in $f; do [[ -f $i ]]; done"),
    "[[ -d ]] 1000 回": ("", "repeat 1000 [[ -d d1 ]]"),
    "[[ -e ]] 無い名前 1000 回": ("", "repeat 1000 [[ -e d1/none ]]"),
    "rehash": ("", "rehash; hash -f"),
    "無いコマンドの探索": ("", "hash -r; whence none-such-command"),
    "compinit (初回)": ("autoload -Uz compinit", "rm -f d; compinit -u -d $PWD/d"),
    "compinit (2 回目以降)": (
        "autoload -Uz compinit; compinit -u -d $PWD/d",
        "compinit -u -d $PWD/d",
    ),
    "$(:) 20 回": ("", "repeat 20 x=$(:)"),
    "外部コマンド 10 回": ("", f"repeat 10 {SYSTEM32}/cmd.exe /d /c rem"),
}
# rm は zsh の組み込みを使い、外部コマンドの起動時間を混ぜない
TIMED = """
zmodload zsh/datetime; zmodload -F zsh/files b:zf_rm; rm() {{ zf_rm "$@"; }}
{setup}
repeat {inner}; do
  t=$EPOCHREALTIME
  {body}
  print -r -- $(( (EPOCHREALTIME - t) * 1000 ))
done
"""


def make_tree(root: Path) -> None:
    """100 フォルダ・合計 4,100 件の木を作る。"""
    for d in range(100):
        parent = root / f"d{d % 10}" if d >= 10 else root
        folder = parent / f"d{d}"
        folder.mkdir()
        for i in range(40):
            name = f"file{i}{SUFFIXES[i % len(SUFFIXES)]}"
            (folder / name).write_text("text\n", "utf-8")


def run(exe: Path, args: list[str], cwd: Path) -> str:
    env = os.environ | {"HOME": cwd.as_posix()}
    env.pop("WINZSH_SHM_NAME", None)
    done = subprocess.run(
        [str(exe), *args],
        cwd=cwd,
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=60,
        creationflags=NO_WINDOW,
    )
    if done.returncode or done.stderr:
        raise SystemExit(f"{exe}: 失敗 ({done.returncode}) {done.stderr}")
    return done.stdout


# 起動から終了までを外側から測る項目
STARTUPS = {
    "起動 (zsh -fc :)": ":",
    "起動して $(:) を 1 回": "x=$(:); :",
    "起動して外部コマンドを 1 回": f"{SYSTEM32}/cmd.exe /d /c rem; :",
}


def measure_startup(exe: Path, name: str, cwd: Path) -> list[float]:
    """起動してから終わるまでの時間を、1 周につき 3 回測る。"""
    times = []
    for _ in range(3):
        start = time.perf_counter()
        run(exe, ["-fc", STARTUPS[name]], cwd)
        times.append((time.perf_counter() - start) * 1000)
    return times


def measure_case(exe: Path, name: str, cwd: Path) -> list[float]:
    setup, body = CASES[name]
    script = TIMED.format(setup=setup, body=body, inner=3)
    return [float(line) for line in run(exe, ["-fc", script], cwd).split()]


def describe(times: list[float]) -> str:
    low, mid, high = statistics.quantiles(times, n=4)
    return f"{mid:8.1f} (±{(high - low) / 2:.1f})"


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="*", default=[str(ROOT / "build/bin/zsh.exe")])
    parser.add_argument("-k", default="", help="名前にこの文字列を含む項目だけを測る")
    parser.add_argument("-r", type=int, default=5, help="周回数")
    args = parser.parse_args()

    exes = [Path(e).resolve() for e in args.exe]
    names = [n for n in [*STARTUPS, *CASES] if args.k in n]
    with tempfile.TemporaryDirectory(prefix="winzsh-bench-") as work:
        cwd = Path(work).resolve()
        make_tree(cwd)
        for name in names:
            times: dict[Path, list[float]] = {exe: [] for exe in exes}
            for lap in range(args.r + 1):
                for exe in exes:
                    measure = measure_case if name in CASES else measure_startup
                    got = measure(exe, name, cwd)
                    # 最初の周はファイルのキャッシュが温まっていないため捨てる
                    if lap:
                        times[exe] += got
            row = "  ".join(describe(times[exe]) for exe in exes)
            print(f"{row}  {name}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
