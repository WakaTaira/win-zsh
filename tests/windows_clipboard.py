#!/usr/bin/env python3
"""/dev/clipboard を検査する。利用者のクリップボードには触れない (offscreen.py)。

使い方:
    python tests/windows_clipboard.py [zsh.exe のパス] [-k 部分一致]
"""

from __future__ import annotations

import argparse
import ctypes
import functools
import os
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from collections.abc import Iterator
from contextlib import contextmanager
from ctypes import wintypes
from pathlib import Path

from peer import work_dir

from offscreen import ensure_offscreen
from test_compat import find_msys_bin

ROOT = Path(__file__).resolve().parent.parent
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
CF_UNICODETEXT, CF_DIB, CF_DIBV5 = 13, 8, 17
PRELUDE = 'C=/dev/clipboard; show() { print -r -- "[$(<$C)] $?" }\n'

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.GlobalAlloc.restype = kernel32.GlobalLock.restype = ctypes.c_void_p
kernel32.GlobalAlloc.argtypes = [wintypes.UINT, ctypes.c_size_t]
kernel32.GlobalLock.argtypes = kernel32.GlobalUnlock.argtypes = [ctypes.c_void_p]
kernel32.GlobalSize.argtypes = [ctypes.c_void_p]
kernel32.GlobalSize.restype = ctypes.c_size_t
user32.GetClipboardData.restype = ctypes.c_void_p
user32.SetClipboardData.argtypes = [wintypes.UINT, ctypes.c_void_p]
user32.SetClipboardData.restype = ctypes.c_void_p
user32.CreateWindowExW.restype = ctypes.c_void_p
user32.CreateWindowExW.argtypes = [
    wintypes.DWORD,
    wintypes.LPCWSTR,
    wintypes.LPCWSTR,
    wintypes.DWORD,
    *([ctypes.c_int] * 4),
    *([ctypes.c_void_p] * 4),
]
user32.OpenClipboard.argtypes = user32.DestroyWindow.argtypes = [ctypes.c_void_p]


def check(actual: object, expected: object) -> None:
    if actual != expected:
        raise AssertionError(f"期待 {expected!r}、実際 {actual!r}")


msys_bin = functools.cache(find_msys_bin)


def environment() -> dict[str, str]:
    """台本の sort などが Windows 付属の同名のコマンドにならないよう、MSYS 製を先に探させる。"""
    return os.environ | {"PATH": f"{msys_bin()}{os.pathsep}{os.environ['PATH']}"}


def run(exe: Path, script: str, cwd: str | None = None) -> str:
    """script を実行し、標準出力と標準エラー出力をまとめて返す。"""
    with work_dir() as work:
        path = Path(work, "t.zsh")
        path.write_text(PRELUDE + script, "utf-8", newline="\n")
        done = subprocess.run(
            [str(exe), "-f", path.as_posix()],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            cwd=cwd or work,
            env=environment(),
            timeout=60,
            creationflags=NO_WINDOW,
        )
        out = done.stdout.decode("utf-8", "replace").replace(
            path.as_posix() + ":", "t:"
        )
    return out


def message_window() -> int:
    return user32.CreateWindowExW(0, "STATIC", "", 0, 0, 0, 0, 0, -3, None, None, None)


@contextmanager
def opened_clipboard() -> Iterator[None]:
    """クリップボードを開く。メッセージを処理しないウィンドウを所有者に残すと、次の書き手が 5 秒待たされるため消す。"""
    window = message_window()
    deadline = time.monotonic() + 5
    while not user32.OpenClipboard(window):
        if time.monotonic() > deadline:
            raise AssertionError("クリップボードを開けない")
        time.sleep(0.01)
    try:
        yield
    finally:
        user32.CloseClipboard()
        user32.DestroyWindow(window)


def set_raw(items: dict[int, bytes]) -> None:
    """他のプログラムが書いた状態を作る。"""
    with opened_clipboard():
        user32.EmptyClipboard()
        for fmt, data in items.items():
            handle = kernel32.GlobalAlloc(2, len(data))
            ctypes.memmove(kernel32.GlobalLock(handle), data, len(data))
            kernel32.GlobalUnlock(handle)
            assert user32.SetClipboardData(fmt, handle)


