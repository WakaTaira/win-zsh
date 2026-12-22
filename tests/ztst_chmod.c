/*
 * ztst_chmod.c - 本家 zsh テストハーネス (Test/ztst.zsh) 用のネイティブ Win32 軽量 chmod 実装
 * Windows NTFS の FILE_ATTRIBUTE_READONLY を制御し、MSYS2 非依存でテスト実行を可能にする。
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int should_make_writable(const char *mode_str) {
    if (!mode_str || !*mode_str) return 1;
    if (mode_str[0] >= '0' && mode_str[0] <= '7') {
        long oct = strtol(mode_str, NULL, 8);
        return (oct & 0200) != 0;
    }
    if (strstr(mode_str, "-w") && !strstr(mode_str, "go-w") && !strstr(mode_str, "g-w") && !strstr(mode_str, "o-w")) {
        return 0;
    }
    if (strstr(mode_str, "=r") && !strstr(mode_str, "w")) {
        return 0;
    }
    return 1;
}

int wmain(int argc, wchar_t **argv) {
    int idx = 1;
    int quiet = 0;
    while (idx < argc && argv[idx][0] == L'-' && argv[idx][1] != L'\0') {
        if (wcschr(argv[idx], L'f')) quiet = 1;
        idx++;
    }
    if (idx + 1 >= argc) return 0;

    char mode_u8[64] = {0};
    WideCharToMultiByte(CP_UTF8, 0, argv[idx], -1, mode_u8, sizeof(mode_u8) - 1, NULL, NULL);
    int writable = should_make_writable(mode_u8);
    idx++;

    int rc = 0;
    for (; idx < argc; idx++) {
        DWORD attr = GetFileAttributesW(argv[idx]);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            if (!quiet) {
                fprintf(stderr, "chmod: cannot access '%ls'\n", argv[idx]);
                rc = 1;
            }
            continue;
        }
        if (attr & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (writable) attr &= ~FILE_ATTRIBUTE_READONLY;
        else attr |= FILE_ATTRIBUTE_READONLY;
        SetFileAttributesW(argv[idx], attr ? attr : FILE_ATTRIBUTE_NORMAL);
    }
    return rc;
}
