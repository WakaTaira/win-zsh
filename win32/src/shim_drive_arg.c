/*
 * shim_drive_arg.c - 外部プログラムへの引数にある /c/... の見分け
 *
 * /c/... は zsh と MSYS 製の中だけで通じる書き方であり、Windows 製のプログラムへ渡すには C:/... に直す。
 * ただし、引数の文字列だけでは、パスなのか、正規表現や別の計算機のパスなのかを見分けられない。
 * 誤って変えると意味の違う引数になるため、手元に実在すると確かめられたものだけを対象にする。
 */
#include "winzsh_internal.h"

/*
 * パスだけの引数には現れない文字を含むか。":" は、/c/src:/data のように複数のパスを並べたものにも使われる。
 * "\"" "<" ">" "|" と、改行などの制御文字は、Windows のファイル名に使えない。含むものは、文章や式とみなす。
 * "*" と "?" も使えないが、glob を自分で展開するプログラムがあるため、ここには含めない。
 */
static int has_non_path_char(const char *arg) {
    for (const unsigned char *p = (const unsigned char *)arg; *p; p++) {
        if (*p < ' ' || strchr(":\"<>|", *p)) return 1;
    }
    return 0;
}

/* "/英字/" の後ろに名前が続く形か */
static int has_drive_form(const char *arg) {
    return arg[0] == '/' && wzsh_is_drive_letter((unsigned char)arg[1]) && arg[2] == '/' &&
           arg[3] && arg[3] != '/' && !has_non_path_char(arg);
}

/* path ("C:\\dir\\name") を、親のフォルダを指すように切り詰める。親がドライブの直下なら 0 を返す */
static int cut_to_parent(wchar_t *path) {
    enum { DRIVE_ROOT = 3 };
    size_t len = wcslen(path);
    while (len > DRIVE_ROOT && path[len - 1] == L'\\') path[--len] = L'\0';
    wchar_t *leaf = wcsrchr(path, L'\\');
    if (!leaf || leaf < path + DRIVE_ROOT) return 0;
    *leaf = L'\0';
    return 1;
}

/*
 * 引数全体が /c/... の形のパスで、手元のファイルを指すか。これから作るファイルのため、親のフォルダがあればよい。
 * 直下の名前は、そのもの自体が実在するときに限る。直下は必ずあり、awk の /c/{print} のような式と区別できない。
 */
int wzsh_is_drive_arg(const char *arg) {
    wchar_t path[WZSH_PATH_CHARS];
    int dfd = -1;
    if (!has_drive_form(arg)) return 0;
    wzsh_path_to_win32_as_is(arg, path, WZSH_PATH_CHARS, &dfd);
    /* 実在しないドライブなら、変換されずに残る */
    if (!wzsh_is_drive_letter(path[0]) || path[1] != L':') return 0;
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return 1;
    if (!cut_to_parent(path)) return 0;
    DWORD parent = GetFileAttributesW(path);
    return parent != INVALID_FILE_ATTRIBUTES && (parent & FILE_ATTRIBUTE_DIRECTORY);
}
