"""shim_wide.c が使う Unicode 単純大小変換表 (win32/src/unicase_table.h) を生成する。

クローンされた子プロセスでは KERNELBASE の NLS テーブルが使えない場合があるため、
CharUpperW 等には頼らず、Python の unicodedata から静的な表を作って同梱する。
"""

from pathlib import Path
import unicodedata

OUT = Path(__file__).resolve().parent.parent / "win32" / "src" / "unicase_table.h"


def collect(convert):
    """1 文字が別の 1 文字へ変換される組だけを集める (ß のように長さが変わるものは対象外)。"""
    pairs = []
    for cp in range(0x80, 0x1F000):
        if 0xD800 <= cp <= 0xDFFF:
            continue
        mapped = convert(chr(cp))
        if len(mapped) == 1 and ord(mapped) != cp:
            pairs.append((cp, ord(mapped)))
    return pairs


def render(name, pairs):
    rows = [f"static const wzsh_case_pair_t {name}[] = {{"]
    for i in range(0, len(pairs), 6):
        rows.append(
            "    " + " ".join(f"{{0x{a:X},0x{b:X}}}," for a, b in pairs[i : i + 6])
        )
    rows.append("};")
    return "\n".join(rows)


def main():
    text = [
        f"/* scripts/gen_unicase.py により生成 (Unicode {unicodedata.unidata_version})。直接編集しないこと */",
        render("s_to_upper", collect(str.upper)),
        render("s_to_lower", collect(str.lower)),
        "",
    ]
    OUT.write_text("\n".join(text), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
