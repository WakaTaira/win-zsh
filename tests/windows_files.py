#!/usr/bin/env python3
"""ファイルの操作が、Linux の zsh と同じファイルに同じ効果を及ぼすことを検査する。

使い方:
    python tests/windows_files.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import contextlib
import ctypes
import os
import shutil
import stat
import subprocess
import sys
import time
from collections.abc import Callable, Iterator
from ctypes import wintypes
from pathlib import Path

import _winapi

import peer

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
READ_ONLY = stat.FILE_ATTRIBUTE_READONLY
K32 = ctypes.windll.kernel32
K32.CreateFileW.restype = wintypes.HANDLE
K32.CreateFileW.argtypes = [wintypes.LPCWSTR] + [wintypes.DWORD] * 2
K32.CreateFileW.argtypes += [ctypes.c_void_p] + [wintypes.DWORD] * 2 + [wintypes.HANDLE]
K32.SetFileInformationByHandle.argtypes = [
    wintypes.HANDLE,
    ctypes.c_int,
    ctypes.c_void_p,
    wintypes.DWORD,
]
K32.CloseHandle.argtypes = [wintypes.HANDLE]
DELETE, FILE_WRITE_ATTRIBUTES = 0x10000, 0x100
FILE_BASIC_INFO, FILE_DISPOSITION_INFO = 0, 4
YEAR_2001 = 978307200


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


def run(exe: Path, cwd: str | Path, script: str, **env: str) -> tuple[list[str], str]:
    """cwd で script を実行し、標準出力の各行とエラー出力を返す。"""
    done = subprocess.run(
        [str(exe), "-fc", f"zmodload -m -F zsh/files 'b:zf_*'; {script}"],
        cwd=cwd,
        env=os.environ | env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
        creationflags=NO_WINDOW,
    )
    return done.stdout.splitlines(), done.stderr


def clear_read_only(folder: str) -> None:
    """フォルダの中の読み取り専用を外す。リンクの先へは進まない。"""
    for entry in os.scandir(folder):
        attributes = entry.stat(follow_symlinks=False).st_file_attributes
        if attributes & READ_ONLY:
            # この API は、リンクであればリンク自体の属性を変える
            K32.SetFileAttributesW(entry.path, attributes & ~READ_ONLY)
        is_link = attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT
        if attributes & stat.FILE_ATTRIBUTE_DIRECTORY and not is_link:
            clear_read_only(entry.path)


@contextlib.contextmanager
def work_dir() -> Iterator[str]:
    """作業フォルダを作る。読み取り専用のものが残っていても、後で消せるようにする。"""
    with peer.work_dir() as work:
        try:
            yield work
        finally:
            clear_read_only(work)


@contextlib.contextmanager
def opened(path: Path, access: int) -> Iterator[int]:
    """path 自身を開く。リンクはたどらず、ほかのプロセスが開くことも消すことも妨げない。"""
    share_all, open_existing, backup_semantics, open_link = 7, 3, 0x2000000, 0x200000
    flags = backup_semantics | open_link
    handle = K32.CreateFileW(
        str(path), access, share_all, None, open_existing, flags, None
    )
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError()
    try:
        yield handle
    finally:
        K32.CloseHandle(handle)


def set_info(handle: int, kind: int, info: ctypes.Array) -> None:
    if not K32.SetFileInformationByHandle(handle, kind, info, ctypes.sizeof(info)):
        raise ctypes.WinError()


def make_old(path: Path) -> None:
    """path 自身の、作成、参照、更新、変更の時刻を、すべて 2001 年にする。"""
    ticks = (YEAR_2001 + 11644473600) * 10**7
    with opened(path, FILE_WRITE_ATTRIBUTES) as handle:
        set_info(handle, FILE_BASIC_INFO, (ctypes.c_int64 * 5)(*[ticks] * 4, 0))


def make_symlink(target: Path, link: Path) -> None:
    link.symlink_to(os.path.relpath(target, link.parent), target_is_directory=True)


def make_junction(target: Path, link: Path) -> None:
    _winapi.CreateJunction(str(target), str(link))


def can_symlink(name: str) -> bool:
    """シンボリックリンクを作れるか。管理者権限か開発者モードが無ければ作れない。"""
    with work_dir() as work:
        try:
            Path(work, "l").symlink_to("none")
        except OSError:
            print(f"SKIP {name}: シンボリックリンクを作る権限が無い")
            return False
    return True


def link_makers(name: str) -> list[Callable[[Path, Path], None]]:
    return [make_junction] + [make_symlink] * can_symlink(name)


@contextlib.contextmanager
def linked_tree(make: Callable[[Path, Path], None]) -> Iterator[Path]:
    """フォルダ p/q/s を指すリンク o/ld を作る。foo は、リンク先の親 (inner) とリンクの置き場所 (outer) の両方に置く。"""
    with work_dir() as work:
        # 8.3 形式の短い名前や、途中のリンクを含まない場所にする
        root = Path(work).resolve()
        (root / "p/q/s").mkdir(parents=True)
        (root / "o").mkdir()
        (root / "o/foo").write_text("outer\n")
        (root / "p/q/foo").write_text("inner\n")
        make(root / "p/q/s", root / "o/ld")
        yield root


THROUGH_LINK = """
print read $(<o/ld/../foo); [[ -e o/ld/../s ]]; print exists $?
print nested $(<o/ld/./../../q/foo) $(<o/../o/ld//../foo) $(<p/q/s/../../../o/foo)
print -r glob o/ld/../*; print 'print sourced $1' > p/q/x; . o/ld/../x yes
(cd o/ld; print logical $(<../foo); print x > ../made; print ${PWD#$W/})
(cd -P o/ld; print physical $(<../foo); print ${PWD#$W/})
(cd o/ld; cd -P ..; print cd-P ${PWD#$W/}); (cd o/ld; cd ..; print cd ${PWD#$W/})
(setopt chase_links; cd o/ld/..; print chase_links ${PWD#$W/})
(setopt chase_dots; cd o/ld/..; print chase_dots ${PWD#$W/})
(cd o/ld/..; print cd-dots ${PWD#$W/}); (cd /${(L)W[1]}${W[3,-1]}/o/ld/..; print cd-mount ${PWD#$W/})
zf_mkdir o/ld/../new; zf_mv o/ld/../foo o/ld/../new/foo; print -l **/(made|foo|new); zf_mv p/q/new/foo p/q/foo
(cd o/ld; cmd.exe /d /c 'type ..\\foo')
zf_rm o/ld/../foo; print left **/foo
"""
THROUGH_LINK_RESULT = """read inner
exists 0
nested inner inner outer
glob o/ld/../foo o/ld/../s
sourced yes
logical inner
o/ld
physical inner
p/q/s
cd-P p/q
cd o
chase_links p/q
chase_dots p/q
cd-dots o
cd-mount o
o/foo
p/q/made
p/q/new
p/q/new/foo
inner
left o/foo"""


def test_parent_of_link(exe: Path) -> None:
    """「リンク/..」がリンク先の親を指し、別のファイルを読み書きしたり消したりしないこと。"""
    for make in link_makers("test_parent_of_link"):
        with linked_tree(make) as root:
            got = run(exe, root, THROUGH_LINK, W=root.as_posix())
            check((make.__name__, got[1]), (make.__name__, ""))
            check(got[0], THROUGH_LINK_RESULT.splitlines())
        with linked_tree(make) as root:
            # 起動した場所がリンクの中であっても同じであること
            check(run(exe, root / "o/ld", "print $(<../foo)"), (["inner"], ""))


def test_parent_of_broken_link(exe: Path) -> None:
    """たどれないリンクの「..」は失敗し、リンクの置き場所にあるファイルを消さないこと。"""
    for make in link_makers("test_parent_of_broken_link"):
        with linked_tree(make) as root:
            (root / "p/q/s").rmdir()
            run(exe, root, "zf_rm -f o/ld/../foo; print x > o/ld/../made")
            check((root / "o/foo").exists(), True)
            check((root / "o/made").exists(), False)


def test_link_text_is_kept(exe: Path) -> None:
    """リンクに書き込む文字列は、「リンク/..」を含んでいても書いたとおりに残ること。"""
    if not can_symlink("test_link_text_is_kept"):
        return
    with linked_tree(make_symlink) as root:
        script = "zf_ln -s o/ld/../foo l; zmodload zsh/stat; zstat +link l"
        check(run(exe, root, script), (["o/ld/../foo"], ""))


def test_short_link_to_deep_folder(exe: Path) -> None:
    """長いパスを短くするためのリンクの中では、これまでどおりプログラムを起動できること。"""
    with work_dir() as work:
        top = Path(work).resolve() / "deep"
        deep = top.joinpath(*["d" * 60] * 5)
        os.makedirs(f"\\\\?\\{deep}")
        link = Path(work, "short")
        make_junction(deep, link)
        Path(work, "foo").write_text("outer")
        try:
            check(run(exe, work, "cd short; cmd.exe /d /c echo ran"), (["ran"], ""))
            # 長いパスを扱えない設定の Windows では消せないが、リンクの置き場所にあるファイルは残ること
            run(exe, work, "cd short; zf_rm -f ../foo; print x > ../made")
            check(
                (Path(work, "foo").exists(), Path(work, "made").exists()), (True, False)
            )
        finally:
            link.rmdir()
            shutil.rmtree(f"\\\\?\\{top}")


def share_of(folder: Path) -> str | None:
    """folder を、この PC の管理用の共有を通した名前で返す。共有を使えなければ None を返す。"""
    here = folder.as_posix()
    share = f"//localhost/{here[0]}$"
    return share + here[2:] if here[1] == ":" and os.path.isdir(share) else None


def make_share_link(target: Path, link: Path) -> None:
    link.symlink_to(share_of(target), target_is_directory=True)


def test_link_to_share(exe: Path) -> None:
    """共有フォルダを指すリンクの中で .cmd が動き、「..」はリンク先の親を指すこと。"""
    name = "test_link_to_share"
    if not can_symlink(name):
        return
    if not share_of(ROOT):
        print(f"SKIP {name}: 管理用の共有を使えない")
        return
    with linked_tree(make_share_link) as root:
        link = root / "o/ld"
        if not link.is_dir():
            print(f"SKIP {name}: 共有フォルダを指すリンクをたどれない設定になっている")
            return
        (link / "w.cmd").write_text("@cd\n")
        (link / "sub").mkdir()
        inside = "cmd.exe /d /c cd; ./w.cmd; print $(<../foo) $(<./../foo) ../f*"
        want = [str(link), str(link), "inner inner ../foo"]
        check(run(exe, root, f"cd o/ld; {inside}"), (want, ""))
        check(run(exe, link, inside), (want, ""))
        script = """cd o/ld; cd sub; print $(<../../foo) $(<sub/../../../foo); (print $(<../../foo)); cd ../..; print $(<foo)
cd ld; cd -P ..; print $(<foo); cd $W/p; print $(<../o/foo); cd $W/o/ld; zf_rm ../foo; print $W/*/**/foo(N)"""
        out, err = run(exe, root, script, W=root.as_posix())
        want = [
            "inner inner",
            "inner",
            "outer",
            "inner",
            "outer",
            f"{root.as_posix()}/o/foo",
        ]
        check((out, err), (want, ""))


def test_delete_keeps_other_hard_link(exe: Path) -> None:
    """読み取り専用のファイルを消しても、残ったハードリンクの読み取り専用が外れないこと。"""
    with work_dir() as work:
        script = ": > a; zf_ln a b; zf_chmod 444 a; zf_rm -f a; print -r * $?; [[ -w b ]]; print $?"
        check(run(exe, work, script), (["b 0", "1"], ""))


def test_failed_delete_keeps_read_only(exe: Path) -> None:
    """他のプロセスが開いていて消せなかったファイルの、読み取り専用が外れないこと。"""
    with work_dir() as work:
        file = Path(work, "ro")
        file.write_text("x")
        file.chmod(stat.S_IREAD)
        with file.open():  # Python は FILE_SHARE_DELETE を付けずに開く
            check(
                run(exe, work, "zf_rm -f ro; print *; [[ -w ro ]]; print $?"),
                (["ro", "1"], ""),
            )
        check(file.stat().st_file_attributes & READ_ONLY, READ_ONLY)


def test_delete_read_only_link(exe: Path) -> None:
    """読み取り専用のリンクを消せて、リンク先は中身も属性も変わらないこと。"""
    for make in link_makers("test_delete_read_only_link"):
        with linked_tree(make) as root:
            (root / "p/q/s/keep").write_text("keep")
            subprocess.run(["attrib", "+r", "/l", str(root / "o/ld")], check=True)
            check(run(exe, root, "zf_rm -rf o/ld; print $? o/*"), (["0 o/foo"], ""))
            check((root / "p/q/s/keep").read_text(), "keep")


def test_read_only_folders(exe: Path) -> None:
    """読み取り専用の属性が付いたフォルダを消せること。中身があれば、属性を残して断ること。"""
    script = """zf_mkdir -p a t/s full/x; zf_chmod 555 a t/s full; zf_rmdir a; print $?; zf_rm -r t; print $?
zf_rmdir full; print $?; print -r *"""
    with work_dir() as work:
        out, err = run(exe, work, script)
        check(out, ["0", "0", "1", "full"])
        check("directory not empty" in err, True)
        full = Path(work, "full")
        check(full.stat().st_file_attributes & READ_ONLY, READ_ONLY)


def test_folder_in_use_is_kept(exe: Path) -> None:
    """他のプロセスの作業場所になっている読み取り専用のフォルダは消せず、属性も残ること。"""
    with work_dir() as work:
        used = Path(work, "used")
        used.mkdir()
        used.chmod(stat.S_IREAD)
        wait = [sys.executable, "-c", "print(1, flush=True); input()"]
        with subprocess.Popen(
            wait,
            cwd=used,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            creationflags=NO_WINDOW,
        ) as user:
            user.stdout.readline()
            check(run(exe, work, "zf_rmdir used; print $?")[0], ["1"])
            user.communicate(b"\n")
        check(used.stat().st_file_attributes & READ_ONLY, READ_ONLY)


def test_move_onto_read_only(exe: Path) -> None:
    """読み取り専用のファイルへ上書き移動できること。中身のあるフォルダへは移せないこと。"""
    with work_dir() as work:
        script = "print new > n; print old > m; zf_chmod 444 m; zf_mv -f n m; print $? $(<m) *"
        check(run(exe, work, script), (["0 new m"], ""))
        script = "zf_mkdir -p d/x e/y; zf_chmod 555 e; zf_mv -f d e; print *(/) e/*"
        check(run(exe, work, script)[0], ["e e/d e/y"])


def test_chmod_follows_link(exe: Path) -> None:
    """リンクを指定した chmod が、リンク先に効き、時刻を変えないこと。リンク先が無ければ失敗すること。"""
    if not can_symlink("test_chmod_follows_link"):
        return
    script = """: > c; zf_ln -s c l; zf_mkdir d; zf_ln -s d dl; zf_ln -s none gone; zmodload zsh/stat
before=$(zstat +mtime -F %s.%N c); zf_chmod 444 l; print $? $+commands[none]; [[ -w c ]]; print $?
zf_chmod 644 l; [[ -w c ]]; print $?; [[ $(zstat +mtime -F %s.%N c) == $before ]]; print $?
zf_chmod 555 dl; print $?; zf_chmod 644 gone; print $?"""
    with work_dir() as work:
        out, err = run(exe, work, script)
        check(out, ["0 0", "1", "0", "0", "0", "1"])
        check("no such file or directory" in err, True)
        check(Path(work, "d").stat().st_file_attributes & READ_ONLY, READ_ONLY)


def test_tmp_at_drive_root(exe: Path) -> None:
    """TEMP がドライブの直下のとき、/tmp が現在のフォルダではなく直下を指すこと。"""
    drive = os.environ["SYSTEMDRIVE"]
    script = """[[ /tmp -ef $D/ ]]; print $?; [[ /tmp -ef . ]]; print $?; d=/tmp; print -r -- $d(:A)
$PY -c 'import sys;print(sys.argv[1])' /tmp; cd /tmp; print -r -- $PWD $(pwd -P)"""
    with work_dir() as work:
        env = {"TMP": f"{drive}\\", "TEMP": f"{drive}\\", "D": drive}
        out, err = run(exe, work, script, PY=Path(sys.executable).as_posix(), **env)
    root = f"{drive}/"
    check((out, err), (["0", "1", root, root, f"{root} {root}"], ""))


def test_invalid_names_do_not_collide(exe: Path) -> None:
    """UTF-8 として正しくない 1 バイト違いの名前が、同じファイルにならないこと。

    既定の文字コードで読めるかは環境で違う。読めなければ、作るときに失敗すればよい。
    """
    script = r"""for a b in $'\xfe' $'\xff' $'\x83e' $'\x83f' $'\xe9' $'\xe8' $'\x81' $'\x82'; do
  for dir in . /tmp; do
    if print 1 > $dir/v$a && print 2 > $dir/v$b; then print -r -- $(<$dir/v$a) $(<$dir/v$b); else print 1 2; fi 2>/dev/null
  done
done; print -r -- ${(M)$(print -r *)%%*$'\ufffd'*}
# 読めない名前を /tmp に続けても、/tmp そのものを指さないこと
[[ /tmp/$'\x81' -ef /tmp ]]; print $?"""
    with work_dir() as work:
        out, _ = run(exe, work, script, TMP=work, TEMP=work)
    check(out, ["1 2"] * 8 + ["", "1"])


def test_link_to_device(exe: Path) -> None:
    """/dev/null などを指すリンクは作れないと断り、壊れたリンクや NUL という名前のファイルを残さないこと。"""
    script = "for d in null tty stdout zero; do zf_ln -s /dev/$d l; print $?; done; print *(N)"
    with work_dir() as work:
        out, err = run(exe, work, script)
        check((out, err.count("operation not permitted")), (["1"] * 4 + [""], 4))


def test_link_before_folder(exe: Path) -> None:
    """名前の末尾に「/」を付けたリンクは、後から作ったフォルダを指せること。"""
    if not can_symlink("test_link_before_folder"):
        return
    script = """zmodload zsh/stat; zf_ln -s r/new/ l; zstat +link l; zf_mkdir -p r/new; print in > r/new/x
[[ -d l ]]; print $?; print l/*; print $(<l/x); (cd l; print *); zf_rm l; print * r/new/*"""
    with work_dir() as work:
        want = ["r/new/", "0", "l/x", "in", "x", "r r/new/x"]
        check(run(exe, work, script), (want, ""))


def test_move_folder_onto_file(exe: Path) -> None:
    """フォルダを、既にあるファイルやリンクの上へ移そうとすると失敗し、どちらも残ること。"""
    script = """zf_mkdir a into; print in > a/x; print keep > file; print keep > into/a
for to in file into; do zf_mv a $to; print $?; zf_mv -f a $to; print $?; done; print $(<file) $(<into/a) **/*
zf_mv a b; print $? */x"""
    want = ["1"] * 4 + ["keep keep a a/x file into into/a", "0 b/x"]
    with work_dir() as work:
        out, err = run(exe, work, script)
        check((out, err.count("not a directory")), (want, 4))
        make_junction(Path(work, "b"), Path(work, "jb"))
        # リンクそのものを移すときは、行き先のファイルを置き換える
        check(run(exe, work, "zf_mv -f jb file; print $? */x"), (["0 b/x file/x"], ""))
        if can_symlink("test_move_folder_onto_file"):
            Path(work, "link").symlink_to(Path("into/a"))
            check(run(exe, work, "zf_mv -f b link; print $? $(<link)")[0], ["1 keep"])


def test_mkdir_on_share(exe: Path) -> None:
    """mkdir -p が、ネットワーク上のパスでも途中のフォルダを作ること。無い共有では失敗すること。"""
    with work_dir() as work:
        share = share_of(Path(work).resolve())
        if not share:
            print("SKIP test_mkdir_on_share: 管理用の共有を使えない")
            return
        script = "zf_mkdir -p $D/a/b/c; print $?; zf_mkdir -p $D/a/b $D; print $?; print **/*"
        check(run(exe, work, script, D=share), (["0", "0", "a a/b a/b/c"], ""))
        out, err = run(exe, work, "zf_mkdir -p //localhost/no-such-share/a; print $?")
        check((out, "no-such-share': no such file" in err), (["1"], True))


def test_change_time(exe: Path) -> None:
    """ctime が作成時刻ではなく、中身、属性、名前のどれかを最後に変えた時刻であること。"""
    script = """zmodload zsh/stat; print more >> data; zf_chmod 444 mode; zf_mv name name2
print old *(Ncm+60); print new *(cm-60); print oldest *(oc[-1]); zstat +ctime old; exec {fd}<data
[[ $(zstat -f $fd +ctime) == $(zstat +ctime data) ]]; print $?"""
    for legacy in ({}, {"WINZSH_NO_STAT_BY_NAME": "1"}):
        with work_dir() as work:
            for name in ("data", "mode", "name", "old"):
                Path(work, name).write_text(name)
                make_old(Path(work, name))
            want = ["old old", "new data mode name2", "oldest old"]
            want += [str(YEAR_2001), "0"]
            check(run(exe, work, script, **legacy), (want, ""))


def test_times_outside_32_bits(exe: Path) -> None:
    """1970 年より前と 2038 年以降の更新時刻を正しく表示し、混ざっていても正しく並べること。"""
    script = """zmodload zsh/stat; zstat +mtime 1950 1969 2110; [[ 1950 -ot 1969 ]]; print $?; print *(om); print *(Om)
zstat -g -F '%F %T.%3.' +mtime 1950; zstat -g -F '%F %T.%3.' +mtime 1969"""
    want = ["1950 -631152000", "1969 -86401", "2110 4417977600", "0"]
    want += ["2110 now 2001 1969 1950", "1950 1969 2001 now 2110"]
    want += ["1950-01-01 00:00:00.000", "1969-12-30 23:59:59.500"]
    for legacy in ({}, {"WINZSH_NO_STAT_BY_NAME": "1"}):
        with work_dir() as work:
            times = {
                "1950": -631152000,
                "1969": -86400.5,
                "2001": YEAR_2001,
                "now": time.time(),
                "2110": 4417977600,
            }
            for name, when in times.items():
                Path(work, name).touch()
                os.utime(Path(work, name), (when, when))
            check(run(exe, work, script, **legacy), (want, ""))


def set_attributes(path: Path, attributes: int) -> None:
    if not K32.SetFileAttributesW(str(path), attributes):
        raise ctypes.WinError()


def test_overwrite_hidden_file(exe: Path) -> None:
    """隠し属性とシステム属性のあるファイルを上書きでき、属性も残ること。読み取り専用なら断ること。"""
    hidden, system = stat.FILE_ATTRIBUTE_HIDDEN, stat.FILE_ATTRIBUTE_SYSTEM
    script = """print n > h && print n >| s && print n > $L; print $?
zmodload zsh/system; sysopen -w -o creat,trunc -u fd t; print $?; print -u $fd n; print -r -- "$(<h)$(<s)$(<target)$(<t)"
print n > ro; print $? $(<ro)"""
    link = can_symlink("test_overwrite_hidden_file")
    with work_dir() as work:
        names = {"h": hidden, "s": system, "t": hidden, "target": hidden}
        names["ro"] = hidden | READ_ONLY
        for name, attributes in names.items():
            Path(work, name).write_text("old old\n")
            set_attributes(Path(work, name), attributes)
        if link:
            Path(work, "l").symlink_to("target")
        out, err = run(exe, work, script, L="l" if link else "target")
        check(out, ["0", "0", "nnnn", "1 old old"])
        check(err.splitlines()[-1].endswith("permission denied: ro"), True)
        for name, attributes in names.items():
            kept = Path(work, name).stat().st_file_attributes
            check((name, kept & (hidden | system | READ_ONLY)), (name, attributes))


def test_overwrite_keeps_file(exe: Path) -> None:
    """> が同じファイルの長さを 0 にするだけで、拡張属性を消さず、空のファイルでも更新時刻を進めること。"""
    script = """zmodload zsh/attr zsh/stat zsh/system; zsetattr a user.k v; print y > a; print $(zgetattr a user.k) $(<a)
: > empty; print old *(mm+60)
sysopen -r -o creat,trunc -u fd r; print $? $(zstat +size r); sysopen -r -o trunc -u fd r2; print $? $(zstat +size r2)
sysopen -wa -o trunc -u fd w; print -u $fd new; print $? $(<w); sysopen -rw -o creat,trunc -u fd made; print $? $(zstat +size made)
print x > nul; print $?"""
    with work_dir() as work:
        for name in ("a", "r", "r2", "w"):
            Path(work, name).write_text("old old\n")
        for name in ("empty", "still"):
            Path(work, name).touch()
            make_old(Path(work, name))
        want = ["v y", "old still", "0 0", "0 0", "0 new", "0 0", "0"]
        check(run(exe, work, script), (want, ""))


def test_append_after_truncation(exe: Path) -> None:
    """sysopen で追記と切り詰めを併せて指定すると、空にしてから、書くたびに末尾へ足すこと。"""
    script = """zmodload zsh/system
for o in -a -wa -rwa; do for t in trunc creat,trunc; do
  print old > f; sysopen $o -o $t -u fd f; print -n "$? "; print -u $fd one; print other >> f; print -u $fd two; exec {fd}>&-
  print $(<f)
done; done"""
    with work_dir() as work:
        check(run(exe, work, script), (["0 one other two"] * 6, ""))


def test_nofollow_refuses_links(exe: Path) -> None:
    """sysopen の nofollow が、リンクを断り、リンク先にも触れないこと。リンクでなければ開けること。"""
    script = """zmodload zsh/system
for f in $=LINKS; do for o in -r -w -rw -wa "-w -o trunc" "-w -o creat,trunc" "-r -o creat"; do
sysopen $=o -o nofollow -u fd $f; print -n "$? "; done; done 2>errors; print; print ${#${(M)${(f)"$(<errors)"}:#*too many levels of symbolic links}}
sysopen -r -o nofollow -u fd file; print $? $(cat <&$fd); sysopen -r -o nofollow -u fd d; print $?
sysopen -w -o nofollow,creat,trunc -u fd file; print $?; print -u $fd new; sysopen -w -o nofollow,creat -u fd made; print $?; print $(<file) *(N@)"""
    link = can_symlink("test_nofollow_refuses_links")
    with work_dir() as work:
        Path(work, "d").mkdir()
        for name in ("file", "target"):
            Path(work, name).write_text(name)
        make_junction(Path(work, "d"), Path(work, "junction"))
        links = ["junction"]
        if link:
            make_symlink(Path(work, "d"), Path(work, "to_d"))
            Path(work, "to_file").symlink_to("target")
            Path(work, "to_none").symlink_to("none")
            links += ["to_d", "to_file", "to_none"]
        out, err = run(exe, work, script, LINKS=" ".join(links))
        count = 7 * len(links)
        want = [" ".join(["2"] * count), str(count), "0 file", "0", "0", "0"]
        want.append(" ".join(["new", *links]))
        check(([line.rstrip() for line in out], err), (want, ""))
        check(
            (Path(work, "target").read_text(), Path(work, "none").exists()),
            ("target", False),
        )


def test_folder_in_the_way(exe: Path) -> None:
    """フォルダへ書こうとしたときと、パスの途中がファイルのときに、原因の分かるエラーを出すこと。"""
    script = "print x > d; print x >> d; print x > f/x; : < f/x/y; cd f/x; cd nodir/x; print x > nodir/x"
    with work_dir() as work:
        Path(work, "d").mkdir()
        Path(work, "f").touch()
        _, err = run(exe, work, script)
        want = ["is a directory: d"] * 2
        want += [f"not a directory: {path}" for path in ("f/x", "f/x/y", "f/x")]
        want += ["no such file or directory: nodir/x"] * 2
        check([": ".join(e.split(": ")[-2:]) for e in err.splitlines()], want)


def test_exclusive_create(exe: Path) -> None:
    """O_EXCL は、フォルダと、行き先の無いリンクも「既にある」として断ること。"""
    script = """zmodload zsh/system
for f in dir link; do sysopen -w -o creat,excl -u fd $f; print $f $?; done"""
    with work_dir() as work:
        Path(work, "dir").mkdir()
        if can_symlink("test_exclusive_create"):
            Path(work, "link").symlink_to("none")
        else:
            Path(work, "link").touch()
        out, err = run(exe, work, script)
        check((out, err.count("file exists")), (["dir 2", "link 2"], 2))
        check(Path(work, "none").exists(), False)


@contextlib.contextmanager
def being_deleted(path: Path) -> Iterator[None]:
    """path を消している途中にする。抜けるまでは、名前が残ったまま、開くことも作ることもできない。"""
    path.touch()
    with opened(path, DELETE) as handle:
        set_info(handle, FILE_DISPOSITION_INFO, (ctypes.c_byte * 1)(1))
        yield


def test_name_being_deleted(exe: Path) -> None:
    """消している途中の名前は、もう無いものとみなすこと。O_EXCL は、消え終わるのを待って作ること。"""
    create = "zmodload zsh/system; print ready; sysopen -w -o creat,excl -u fd going; print $?"
    with work_dir() as work:
        going = Path(work, "going")
        with being_deleted(going):
            for legacy in ({}, {"WINZSH_NO_STAT_BY_NAME": "1"}):
                _, err = run(exe, work, "zmodload zsh/stat; zstat -L going", **legacy)
                check("no such file or directory" in err, True)
            # 消え終わらなければ諦めること
            out, err = run(exe, work, create)
            check((out, "permission denied" in err), (["ready", "2"], True))
        with being_deleted(going):
            creator = subprocess.Popen(
                [str(exe), "-fc", create],
                cwd=work,
                stdout=subprocess.PIPE,
                encoding="utf-8",
                creationflags=NO_WINDOW,
            )
            check(creator.stdout.readline(), "ready\n")
            time.sleep(0.2)
        check((creator.communicate(timeout=60)[0], going.exists()), ("0\n", True))


def save_history(exe: Path, work: str, name: str, count: int) -> subprocess.Popen:
    """履歴を 1 行ずつ、count 回に分けて共通の履歴ファイル h に書く zsh を起動する。"""
    script = f"HISTFILE=h HISTSIZE=999 SAVEHIST=999; for i in {{1..{count}}}; do print -s {name} $i; fc -AI; done"
    return subprocess.Popen(
        [str(exe), "-fic", script],
        cwd=work,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        encoding="utf-8",
        creationflags=NO_WINDOW,
    )


def test_history_is_shared(exe: Path) -> None:
    """2 つの zsh が同じ履歴ファイルへ同時に書いても、失敗せず、1 行も失われないこと。"""
    with work_dir() as work:
        writers = [save_history(exe, work, name, 40) for name in "ab"]
        check([writer.communicate(timeout=60)[0] for writer in writers], ["", ""])
        want = sorted(f"{name} {i}" for name in "ab" for i in range(1, 41))
        check(sorted(Path(work, "h").read_text().splitlines()), want)
        check(os.listdir(work), ["h"])


def test_history_lock_being_deleted(exe: Path) -> None:
    """ロックがいつまでも消え終わらないとき、履歴の保存を諦めて、終われること。"""
    with work_dir() as work:
        with being_deleted(Path(work, "h.LOCK")):
            out, _ = save_history(exe, work, "a", 1).communicate(timeout=60)
            check("locking failed for h: permission denied" in out, True)
        check(save_history(exe, work, "b", 1).communicate(timeout=60)[0], "")
        check(Path(work, "h").read_text(), "b 1\n")


def test_stale_history_lock(exe: Path) -> None:
    """以前の版が残した、行き先の無いリンクのロックがあっても、履歴を保存できること。"""
    if not can_symlink("test_stale_history_lock"):
        return
    with work_dir() as work:
        lock = Path(work, "h.LOCK")
        lock.symlink_to("/pid-1/host-x")
        make_old(lock)
        check(save_history(exe, work, "a", 1).communicate(timeout=60)[0], "")
        check(Path(work, "h").read_text(), "a 1\n")
        check(os.listdir(work), ["h"])


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    exe, failed = Path(args.exe).resolve(), 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or args.k not in name:
            continue
        try:
            test(exe)
            print(f"PASS files {name}")
        except (AssertionError, OSError, subprocess.TimeoutExpired) as err:
            failed += 1
            print(f"FAIL files {name}: {err}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
