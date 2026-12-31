#!/usr/bin/env python3
"""本家の追従の台本 (scripts/sync_upstream.py) を、小さなリポジトリで検査する。

利用者の upstream/zsh と patches/ には触れない。外部のネットワークにも接続しない。

使い方:
    python tests/repository_sync.py
"""

from __future__ import annotations

import argparse
import contextlib
import io
import subprocess
import sys
import tempfile
from collections.abc import Callable, Iterator
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))
import sync_upstream as sync  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
SOURCE = "Src/utils.c"
ORIGINAL = "".join(f"line {i}\n" for i in range(20))
NONE = argparse.Namespace(force=False, ref="new")


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def commit(message: str) -> None:
    """検査用のリポジトリにコミットを作る。利用者の名前と署名の設定は使わない。"""
    who = ["-c", "user.name=test", "-c", "user.email=test@example.com"]
    # 対象の切り替えに失敗したときに、利用者のリポジトリへコミットしない
    check(Path(sync.output("rev-parse", "--show-toplevel")).resolve(), sync.ZSH)
    check(sync.ZSH != ROOT / "upstream" / "zsh", True)
    sync.git("add", "--all")
    sync.git(*who, "commit", "--no-verify", "--no-gpg-sign", "-m", message)


@contextlib.contextmanager
def small_repository() -> Iterator[Path]:
    """本家の代わりになるリポジトリと patches/ を作り、台本の対象をそこへ向ける。"""
    names = ("ROOT", "ZSH", "PATCHES", "PENDING", "BASE_FILE")
    saved = {name: getattr(sync, name) for name in names}
    # git の保存先のファイルは読み取り専用である。TemporaryDirectory は、属性を外して消す
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        root = Path(work).resolve()
        zsh, patches = root / "upstream" / "zsh", root / "patches"
        places = (root, zsh, patches, patches / "pending", patches / "BASE")
        for name, place in zip(names, places):
            setattr(sync, name, place)
        try:
            (zsh / "Src").mkdir(parents=True)
            subprocess.run(["git", "init", "--quiet", str(zsh)], check=True)
            write(zsh, ORIGINAL)
            commit("base")
            yield zsh
        finally:
            for name, place in saved.items():
                setattr(sync, name, place)


def write(tree: Path, text: str) -> None:
    (tree / SOURCE).write_text(text, "utf-8", newline="\n")


def failure(action: Callable, **options: object) -> str:
    """台本が止まったときの説明を返す。止まらなければ空を返す。"""
    args = argparse.Namespace(**{**vars(NONE), **options})
    with contextlib.redirect_stdout(io.StringIO()):
        try:
            action(args)
        except SystemExit as stop:
            return str(stop)
    return ""


def patch_texts() -> dict[str, str]:
    return {p.name: p.read_text("utf-8") for p in sync.PATCHES.glob("*.patch")}


def updated_patches_are_noticed() -> None:
    """patches/ だけが新しくなったときに知らせ、apply --force で当て直せること。"""
    with small_repository() as zsh:
        write(zsh, ORIGINAL.replace("line 3\n", "new 3\n"))
        check(failure(sync.do_export), "")
        check(failure(sync.do_status), "")
        old = patch_texts()
        # git pull の代わりに、別の人が書き出した新しいパッチへ置き換える
        newer = ORIGINAL.replace("line 3\n", "newer 3\n")
        name, text = next(iter(old.items()))
        (sync.PATCHES / name).write_text(
            text.replace("+new 3", "+newer 3"), "utf-8", newline="\n"
        )
        for action in (sync.do_status, sync.do_apply, sync.do_verify):
            check(
                (action.__name__, "apply --force" in failure(action)),
                (action.__name__, True),
            )
        check(failure(sync.do_apply, force=True), "")
        check((zsh / SOURCE).read_text("utf-8"), newer)
        check((failure(sync.do_status), failure(sync.do_verify)), ("", ""))


def missing_record_is_noticed() -> None:
    """記録を始める前の版で当てたツリーでも知らせ、verify で一致を確かめれば記録が作られること。"""
    with small_repository() as zsh:
        write(zsh, ORIGINAL.replace("line 3\n", "new 3\n"))
        check(failure(sync.do_export), "")
        sync.record_file().unlink()
        check("記録が無い" in failure(sync.do_status), True)
        check((failure(sync.do_verify), failure(sync.do_status)), ("", ""))


def new_files_are_refused() -> None:
    """パッチに入らない新しいファイルを、export と verify が見落とさないこと。"""
    with small_repository() as zsh:
        write(zsh, ORIGINAL.replace("line 3\n", "new 3\n"))
        check(failure(sync.do_export), "")
        before = patch_texts()
        (zsh / "Src" / "newfile.c").write_text("int x;\n")
        for prepare in ([], ["add", "Src/newfile.c"]):
            if prepare:
                sync.git(*prepare)
            for action in (sync.do_export, sync.do_verify):
                check("Src/newfile.c" in failure(action), True)
        check(patch_texts(), before)


def unresolved_conflict_is_refused() -> None:
    """衝突の印が残っていれば adopt が止まり、何も変えないこと。解消すれば基準版が移ること。"""
    with small_repository() as zsh:
        ours = ORIGINAL.replace("line 3\n", "ours 3\n")
        write(zsh, ORIGINAL.replace("line 3\n", "theirs 3\n"))
        commit("new")
        sync.git("tag", "new")
        sync.git("checkout", "--quiet", "--detach", "HEAD~1")
        write(zsh, ours)
        check(failure(sync.do_export), "")
        before = (sync.read_base(), patch_texts())
        tree = sync.ROOT / "build" / "sync" / "zsh-new"
        sync.make_tree("new", tree)
        with contextlib.redirect_stdout(io.StringIO()):
            check(len(sync.apply_patches(tree)), 1)
        check(SOURCE in failure(sync.do_adopt), True)
        check((sync.read_base(), patch_texts()), before)
        check((zsh / SOURCE).read_text("utf-8"), ours)
        write(tree, ours)
        check(failure(sync.do_adopt), "")
        check(sync.read_base(), sync.output("rev-parse", "new"))
        check((zsh / SOURCE).read_text("utf-8"), ours)


CHECKS = (
    updated_patches_are_noticed,
    missing_record_is_noticed,
    new_files_are_refused,
    unresolved_conflict_is_refused,
)


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    failed = 0
    for part in CHECKS:
        try:
            part()
            print(f"PASS {part.__name__}")
        except (AssertionError, SystemExit) as err:
            failed += 1
            print(f"FAIL {part.__name__}: {err}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
