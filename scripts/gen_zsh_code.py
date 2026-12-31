#!/usr/bin/env python3
"""
gen_zsh_code.py - autoconf / awk / sed / sh 不要の本家 zsh コード生成エンジン

生成対象:
1. 全 .c ファイルのシンボルプロトタイプ (.epro / .pro) — Src/makepro.awk 完全互換
2. 各有効モジュールのモジュールヘッダ (<mdd>.mdh)
3. ZLE ウィジェット定義 (thingies.list, widgets.list, zle_things.h, zle_widget.h)
4. シグナル名テーブル (signames.c, sigcount.h)
5. エラー名テーブル (errnames.c, errcount.h)
6. 静的リンクモジュール登録コード (bltinmods.list, zshxmods.h, zshpaths.h, version.h, patchlevel.h)
7. CMake 取り込み用ソース一覧 (generated_sources.cmake) および share/zsh (付属関数、台本、説明) の配置
"""

from __future__ import annotations
import argparse
import re
import subprocess
import sys
from pathlib import Path

from gen_help import help_topics

# サードパーティ外部Cライブラリ依存やLinux固有カーネル機能モジュールのみ除外。
# ビルドの構成によって外すものは --exclude で受け取る
EXCLUDED_MODULES = {
    "zsh/cap",  # sys/capability.h (Linux POSIX.1e capabilities)
    "zsh/curses",  # 外部 libncursesw GUI ウィジェット
    "zsh/db/gdbm",  # 外部 libgdbm
    "zsh/example",  # サンプルモジュール
}


