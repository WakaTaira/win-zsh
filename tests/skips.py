"""実行する環境の都合で動かない検査を、理由を付けて外す。

環境変数 WINZSH_TEST_SKIP に一覧 (JSON) のパスを指定したときだけ働く。GitHub Actions は tests/ci_skip.json を使う。
一覧の skips に、次の形で 1 件ずつ書く。below_build は省略でき、その番号より古い Windows でだけ外す。

    {"script": "test_windows", "test": "test_name", "reason": "外す理由", "below_build": 26100}

script は検査のファイル名、test は表示される名前 (公式テストはスイート名、tests/compat は台本名) である。
"""

from __future__ import annotations

import json
import os
import sys
from functools import cache
from pathlib import Path


@cache
def load() -> dict[tuple[str, str], str]:
    """今の環境で外す検査と、その理由を返す。"""
    path = os.environ.get("WINZSH_TEST_SKIP")
    if not path:
        return {}
    entries = json.loads(Path(path).read_text("utf-8"))["skips"]
    build = sys.getwindowsversion().build
    active = [e for e in entries if build < e.get("below_build", build + 1)]
    return {(e["script"], e["test"]): e["reason"] for e in active}


def skipped(script: str, test: str) -> bool:
    """外す検査なら、理由を表示して True を返す。"""
    reason = load().get((Path(script).stem, test))
    if reason:
        print(f"SKIP {test}: {reason}")
    return bool(reason)
