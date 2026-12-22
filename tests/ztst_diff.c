/*
 * ztst_diff.c - 本家 zsh テストハーネス (Test/ztst.zsh) 用のネイティブ Win32 軽量 diff 実装
 * MSYS2 / Cygwin 非依存で `diff [-a] [-u] [-c] <file1> <file2>` を実行する。
 */
#include <stdio.h>
#include <io.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *load_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz < 0) sz = 0;
    fseek(fp, 0, SEEK_SET);
    unsigned char *buf = (unsigned char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t got = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    /* Windows 外部コマンド出力混在に備え、CRLF (\r\n) を LF (\n) へ正規化して比較可能にする */
    size_t w = 0;
    for (size_t r = 0; r < got; r++) {
        if (buf[r] == '\r' && r + 1 < got && buf[r + 1] == '\n') continue;
        buf[w++] = buf[r];
    }
    buf[w] = '\0';
    *out_len = w;
    return buf;
}

static void print_prefixed_lines(char prefix, const unsigned char *buf, size_t len) {
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && buf[i] != '\n') i++;
        putchar(prefix);
        fwrite(buf + start, 1, i - start, stdout);
        putchar('\n');
        if (i < len && buf[i] == '\n') i++;
    }
}

int main(int argc, char **argv) {
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
    const char *f1 = NULL;
    const char *f2 = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') continue;
        if (!f1) f1 = argv[i];
        else if (!f2) f2 = argv[i];
    }
    if (!f1 || !f2) {
        fprintf(stderr, "diff: missing file operand\n");
        return 2;
    }

    size_t len1 = 0, len2 = 0;
    unsigned char *b1 = load_file(f1, &len1);
    if (!b1) { perror(f1); return 2; }
    unsigned char *b2 = load_file(f2, &len2);
    if (!b2) { free(b1); perror(f2); return 2; }

    if (len1 == len2 && memcmp(b1, b2, len1) == 0) {
        free(b1);
        free(b2);
        return 0;
    }

    printf("--- %s\n+++ %s\n", f1, f2);
    print_prefixed_lines('-', b1, len1);
    print_prefixed_lines('+', b2, len2);
    free(b1);
    free(b2);
    return 1;
}
