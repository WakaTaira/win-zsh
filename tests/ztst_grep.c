/*
 * ztst_grep.c - 本家 zsh テストハーネス (Test/ztst.zsh) 用のネイティブ Win32 軽量 POSIX grep 実装
 */
#include <stdio.h>
#include <io.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "../win32/include/regex.h"

static int grep_stream(FILE *fp, regex_t *re, const char *fixed, int icase,
                       int invert, int quiet, int count_only, int line_num,
                       const char *prefix, int *total_matched) {
    char line[65536];
    long lno = 0;
    long matched_here = 0;
    while (fgets(line, sizeof(line), fp)) {
        lno++;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        int hit = 0;
        if (fixed) {
            if (!icase) {
                hit = (strstr(line, fixed) != NULL);
            } else {
                size_t flen = strlen(fixed);
                for (size_t i = 0; flen == 0 || (i + flen <= len); i++) {
                    if (_strnicmp(line + i, fixed, flen) == 0) { hit = 1; break; }
                    if (len == 0) break;
                }
            }
        } else {
            hit = (wzsh_regexec(re, line, 0, NULL, 0) == 0);
        }
        if (invert) hit = !hit;
        if (hit) {
            matched_here++;
            (*total_matched)++;
            if (quiet) return 1;
            if (!count_only) {
                if (prefix) printf("%s:", prefix);
                if (line_num) printf("%ld:", lno);
                printf("%s\n", line);
            }
        }
    }
    if (count_only && !quiet) {
        if (prefix) printf("%s:", prefix);
        printf("%ld\n", matched_here);
    }
    return matched_here > 0 ? 1 : 0;
}

int main(int argc, char **argv) {
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
    int invert = 0, icase = 0, fixed_mode = 0, quiet = 0, count_only = 0, line_num = 0;
    const char *pattern = NULL;
    int idx = 1;

    while (idx < argc && argv[idx][0] == '-' && argv[idx][1] != '\0') {
        if (strcmp(argv[idx], "--") == 0) { idx++; break; }
        const char *p = argv[idx] + 1;
        int next_arg_consumed = 0;
        while (*p) {
            switch (*p) {
            case 'v': invert = 1; break;
            case 'i': icase = 1; break;
            case 'F': fixed_mode = 1; break;
            case 'E': break;
            case 'q': case 's': quiet = 1; break;
            case 'c': count_only = 1; break;
            case 'n': line_num = 1; break;
            case 'e':
                if (p[1] != '\0') {
                    pattern = p + 1;
                    p += strlen(p) - 1;
                } else if (idx + 1 < argc) {
                    pattern = argv[++idx];
                    next_arg_consumed = 1;
                }
                break;
            default: break;
            }
            if (next_arg_consumed) break;
            p++;
        }
        idx++;
    }

    if (!pattern) {
        if (idx >= argc) return 2;
        pattern = argv[idx++];
    }

    regex_t re;
    if (!fixed_mode) {
        int cflags = REG_EXTENDED | REG_NOSUB | (icase ? REG_ICASE : 0);
        if (wzsh_regcomp(&re, pattern, cflags) != 0) {
            return 2;
        }
    }

    int total_matched = 0;
    int nfiles = argc - idx;
    if (nfiles <= 0) {
        grep_stream(stdin, &re, fixed_mode ? pattern : NULL, icase,
                    invert, quiet, count_only, line_num, NULL, &total_matched);
    } else {
        for (int i = idx; i < argc; i++) {
            FILE *fp = (strcmp(argv[i], "-") == 0) ? stdin : fopen(argv[i], "rb");
            if (!fp) {
                if (!quiet) perror(argv[i]);
                continue;
            }
            grep_stream(fp, &re, fixed_mode ? pattern : NULL, icase,
                        invert, quiet, count_only, line_num,
                        nfiles > 1 ? argv[i] : NULL, &total_matched);
            if (fp != stdin) fclose(fp);
            if (quiet && total_matched > 0) break;
        }
    }

    if (!fixed_mode) wzsh_regfree(&re);
    return (total_matched > 0) ? 0 : 1;
}