def get_raw(fmt: int) -> bytes | None:
    with opened_clipboard():
        handle = user32.GetClipboardData(fmt)
        if not handle:
            return None
        size = kernel32.GlobalSize(handle)
        data = ctypes.string_at(kernel32.GlobalLock(handle), size)
        kernel32.GlobalUnlock(handle)
    return data


def make_png(width: int, height: int, pixel, noise: bool = False) -> bytes:
    if noise:
        row = width * 4
        body = os.urandom(row * height)
        rows = (body[i : i + row] for i in range(0, len(body), row))
    else:
        rows = (
            b"".join(bytes(pixel(x, y)) for x in range(width)) for y in range(height)
        )
    raw = b"".join(b"\0" + r for r in rows)

    def chunk(kind: bytes, data: bytes) -> bytes:
        crc = struct.pack(">I", zlib.crc32(kind + data))
        return struct.pack(">I", len(data)) + kind + data + crc

    head = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", head)
        + chunk(b"IDAT", zlib.compress(raw, 1))
        + chunk(b"IEND", b"")
    )


def png_to_dib_pixels(png: bytes) -> tuple[int, int, set[tuple[int, ...]]]:
    """幅・高さと、使われている画素 (B, G, R, A) の種類を返す。"""
    work = Path(tempfile.gettempdir(), f"winzsh-test-{os.getpid()}.png")
    work.write_bytes(png)
    gdiplus, image = ctypes.WinDLL("gdiplus"), ctypes.c_void_p()
    token, startup = ctypes.c_size_t(), (ctypes.c_uint64 * 3)(1, 0, 0)
    gdiplus.GdiplusStartup(ctypes.byref(token), startup, None)
    check(gdiplus.GdipCreateBitmapFromFile(str(work), ctypes.byref(image)), 0)
    width, height, argb = wintypes.UINT(), wintypes.UINT(), wintypes.DWORD()
    gdiplus.GdipGetImageWidth(image, ctypes.byref(width))
    gdiplus.GdipGetImageHeight(image, ctypes.byref(height))
    pixels = set()
    for y in range(height.value):
        for x in range(width.value):
            gdiplus.GdipBitmapGetPixel(image, x, y, ctypes.byref(argb))
            pixels.add(tuple(struct.pack("<I", argb.value)))
    gdiplus.GdipDisposeImage(image)
    work.unlink()
    return width.value, height.value, pixels


def sample_pixel(x: int, y: int) -> tuple[int, int, int, int]:
    return x * 40, y * 80, 200, 255 if x else 100


def test_background_write_outlives_shell(exe: Path) -> None:
    """起動した zsh が先に終わっても、背景のジョブが書いた内容が反映されること。"""
    for script, expected in (
        ("{ sleep 0.3; print -n bg } > $C &", "bg"),
        ("exec > $C; print -n main; (sleep 0.3; print -n sub) &", "mainsub"),
    ):
        run(exe, "print -n base > $C")
        # 残るジョブが作業フォルダを使い続けるため、消さないフォルダで動かす
        run(exe, script, tempfile.gettempdir())
        time.sleep(1.5)
        check(run(exe, 'print -rn -- "$(<$C)"'), expected)


def test_text_round_trip(exe: Path) -> None:
    """書いた UTF-8 がそのまま読め、他のアプリには CRLF の UTF-16 として見えること。"""
    out = run(exe, "print -n '日本語😀\\nb' > $C; print $?; show")
    check(out, "0\n[日本語😀\nb] 0\n")
    raw = get_raw(CF_UNICODETEXT) or b""
    check(raw.decode("utf-16-le").split("\0")[0], "日本語😀\r\nb")
    set_raw({CF_UNICODETEXT: "x\r\ny\rz\r\n\0ゴミ".encode("utf-16-le")})
    check(run(exe, "v=$(<$C); [[ $v == $'x\\ny\\rz' ]]; print $?"), "0\n")


