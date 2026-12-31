"""shim_wide.c が使う Unicode の表 (win32/src/unicode_table.h) を生成する。

大小の変換、文字の分類、表示の幅を、Unicode Character Database から作る。分類と幅の決め方は
glibc (localedata/unicode-gen) に合わせ、[[:punct:]] や桁の計算の結果を Linux とそろえる。
Windows の端末の幅に合わせて、結果を変えている文字は 2 種類ある。国旗を作る文字と、分解された
ハングルの母音と終声である。理由は double_width() と zero_width() に書く。

Windows の関数は使わない。クローンされた子プロセスでは KERNELBASE の NLS テーブルが使えない場合が
あり、結果も Windows の版によって変わるためである。

使い方:
    python scripts/gen_unicode.py

元のファイルは unicode.org から取得する。新しい版に上げるときは、VERSION を変えて実行する。
"""

from __future__ import annotations

import urllib.request
from collections.abc import Callable, Iterable, Iterator
from pathlib import Path

VERSION = "18.0.0"
SOURCE = f"https://www.unicode.org/Public/{VERSION}/ucd/"
OUT = Path(__file__).resolve().parent.parent / "win32" / "src" / "unicode_table.h"

SOFT_HYPHEN = 0xAD
SHARP_S = 0xDF
HANGUL_CHOSEONG_FILLER = 0x115F
REGIONAL_INDICATORS = set(range(0x1F1E6, 0x1F200))


class Database:
    """UCD のファイルから、表を作るのに必要な項目だけを読み込む。"""

    def __init__(self, read: Callable[[str], str]) -> None:
        self.category: dict[int, str] = {}
        self.no_break: set[int] = set()
        self.upper: dict[int, int] = {}
        self.lower: dict[int, int] = {}
        self._load_characters(read("UnicodeData.txt"))
        derived = read("DerivedCoreProperties.txt")
        self.alphabetic = property_set(derived, {"Alphabetic"})
        self.uppercase = property_set(derived, {"Uppercase"})
        self.lowercase = property_set(derived, {"Lowercase"})
        self.ignorable = property_set(derived, {"Default_Ignorable_Code_Point"})
        self.wide = property_set(read("EastAsianWidth.txt"), {"W", "F"})

    def _load_characters(self, text: str) -> None:
        first = 0
        for line in text.splitlines():
            fields = line.split(";")
            cp = int(fields[0], 16)
            # 漢字や私用領域は、最初と最後の 2 行だけで範囲を表す
            if fields[1].endswith(", First>"):
                first = cp
                continue
            start = first if fields[1].endswith(", Last>") else cp
            for c in range(start, cp + 1):
                self.category[c] = fields[2]
            if fields[5].startswith("<noBreak>"):
                self.no_break.add(cp)
            if fields[12]:
                self.upper[cp] = int(fields[12], 16)
            if fields[13]:
                self.lower[cp] = int(fields[13], 16)

    def having(self, *categories: str) -> set[int]:
        return {cp for cp, name in self.category.items() if name in categories}


def property_set(text: str, wanted: set[str]) -> set[int]:
    """「範囲 ; 値 # 注釈」の形のファイルから、値が wanted に含まれる文字を集める。"""
    found: set[int] = set()
    for line in text.splitlines():
        fields = [field.strip() for field in line.split("#")[0].split(";")]
        if len(fields) < 2 or fields[1] not in wanted:
            continue
        first, _, last = fields[0].partition("..")
        found.update(range(int(first, 16), int(last or first, 16) + 1))
    return found


def printable(db: Database) -> set[int]:
    """割り当て済みで、制御文字でも行の区切りでもない文字。アイコンフォントが使う私用領域も含む。"""
    return set(db.category) - db.having("Cc", "Zl", "Zp", "Cs")


def spaces(db: Database) -> set[int]:
    """空白。改行を禁じる空白 (U+00A0 など) は、語の区切りではないため含めない。"""
    return set(range(0x09, 0x0E)) | db.having("Zs", "Zl", "Zp") - db.no_break


