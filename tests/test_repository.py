#!/usr/bin/env python3
"""文書の番号や本数と、スクリプトの書き方が、実際のファイルと食い違っていないことを確かめる。

使い方:
    python tests/test_repository.py [-k 部分一致]
"""

from __future__ import annotations

import argparse
import ast
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def read(name: str) -> str:
    return (ROOT / name).read_text("utf-8")


def test_design_sections() -> None:
    """DESIGN.md の節の番号が、章ごとに 1 から順に並んでいること。"""
    chapter, last = 0, 0
    for major, minor in re.findall(r"^### (\d+)\.(\d+) ", read("DESIGN.md"), re.M):
        last = last + 1 if int(major) == chapter else 1
        chapter = int(major)
        check(f"{major}.{minor}", f"{chapter}.{last}")


def test_patch_count() -> None:
    """文書に書いたパッチの本数が、patches/ と一致すること。"""
    count = str(len(list((ROOT / "patches").glob("*.patch"))))
    check(re.findall(r"主題別 (\d+) 本", read("DESIGN.md")), [count])
    check(re.findall(r"パッチ (\d+) 本の合計", read("UPSTREAM.md")), [count])


def test_readme_versions() -> None:
    """2 つの README に書いた本家の版・必要なツールの版・配布物の名前が、一致すること。"""
    pattern = r"zsh`?\S* ?\S*?(5\.9\.\d+)|CMake (\d[\d.]+)|Python (\d[\d.]+)|(win-zsh-\S+\.zip)"
    found = [
        {"".join(m).rstrip(".") for m in re.findall(pattern, read(name))}
        for name in ("README.md", "README.en.md")
    ]
    check(sorted(found[1] - found[0]), [])


def new_fstring_syntax(source: str) -> list[int]:
    """Python 3.12 で初めて許された、式の中にバックスラッシュのある f-string の行番号を返す。"""
    parts = [
        n for n in ast.walk(ast.parse(source)) if isinstance(n, ast.FormattedValue)
    ]
    return [
        n.lineno
        for n in parts
        if "\\" in (ast.get_source_segment(source, n.value) or "")
    ]


def test_python_version() -> None:
    """README.md に書いた最も古い Python で、すべてのスクリプトを読み込めること。"""
    minor = int(re.search(r"Python 3\.(\d+) 以降", read("README.md"))[1])
    for folder in ("scripts", "tests", "tools"):
        for path in sorted((ROOT / folder).glob("*.py")):
            source = path.read_text("utf-8")
            ast.parse(source, feature_version=(3, minor))
            lines = new_fstring_syntax(source) if minor < 12 else []
            check((path.name, lines), (path.name, []))


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("-k", default="")
    args, failed = parser.parse_known_args()[0], 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        try:
            test()
            print(f"PASS {name}")
        except (AssertionError, SyntaxError) as err:
            failed += 1
            print(f"FAIL {name}: {err}")
    print(f"失敗 {failed} 件")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