def write_if_changed(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        try:
            if path.read_text(encoding="utf-8") == content:
                return
        except Exception:
            pass
    path.write_text(content, encoding="utf-8", newline="\n")


def q_mod_name(name: str) -> str:
    return name.replace("Q", "Qq").replace("_", "Qu").replace("/", "Qs")


# --- 1. makepro.awk 完全互換トランスレータ ---
RE_BLOCK_COMMENT = re.compile(r"/\*([^*]|\*+[^*/])*\*+/")
RE_FUNC_END = re.compile(r"\) *(?:VA_DCL )*[{].*$")
RE_TERM = re.compile(r" *[{;].*$")
RE_BOUNDARY_1 = re.compile(r"([^_0-9A-Za-z ])([_0-9A-Za-z])")
RE_BOUNDARY_2 = re.compile(r"([_0-9A-Za-z])([^_0-9A-Za-z ])")
RE_TRAIL_PARENS = re.compile(r"\([^()]*\)$")
RE_PARAM_COMMA = re.compile(r"( _ \(\([^,()]*),")
RE_PARAM_CLOSE = re.compile(r" _ \(\(([^,()]*)\)\)")
RE_PLAIN_PARENS = re.compile(r"\(([^,()]*)\)")
RE_DTYPE = re.compile(
    r"^((?:(?:const|enum|mod_export|static|struct|union|volatile) +)*"
    r"(?:(?:(?:char|double|float|int|long|short|signed|unsigned|void) +)+|[_0-9A-Za-z]+ +)"
    r"(?:(?:const|static) +)*)"
)
RE_DCL_PREFIX = re.compile(r"^(?:[^_0-9A-Za-z]| const )*")
RE_DCL_NAME = re.compile(r"^(.*@\+[_0-9A-Za-z]+)")
RE_SPACE_TRIM_1 = re.compile(r"([^_0-9A-Za-z]) (.)")
RE_SPACE_TRIM_2 = re.compile(r"(.) ([^_0-9A-Za-z])")


def generate_pro_for_c_file(c_path: Path, subdir: str) -> tuple[str, str]:
    stem = c_path.stem
    guard_name = f"{subdir}_{stem}".replace("/", "_")

    e_lines = [
        "/* Generated automatically */",
        f"#ifndef have_{guard_name}_globals",
        f"#define have_{guard_name}_globals",
        "",
    ]
    l_lines = ["/* Generated automatically */"]

    raw_lines = c_path.read_text(encoding="utf-8", errors="replace").splitlines()
    n = len(raw_lines)
    i = 0

    while i < n:
        if raw_lines[i].strip() != "/**/":
            i += 1
            continue
        i += 1
        line = ""
        isfunc = False
        aborted_preproc = False

        while i < n:
            cur = raw_lines[i]
            i += 1
            if line == "" and re.match(r"^[ \t]*#", cur):
                e_lines.append(cur)
                l_lines.append(cur)
                aborted_preproc = True
                break
            cur = cur.replace("\t", " ")
            line = line + " " + cur
            line = RE_BLOCK_COMMENT.sub(" ", line)
            if "/*" in line:
                continue
            if RE_FUNC_END.search(line):
                isfunc = True
            new_line, subs = RE_TERM.subn("", line, count=1)
            if subs > 0:
                line = new_line
                break

        if aborted_preproc or not line.strip():
            continue

        if "VA_ALIST" not in line:
            while True:
                m1 = RE_BOUNDARY_1.search(line)
                if m1:
                    line = line[: m1.start() + 1] + " " + line[m1.start() + 1 :]
                    continue
                m2 = RE_BOUNDARY_2.search(line)
                if m2:
                    line = line[: m2.start() + 1] + " " + line[m2.start() + 1 :]
                    continue
                break

        line = re.sub(r" _ +", " _ ", line)
        while True:
            if isfunc and RE_TRAIL_PARENS.search(line):
                m = RE_TRAIL_PARENS.search(line)
                assert m is not None
                line = line[: m.start()] + " _ (" + line[m.start() :] + ")"
            elif RE_PARAM_COMMA.search(line):
                line = RE_PARAM_COMMA.sub(r"\1@!", line, count=1)
            elif RE_PARAM_CLOSE.search(line):
                line = RE_PARAM_CLOSE.sub(r"@{\1@}", line, count=1)
            elif RE_PLAIN_PARENS.search(line):
                line = RE_PLAIN_PARENS.sub(r"@<\1@>", line, count=1)
            else:
                break

        line = line.lstrip(" ")
        m_dt = RE_DTYPE.match(line)
        if not m_dt:
            continue
        dtype = m_dt.group(1).rstrip(" ")
        locality = "L" if (" static " in f" {dtype} ") else "E"
        rest = line[m_dt.end() :] + ","

        if "VA_ALIST" in rest:
            rest = (
                rest.replace("@{", "((")
                .replace("@}", "))")
                .replace("@<", "(")
                .replace("@>", ")")
                .replace("@!", ",")
            )
            rest = re.sub(r",$", ";", rest)
            dt_out = dtype.replace("mod_export", "mod_import_function")
            rest = rest.replace("VA_ALIST", "VA_ALIST_PROTO")
            rest = rest.replace(" VA_DCL", "", 1)
            if locality == "E":
                dt_out = "extern " + dt_out
            out_decl = f"{dt_out} {rest}"
            if locality == "E":
                e_lines.append(out_decl)
            else:
                l_lines.append(out_decl)
        else:
            while rest:
                m_part = re.match(r"^([^,]*),", rest)
                if not m_part:
                    break
                dcltor = m_part.group(1)
                rest = rest[m_part.end() :]
                if not dcltor.strip():
                    continue
                dcltor = re.sub(r"=.*$", "", dcltor)
                mp = RE_DCL_PREFIX.match(dcltor)
                plen = mp.end() if mp else 0
                dcltor = dcltor[:plen] + "@+" + dcltor[plen:]
                mn = RE_DCL_NAME.match(dcltor)
                if mn:
                    nlen = mn.end()
                    dcltor = dcltor[:nlen] + "@-" + dcltor[nlen:]
                dcltor = (
                    dcltor.replace("@{", " (")
                    .replace("@}", ")")
                    .replace("@<", "(")
                    .replace("@>", ")")
                    .replace("@!", ",")
                )
                dcl = f"{dtype} {dcltor};"
                if locality == "E":
                    dcl = "extern " + dcl
                if isfunc:
                    dcl = f" {dcl} ".replace(
                        " mod_export ", " mod_import_function "
                    ).strip()
                else:
                    dcl = f" {dcl} ".replace(
                        " mod_export ", " mod_import_variable "
                    ).strip()
                dcl = dcl.replace("@+", "").replace("@-", "")
                dcl = re.sub(r" +", " ", dcl)
                while True:
                    mt1 = RE_SPACE_TRIM_1.search(dcl)
                    if mt1:
                        dcl = dcl[: mt1.start() + 1] + dcl[mt1.start() + 2 :]
                        continue
                    mt2 = RE_SPACE_TRIM_2.search(dcl)
                    if mt2:
                        dcl = dcl[: mt2.start() + 1] + dcl[mt2.start() + 2 :]
                        continue
                    break
                if locality == "E":
                    e_lines.append(dcl)
                else:
                    l_lines.append(dcl)

    e_lines.append("")
    e_lines.append(f"#endif /* !have_{guard_name}_globals */")
    return "\n".join(e_lines) + "\n", "\n".join(l_lines) + "\n"


# --- 2. .mdd パーサ ---
def parse_mdd(mdd_path: Path, src_root: Path) -> dict:
    txt = mdd_path.read_text(encoding="utf-8", errors="replace")
    # :<<\Make 以降を除去
    txt = re.split(r"^ *: *<< *\\Make *$", txt, flags=re.M)[0]

    def extract_var(key: str) -> str:
        m = re.search(
            rf'^{key}=(?:"([^"]*)"|\'([^\']*)\'|([^\n#]*))', txt, flags=re.M | re.S
        )
        if not m:
            return ""
        val = (
            m.group(1)
            if m.group(1) is not None
            else (m.group(2) if m.group(2) is not None else m.group(3))
        )
        return re.sub(r"\\\n", " ", val).strip()

    rel_dir = mdd_path.parent.relative_to(src_root.parent).as_posix()
    name = extract_var("name")
    objects = [
        o.replace(".o", ".c")
        for o in extract_var("objects").split()
        if o.endswith(".o")
    ]
    headers = extract_var("headers").split()
    moddeps = extract_var("moddeps").split()
    autofeatures = extract_var("autofeatures").split()
    autofeatures_emu = extract_var("autofeatures_emu").split()
    load_yes = extract_var("load") == "yes"
    nozshdep = extract_var("nozshdep") == "1"

    return {
        "mdd_path": mdd_path,
        "mdd_base": mdd_path.stem,
        "subdir": rel_dir,
        "name": name,
        "q_name": q_mod_name(name),
        "objects": objects,
        "headers": headers,
        "moddeps": moddeps,
        "autofeatures": autofeatures,
        "autofeatures_emu": autofeatures_emu,
        "load_yes": load_yes,
        "nozshdep": nozshdep,
    }


# --- 3. ZLE thingies / widgets 生成 ---
def generate_zle_lists(iwidgets_path: Path, out_zle_dir: Path) -> None:
    entries = []
    for raw in iwidgets_path.read_text(encoding="utf-8").splitlines():
        line = re.sub(r"#.*", "", raw).strip()
        if not line:
            continue
        m = re.match(r'^"([^"]+)"\s*,\s*([^,\s]+)\s*,\s*(.+)$', line)
        if m:
            entries.append((m.group(1), m.group(2), m.group(3).strip()))

    t_lines = [
        "/** thingies.list                            **/",
        "/** thingy structures for the known thingies **/",
        "",
        '/* format: T("name", TH_FLAGS, w_widget, t_nextthingy) */',
        "",
    ]
    for name, _, _ in entries:
        cid = name.replace("-", "")
        t_lines.append(f'T("{name}", 0, w_{cid}, t_D{cid})')
    for name, _, _ in entries:
        cid = name.replace("-", "")
        t_lines.append(f'T(".{name}", TH_IMMORTAL, w_{cid}, t_{cid})')
    write_if_changed(out_zle_dir / "thingies.list", "\n".join(t_lines) + "\n")

    w_lines = [
        "/** widgets.list                               **/",
        "/** widget structures for the internal widgets **/",
        "",
        "/* format: W(ZLE_FLAGS, t_firstname, functionname) */",
        "",
    ]
    for name, fn, flags in entries:
        cid = name.replace("-", "")
        w_lines.append(f"W({flags}, t_{cid}, {fn})")
    write_if_changed(out_zle_dir / "widgets.list", "\n".join(w_lines) + "\n")

    zt_lines = [
        "/** zle_things.h                              **/",
        "/** indices of and pointers to known thingies **/",
        "",
        "enum {",
    ]
    for name, _, _ in entries:
        cid = name.replace("-", "")
        zt_lines.append(f"    z_{cid},")
        zt_lines.append(f"#define t_{cid} (&thingies[z_{cid}])")
    for name, _, _ in entries:
        cid = name.replace("-", "")
        zt_lines.append(f"    z_D{cid},")
        zt_lines.append(f"#define t_D{cid} (&thingies[z_D{cid}])")
    zt_lines.append("    ZLE_BUILTIN_THINGY_COUNT")
    zt_lines.append("};")
    write_if_changed(out_zle_dir / "zle_things.h", "\n".join(zt_lines) + "\n")

    zw_lines = [
        "/** zle_widget.h                                **/",
        "/** indices of and pointers to internal widgets **/",
        "",
        "enum {",
    ]
    for name, _, _ in entries:
        cid = name.replace("-", "")
        zw_lines.append(f"    wi_{cid},")
        zw_lines.append(f"#define w_{cid} (&widgets[wi_{cid}])")
    zw_lines.append("    ZLE_BUILTIN_WIDGET_COUNT")
    zw_lines.append("};")
    write_if_changed(out_zle_dir / "zle_widget.h", "\n".join(zw_lines) + "\n")


# --- 4. signames.c / sigcount.h 生成 ---
def generate_signames(out_src_dir: Path) -> None:
    sigs = {
        1: ("HUP", "hangup"),
        2: ("INT", "interrupt"),
        3: ("QUIT", "quit"),
        4: ("ILL", "illegal hardware instruction"),
        5: ("TRAP", "trace trap"),
        7: ("BUS", "bus error"),
        8: ("FPE", "floating point exception"),
        9: ("KILL", "killed"),
        10: ("USR1", "user-defined signal 1"),
        11: ("SEGV", "segmentation fault"),
        12: ("USR2", "user-defined signal 2"),
        13: ("PIPE", "broken pipe"),
        14: ("ALRM", "alarm"),
        15: ("TERM", "terminated"),
        17: ("CHLD", "death of child"),
        18: ("CONT", "continued"),
        19: ("STOP", None),
        20: ("TSTP", None),
        21: ("BREAK", "SIGBREAK"),
        22: ("ABRT", "abort"),
        23: ("URG", "urgent condition"),
        24: ("XCPU", "cpu limit exceeded"),
        25: ("XFSZ", "file size limit exceeded"),
        26: ("VTALRM", "virtual time alarm"),
        27: ("PROF", "profile signal"),
        28: ("WINCH", "window size changed"),
        29: ("IO", "i/o ready"),
        30: ("TTIN", None),
        31: ("TTOU", None),
    }
    max_sig = 31
    lines = [
        "/** signames.c                                 **/",
        "/** architecture-customized signames.c for zsh **/",
        "",
        f"#define SIGCOUNT\t{max_sig}",
        "",
        '#include "zsh.mdh"',
        "",
        "/**/",
        "mod_export char *sig_msg[SIGCOUNT+2] = {",
        '\t"done",',
    ]
    stop_suffix = {
        "STOP": " (signal)",
        "TSTP": "",
        "TTIN": " (tty input)",
        "TTOU": " (tty output)",
    }
    for i in range(1, max_sig + 1):
        if i not in sigs:
            lines.append('\t"",')
        else:
            nam, msg = sigs[i]
            if nam in stop_suffix:
                sfx = stop_suffix[nam]
                lines.append("# ifdef USE_SUSPENDED")
                lines.append(f'\t"suspended{sfx}",')
                lines.append("# else")
                lines.append(f'\t"stopped{sfx}",')
                lines.append("# endif")
            else:
                lines.append(f'\t"{msg}",')
    lines.append("\tNULL")
    lines.append("};")
    lines.append("")
    lines.append("/**/")
    lines.append("char *sigs[SIGCOUNT+4] = {")
    lines.append('\t"EXIT",')
    for i in range(1, max_sig + 1):
        if i not in sigs:
            lines.append(f'\t"{i}",')
        else:
            lines.append(f'\t"{sigs[i][0]}",')
    lines.extend(['\t"ZERR",', '\t"DEBUG",', "\tNULL", "};"])

    write_if_changed(out_src_dir / "signames.c", "\n".join(lines) + "\n")
    write_if_changed(out_src_dir / "sigcount.h", f"#define SIGCOUNT\t{max_sig}\n")


# --- 5. errnames.c / errcount.h 生成 ---
def generate_errnames(cc: str, win32_inc: Path, out_mod_dir: Path) -> None:
    # ほかのヘッダーにも E で始まる定数 (EXIT_FAILURE、ERA など) があるため、errno.h だけを読む
    cmd = [cc, "-E", "-dM", f"-I{win32_inc}", "-xc", "-"]
    source = "#include <errno.h>\n"
    proc = subprocess.run(cmd, input=source, capture_output=True, text=True, check=True)
    err_map: dict[int, str] = {}
    for line in proc.stdout.splitlines():
        m = re.match(r"^#define\s+(E[A-Z0-9_]+)\s+([1-9][0-9]*)\s*$", line.strip())
        if m:
            ename, eval_s = m.group(1), int(m.group(2))
            if 1 <= eval_s < 1024 and eval_s not in err_map:
                err_map[eval_s] = ename
    # 別名マクロ (EWOULDBLOCK = EAGAIN 等) を解決
    for line in proc.stdout.splitlines():
        m = re.match(r"^#define\s+(E[A-Z0-9_]+)\s+(E[A-Z0-9_]+)\s*$", line.strip())
        if m:
            alias, target = m.group(1), m.group(2)
            for k, v in list(err_map.items()):
                if v == target and k not in err_map:
                    err_map[k] = alias

    max_err = max(err_map.keys()) if err_map else 140
    lines = [
        "/** errnames.c                                 **/",
        "/** architecture-customized errnames.c for zsh **/",
        "",
        f"#define ERRCOUNT\t{max_err}",
        "",
        '#include "system.mdh"',
        "",
        "/**/",
        "const char *sys_errnames[ERRCOUNT+1] = {",
    ]
    for i in range(1, max_err + 1):
        en = err_map.get(i, f"E{i}")
        lines.append(f'\t"{en}",')
    lines.extend(["\tNULL", "};"])

    write_if_changed(out_mod_dir / "errnames.c", "\n".join(lines) + "\n")
    write_if_changed(out_mod_dir / "errcount.h", f"#define ERRCOUNT\t{max_err}\n")


# --- 6. モジュールヘッダ (.mdh) および静的モジュールリスト生成 ---
def topo_sort_modules(mods: list[dict]) -> list[dict]:
    by_name = {m["name"]: m for m in mods}
    visited = set()
    ordered = []

    def visit(m: dict) -> None:
        if m["name"] in visited:
            return
        visited.add(m["name"])
        if not m["nozshdep"] and "zsh/main" in by_name and m["name"] != "zsh/main":
            visit(by_name["zsh/main"])
        for dep in m["moddeps"]:
            if dep in by_name:
                visit(by_name[dep])
        ordered.append(m)

    for m in mods:
        visit(m)
    return ordered


def generate_mdh_files(mods: list[dict], gen_root: Path) -> None:
    by_name = {m["name"]: m for m in mods}
    for m in mods:
        q_name = m["q_name"]
        out_dir = gen_root / m["subdir"]
        lines = [
            f"#ifndef have_{q_name}_module",
            f"#define have_{q_name}_module",
            "",
            f"# ifndef IMPORTING_MODULE_{q_name}",
            "#  ifndef MODULE",
            f"#   define boot_ boot_{q_name}",
            f"#   define cleanup_ cleanup_{q_name}",
            f"#   define features_ features_{q_name}",
            f"#   define enables_ enables_{q_name}",
            f"#   define setup_ setup_{q_name}",
            f"#   define finish_ finish_{q_name}",
            "#  endif /* !MODULE */",
            f"# endif /* !IMPORTING_MODULE_{q_name} */",
            "",
        ]

        deps = []
        if not m["nozshdep"] and m["name"] != "zsh/main":
            deps.append("zsh/main")
        for d in m["moddeps"]:
            if d not in deps:
                deps.append(d)

        if deps:
            lines.append("/* Module dependencies */")
            for d in deps:
                dm = by_name[d]
                lines.append(f"# define IMPORTING_MODULE_{dm['q_name']} 1")
                lines.append(f'# include "{dm["mdd_base"]}.mdh"')
            lines.append("")

        if m["headers"]:
            lines.append("/* Extra headers for this module */")
            for h in m["headers"]:
                h_clean = h.replace("../config.h", "config.h")
                lines.append(f'# include "{h_clean}"')
            lines.append("")

        lines.extend(
            [
                "# undef mod_import_variable",
                "# undef mod_import_function",
                "# define mod_import_function",
                "# define mod_import_variable",
            ]
        )
        for c_file in m["objects"]:
            epro = Path(c_file).with_suffix(".epro").name
            lines.append(f'# include "{epro}"')
        if m["name"] == "zsh/main":
            lines.append('# include "main.epro"')
        lines.extend(
            [
                "# ifndef mod_export",
                "#  define mod_export",
                "# endif",
                "",
                f"#endif /* !have_{q_name}_module */",
            ]
        )
        write_if_changed(out_dir / f"{m['mdd_base']}.mdh", "\n".join(lines) + "\n")


def generate_bltinmods_and_xmods(mods: list[dict], gen_src: Path) -> None:
    xmods_lines = []
    for m in mods:
        if m["name"] == "zsh/main":
            continue
        xmods_lines.append(f"#define LINKED_XMOD_{m['q_name']} 1")
    write_if_changed(gen_src / "zshxmods.h", "\n".join(xmods_lines) + "\n")

    blt = []
    # 本家 mkbltnmlst.sh と同じく、自動ロードの登録は load=yes のモジュールだけに行う
    # (load=no の zsh/files まで登録すると、mv や rm が外部コマンドを勝手に隠してしまう)
    for m in mods:
        if not m["load_yes"]:
            continue
        blt.append(f"/* linked-in known module `{m['name']}' */")
        af = m["autofeatures"]
        af_emu = m["autofeatures_emu"]
        if af:
            if af_emu:
                blt.append("  {")
                blt.append("    char *zsh_features[] = {")
                for f in af:
                    blt.append(f'      "{f}",')
                blt.append("      NULL\n    };")
                blt.append("    char *emu_features[] = {")
                for f in af_emu:
                    blt.append(f'      "{f}",')
                blt.append("      NULL\n    };")
                blt.append(f'    autofeatures("zsh", "{m["name"]}",')
                blt.append(
                    "       EMULATION(EMULATE_ZSH) ? zsh_features : emu_features, 0, 1);"
                )
                blt.append("  }")
            else:
                blt.append("  if (EMULATION(EMULATE_ZSH)) {")
                blt.append("    char *features[] = {")
                for f in af:
                    blt.append(f'      "{f}",')
                blt.append("      NULL\n    };")
                blt.append(f'    autofeatures("zsh", "{m["name"]}", features, 0, 1);')
                blt.append("  }")
        for dep in m["moddeps"]:
            blt.append(f'  add_dep("{m["name"]}", "{dep}");')

    # 依存関係は load=no のモジュールにも登録する。本家は動的モジュールについて登録しており、
    # 欠けると zsh/zftp だけを読んだときに zsh/net/tcp が起動されず、異常終了する
    for m in mods:
        if m["load_yes"]:
            continue
        for dep in m["moddeps"]:
            blt.append(f'  add_dep("{m["name"]}", "{dep}");')

    blt.append("")
    for m in mods:
        qn = m["q_name"]
        blt.extend(
            [
                f"/* linked-in module `{m['name']}' */",
                "    {",
                f"        extern int setup_{qn} (Module);",
                f"        extern int boot_{qn} (Module);",
                f"        extern int features_{qn} (Module,char***);",
                f"        extern int enables_{qn} (Module,int**);",
                f"        extern int cleanup_{qn} (Module);",
                f"        extern int finish_{qn} (Module);",
                f'        register_module("{m["name"]}", setup_{qn}, features_{qn}, enables_{qn}, boot_{qn}, cleanup_{qn}, finish_{qn});',
                "    }",
            ]
        )
    write_if_changed(gen_src / "bltinmods.list", "\n".join(blt) + "\n")


def generate_config_modules(
    all_mods: list[dict], excluded: set[str], out_path: Path
) -> None:
    """configure が作る config.modules 相当。どのモジュールを組み込んだかの一覧で、公式テストも参照する。"""
    lines = ["# 自動生成 (scripts/gen_zsh_code.py)"]
    for m in all_mods:
        link = "no" if m["name"] in excluded else "static"
        load = "yes" if m["load_yes"] else "no"
        modfile = f"{m['subdir']}/{m['mdd_path'].name}"
        lines.append(
            f"name={m['name']} modfile={modfile} link={link} auto=yes load={load}"
        )
    write_if_changed(out_path, "\n".join(lines) + "\n")


# --- 7. Functions / Completion ステージング (compinit 即時動作保証) ---
def function_sources(zsh_root: Path) -> dict[str, Path]:
    """配布する付属関数の名前と、本家の作業ツリーでの場所を返す。"""
    skip_names = {".distfiles", ".cvsignore", ".gitignore", "Makefile.in"}
    return {
        path.name: path
        for top_sub in ("Functions", "Completion")
        for path in (zsh_root / top_sub).rglob("*")
        if path.name not in skip_names and path.suffix != ".zwc" and path.is_file()
    }


def stage_files(contents: dict[str, bytes], folder: Path) -> None:
    """folder の中のファイルを、contents の名前と中身に合わせる。改行は LF にそろえる。

    パッチは作業ツリーに当てるだけなので、本家のコミットの番号では変更を見分けられない。毎回、中身を比べる。
    """
    folder.mkdir(parents=True, exist_ok=True)
    for name, content in contents.items():
        content = content.replace(b"\r\n", b"\n")
        staged = folder / name
        if not staged.is_file() or staged.read_bytes() != content:
            staged.write_bytes(content)
    # 本家から消えたものを残すと、古いものが検査され、配布物にも入る
    for staged in folder.iterdir():
        if staged.is_file() and staged.name not in contents:
            staged.unlink()


def stage_zsh_functions(zsh_root: Path, folder: Path) -> None:
    sources = function_sources(zsh_root)
    stage_files({name: path.read_bytes() for name, path in sources.items()}, folder)


def stage_share(zsh_root: Path, share_dir: Path) -> None:
    """付属関数、初回の起動で読む台本 (zsh/newuser モジュール)、run-help の説明を share_dir に置く。"""
    stage_zsh_functions(zsh_root, share_dir / "functions")
    newuser = (zsh_root / "Scripts" / "newuser").read_bytes()
    stage_files({"newuser": newuser}, share_dir / "scripts")
    topics = help_topics(zsh_root)
    stage_files({n: t.encode("utf-8") for n, t in topics.items()}, share_dir / "help")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--zsh-root", required=True, type=Path)
    ap.add_argument("--win32-inc", required=True, type=Path)
    ap.add_argument(
        "--extra-root",
        type=Path,
        help="win-zsh 専用モジュールの場所。中の構成は本家と同じ Src/<分類>/*.mdd",
    )
    ap.add_argument("--out-dir", required=True, type=Path)
    ap.add_argument("--share-dir", required=True, type=Path)
    ap.add_argument("--cc", default="gcc")
    ap.add_argument(
        "--exclude", action="append", default=[], help="追加で外すモジュール"
    )
    args = ap.parse_args()
    excluded = EXCLUDED_MODULES | set(args.exclude)

    zsh_root: Path = args.zsh_root.resolve()
    src_root = zsh_root / "Src"
    out_dir: Path = args.out_dir.resolve()
    gen_src = out_dir / "Src"
    gen_mod = out_dir / "Src" / "Modules"
    gen_zle = out_dir / "Src" / "Zle"
    gen_blt = out_dir / "Src" / "Builtins"
    module_roots = [zsh_root] + ([args.extra_root.resolve()] if args.extra_root else [])
    for d in (gen_src, gen_mod, gen_zle, gen_blt):
        d.mkdir(parents=True, exist_ok=True)

    # バージョンとパッチレベル
    ver_mk = (zsh_root / "Config" / "version.mk").read_text(encoding="utf-8")
    m_ver = re.search(r"^VERSION=([^\s]+)", ver_mk, flags=re.M)
    version_str = m_ver.group(1) if m_ver else "5.9.3"
    patchlevel = f"zsh-{version_str}-win32-native"
    try:
        gp = subprocess.run(
            ["git", "-C", str(zsh_root), "describe", "--tags", "--long", "--abbrev=7"],
            capture_output=True,
            text=True,
            check=False,
        )
        if gp.returncode == 0 and gp.stdout.strip():
            patchlevel = gp.stdout.strip() + "-win32"
    except Exception:
        pass

    write_if_changed(out_dir / "config.h", "#include <config.h>\n")
    write_if_changed(gen_src / "version.h", f'#define ZSH_VERSION "{version_str}"\n')
    write_if_changed(
        gen_src / "patchlevel.h", f'#define ZSH_PATCHLEVEL "{patchlevel}"\n'
    )
    write_if_changed(gen_src / "zshcurses.h", "\n")
    write_if_changed(gen_src / "zshterm.h", "#include <termcap.h>\n")
    write_if_changed(
        gen_src / "zshpaths.h",
        '#define MODULE_DIR "/usr/local/lib/zsh"\n'
        '#define FPATH_DIR "/usr/local/share/zsh/functions"\n'
        '#define SCRIPT_DIR "/usr/local/share/zsh/scripts"\n',
    )

    # signames.c / errnames.c / ZLE リスト
    generate_signames(gen_src)
    generate_errnames(args.cc, args.win32_inc.resolve(), gen_mod)
    generate_zle_lists(src_root / "Zle" / "iwidgets.list", gen_zle)

    # 有効モジュールの収集とトポロジカルソート
    # configure と同じ並び (Src/*.mdd、次いで Src/*/*.mdd)
    all_mods = []
    for root in module_roots:
        src = root / "Src"
        all_mdds = sorted(src.glob("*.mdd")) + sorted(src.glob("*/*.mdd"))
        parsed = (parse_mdd(mp, src) for mp in all_mdds)
        all_mods.extend(info for info in parsed if info["name"])
    # 公式テストは一覧にある .mdd を本家の Src から読むため、win-zsh 専用のものは載せない
    upstream_mods = [m for m in all_mods if m["mdd_path"].is_relative_to(src_root)]
    generate_config_modules(upstream_mods, excluded, out_dir / "config.modules")
    ordered_mods = topo_sort_modules([m for m in all_mods if m["name"] not in excluded])

    # .epro / .pro を全対象 .c (生成された signames.c / errnames.c + main.c を含む) について出力
    c_targets: list[tuple[Path, str, Path]] = []
    c_targets.append((src_root / "main.c", "Src", gen_src))
    for m in ordered_mods:
        sub = m["subdir"]
        out_sub = out_dir / sub
        for cf in m["objects"]:
            src_c = m["mdd_path"].parent / cf
            if not src_c.exists():
                src_c = out_sub / cf
            c_targets.append((src_c, sub, out_sub))

    seen_c = set()
    cmake_c_files: list[str] = []
    for c_path, sub, out_sub in c_targets:
        key = c_path.as_posix()
        if key in seen_c:
            continue
        seen_c.add(key)
        epro_txt, pro_txt = generate_pro_for_c_file(c_path, sub)
        write_if_changed(out_sub / f"{c_path.stem}.epro", epro_txt)
        write_if_changed(out_sub / f"{c_path.stem}.pro", pro_txt)
        cmake_c_files.append(key)

    generate_mdh_files(ordered_mods, out_dir)
    generate_bltinmods_and_xmods(ordered_mods, gen_src)

    # Functions / Completion は 1 つのフォルダへ平らに置く (FPATH_DIR だけで見つかる)
    stage_share(zsh_root, args.share_dir.resolve())

    # CMake 用ソースリスト出力
    cmake_lines = ["set(ZSH_GENERATED_SOURCES"]
    for cf in cmake_c_files:
        cmake_lines.append(f'    "{cf}"')
    cmake_lines.append(")")
    write_if_changed(out_dir / "generated_sources.cmake", "\n".join(cmake_lines) + "\n")

    print(
        f"[gen_zsh_code] Generated prototypes & headers for {len(ordered_mods)} modules ({len(cmake_c_files)} C files)."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
