/*
 * shim_names.c - Windows で使えない文字を含むファイル名
 *
 * 使えない文字は、私用領域の文字 (U+F000 + 文字番号) に置き換えて保存し、読むときに戻す。
 * MSYS / Cygwin と WSL も同じ文字を使うため、どれで作っても、互いに元の名前で扱える。
 */
#include "winzsh_internal.h"

#define STORED_BASE 0xF000

/* Windows のファイル名に使えない文字か。区切りの '/' と '\\' は含めない */
static int is_forbidden(wchar_t c) {
    return (c > 0 && c < 0x20) || (c && wcschr(L"\"*:<>?|", c));
}

static int is_separator(wchar_t c) {
    return c == L'\\' || c == L'/';
}

/* ドライブ名に使える文字か。iswalpha() はかなや漢字も英字とみなすため使えない */
int wzsh_is_drive_letter(wchar_t c) {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

/* 書かれたまま Windows へ渡すパス ("\\?\" か "\\.\" で始まる) か */
int wzsh_is_verbatim_path(const wchar_t *path) {
    return wcsncmp(path, L"\\\\?\\", 4) == 0 || wcsncmp(path, L"\\\\.\\", 4) == 0;
}

/* "NUL:" や "COM3:" のように、コロンを付けたデバイス名か */
static int is_device_with_colon(const wchar_t *path) {
    static const wchar_t *const names[] = { L"NUL:", L"CON:", L"PRN:", L"AUX:", L"CONIN$:", L"CONOUT$:" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (_wcsicmp(path, names[i]) == 0) return 1;
    }
    return (_wcsnicmp(path, L"COM", 3) == 0 || _wcsnicmp(path, L"LPT", 3) == 0) && path[3] >= L'1' &&
           path[3] <= L'9' && path[4] == L':' && !path[5];
}

/* 使えない文字を、保存用の文字へ置き換える */
void wzsh_store_names(wchar_t *path) {
    if (wzsh_is_verbatim_path(path) || is_device_with_colon(path)) return;
    if (wzsh_is_drive_letter(path[0]) && path[1] == L':') path += 2;
    for (; *path; path++) {
        if (is_forbidden(*path)) *path = (wchar_t)(STORED_BASE + *path);
    }
}

/* path[i] が、要素の先頭にある「英字 1 文字とコロン」のコロンか */
static int looks_like_drive(const wchar_t *path, size_t i) {
    return i > 0 && wzsh_is_drive_letter(path[i - 1]) && (i == 1 || is_separator(path[i - 2]));
}

/*
 * 保存用の文字を元へ戻す。"c:memo" のような名前だけは戻さない。戻すとドライブの指定と区別できず、
 * `rm c*` のように一覧の結果を渡した先で、別のファイル (現在のフォルダの memo) を消してしまう。
 */
void wzsh_restore_names(wchar_t *path) {
    for (size_t i = 0; path[i]; i++) {
        if (path[i] <= STORED_BASE || path[i] >= STORED_BASE + 0x80) continue;
        wchar_t original = (wchar_t)(path[i] - STORED_BASE);
        if (!is_forbidden(original) || (original == L':' && looks_like_drive(path, i))) continue;
        path[i] = original;
    }
}
