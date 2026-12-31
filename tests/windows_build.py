#!/usr/bin/env python3
"""PCRE2 の取得 (cmake/pcre2.cmake)、リソースの変換 (cmake/windres.cmake)、付属関数の配置、ビルドと配布と設置の台本 (scripts/) を検査する。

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
sys.path.insert(0, str(ROOT / "scripts"))

from gen_help import help_topics  # noqa: E402
from gen_zsh_code import stage_share, stage_zsh_functions  # noqa: E402

BUILD = ROOT / "build"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
ARCHIVE = "pcre2-10.50.tar.bz2"
PROJECT = """cmake_minimum_required(VERSION 3.20)
project(pcre2_test C)
include(pcre2.cmake)
message(STATUS "pcre=${WINZSH_HAVE_PCRE2}")
"""
# zsh と同じく、.rc を持つ実行ファイルに、絶対パスのインクルードの指定を付ける
RESOURCE_PROJECT = """cmake_minimum_required(VERSION 3.20)
project(resource_test C)
include(windres.cmake)
add_executable(sample main.c sample.rc)
target_include_directories(sample PRIVATE "${CMAKE_SOURCE_DIR}/include")
"""


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def cached(name: str) -> str:
    """検査対象をビルドしたときの CMake の設定を返す。"""
    text = (BUILD / "CMakeCache.txt").read_text("utf-8")
    return re.search(rf"^{name}:\w+=(.*)$", text, re.M)[1]


def cmake(folder: Path, *args: str, **env: str) -> str:
    """folder で cmake を実行し、表示を返す。"""
    done = subprocess.run(
        [cached("CMAKE_COMMAND"), *args],
        cwd=folder,
        env=os.environ | env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        encoding="utf-8",
        errors="replace",
        timeout=60,
        creationflags=NO_WINDOW,
    )
    assert done.returncode == 0, done.stdout
    return done.stdout


def configure_options() -> list[str]:
    """検査対象と同じコンパイラと ninja で、out フォルダに構成するための指定。"""
    names = ("CMAKE_MAKE_PROGRAM", "CMAKE_C_COMPILER")
    tools = [f"-D{name}={cached(name)}" for name in names]
    return ["-G", "Ninja", "-S", ".", "-B", "out", *tools]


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
        shown = cmake(self.root, *configure_options(), NO_PROXY="127.0.0.1", **env)
        return re.sub(r"\s+", "", shown)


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


def resource_in_folder_with_space(exe: Path) -> None:
    """フォルダの名前に空白があっても、リソースを変換して組み込めること。"""
    with work_dir() as work:
        folder = Path(work, "sp ace")
        (folder / "include").mkdir(parents=True)
        shutil.copy(ROOT / "cmake" / "windres.cmake", folder)
        (folder / "CMakeLists.txt").write_text(RESOURCE_PROJECT, "utf-8")
        (folder / "main.c").write_text("int main(void) { return 0; }\n")
        # zsh.rc と manifest.rc のように、同じフォルダのファイルを名前だけで指す
        (folder / "sample.rc").write_text('1 10 "sample.txt"\n')
        (folder / "sample.txt").write_text("resource sample text")
        cmake(folder, *configure_options())
        cmake(folder, "--build", "out")
        built = (folder / "out" / "sample.exe").read_bytes()
        check(b"resource sample text" in built, True)


def fake_cmake(folder: Path) -> dict[str, str]:
    """受け取った引数を表示して失敗する cmake.exe を作り、それを先に見つける環境変数を返す。"""
    source = folder / "cmake.c"
    source.write_text(
        "#include <stdio.h>\n"
        "int main(int c, char **v) { while (*++v) puts(*v); return 1; }\n"
    )
    compiler = cached("CMAKE_C_COMPILER")
    folders = [str(folder), str(Path(compiler).parent)]
    folders += [str(Path(cached("CMAKE_MAKE_PROGRAM")).parent), os.environ["PATH"]]
    env = os.environ | {"PATH": os.pathsep.join(folders)}
    command = [compiler, str(source), "-o", str(folder / "cmake.exe")]
    subprocess.run(command, env=env, check=True, creationflags=NO_WINDOW)
    return env


def build_options_reach_cmake(exe: Path) -> None:
    """build.ps1 に付けた -D の指定が、コロンや小数点を含んでいても、書いたまま cmake に届くこと。"""
    script = str(ROOT / "scripts" / "build.ps1")
    options = ["-DA=OFF", "-DB=C:/x y/z", "-DC:STRING=ab", "-DD=1.5", "-DE="]
    quoted = " ".join(f"'{option}'" for option in options)
    bare = "-DA=OFF -DB=C:/x/z -DC:STRING=ab -DD=1.5 -DE="
    with work_dir() as work:
        env = fake_cmake(Path(work))
        # 本物の upstream/zsh の状態を調べる処理を通らないよう、本家の代わりのフォルダを渡す
        (Path(work) / "Src").mkdir()
        (Path(work) / "Src" / "zsh.h").touch()
        where = ["-ZshRoot", work, "-BuildDir", str(Path(work, "out"))]
        inside = f"& '{script}' -ZshRoot '{work}' -BuildDir '{where[3]}'"
        for command, expected in (
            (["-File", script, *options, *where], options),
            (["-Command", f"{inside} {quoted}"], options),
            (["-Command", f"{inside} {bare}"], bare.split()),
            (["-File", script, *where, "typo"], []),
        ):
            done = subprocess.run(
                ["pwsh", "-NoProfile", *command],
                env=env,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
                creationflags=NO_WINDOW,
            )
            _, _, passed = done.stdout.partition("-DZSH_UPSTREAM_DIR=")
            check((done.returncode != 0, passed.splitlines()[1:]), (True, expected))


@contextlib.contextmanager
def build_folder(program: Path) -> Iterator[Path]:
    """program を zsh.exe とするビルドフォルダの模型を build/ の中に作る。"""
    folder = Path(tempfile.mkdtemp(prefix="package-test-", dir=BUILD))
    try:
        for name in ("bin", "licenses"):
            (folder / name).mkdir(parents=True)
        shutil.copy(program, folder / "bin" / "zsh.exe")
        (folder / "licenses" / "LICENSE-pcre2").write_text("license", "utf-8")
        stage_share(ROOT / "upstream" / "zsh", folder / "share/zsh")
        yield folder
    finally:
        until(lambda: remove_tree(str(folder)), f"{folder} を使うプロセスの終了")


def run_script(name: str, *options: str) -> int:
    """scripts/ の台本を実行し、終了コードを返す。"""
    done = subprocess.run(
        ["pwsh", "-NoProfile", "-File", str(ROOT / "scripts" / name), *options],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        timeout=60,
        creationflags=NO_WINDOW,
    )
    return done.returncode


def package(folder: Path) -> tuple[int, Path]:
    code = run_script("package.ps1", "-Version", "test", "-BuildDir", str(folder))
    return code, folder / "win-zsh-test-x64.zip"


def package_requires_working_pcre(exe: Path) -> None:
    """zsh/pcre を読み込めない zsh.exe からは、ライセンスが置かれていても zip を作らないこと。"""
    with build_folder(exe) as folder:
        code, result = package(folder)
        check(code, 0)
        with zipfile.ZipFile(result) as archive:
            names = {name.replace("\\", "/") for name in archive.namelist()}
        shared = {
            f"share/zsh/{n}"
            for n in ("functions/compinit", "help/cd", "scripts/newuser")
        }
        licenses = {"LICENSE", "LICENSE-zsh", "LICENSE-pcre2", "LICENSE-unicode"}
        check(({"bin/zsh.exe"} | licenses | shared) - names, set())
    # 古い zsh.exe の代わりに、zmodload を実行できず失敗を返すプログラムを置く
    with build_folder(
        Path(os.environ["SystemRoot"], "System32", "where.exe")
    ) as folder:
        code, result = package(folder)
        check((code != 0, result.exists()), (True, False))


def content(path: Path) -> str | None:
    """ファイルの中身を返す。無ければ None を返す。"""
    return path.read_text() if path.exists() else None


def failed_install_keeps_zsh(exe: Path) -> None:
    """写す元が無い、または写せないときに、設置済みの zsh.exe が元のまま残ること。"""
    with build_folder(exe) as folder, work_dir() as prefix:
        installed = Path(prefix, "bin", "zsh.exe")
        installed.parent.mkdir()
        installed.write_text("current")
        for _ in range(2):
            code = run_script(
                "install.ps1", "-Prefix", prefix, "-BuildDir", "build-none"
            )
            check((code != 0, content(installed)), (True, "current"))
        # 写す先と同じ名前のフォルダを置き、写す途中で失敗させる
        Path(prefix, "bin", "zsh.exe.new", "zsh.exe").mkdir(parents=True)
        code = run_script("install.ps1", "-Prefix", prefix, "-BuildDir", str(folder))
        check((code != 0, content(installed)), (True, "current"))


def install_retires_old_zsh(exe: Path) -> None:
    """絶対パスのビルドから設置でき、今の zsh.exe だけが退避され、前回までの退避分は消えること。"""
    with build_folder(exe) as folder, work_dir() as prefix:
        bin_dir = Path(prefix, "bin")
        bin_dir.mkdir()
        (bin_dir / "zsh.exe").write_text("current")
        (bin_dir / "zsh.exe.old-20000101000000").write_text("previous")
        code = run_script("install.ps1", "-Prefix", prefix, "-BuildDir", str(folder))
        check(code, 0)
        old = [p.read_text() for p in bin_dir.glob("zsh.exe.old-*")]
        check((old, len(list(bin_dir.iterdir()))), (["current"], 2))
        check((bin_dir / "zsh.exe").read_bytes(), exe.read_bytes())
        check(Path(prefix, "share/zsh/functions/compinit").exists(), True)


def functions_follow_source(exe: Path) -> None:
    """二度目に写すときも、本家の作業ツリーでの変更、追加、削除が反映されること。"""
    with work_dir() as work:
        source, share = Path(work, "zsh"), Path(work, "share")
        (source / "Functions/Misc").mkdir(parents=True)
        (source / "Completion/Unix").mkdir(parents=True)
        edited, removed = source / "Functions/Misc/edited", source / "Completion/_old"
        edited.write_bytes(b"one\r\ntwo\r\n")
        removed.write_bytes(b"#autoload\n")
        stage_zsh_functions(source, share)
        check((share / "edited").read_bytes(), b"one\ntwo\n")
        edited.write_bytes(b"one\nchanged\n")
        removed.unlink()
        (source / "Completion/Unix/_new").write_bytes(b"#autoload\n")
        stage_zsh_functions(source, share)
        check({path.name for path in share.iterdir()}, {"edited", "_new"})
        check((share / "edited").read_bytes(), b"one\nchanged\n")


def package_refuses_stale_functions(exe: Path) -> None:
    """付属関数が本家の作業ツリーと違うビルドからは、zip を作らないこと。"""
    with build_folder(exe) as folder:
        functions = folder / "share/zsh/functions"
        (functions / "relative").write_text("stale\n", "utf-8")
        code, result = package(folder)
        check((code != 0, result.exists()), (True, False))
        stage_zsh_functions(ROOT / "upstream" / "zsh", functions)
        (functions / "_removed_upstream").write_text("#autoload\n", "utf-8")
        code, result = package(folder)
        check((code != 0, result.exists()), (True, False))


def help_covers_builtins(exe: Path) -> None:
    """本家の文書から作った run-help の説明に、組み込みコマンドがそろい、yodl のマクロが残らないこと。"""
    topics = help_topics(ROOT / "upstream" / "zsh")
    check({"cd", "dot", "colon", "print", "typeset", "zstyle"} - topics.keys(), set())
    check(topics["cd"].startswith("cd [ -qsLP ] [ arg ]\ncd [ -qsLP ] old new\n"), True)
    # 「... と同じ」とだけ書かれたものは、相手の説明を表示する
    check(topics["which"], topics["whence"])
    left = r"\b(tt|var|em|x?item|sitem|ifn?zman|noderef|example|[A-Z]+)\([^ )]*\)"
    found = {name: re.findall(left, text) for name, text in topics.items()}
    check({name: hits for name, hits in found.items() if hits}, {})


CHECKS = (
    functions_follow_source,
    help_covers_builtins,
    stalled_download_ends,
    broken_download_is_not_kept,
    broken_archive_is_explained,
    resource_in_folder_with_space,
    build_options_reach_cmake,
    package_requires_working_pcre,
    failed_install_keeps_zsh,
    install_retires_old_zsh,
    package_refuses_stale_functions,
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