def test_text_from_every_context(exe: Path) -> None:
    """組み込み・外部プログラム・サブシェル・パイプのどれからでも、書いた直後に読めること。"""
    script = """
print a > $C; show
printf 'b\\n' | tr b c > $C; show
( print d > $C ); show
: | { print e > $C }; show
{ print 1; print 2 | cat; ( print 3 ) } > $C; show
print -l c b a > $C; sort < $C > $C; print $?; show
print more >> $C; show
while read -r l; do print -n "<$l>"; done < $C; print
$ZSH_ARGZERO -fc 'print nested' > $C 2>/dev/null || print nested > $C; show
setopt noclobber; print n > $C; show
"""
    check(
        run(exe, script).split("\n")[:-1],
        "[a] 0|[c] 0|[d] 0|[e] 0|[1|2|3] 0|0|[a|b|c] 0|[a|b|c|more] 0|<a><b><c><more>|[nested] 0|[n] 0".split(
            "|"
        ),
    )


def test_commit_on_last_close(exe: Path) -> None:
    """複製や子が残る間は反映されず、最後の 1 つを閉じたときに反映されること。"""
    script = """
print old > $C; exec {f}>$C {g}>&$f; print -u $f new; exec {f}>&-; show; exec {g}>&-; show
{ print held; { sleep 1; print -n late } & } > $C; show; wait; show
"""
    check(
        run(exe, script).split("\n")[:-1],
        ["[old] 0", "[new] 0", "[new] 0", "[held", "late] 0"],
    )


def test_errors(exe: Path) -> None:
    """形式が無い、内容が不正などのときに、空や成功にならず元の内容も壊さないこと。"""
    script = """
print keep > $C
x=$(<$C/png) 2>/dev/null; print png $?
print bad > $C/png; print $?; ( print bad > $C/png ); print $?
print bad | cat > $C/png; print $?
{ print bad } > $C/png || print or
printf '\\xff\\xfe' > $C; print $?; printf 'a\\0b' > $C; print $?
print /no/such/file > $C/files; print $?
{ print x >> $C/png } 2>/dev/null; print $?
{ print x > $C/formats } 2>/dev/null; print $?
{ : > $C/other } 2>/dev/null; print $?
[[ -e $C && -e $C/png && ! -e $C/other ]]; print $?
show; : > $C; print $?; { : < $C } 2>/dev/null; print $?
"""
    png, text = (
        "zsh: /dev/clipboard: not a PNG image",
        "zsh: /dev/clipboard: not valid UTF-8 text",
    )
    expected = ["png 1", png, "1", png, "1", png, "1", png, "or", text, "1", text, "1"]
    expected += ["zsh: /dev/clipboard: no such file in the list", "1"]
    expected += ["1", "1", "1", "0", "[keep] 0", "0", "1"]
    check(run(exe, script).split("\n")[:-1], expected)


def test_png_round_trip(exe: Path) -> None:
    """PNG のバイト列が変わらず、普通のアプリ向けの DIB も正しい画素になること。"""
    png = make_png(5, 3, sample_pixel)
    with work_dir() as work:
        Path(work, "a.png").write_bytes(png)
        script = "cat a.png > $C/png; print $?; cat < $C/png > b.png; print $?; cat < $C/formats | head -2"
        check(run(exe, script, work).split(), ["0", "0", "PNG", "CF_DIBV5"])
        check(Path(work, "b.png").read_bytes(), png)
    dib = get_raw(CF_DIBV5) or b""
    size, width, height, _, bits = struct.unpack("<IiiHH", dib[:16])
    check((size, width, height, bits), (124, 5, 3, 32))
    for y in range(3):
        for x in range(5):
            at = size + ((2 - y) * 5 + x) * 4
            r, g, b, a = sample_pixel(x, y)
            check(tuple(dib[at : at + 4]), (b, g, r, a))


