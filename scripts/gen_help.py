#!/usr/bin/env python3
"""付属関数 run-help が表示する、組み込みコマンドの説明を作る。

本家は、yodl で書いた文書を man ページにし、man と perl (Util/helpfiles) で 1 つのコマンドにつき 1 つのファイルへ分ける。
ここでは yodl などの道具を増やさず、文書 (Doc/Zsh/builtins.yo) が使うマクロだけを読んで、同じ形の文章にする。

使い方 (確認用):
    python scripts/gen_help.py <本家のソース> <コマンド>
"""

from __future__ import annotations

import re
import sys
import textwrap
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

WIDTH = 78
INDENT = 7
MACRO = re.compile(r"[A-Za-z]+(?=\()")
HARD_SPACE = "\xa0"  # 行の折り返しで詰めない空白
SYMBOLS = {"LPAR": "(", "RPAR": ")", "LSQUARE": "[", "PLUS": "+", "DASH": "-"}
# 引数の数。引数の無い LPAR() なども、括弧を 1 つ読む。ここと SYMBOLS に無い名前は、マクロではなく文章とみなす
ARITY = (
    dict.fromkeys(SYMBOLS, 1)
    | dict.fromkeys("tt var em bf NOTRANS noderef zmanref".split(), 1)
    | dict.fromkeys("cindex findex pindex vindex chapter sect".split(), 1)
    | dict.fromkeys("ifzman ifnzman ifztexi ifnztexi xitem example".split(), 1)
    | dict.fromkeys("startitem enditem startsitem endsitem".split(), 1)
    | {"manref": 2, "item": 2, "sitem": 2, "def": 3, "redef": 3, "texinode": 4}
)
# 文章の中で使うマクロ。これ以外は、段落や項目の区切りになる
INLINE = {*SYMBOLS, *"tt var em bf NOTRANS noderef zmanref manref".split()}
SAME_AS = re.compile(r"(?:same\s+as|equivalent\s+to)\s+(\S+)", re.I)


@dataclass
class Item:
    """見出しと、その説明。"""

    heads: list[str]
    body: list[str | Item | Example]
    compact: bool = False  # 前の項目との間を空けない


@dataclass
class Example:
    """折り返さずに表示する例。"""

    text: str


def read_argument(text: str, start: int) -> int:
    """start にある ( と対になる ) の次の位置を返す。"""
    depth = 0
    for match in re.compile(r"[()]").finditer(text, start):
        depth += 1 if match[0] == "(" else -1
        if depth == 0:
            return match.end()
    raise ValueError(f"括弧が閉じていない: {text[start : start + 60]!r}")


class Reader:
    def __init__(self) -> None:
        self.defined: dict[str, tuple[int, str]] = {}  # def で定義されたマクロ

    def arity(self, name: str) -> int | None:
        return self.defined[name][0] if name in self.defined else ARITY.get(name)

    def next_macro(self, text: str) -> tuple[str, str, list[str], str] | None:
        """最初のマクロを探し、その前の文章、名前、引数、残りに分ける。"""
        for match in MACRO.finditer(text):
            count = self.arity(match[0])
            if count is None:
                continue
            args, end = [], match.end()
            for _ in range(max(count, 1)):
                start, end = end, read_argument(text, end)
                args.append(text[start + 1 : end - 1])
            return text[: match.start()], match[0], args, text[end:]
        return None

    def expand(self, name: str, args: list[str]) -> str | None:
        """展開した結果をもう一度読むマクロなら、展開した文章を返す。"""
        if name in ("ifzman", "ifnztexi"):
            return args[0]
        if name in ("def", "redef"):
            self.defined[args[0]] = (int(args[1]), args[2])
            return ""
        if name in self.defined:
            count, text = self.defined[name]
            for number, value in enumerate(args[:count], 1):
                text = text.replace(f"ARG{number}", value)
            return text
        return None

    def inline(self, text: str) -> str:
        """文章の中のマクロを文字に置き換える。"""
        done = ""
        while found := self.next_macro(text):
            before, name, args, text = found
            done += before
            expanded = self.expand(name, args)
            if expanded is not None:
                text = expanded + text
            elif name in SYMBOLS:
                done += SYMBOLS[name]
            elif name == "NOTRANS":
                done += args[0]
            elif name in ("tt", "var", "em", "bf"):
                value = self.inline(args[0])
                done += value.replace(" ", HARD_SPACE) if name == "tt" else value
            elif name == "noderef":
                done += f"the section `{self.inline(args[0])}'"
            elif name in ("zmanref", "manref"):
                done += f"{self.inline(args[0])}({args[1] if args[1:] else 1})"
        return done + text

    def blocks(self, text: str) -> list[str | Item | Example]:
        """文章を、段落と項目と例の並びにする。"""
        done: list[str | Item | Example] = []
        prose = ""
        heads: list[str] = []

        def flush() -> None:
            nonlocal prose
            parts = re.split(r"\n[ \n]*\n", prose)
            done.extend(part.strip(" \n") for part in parts if part.strip(" \n"))
            prose = ""

        while found := self.next_macro(text):
            before, name, args, text = found
            prose += before
            expanded = self.expand(name, args)
            if expanded is not None:
                text = expanded + text
            elif name == "xitem":
                flush()
                heads.append(self.inline(args[0]))
            elif name in ("item", "sitem"):
                flush()
                heads.append(self.inline(args[0]))
                done.append(Item(heads, self.blocks(args[1]), name == "sitem"))
                heads = []
            elif name == "example":
                flush()
                done.append(Example(self.inline(args[0])))
            elif name in INLINE:
                prose += self.inline(name + "".join(f"({arg})" for arg in args))
        prose += text
        flush()
        return done