def alphabetic(db: Database) -> set[int]:
    """英字。iswdigit() が受け付けない ASCII 以外の数字も、iswalnum() が真になるようここに含める。"""
    return db.alphabetic | db.having("Nd") - set(range(ord("0"), ord("9") + 1))


def zero_width(db: Database) -> set[int]:
    """前の文字に重なる文字と、表示されない書式文字。

    glibc は、分解されたハングルの母音と終声 (U+1161 など) も 0 桁とする。conhost は 1 桁ずつ使って
    表示するため、ここには含めない。
    """
    zero = db.having("Mn", "Me") | db.ignorable
    return zero - {SOFT_HYPHEN, HANGUL_CHOSEONG_FILLER}


def double_width(db: Database) -> set[int]:
    """2 桁の文字。幅があいまいな文字 (罫線や ○ など) は含めない。

    国旗は、国名を表す 2 文字を並べて作る。glibc はその 1 文字ずつを 1 桁とするが、conhost は 2 桁
    ずつ使って表示するため、ここに加える。

    U+FE0F を付けた絵文字 (U+1F6E0 U+FE0F など) は、conhost では 2 桁、ここの計算では 1 桁になる。
    zsh は 1 文字ずつ幅を足すため、この表では直せない。元の文字を 2 桁とすると、U+FE0F の無い形で
    幅が合わず、行を消すときにプロンプトまで消える。Linux の zsh も同じ計算である。
    """
    return (db.wide | REGIONAL_INDICATORS) - zero_width(db)


def unpaired(db: Database, letters: set[int], mapping: dict[int, int]) -> set[int]:
    """大文字または小文字のうち、対になる文字が無く、変換の表からは分からないもの。"""
    return {cp for cp in letters if mapping.get(cp, cp) == cp}


def ranges(code_points: Iterable[int]) -> Iterator[tuple[int, int]]:
    """連続する文字を (最初, 最後) の組にまとめる。"""
    first = last = -1
    for cp in sorted(code_points):
        if first >= 0 and cp == last + 1:
            last = cp
            continue
        if first >= 0:
            yield first, last
        first = last = cp
    if first >= 0:
        yield first, last


def render(kind: str, name: str, pairs: Iterable[tuple[int, int]]) -> str:
    items = [f"{{0x{a:X},0x{b:X}}}," for a, b in pairs]
    rows = [f"static const {kind} {name}[] = {{"]
    rows += ["    " + " ".join(items[i : i + 6]) for i in range(0, len(items), 6)]
    rows.append("};")
    return "\n".join(rows)


def render_mapping(name: str, mapping: dict[int, int]) -> str:
    # ASCII は shim_wide.c が表を引かずに変換する
    pairs = sorted((a, b) for a, b in mapping.items() if a >= 0x80 and a != b)
    return render("wzsh_case_pair_t", name, pairs)


def render_set(name: str, code_points: set[int]) -> str:
    return render("wzsh_range_t", name, ranges(code_points))


def generate(db: Database) -> str:
    return "\n".join(
        [
            f"/* scripts/gen_unicode.py により生成 (Unicode {VERSION})。直接編集しないこと */",
            render_mapping("s_to_upper", db.upper),
            render_mapping("s_to_lower", db.lower),
            render_set("s_upper_unpaired", unpaired(db, db.uppercase, db.lower)),
            render_set(
                "s_lower_unpaired", unpaired(db, db.lowercase | {SHARP_S}, db.upper)
            ),
            render_set("s_alpha", alphabetic(db)),
            render_set("s_space", spaces(db)),
            render_set("s_print", printable(db)),
            render_set("s_zero_width", zero_width(db)),
            render_set("s_double_width", double_width(db)),
            "",
        ]
    )


def download(name: str) -> str:
    with urllib.request.urlopen(SOURCE + name) as response:
        return response.read().decode("utf-8")


def main() -> None:
    OUT.write_text(generate(Database(download)), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