def test_png_from_bitmap(exe: Path) -> None:
    """PNG 形式を置かないアプリの画像も、PNG として読めること。"""
    v5 = struct.pack("<IiiHHI", 124, 2, 2, 1, 32, 3)
    v5 += struct.pack("<IiiII", 16, 0, 0, 0, 0)
    v5 += struct.pack("<IIII", 0xFF0000, 0xFF00, 0xFF, 0xFF000000)
    v5 += b"BGRs".ljust(4) + bytes(124 - 60)
    alpha = v5 + bytes([1, 2, 3, 128] * 4)
    opaque = v5 + bytes([1, 2, 3, 0] * 4)
    rgb = struct.pack("<IiiHHIIiiII", 40, 3, 2, 1, 24, 0, 0, 0, 0, 0, 0)
    rgb += bytes([9, 8, 7] * 3 + [0] * 3) * 2
    palette = struct.pack("<IiiHHIIiiII", 40, 9, -2, 1, 8, 0, 0, 0, 0, 2, 0)
    palette += bytes([0, 0, 0, 0, 255, 0, 0, 0]) + bytes(24)
    xrgb = struct.pack("<IiiHHIIiiII", 40, 2, 2, 1, 32, 0, 0, 0, 0, 0, 0)
    xrgb += bytes([1, 2, 3, 0] * 4)
    cases = [
        (CF_DIB, xrgb, (2, 2, {(1, 2, 3, 255)})),
        (CF_DIBV5, alpha, (2, 2, {(1, 2, 3, 128)})),
        (CF_DIBV5, opaque, (2, 2, {(1, 2, 3, 255)})),
        (CF_DIB, rgb, (3, 2, {(9, 8, 7, 255)})),
        (CF_DIB, palette, (9, 2, {(0, 0, 0, 255)})),
    ]
    for fmt, data, expected in cases:
        set_raw({fmt: data})
        with work_dir() as work:
            check(run(exe, "cat < $C/png > a.png; print $?", work), "0\n")
            check(png_to_dib_pixels(Path(work, "a.png").read_bytes()), expected)
    for broken in (rgb[:50], rgb[:4] + b"\xff\xff\xff\x7f" + rgb[8:]):
        set_raw({CF_DIB: broken})
        check(run(exe, "{ : < $C/png } 2>/dev/null; print $?"), "1\n")


def test_large_image(exe: Path) -> None:
    """数十 MB の画像を往復できること。"""
    png = make_png(3000, 2500, None, noise=True)
    with work_dir() as work:
        Path(work, "a.png").write_bytes(png)
        start = time.monotonic()
        check(run(exe, "cat a.png > $C/png; print $?", work), "0\n")
        middle = time.monotonic()
        check(run(exe, "cat < $C/png > b.png; print $?", work), "0\n")
        end = time.monotonic()
        assert Path(work, "b.png").read_bytes() == png, "内容が違う"
        print(
            f"  {len(png) >> 20} MB 書き込み {middle - start:.1f} 秒、読み取り {end - middle:.1f} 秒"
        )


def test_html_and_files(exe: Path) -> None:
    """HTML の断片とファイルの一覧を読み書きできること。"""
    with work_dir() as work:
        Path(work, "日本 語.txt").touch()
        script = """
print -n '<b>日本</b>' > $C/html; print $?; print -r -- "$(<$C/html)"
print -l '日本 語.txt' . > $C/files; print $?
for f in ${(f)"$(<$C/files)"}; do print -r -- ${f:t} $f(:q); [[ $f -ef '日本 語.txt' ]] && print same; done
"""
        script = script.replace(" $f(:q)", "")
        name = Path(work).resolve().name
        out = run(exe, script, work).split("\n")[:-1]
    check(out, ["0", "<b>日本</b>", "0", "日本 語.txt", "same", name])
    raw = get_raw(user32.RegisterClipboardFormatW("Preferred DropEffect"))
    check((raw or b"")[:4], b"\1\0\0\0")