def wrap(text: str, indent: int, first: str = "") -> list[str]:
    """段落を折り返す。first は 1 行目の先頭に置く見出し。"""
    lead = first.ljust(indent) if first else " " * indent
    words = re.sub(r"[ \n\t]+", " ", text).strip(" ")
    return textwrap.wrap(
        words,
        WIDTH,
        initial_indent=lead,
        subsequent_indent=" " * indent,
        break_long_words=False,
        break_on_hyphens=False,
    )


def render(item: Item, indent: int = 0) -> list[str]:
    """項目を、見出しと、字下げした説明の行にする。"""
    left, inner = " " * indent, indent + INDENT
    lines = [line for head in item.heads for line in wrap(head, indent) or [""]]
    short = len(lines[-1]) < inner - 1 and item.body and isinstance(item.body[0], str)
    first = lines.pop() if short else ""
    for number, block in enumerate(item.body):
        if number and not (isinstance(block, Item) and block.compact):
            lines.append("")
        if isinstance(block, Item):
            lines += render(block, inner)
        elif isinstance(block, Example):
            body = block.text.strip("\n").split("\n")
            lines += [f"{left}{' ' * INDENT * 2}{line}".rstrip() for line in body]
        else:
            lines += wrap(block, inner, first)
        first = ""
    return lines


def topic_name(head: str) -> str | None:
    """見出しから、説明のファイルの名前を決める。run-help は . と : を dot と colon で探す。"""
    word = head.replace(HARD_SPACE, " ").split()[0]
    word = {".": "dot", ":": "colon"}.get(word, word)
    return word if re.fullmatch(r"[a-z0-9_]+", word) else None


def merge_aliases(topics: dict[str, str]) -> None:
    """「... と同じ」とだけ書かれたコマンドは、相手の説明の末尾へ加え、相手の説明を表示する (本家と同じ)。"""
    targets = {}
    for name, text in topics.items():
        found = SAME_AS.search(" ".join(text.split("\n", 3)[:3]))
        target = topic_name(re.sub(r"[.,]$", "", found[1])) if found else None
        if target in topics and target != name:
            targets[name] = target
    for name, target in targets.items():
        while target in targets:
            target = targets[target]
        topics[target] += "\n" + topics[name]
        targets[name] = target
    for name, target in targets.items():
        topics[name] = topics[target]


def items_of(source: str) -> Iterator[Item]:
    # 行末の \ は、次の行へ続くことを表す
    blocks = Reader().blocks(source.replace("\\\n", ""))
    return (block for block in blocks if isinstance(block, Item))


def help_topics(zsh_root: Path) -> dict[str, str]:
    """コマンドの名前と、その説明の一覧を返す。"""
    source = (zsh_root / "Doc" / "Zsh" / "builtins.yo").read_text(encoding="utf-8")
    topics: dict[str, str] = {}
    for item in items_of(source):
        name = topic_name(item.heads[0])
        if name:
            text = "\n".join(render(item)).replace(HARD_SPACE, " ") + "\n"
            topics[name] = topics.get(name, "") + text
    merge_aliases(topics)
    return topics


def main() -> int:
    topics = help_topics(Path(sys.argv[1]))
    print(topics[sys.argv[2]] if sys.argv[2:] else "\n".join(topics))
    return 0


if __name__ == "__main__":
    sys.exit(main())
