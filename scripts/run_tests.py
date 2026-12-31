#!/usr/bin/env python3
"""
run_tests.py - 本家 zsh の Test/*.ztst を並列かつタイムアウト付きで実行する

スイートごとに独立した作業ディレクトリ (build/ztst/T_<suite>) を使うため、並列に実行しても
*.tmp が衝突しない。結果は build/ztst/results.json と各 T_<suite>/log.txt に残る。

使い方:
    python scripts/run_tests.py                 # 全スイート
    python scripts/run_tests.py A04 D03         # 前方一致で選択
    python scripts/run_tests.py --stop-first    # スイート内の最初の失敗で中断する (本家の既定動作)
    python scripts/run_tests.py --check tests/expected_failures.json   # 既知の失敗と比較する
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# ztst.zsh が、検査の節を最後まで終えたときにだけ出す行。zsh が落ちたときや %prep の失敗では出ない
FINISHED = re.compile(
    r"^(ZTST_test: \d+ test\(s\) failed|.*: all tests successful\.)$", re.M
)
sys.path.insert(0, str(ROOT / "tests"))
from offscreen import ensure_offscreen  # noqa: E402
from peer import identify, terminate_tree  # noqa: E402
from skips import skipped  # noqa: E402
from test_compat import find_msys_bin  # noqa: E402


def prepare_area(build: Path) -> tuple[Path, Path]:
    """ztst.zsh が期待する <testdir>/../Src/zsh と ../config.h の配置を再現する。"""
    area = build / "ztst"
    (area / "Src").mkdir(parents=True, exist_ok=True)
    shutil.copy2(build / "bin" / "zsh.exe", area / "Src" / "zsh.exe")
    shutil.copy2(ROOT / "win32" / "include" / "config.h", area / "config.h")
    shutil.copy2(build / "generated" / "config.modules", area / "config.modules")
    # 付属関数の変更を取りこぼさないよう、毎回入れ替える
    shutil.rmtree(area / "share", ignore_errors=True)
    shutil.copytree(build / "share", area / "share")
    return area, area / "Src" / "zsh.exe"


def posix_mount(path: Path) -> str:
    """C:/x を /c/x へ変換する。ztst.zsh の絶対パス判定 ([[ $x = /* ]]) を無改変で通すため。"""
    text = path.resolve().as_posix()
    return f"/{text[0].lower()}{text[2:]}"


def run_suite(
    suite: str, args, area: Path, exe: Path, test_src: Path, env: dict
) -> dict:
    work = area / f"T_{suite}"
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    log = work / "log.txt"
    # 作業用の接頭辞を分け、PID の再利用で他の実行の残骸と衝突しないようにする
    env = {**env, "TMPPREFIX": (work / "tmp_zsh").as_posix()}
    cmd = [
        str(exe),
        "+Z",
        "-f",
        posix_mount(test_src / "ztst.zsh"),
        posix_mount(test_src / f"{suite}.ztst"),
    ]
    start = time.monotonic()
    timed_out = False
    with open(log, "wb") as out:
        # 専用コンソールを与え、端末の Ctrl-C やコンソールモードの共有を避ける
        proc = subprocess.Popen(
            cmd,
            cwd=work,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=out,
            stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        try:
            rc = proc.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            terminate_tree(identify(proc.pid))
            rc = proc.wait()
    text = log.read_text(encoding="utf-8", errors="replace")
    status = "timeout" if timed_out else {0: "pass", 2: "skip"}.get(rc, "fail")
    return {
        "suite": suite,
        "status": status,
        "rc": rc,
        "seconds": round(time.monotonic() - start, 1),
        "passed_cases": text.count("Test successful."),
        "last_test": (re.findall(r"^Running test: (.*)$", text, re.M) or [""])[-1],
        "failed_cases": re.findall(r"^Was testing: (.*)$", text, re.M),
        # --stop-first では途中で止めるため、判定しない
        "finished": args.stop_first or bool(FINISHED.search(text)),
    }


def is_regression(result: dict, known: dict | None) -> bool:
    """既知の失敗では説明できない結果かを返す。known は、そのスイートの既知の失敗 (無ければ None)。"""
    if result["status"] == "pass":
        return not result["finished"]
    if not known or set(result["failed_cases"]) - set(known["cases"]):
        return True
    if result["status"] == "timeout":
        return known["status"] != "timeout"
    return not result["finished"]


def describe_regression(result: dict, known: dict | None) -> object:
    """回帰した検査の名前を返す。名前が分からないときは、最後に始めた検査を示す。"""
    known_cases = known["cases"] if known else {}
    new_cases = [c for c in result["failed_cases"] if c not in known_cases]
    if new_cases or result["finished"]:
        return new_cases or result["last_test"]
    return f"途中で終わった (最後の検査: {result['last_test'] or 'なし'})"


def print_improvements(result: dict, known: dict) -> None:
    """既知の失敗のうち、成功するようになったものを知らせる。途中で終わったスイートでは分からない。"""
    if result["status"] == "pass":
        print(f"IMPROVED  {result['suite']}: 既知の失敗が解消している")
    elif result["status"] == "fail" and result["finished"]:
        fixed = [c for c in known["cases"] if c not in result["failed_cases"]]
        if fixed:
            print(f"IMPROVED  {result['suite']}: 失敗しなくなった {fixed}")


def compare_expected(results: list[dict], path: Path) -> int:
    """既知の失敗と突き合わせ、新しく壊れたものだけを失敗とみなす。"""
    expected = json.loads(path.read_text(encoding="utf-8"))
    bad = 0
    for r in results:
        name, known = r["suite"], expected["suites"].get(r["suite"])
        if r["status"] == "skip":
            if name not in expected["skips"]:
                bad += 1
                print(f"REGRESSED {name} (skip): 飛ばしてよい検査の一覧に無い")
        elif is_regression(r, known):
            bad += 1
            print(f"REGRESSED {name} ({r['status']}): {describe_regression(r, known)}")
        elif known:
            print_improvements(r, known)
    print(f"新規の失敗: {bad}")
    return 1 if bad else 0


def without_spaces(folder: str) -> str:
    """空白を含むフォルダを短い名前に変える。一部のテストは、PATH で見つけた sh を #! 行に書くためである。"""
    if " " not in folder:
        return folder
    short = ctypes.create_unicode_buffer(1024)
    found = ctypes.windll.kernel32.GetShortPathNameW(folder, short, len(short))
    return short.value if found else folder


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("suites", nargs="*", help="スイート名の前方一致 (省略時は全部)")
    ap.add_argument(
        "--build", type=Path, default=ROOT / "build", help="ビルドディレクトリ"
    )
    ap.add_argument(
        "--zsh-root",
        type=Path,
        default=ROOT / "upstream" / "zsh",
        help="本家ソースの場所",
    )
    ap.add_argument("--timeout", type=int, default=180)
    ap.add_argument("-j", "--jobs", type=int, default=8)
    ap.add_argument(
        "--stop-first",
        action="store_true",
        help="スイート内の最初の失敗で中断する (本家の既定動作)",
    )
    ap.add_argument(
        "--tail", type=int, default=0, help="失敗時にログ末尾を表示する行数"
    )
    ap.add_argument(
        "--check", type=Path, help="既知の失敗一覧 (JSON) と比較して終了コードを決める"
    )
    args = ap.parse_args()
    ensure_offscreen()

    build = args.build.resolve()
    test_src = args.zsh_root.resolve() / "Test"
    area, exe = prepare_area(build)

    env = dict(os.environ)
    coreutils = Path.home() / "scoop/apps/uutils-coreutils/current"
    env["PATH"] = os.pathsep.join(
        [
            str(build / "bin"),
            str(build / "bin" / "ztst_helpers"),
            str(coreutils),
            # C02cond の準備は chgrp を使う。呼び出し元の PATH に無くても、すべての検査を動かす
            *map(
                without_spaces,
                [*env["PATH"].split(os.pathsep), str(find_msys_bin())],
            ),
        ]
    )
    env["ZTST_exe"] = "../Src/zsh"
    if not args.stop_first:
        env["ZTST_continue"] = "1"
    env["ZTST_verbose"] = "1"
    env["LANG"] = "en_US.UTF-8"
    for key in ("WINZSH_SHM_NAME", "ZDOTDIR"):
        env.pop(key, None)

    names = sorted(p.stem for p in test_src.glob("*.ztst"))
    if args.suites:
        names = [n for n in names if any(n.startswith(s) for s in args.suites)]
    names = [n for n in names if not skipped(__file__, n)]

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [
            pool.submit(run_suite, n, args, area, exe, test_src, env) for n in names
        ]
        results = []
        for fut in futures:
            r = fut.result()
            results.append(r)
            print(
                f"[{r['status'].upper():7} {r['seconds']:6.1f}s ok={r['passed_cases']:3}] {r['suite']}"
            )
            if r["status"] == "timeout":
                print(f"          停止位置: {r['last_test']}")
            for c in r["failed_cases"]:
                print(f"          失敗: {c}")
            if args.tail and r["status"] not in ("pass", "skip"):
                lines = (
                    (area / f"T_{r['suite']}" / "log.txt")
                    .read_text("utf-8", "replace")
                    .splitlines()
                )
                print("\n".join("          | " + ln for ln in lines[-args.tail :]))
            sys.stdout.flush()

    (area / "results.json").write_text(
        json.dumps(results, ensure_ascii=False, indent=1), encoding="utf-8"
    )
    tally = {
        s: sum(r["status"] == s for r in results)
        for s in ("pass", "fail", "timeout", "skip")
    }
    print(
        f"=== スイート: {tally}  成功ケース計: {sum(r['passed_cases'] for r in results)}"
        f"  失敗ケース計: {sum(len(r['failed_cases']) for r in results)} ==="
    )
    if args.check:
        return compare_expected(results, args.check)
    return 1 if tally["fail"] or tally["timeout"] else 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