def test_argument_of_native_program(exe: Path) -> None:
    """外部プログラムの引数でも読み書きでき、一時ファイルを残さないこと。"""
    png = make_png(4, 4, sample_pixel)
    script = """
print one > $C; "$PY" -c 'import sys;print(open(sys.argv[1]).read().strip(),end="")' $C
"$PY" -c 'import sys;open(sys.argv[1],"w").write("two")' $C; print $?; show
( "$PY" -c 'import sys;open(sys.argv[1],"a").write("+")' $C ) | cat; show
"$PY" -c 'import sys,shutil;shutil.copy(sys.argv[1],sys.argv[2])' a.png $C/png; print $?
"$PY" -c 'import sys;sys.exit(open(sys.argv[1],"rb").read()!=open("a.png","rb").read())' $C/png; print $?
"$PY" -c 'import sys,os;sys.exit(3 if os.path.exists(sys.argv[1]) else 4)' $C; print $?
"$PY" -c 'import sys;open(sys.argv[1],"w").write("bad")' $C/png; print $?
print ${#${(@M)$(print -l /tmp/winzsh-clip-*(N)):#*-clip-*}}
"""
    os.environ["PY"] = Path(sys.executable).as_posix()
    with work_dir() as work:
        Path(work, "a.png").write_bytes(png)
        os.environ["TMP"] = os.environ["TEMP"] = work
        out = run(exe, script, work).split("\n")[:-1]
    check(
        out,
        "one0|[two] 0|[two+] 0|0|0|4|zsh: /dev/clipboard: not a PNG image|1|0".split(
            "|"
        ),
    )


def hold_clipboard(
    seconds: float, release: threading.Event | None = None
) -> threading.Thread:
    """別のプログラムがクリップボードを開いたままにしている状態を作る。release を渡せば、その時点で閉じる。"""
    ready, release = threading.Event(), release or threading.Event()

    def hold() -> None:
        with opened_clipboard():
            ready.set()
            release.wait(seconds)

    thread = threading.Thread(target=hold)
    thread.start()
    ready.wait()
    return thread


def test_busy_clipboard(exe: Path) -> None:
    """他のプログラムが開いている間は待ち、長引けば固まらずに失敗すること。"""
    holder = hold_clipboard(1)
    check(run(exe, "print waited > $C; print $?; show"), "0\n[waited] 0\n")
    holder.join()
    holder = hold_clipboard(2)
    script = "( print lost > $C ) & sleep 0.7; kill -TERM $!; wait $!; print $?"
    check(run(exe, script), "143\n")
    holder.join()
    release = threading.Event()
    holder = hold_clipboard(30, release)
    out = run(exe, "print lost > $C; print $?")
    held = holder.is_alive()
    release.set()
    check(out, "zsh: /dev/clipboard: clipboard is in use by another program\n1\n")
    check(held, True)
    holder.join()
    check(run(exe, "show"), "[waited] 0\n")


def test_unresponsive_owner(exe: Path) -> None:
    """内容を後から作る約束のまま応答しないプログラムがあっても、中断できること。"""
    done, ready = threading.Event(), threading.Event()

    def own() -> None:
        assert user32.OpenClipboard(message_window())
        user32.EmptyClipboard()
        user32.SetClipboardData(CF_UNICODETEXT, None)
        user32.CloseClipboard()
        ready.set()
        done.wait()

    thread = threading.Thread(target=own, daemon=True)
    thread.start()
    assert ready.wait(10), "クリップボードを開けない"
    start = time.monotonic()
    out = run(exe, "( : < $C ) & sleep 1; kill -TERM $!; wait $!; print $?")
    done.set()
    thread.join()
    check(out, "143\n")
    assert time.monotonic() - start < 10, "中断できない"


def run_inside(exe: Path, pattern: str) -> int:
    failed = 0
    for name, test in list(globals().items()):
        if not name.startswith("test_") or pattern not in name:
            continue
        try:
            test(exe)
            print(f"PASS {name}", flush=True)
        except (
            AssertionError,
            ValueError,
            OSError,
            struct.error,
            subprocess.TimeoutExpired,
        ) as err:
            failed += 1
            print(f"FAIL {name}: {err}", flush=True)
    return 1 if failed else 0


def run_all(exe: Path, pattern: str = "") -> tuple[int, str]:
    """このスクリプトを別プロセスで動かし、終了コードと出力を返す。呼び出し元と同じく、画面の外で動く。"""
    done = subprocess.run(
        [sys.executable, "-X", "utf8", __file__, str(exe), "-k", pattern],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=300,
        creationflags=NO_WINDOW,
    )
    return done.returncode, done.stdout.decode("utf-8", "replace")


def main() -> int:
    ensure_offscreen()
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("-k", default="")
    args = parser.parse_args()
    return run_inside(Path(args.exe).resolve(), args.k)


if __name__ == "__main__":
    sys.exit(main())
