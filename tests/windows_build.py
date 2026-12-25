#!/usr/bin/env python3
"""PCRE2 の取得 (cmake/pcre2.cmake) と、配布用の zip の作成 (scripts/package.ps1) を検査する。

PCRE2 の取得は、pcre2.cmake の写しだけを読み込む小さなプロジェクトで試す。外部のネットワークには接続しない。

使い方:
    python tests/windows_build.py [zsh.exe のパス]
"""

from __future__ import annotations

import contextlib
import functools
import http.server
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import zipfile
from collections.abc import Iterator
from pathlib import Path

from peer import remove_tree, until, work_dir

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
ARCHIVE = "pcre2-10.50.tar.bz2"
PROJECT = """cmake_minimum_required(VERSION 3.20)
project(pcre2_test C)
include(pcre2.cmake)
message(STATUS "pcre=${WINZSH_HAVE_PCRE2}")
"""


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def cached(name: str) -> str:
    """検査対象をビルドしたときの CMake の設定を返す。"""
    text = (BUILD / "CMakeCache.txt").read_text("utf-8")
    return re.search(rf"^{name}:\w+=(.*)$", text, re.M)[1]


class Project:
    """cmake/pcre2.cmake だけを読み込むプロジェクト。取得先と時間の上限は、検査用のものに置き換える。"""

    def __init__(self, work: str, url: str | None = None, timeout: int = 20):
        self.root = Path(work)
        self.archive = self.root / "upstream" / ARCHIVE
        self.archive.parent.mkdir()
        text = (ROOT / "cmake" / "pcre2.cmake").read_text("utf-8")
        text = re.sub(r"(set\(PCRE2_DOWNLOAD_TIMEOUT) \d+\)", rf"\1 {timeout})", text)
        if url:
            text = re.sub(r'(set\(PCRE2_URL) "[^"]*"\)', rf'\1 "{url}")', text)
        (self.root / "pcre2.cmake").write_text(text, "utf-8")
        (self.root / "CMakeLists.txt").write_text(PROJECT, "utf-8")

    def configure(self, **env: str) -> str:
        """構成を行い、表示を返す。警告は途中で折り返されるため、空白を取り除く。"""
        tools = [
            f"-D{name}={cached(name)}"
            for name in ("CMAKE_MAKE_PROGRAM", "CMAKE_C_COMPILER")
        ]
        done = subprocess.run(
            [cached("CMAKE_COMMAND"), "-G", "Ninja", "-S", ".", "-B", "out", *tools],
            cwd=self.root,
            env=os.environ | {"NO_PROXY": "127.0.0.1"} | env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            encoding="utf-8",
            errors="replace",
            timeout=60,
            creationflags=NO_WINDOW,
        )
        assert done.returncode == 0, done.stdout
        return re.sub(r"\s+", "", done.stdout)


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args: object) -> None:
        pass


@contextlib.contextmanager
def served(folder: Path) -> Iterator[str]:
    """folder の中身を 127.0.0.1 で配信し、その URL を返す。"""
    handler = functools.partial(QuietHandler, directory=str(folder))
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            yield f"http://127.0.0.1:{server.server_port}"
        finally:
            server.shutdown()


def stalled_download_ends(exe: Path) -> None:
    """プロキシが応答せず接続が確立しなくても、上限の時間で打ち切り、構成を終えること。"""
    with work_dir() as work, socket.create_server(("127.0.0.1", 0)) as proxy:
        address = f"http://127.0.0.1:{proxy.getsockname()[1]}"
        project = Project(work, timeout=2)
        shown = project.configure(https_proxy=address, HTTPS_PROXY=address)
        check(("取得に失敗した" in shown, "pcre=FALSE" in shown), (True, True))


def broken_download_is_not_kept(exe: Path) -> None:
    """正しくないものを受け取っても残さず、次の構成で取得し直すこと。"""
    with work_dir() as work, work_dir() as site, served(Path(site)) as url:
        project = Project(work, f"{url}/{ARCHIVE}")
        page = Path(site, ARCHIVE)
        page.write_text("<html>sign in</html>", "utf-8")
        shown = project.configure()
        check(("SHA256が一致しない" in shown, "pcre=FALSE" in shown), (True, True))
        check(project.archive.exists(), False)
        shutil.copy(ROOT / "upstream" / ARCHIVE, page)
        check("pcre=TRUE" in project.configure(), True)


def broken_archive_is_explained(exe: Path) -> None:
    """正しくない書庫が既に置かれていれば、上書きせず、削除か置き換えが必要であることを伝えること。"""
    with work_dir() as work:
        project = Project(work)
        project.archive.write_text("broken", "utf-8")
        shown = project.configure()
        check(("を削除して" in shown, "pcre=FALSE" in shown), (True, True))
        check(project.archive.read_text("utf-8"), "broken")


@contextlib.contextmanager
def build_folder(program: Path) -> Iterator[Path]:
    """program を zsh.exe とするビルドフォルダの模型を build/ の中に作る。"""
    folder = Path(tempfile.mkdtemp(prefix="package-test-", dir=BUILD))
    try:
        for name in ("bin", "licenses", "share/zsh/functions"):
            (folder / name).mkdir(parents=True)
        shutil.copy(program, folder / "bin" / "zsh.exe")
        (folder / "licenses" / "LICENSE-pcre2").write_text("license", "utf-8")
        (folder / "share/zsh/functions/_sample").write_text("#autoload\n", "utf-8")
        yield folder
    finally:
        until(lambda: remove_tree(str(folder)), f"{folder} を使うプロセスの終了")


def package(folder: Path) -> tuple[int, Path]:
    script = str(ROOT / "scripts" / "package.ps1")
    options = ["-Version", "test", "-BuildDir", str(folder.relative_to(ROOT))]
    done = subprocess.run(
        ["pwsh", "-NoProfile", "-File", script, *options],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        timeout=60,
        creationflags=NO_WINDOW,
    )
    return done.returncode, folder / "win-zsh-test-x64.zip"


def package_requires_working_pcre(exe: Path) -> None:
    """zsh/pcre を読み込めない zsh.exe からは、ライセンスが置かれていても zip を作らないこと。"""
    with build_folder(exe) as folder:
        code, result = package(folder)
        check(code, 0)
        with zipfile.ZipFile(result) as archive:
            names = {name.replace("\\", "/") for name in archive.namelist()}
        check({"bin/zsh.exe", "LICENSE-pcre2"} <= names, True)
    # 古い zsh.exe の代わりに、zmodload を実行できず失敗を返すプログラムを置く
    with build_folder(
        Path(os.environ["SystemRoot"], "System32", "where.exe")
    ) as folder:
        code, result = package(folder)
        check((code != 0, result.exists()), (True, False))


CHECKS = (
    stalled_download_ends,
    broken_download_is_not_kept,
    broken_archive_is_explained,
    package_requires_working_pcre,
)


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    exe = Path(sys.argv[1] if len(sys.argv) > 1 else BUILD / "bin/zsh.exe").resolve()
    failed = 0
    for part in CHECKS:
        try:
            part(exe)
            print(f"PASS {part.__name__}")
        except (AssertionError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL {part.__name__}: {err}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
