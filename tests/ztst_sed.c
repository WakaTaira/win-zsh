/*
 * ztst_sed.c - 本家 zsh テストハーネス (Test/ztst.zsh) 用のネイティブ Win32 軽量 sed 実装
 * s/pat/rep/[gp], カスタム区切り文字 (s,a,b,), -e, -n, /pat/d, /pat/!d, /pat/p 等をサポートする。
 */
#include <stdio.h>
#include <io.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "../win32/include/regex.h"

typedef enum {
    SED_CMD_SUBST = 1,
    SED_CMD_DEL_PAT,
    SED_CMD_PRINT_PAT,
    SED_CMD_DEL_LINE,
    SED_CMD_QUIT
} sed_op_t;

typedef struct {
    sed_op_t op;
    regex_t re;
    char repl[4096];
    int global;
    int print_on_match;
    int icase;
    int negate;
    long target_line;
} sed_cmd_t;

#define MAX_SED_CMDS 32
static sed_cmd_t s_cmds[MAX_SED_CMDS];
static int s_ncmds = 0;

/* BRE の \( \) を ERE の ( ) へ正規化して wzsh_regcomp へ渡す */
static void bre_to_ere(const char *src, char *dst, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 3 < cap; i++) {
        if (src[i] == '\\' && (src[i + 1] == '(' || src[i + 1] == ')' || src[i + 1] == '+' || src[i + 1] == '?' || src[i + 1] == '|')) {
            dst[o++] = src[++i];
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static int parse_one_cmd(const char *sc) {
    while (*sc == ' ' || *sc == '\t' || *sc == ';') sc++;
    if (!*sc) return 0;
    if (s_ncmds >= MAX_SED_CMDS) return -1;
    sed_cmd_t *c = &s_cmds[s_ncmds];
    memset(c, 0, sizeof(*c));

    if (*sc == 'q' && (sc[1] == '\0' || sc[1] == ';')) {
        c->op = SED_CMD_QUIT;
        s_ncmds++;
        return 0;
    }
    if (*sc >= '0' && *sc <= '9') {
        char *endp = NULL;
        long ln = strtol(sc, &endp, 10);
        while (*endp == ' ') endp++;
        if (*endp == 'd') {
            c->op = SED_CMD_DEL_LINE;
            c->target_line = ln;
            s_ncmds++;
            return 0;
        }
    }
    if (*sc == '/') {
        const char *p = sc + 1;
        char pat[2048], ere[2048];
        size_t l = 0;
        while (*p && *p != '/' && l + 2 < sizeof(pat)) {
            if (*p == '\\' && p[1]) pat[l++] = *p++;
            pat[l++] = *p++;
        }
        pat[l] = '\0';
        if (*p == '/') p++;
        while (*p == ' ') p++;
        if (*p == '!') { c->negate = 1; p++; }
        bre_to_ere(pat, ere, sizeof(ere));
        if (*p == 'd') {
            c->op = SED_CMD_DEL_PAT;
            if (wzsh_regcomp(&c->re, ere, REG_EXTENDED) != 0) return -1;
            s_ncmds++;
            return parse_one_cmd(p + 1);
        }
        if (*p == 'p') {
            c->op = SED_CMD_PRINT_PAT;
            if (wzsh_regcomp(&c->re, ere, REG_EXTENDED) != 0) return -1;
            s_ncmds++;
            return parse_one_cmd(p + 1);
        }
    }
    if (*sc == 's' && sc[1] != '\0') {
        char delim = sc[1];
        const char *p = sc + 2;
        char pat[2048], ere[2048];
        size_t l = 0;
        while (*p && *p != delim && l + 2 < sizeof(pat)) {
            if (*p == '\\' && p[1]) {
                if (p[1] == delim) { pat[l++] = delim; p += 2; continue; }
                pat[l++] = *p++;
            }
            pat[l++] = *p++;
        }
        pat[l] = '\0';
        if (*p != delim) return -1;
        p++;

        size_t rl = 0;
        while (*p && *p != delim && rl + 2 < sizeof(c->repl)) {
            if (*p == '\\' && p[1] == delim) {
                c->repl[rl++] = delim;
                p += 2;
                continue;
            }
            if (*p == '\\' && p[1]) c->repl[rl++] = *p++; /* 「\\」の 2 文字目を、区切り文字のエスケープと誤認しない */
            c->repl[rl++] = *p++;
        }
        c->repl[rl] = '\0';
        if (*p == delim) p++;
        while (*p && *p != ';') {
            if (*p == 'g') c->global = 1;
            else if (*p == 'p') c->print_on_match = 1;
            else if (*p == 'i' || *p == 'I') c->icase = 1;
            p++;
        }
        bre_to_ere(pat, ere, sizeof(ere));
        c->op = SED_CMD_SUBST;
        if (wzsh_regcomp(&c->re, ere, REG_EXTENDED | (c->icase ? REG_ICASE : 0)) != 0) return -1;
        s_ncmds++;
        return (*p == ';') ? parse_one_cmd(p + 1) : 0;
    }
    return 0;
}

static void apply_subst(sed_cmd_t *c, char *line, size_t cap, int *did_match) {
    char out[65536];
    size_t opos = 0;
    const char *cur = line;
    *did_match = 0;

    for (;;) {
        regmatch_t pm[10];
        if (wzsh_regexec(&c->re, cur, 10, pm, (cur > line) ? REG_NOTBOL : 0) != 0) {
            break;
        }
        *did_match = 1;
        size_t pre = (size_t)pm[0].rm_so;
        if (opos + pre < sizeof(out) - 1) {
            memcpy(out + opos, cur, pre);
            opos += pre;
        }

        for (const char *r = c->repl; *r && opos < sizeof(out) - 2; r++) {
            if (*r == '&') {
                size_t mlen = (size_t)(pm[0].rm_eo - pm[0].rm_so);
                if (opos + mlen < sizeof(out) - 1) {
                    memcpy(out + opos, cur + pm[0].rm_so, mlen);
                    opos += mlen;
                }
            } else if (*r == '\\' && r[1] != '\0') {
                r++;
                if (*r >= '0' && *r <= '9') {
                    int g = *r - '0';
                    if (pm[g].rm_so >= 0) {
                        size_t gl = (size_t)(pm[g].rm_eo - pm[g].rm_so);
                        if (opos + gl < sizeof(out) - 1) {
                            memcpy(out + opos, cur + pm[g].rm_so, gl);
                            opos += gl;
                        }
                    }
                } else if (*r == 'n') {
                    out[opos++] = '\n';
                } else if (*r == 't') {
                    out[opos++] = '\t';
                } else {
                    out[opos++] = *r;
                }
            } else {
                out[opos++] = *r;
            }
        }

        if (pm[0].rm_eo == pm[0].rm_so) {
            if (cur[pm[0].rm_eo] == '\0') {
                cur += pm[0].rm_eo;
                break;
            }
            out[opos++] = cur[pm[0].rm_eo];
            cur += pm[0].rm_eo + 1;
        } else {
            cur += pm[0].rm_eo;
        }
        if (!c->global) break;
    }

    if (*did_match) {
        size_t rem = strlen(cur);
        if (opos + rem < sizeof(out) - 1) {
            memcpy(out + opos, cur, rem);
            opos += rem;
        }
        out[opos] = '\0';
        strncpy(line, out, cap - 1);
        line[cap - 1] = '\0';
    }
}

static void process_stream(FILE *fp, int quiet_n) {
    char line[65536];
    long lno = 0;
    while (fgets(line, sizeof(line), fp)) {
        lno++;
        size_t len = strlen(line);
        int had_nl = 0;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            if (line[len - 1] == '\n') had_nl = 1;
            line[--len] = '\0';
        }

        int deleted = 0, explicit_printed = 0, quit_now = 0;
        for (int i = 0; i < s_ncmds; i++) {
            sed_cmd_t *c = &s_cmds[i];
            if (c->op == SED_CMD_DEL_LINE && lno == c->target_line) {
                deleted = 1;
                break;
            } else if (c->op == SED_CMD_DEL_PAT) {
                if ((wzsh_regexec(&c->re, line, 0, NULL, 0) == 0) != c->negate) { deleted = 1; break; }
            } else if (c->op == SED_CMD_PRINT_PAT) {
                if ((wzsh_regexec(&c->re, line, 0, NULL, 0) == 0) != c->negate) {
                    printf("%s%s", line, had_nl ? "\n" : "");
                    explicit_printed = 1;
                }
            } else if (c->op == SED_CMD_SUBST) {
                int matched = 0;
                apply_subst(c, line, sizeof(line), &matched);
                if (matched && c->print_on_match) {
                    printf("%s%s", line, had_nl ? "\n" : "");
                    explicit_printed = 1;
                }
            } else if (c->op == SED_CMD_QUIT) {
                quit_now = 1;
                break;
            }
        }
        (void)explicit_printed;
        if (!deleted && !quiet_n) {
            printf("%s%s", line, had_nl ? "\n" : "");
        }
        if (quit_now) break;
    }
}

int main(int argc, char **argv) {
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
    int quiet_n = 0;
    int got_script = 0;
    int idx = 1;

    while (idx < argc && argv[idx][0] == '-' && argv[idx][1] != '\0') {
        if (strcmp(argv[idx], "--") == 0) { idx++; break; }
        if (strcmp(argv[idx], "-n") == 0) { quiet_n = 1; idx++; continue; }
        if (strcmp(argv[idx], "-E") == 0 || strcmp(argv[idx], "-r") == 0) { idx++; continue; }
        if (strncmp(argv[idx], "-e", 2) == 0) {
            const char *sc = (argv[idx][2] != '\0') ? (argv[idx] + 2) : ((idx + 1 < argc) ? argv[++idx] : "");
            if (parse_one_cmd(sc) != 0) return 1;
            got_script = 1;
            idx++;
            continue;
        }
        idx++;
    }

    if (!got_script) {
        if (idx >= argc) return 1;
        if (parse_one_cmd(argv[idx++]) != 0) return 1;
    }

    if (idx >= argc) {
        process_stream(stdin, quiet_n);
    } else {
        for (; idx < argc; idx++) {
            FILE *fp = (strcmp(argv[idx], "-") == 0) ? stdin : fopen(argv[idx], "rb");
            if (!fp) { perror(argv[idx]); return 1; }
            process_stream(fp, quiet_n);
            if (fp != stdin) fclose(fp);
        }
    }
    return 0;
}
