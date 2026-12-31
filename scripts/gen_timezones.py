"""shim_time.c が使うタイムゾーンの表 (win32/src/timezone_table.h) を生成する。

IANA の地域名 (別名を含む) と、現在の規則を表す POSIX の TZ 文字列を対応付ける。規則は、tzdata の
各ファイル (TZif 形式) の最終行にある。過去の規則は含めない。

使い方: uv run --with tzdata python scripts/gen_timezones.py
"""

from importlib import resources
from pathlib import Path

import tzdata

OUT = Path(__file__).resolve().parent.parent / "win32" / "src" / "timezone_table.h"


def read_rule(name: str) -> str:
    """TZif ファイルの最終行から、現在の規則を取り出す。"""
    data = resources.files("tzdata").joinpath("zoneinfo", *name.split("/")).read_bytes()
    rule = data.rstrip(b"\n").rpartition(b"\n")[2].decode("ascii")
    if not data.startswith(b"TZif2") and not data.startswith(b"TZif3") or not rule:
        raise SystemExit(f"規則を読み取れない: {name}")
    return rule


def main() -> None:
    names = resources.files("tzdata").joinpath("zones").read_text("ascii").split()
    rows = [
        f"/* scripts/gen_timezones.py により生成 (tzdata {tzdata.IANA_VERSION})。直接編集しないこと */",
        "/* 二分探索のため、名前の文字コード順に並べる */",
        "static const struct { const char *name, *rule; } s_timezones[] = {",
        *(f'    {{"{name}", "{read_rule(name)}"}},' for name in sorted(names)),
        "};",
    ]
    OUT.write_text("\n".join(rows) + "\n", encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
