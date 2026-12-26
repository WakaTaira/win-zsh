#!/usr/bin/env python3
"""本家 zsh への変更をパッチ列として管理し、新しい版へ追従させる。

    python scripts/sync_upstream.py export            # upstream/zsh の変更を patches/ へ書き出す
    python scripts/sync_upstream.py verify            # 基準版 + patches/ が upstream/zsh と一致するか検査する
    python scripts/sync_upstream.py apply             # 素の upstream/zsh (基準版) へ patches/ を当てる
    python scripts/sync_upstream.py try REF [--test]  # 別ディレクトリで REF に当て、ビルド (とテスト) する
    python scripts/sync_upstream.py try REF --keep    # 上のツリーを手直しした後、当て直さずにビルドする
    python scripts/sync_upstream.py adopt REF         # upstream/zsh を REF へ移し、基準版を更新する

REF はタグ・ブランチ・コミット (例: zsh-5.9.3, origin/master)。コミットの作成と push は行わない。
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ZSH = ROOT / "upstream" / "zsh"
PATCHES = ROOT / "patches"
PENDING = PATCHES / "pending"
BASE_FILE = PATCHES / "BASE"
UPSTREAM_URL = "https://github.com/zsh-users/zsh.git"


@dataclass(frozen=True)
class Topic:
    """1 本のパッチにまとめる変更の分類。path と hunk の両方に一致した変更を受け持つ。"""

    name: str
    why: str
    path: str
    hunk: str = ""


# 先に一致した分類が優先される。0008 が Src/ の受け皿になる
TOPICS = (
    Topic(
        "0001-path-macros",
        "絶対パスとドライブ名を判定するマクロ IS_ABSPATH / IS_WIN_DRIVE を加える。\n"
        "Windows 以外では従来の '/' 判定と同じ式に展開される。",
        r"Src/zsh_system\.h",
    ),
    Topic(
        "0002-utf32-literals",
        "zsh 本体の wchar_t を 32bit (char32_t) として扱うため、文字列リテラルの接頭辞を合わせる。",
        r"Src/zsh\.h",
    ),
    Topic(
        "0003-llp64-pointers",
        "ポインタを long に入れて往復させている箇所を、同じ幅の整数型へ直す。\n"
        "64bit Windows の long は 32bit である。Unix では動作が変わらない。",
        r"Src/(Modules/terminfo|Zle/complist|Zle/compresult)\.c",
    ),
    Topic("0004-runtime-init", "main() の先頭で互換層を初期化する。", r"Src/main\.c"),
    Topic(
        "0005-crlf-input",
        "CRLF で書かれたスクリプト・関数ファイルと、CRLF を出力する外部プログラムを受け入れる。",
        r"Src/(input|exec)\.c",
        r"'\\r'",
    ),
    Topic(
        "0006-executable-lookup",
        "実行ビットの代わりに拡張子 (.exe .com .cmd .bat) でコマンドを見つける。",
        r"Src/(hashtable|exec)\.c",
        r"PATHEXT|wzsh_has_win32_executable",
    ),
    Topic(
        "0007-exec-hooks",
        "プロセス置換に名前付きパイプを使い、組み込みコマンドだけのループでもシグナルを受け取る。\n"
        "変数 STTY の適用には、端末設定を共有する組み込みの stty を使う。\n"
        "外部コマンドの代わりをする組み込みは、外部コマンドと同じく fork して実行し、前置した変数を渡す。",
        r"Src/exec\.c",
        r"wzsh_alloc_namedpipe_path|wzsh_poll_signals_hook|wzsh_interrupt_|wzsh_clipboard_take_failure|builtin stty|wzsh_tool_|is_tool|fork_tool",
    ),
    Topic(
        "0012-bgnice-default",
        "BG_NICE を既定で無効にする。Windows の優先度クラスは厳密な優先順であり、CPU が埋まっている間、\n"
        "優先度を下げた '&' のジョブは全く進まなくなる (Linux の nice 5 は割り当てが減るだけで済む)。",
        r"Src/options\.c",
    ),
    Topic(
        "0011-rlimit-check",
        "Windows で強制できない資源制限を、limit / ulimit の時点でエラーにする。\n"
        "そうしないと、fork した子での設定だけが黙って失敗する。",
        r"Src/Builtins/rlimits\.c",
    ),
    Topic(
        "0010-upstream-read-fix",
        "本家 52468 の先取り。5.9.3 の read -s は、標準入力が端末でもエコーを止めず、入力が画面に出る。\n"
        "本家の master と zsh-5.9-patches には入っている。取り込み済みの版では当てず、adopt のときに消える (BACKPORTS)。",
        r"Src/(builtin|utils)\.c",
        r"fd[gs]ettyinfo",
    ),
    Topic(
        "0013-cheap-stat",
        "結果に影響しないときは、実行ビットの判定 (ファイルを開いて先頭を読む) を省く。\n"
        "**/ の探索では、フォルダかどうかを readdir が返す種別で判断する。",
        r"Src/(cond|glob|parse)\.c",
        r"needs?_exec_bits|wzsh_l?stat_noexec|wzsh_dirent_type|dumpstat",
    ),
    Topic(
        "0014-pipeline-interrupt",
        "パイプラインの先頭が先に終わっていても、Ctrl-C でループなどを止める。\n"
        "5.9.3 は先頭の終了状態だけを見るため、`while :; do a | b; done` の b だけが止まり、ループが続く (5.9.1 では止まる)。",
        r"Src/jobs\.c",
        r"laststatus",
    ),
    Topic(
        "0015-reused-pid-status",
        "バックグラウンドの子の終了状態を記録するとき、同じ PID の古い記録を捨てる。\n"
        "Windows は PID を短い間隔で使い回すため、残っていると wait が前の子の終了状態を返す。",
        r"Src/jobs\.c",
        r"getbgstatus",
    ),
    Topic(
        "0016-queued-signal-loss",
        "溜めておいたシグナルを処理する瞬間に別のシグナルが届くと、溜めた分が 1 つ消える問題を直す。\n"
        "マスクを戻す間に残りが先に処理されて先頭の位置が進み、別のシグナルを読んでしまう。本家の master にもある。",
        r"Src/signals\.h",
        r"qsig",
    ),
    Topic(
        "0017-long-glob-cwd",
        "4096 バイトを超えるパスの glob の後に、作業場所が別のフォルダへ変わる問題を直す。\n"
        "途中のフォルダへ移って続きを探した後、階層の数だけを頼りに戻るため、戻る先を誤る。元の場所を記録して戻す。",
        r"Src/utils\.c",
        r"can't restore the directory",
    ),
    Topic(
        "0008-absolute-paths",
        "先頭が '/' かどうかの判定を IS_ABSPATH へ置き換え、ドライブ名を根として扱う。",
        r"Src/.*",
    ),
    Topic(
        "0009-shell-functions",
        "付属シェル関数の絶対パス判定で C:/ 形式を認める。",
        r"(Completion|Functions)/.*",
    ),
)


# 本家の修正を先取りしたパッチ。右の語が本家側に既にあれば、取り込み済みとみなして当てない
BACKPORTS = {"0010-upstream-read-fix": ("Src/utils.c", "fdgettyinfo")}


def git(
    *args: str, cwd: Path = ZSH, check: bool = True, **kwargs
) -> subprocess.CompletedProcess:
    cmd = ["git", "-c", "core.autocrlf=false", "-c", "core.safecrlf=false", *args]
    done = subprocess.run(cmd, cwd=cwd, capture_output=True, **kwargs)
    if check and done.returncode != 0:
        sys.exit(
            f"git {' '.join(args)} が失敗した:\n{done.stderr.decode('utf-8', 'replace')}"
        )
    return done


def output(*args: str, cwd: Path = ZSH) -> str:
    return git(*args, cwd=cwd).stdout.decode("utf-8").strip()


def read_base() -> str:
    return BASE_FILE.read_text(encoding="utf-8").split()[0]


def write_base(ref: str) -> None:
    commit = output("rev-parse", f"{ref}^{{commit}}")
    name = output("describe", "--tags", "--always", commit)
    BASE_FILE.write_text(f"{commit} {name}\n", encoding="utf-8", newline="\n")


# --- パッチの書き出し ---


def split_hunks(diff: str) -> list[tuple[str, str, str]]:
    """diff を (ファイル名, ファイル見出し, hunk) の列へ分解する。"""
    pieces = []
    for block in re.split(r"(?m)^(?=diff --git )", diff):
        if not block:
            continue
        header, *hunks = re.split(r"(?m)^(?=@@ )", block)
        path = re.search(r"(?m)^\+\+\+ b/(.*)$", header)
        if not path:
            sys.exit(
                "内容の変更以外 (モード変更・バイナリ・削除) は扱えない:\n" + header
            )
        pieces += [(path.group(1), header, hunk) for hunk in hunks]
    return pieces


def topic_of(path: str, hunk: str) -> Topic:
    changed = "\n".join(line for line in hunk.splitlines() if line[:1] in "+-")
    for topic in TOPICS:
        if re.fullmatch(topic.path, path) and re.search(topic.hunk, changed):
            return topic
    sys.exit(f"分類できない変更: {path} (TOPICS に追加すること)")


def count_changes(hunks: list[str]) -> tuple[int, int]:
    lines = [line for hunk in hunks for line in hunk.splitlines()]
    return sum(line[0] == "+" for line in lines if line), sum(
        line[0] == "-" for line in lines if line
    )


def render_patch(topic: Topic, files: dict[str, tuple[str, list[str]]]) -> str:
    listing = []
    for path, (_, hunks) in files.items():
        added, removed = count_changes(hunks)
        listing.append(f"  {path}  +{added} -{removed}")
    body = "".join(header + "".join(hunks) for header, hunks in files.values())
    return f"{topic.name}\n\n{topic.why}\n\n" + "\n".join(listing) + "\n\n" + body


def do_export(_args: argparse.Namespace | None = None) -> None:
    PATCHES.mkdir(exist_ok=True)
    if not BASE_FILE.exists():
        write_base("HEAD")
    diff = git("diff", "--no-color", "--no-ext-diff", read_base(), "--").stdout.decode(
        "utf-8"
    )
    groups: dict[str, dict[str, tuple[str, list[str]]]] = {}
    for path, header, hunk in split_hunks(diff):
        files = groups.setdefault(topic_of(path, hunk).name, {})
        files.setdefault(path, (header, []))[1].append(hunk)
    for old in PATCHES.glob("*.patch"):
        old.unlink()
    for topic in TOPICS:
        if topic.name not in groups:
            continue
        text = render_patch(topic, groups[topic.name])
        (PATCHES / f"{topic.name}.patch").write_text(
            text, encoding="utf-8", newline="\n"
        )
        added, removed = count_changes(
            [h for _, hunks in groups[topic.name].values() for h in hunks]
        )
        print(
            f"{topic.name}.patch  {len(groups[topic.name])} ファイル +{added} -{removed}"
        )


# --- 適用 ---


def is_absorbed(patch: Path, tree: Path) -> bool:
    """本家の修正を先取りしたパッチが、対象の版には既に入っているか判定する。"""
    if patch.stem not in BACKPORTS:
        return False
    path, word = BACKPORTS[patch.stem]
    return word in (tree / path).read_text(encoding="utf-8", errors="replace")


def apply_patches(tree: Path, pending: bool = False) -> list[str]:
    """パッチを順に当て、衝突したパッチの名前を返す。衝突箇所には印が残る。

    pending が真なら、基準版にはまだ無いコードに対する変更 (patches/pending/) も当てる。
    """
    conflicted = []
    # 3-way マージはインデックスと作業ツリーの一致を求めるため、1 本ごとに登録し、最後に登録を解除する
    extra = sorted(PENDING.glob("*.patch")) if pending else []
    for patch in sorted(PATCHES.glob("*.patch")) + extra:
        if is_absorbed(patch, tree):
            print(f"  不要: {patch.name} (本家に取り込み済み)")
            continue
        plain = git("apply", str(patch), cwd=tree, check=False)
        if plain.returncode == 0:
            print(f"  適用: {patch.name}")
            git("add", "--update", cwd=tree)
            continue
        if patch in extra:
            print(
                f"  見送り: pending/{patch.name} (対象のコードが無いか、変わっている)"
            )
            continue
        merged = git("apply", "--3way", str(patch), cwd=tree, check=False)
        if merged.returncode == 0:
            print(f"  適用 (3-way マージ): {patch.name}")
        else:
            print(f"  衝突: {patch.name}\n{merged.stderr.decode('utf-8', 'replace')}")
            conflicted.append(patch.name)
            git("add", "--update", cwd=tree)
    git("reset", "--quiet", cwd=tree)
    return conflicted


def make_tree(ref: str, tree: Path) -> None:
    """upstream/zsh の作業ツリーに触れず、ref の内容を別ディレクトリへ取り出す。"""
    if tree.exists():
        git("worktree", "remove", "--force", str(tree), check=False)
        shutil.rmtree(tree, ignore_errors=True)
    git("worktree", "prune")
    tree.parent.mkdir(parents=True, exist_ok=True)
    git("worktree", "add", "--detach", str(tree), ref)


def drop_tree(tree: Path) -> None:
    git("worktree", "remove", "--force", str(tree), check=False)


def do_verify(_args: argparse.Namespace) -> None:
    tree = ROOT / "build" / "sync" / "verify"
    make_tree(read_base(), tree)
    try:
        if apply_patches(tree):
            sys.exit("基準版へパッチが当たらない")
        names = output("diff", "--name-only", read_base(), "--").splitlines()
        patched = output("diff", "--name-only", "HEAD", "--", cwd=tree).splitlines()
        wrong = sorted(set(names) ^ set(patched))
        wrong += [
            n
            for n in names
            if n not in wrong and (ZSH / n).read_bytes() != (tree / n).read_bytes()
        ]
        if wrong:
            sys.exit(
                "一致しないファイル: "
                + ", ".join(wrong)
                + "\n先に export を実行すること"
            )
        print(f"一致: {len(names)} ファイル")
    finally:
        drop_tree(tree)


def do_apply(_args: argparse.Namespace) -> None:
    if output("diff", "--name-only", "HEAD", "--"):
        sys.exit("upstream/zsh に変更がある。素の基準版に対して実行すること")
    if output("rev-parse", "HEAD") != read_base():
        git("checkout", "--detach", read_base())
    if apply_patches(ZSH):
        sys.exit(1)


def run(*cmd: str) -> None:
    print("$", " ".join(cmd), flush=True)
    if subprocess.run(cmd, cwd=ROOT).returncode != 0:
        sys.exit(f"失敗: {' '.join(cmd)}")


def do_try(args: argparse.Namespace) -> None:
    git("fetch", "--tags", "origin")
    slug = re.sub(r"[^\w.-]+", "-", args.ref)
    tree, build = (
        ROOT / "build" / "sync" / f"zsh-{slug}",
        ROOT / "build" / "sync" / f"build-{slug}",
    )
    if args.keep:
        print(f"{tree} を現状のまま使う")
    else:
        make_tree(args.ref, tree)
    print(f"{args.ref} = {output('describe', '--tags', '--always', 'HEAD', cwd=tree)}")
    if not args.keep and apply_patches(tree, pending=True):
        sys.exit(f"衝突を {tree} で解消してからビルドすること (手順は UPSTREAM.md)")
    powershell = shutil.which("pwsh") or "powershell"
    script = [powershell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File"]
    where = ["-BuildDir", str(build), "-ZshRoot", str(tree)]
    run(*script, "scripts/build.ps1", *where)
    run(
        str(build / "bin" / "zsh.exe"),
        "-fc",
        "print -r -- $ZSH_VERSION $ZSH_PATCHLEVEL $(print ok)",
    )
    if args.test:
        run(*script, "scripts/test.ps1", *where)


def drop_absorbed_pending() -> None:
    """基準版の更新によって通常のパッチ列へ入った pending パッチを消す。"""
    for patch in sorted(PENDING.glob("*.patch")):
        if (
            git("apply", "--reverse", "--check", str(patch), check=False).returncode
            == 0
        ):
            patch.unlink()
            print(f"取り込み済み: pending/{patch.name}")


def do_adopt(args: argparse.Namespace) -> None:
    do_verify(args)
    slug = re.sub(r"[^\w.-]+", "-", args.ref)
    tree = ROOT / "build" / "sync" / f"zsh-{slug}"
    if not tree.exists():
        sys.exit(f"先に try {args.ref} を通すこと")
    commit = output("rev-parse", "HEAD", cwd=tree)
    diff = git("diff", "HEAD", "--", cwd=tree).stdout
    # verify により、ここで捨てる変更は patches/ に保存済みであることが分かっている
    git("checkout", "--force", "--detach", commit)
    git("apply", "-", input=diff)
    write_base(commit)
    do_export()
    drop_absorbed_pending()
    print(f"基準版: {BASE_FILE.read_text(encoding='utf-8').strip()}")


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = parser.add_subparsers(required=True)
    for name, func in (
        ("export", do_export),
        ("verify", do_verify),
        ("apply", do_apply),
        ("try", do_try),
        ("adopt", do_adopt),
    ):
        cmd = sub.add_parser(name)
        cmd.set_defaults(func=func)
        if name in ("try", "adopt"):
            cmd.add_argument("ref")
        if name == "try":
            cmd.add_argument(
                "--test",
                action="store_true",
                help="ビルド後に公式テストと対話テストを実行する",
            )
            cmd.add_argument(
                "--keep",
                action="store_true",
                help="取り出し済みのツリーを手直し込みでそのまま使う",
            )
    if not (ZSH / ".git").exists():
        sys.exit(
            f"先に取得すること: git clone --config core.autocrlf=false {UPSTREAM_URL} upstream/zsh"
        )
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
