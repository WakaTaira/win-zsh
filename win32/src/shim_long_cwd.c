/*
 * shim_long_cwd.c - 260 文字を超えるフォルダを作業場所にしたときの、プログラムの起動
 *
 * 読み書きと移動は、マニフェストの longPathAware と Windows の設定 LongPathsEnabled で長いパスに対応する。
 * プログラムの起動だけは別の上限があり、CreateProcessW は 258 文字を超える作業場所を受け付けない。
 * そのため、短い場所で起動してから本来の作業場所へ移らせる。移れるのは次の 2 つに限られる。
 *   zsh 自身           環境変数で作業場所を渡し、起動直後に自分で移る
 *   MSYS / Cygwin 製   同じ場所にある `env -C` に移らせる。MSYS は作業場所を自前で管理しており、長さの上限が無い
 * それ以外は、Git Bash と同じく、理由を示して起動しない。
 */
#include "winzsh_internal.h"

#define SPAWN_CWD_MAX 258       /* CreateProcessW が受け付ける作業場所の文字数 (実測) */

/* 現在の作業場所を返す。戻り値は free() で解放する */
static wchar_t *current_directory(void) {
    DWORD size = GetCurrentDirectoryW(0, NULL);
    wchar_t *dir = size ? (wchar_t *)malloc(size * sizeof(wchar_t)) : NULL;
    if (!dir) return NULL;
    DWORD len = GetCurrentDirectoryW(size, dir);
    if (len > 0 && len < size) return dir;
    free(dir);
    return NULL;
}

int wzsh_cwd_is_too_long(void) {
    /* 戻り値は終端を含む */
    return GetCurrentDirectoryW(0, NULL) > SPAWN_CWD_MAX + 1;
}

/*
 * CreateProcessW へ渡す作業場所を out に書く。現在の作業場所が長すぎる場合は、代わりにドライブの直下を書き、
 * 本来の作業場所を返す。戻り値は free() で解放する。
 */
wchar_t *wzsh_choose_spawn_cwd(wchar_t *out, size_t cap) {
    wchar_t *dir = current_directory();
    out[0] = L'\0';
    if (!dir) return NULL;
    if (wcslen(dir) <= SPAWN_CWD_MAX && wcslen(dir) < cap) {
        wcscpy(out, dir);
        free(dir);
        return NULL;
    }
    if (g_self_exe_w[1] == L':') _snwprintf(out, cap, L"%lc:\\", g_self_exe_w[0]);
    return dir;
}

/* 起動元の zsh が伝えた作業場所へ移る。別の場所で動き出すと無関係なファイルを操作しうるため、移れなければ終了する */
void wzsh_adopt_handoff_cwd(void) {
    static const wchar_t name[] = L"" WZSH_CWD_ENV;
    DWORD size = GetEnvironmentVariableW(name, NULL, 0);
    if (size == 0) return;
    wchar_t *dir = (wchar_t *)malloc(size * sizeof(wchar_t));
    if (!dir || GetEnvironmentVariableW(name, dir, size) >= size || !SetCurrentDirectoryW(dir)) {
        fprintf(stderr, "win-zsh: cannot change to the current directory of the parent shell\n");
        ExitProcess(1);
    }
    free(dir);
    SetEnvironmentVariableW(name, NULL);
}

/* 直前に断った起動。zsh は、起動に失敗すると、PATH の後ろにある同名のプログラムを続けて試す */
static struct {
    int refused;                    /* 今の起動を断ったか。入れ子の起動 (env など) では、外側にも伝える */
    char *const *argv;
    char leaf[256];
} s_last;

/* 起動できない理由を示す */
int wzsh_refuse_long_cwd(void) {
    char msg[160];
    int n = snprintf(msg, sizeof(msg),
                     "zsh: current directory path is too long (%lu characters, the limit is %d);"
                     " can't start Windows programs from here\n",
                     (unsigned long)GetCurrentDirectoryW(0, NULL) - 1, SPAWN_CWD_MAX);
    wzsh_write(2, msg, (size_t)n);
    s_last.refused = 1;
    errno = ENAMETOOLONG;
    return -1;
}

static const char *leaf_of(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* 直前の起動を断っていれば、どのコマンドであったかを記録する */
void wzsh_note_refused(const char *path, char *const argv[]) {
    if (!s_last.refused) return;
    s_last.argv = argv;
    snprintf(s_last.leaf, sizeof(s_last.leaf), "%s", leaf_of(path));
}

/* 断ったコマンドの、PATH の別の候補か。動作の違う同名のプログラムを黙って動かさないよう、続けて断る */
int wzsh_was_refused(const char *path, char *const argv[]) {
    if (!argv || s_last.argv != argv || strcmp(s_last.leaf, leaf_of(path)) != 0 || !wzsh_cwd_is_too_long()) {
        s_last.refused = 0;
        return 0;
    }
    errno = ENAMETOOLONG;
    return 1;
}

static int file_identity(const wchar_t *path, BY_HANDLE_FILE_INFORMATION *out) {
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BOOL ok = GetFileInformationByHandle(h, out);
    CloseHandle(h);
    return ok;
}

static BY_HANDLE_FILE_INFORMATION s_own_image;
static int s_own_image_known;

/* 動作中の実行ファイルを記録する。後から同じ場所に別の版が置かれても見分けられるよう、起動時に呼ぶ */
void wzsh_remember_own_image(void) {
    s_own_image_known = file_identity(g_self_exe_w, &s_own_image);
}

static int is_own_image(const wchar_t *path) {
    BY_HANDLE_FILE_INFORMATION found;
    return s_own_image_known && file_identity(path, &found) &&
           found.dwVolumeSerialNumber == s_own_image.dwVolumeSerialNumber &&
           found.nFileIndexHigh == s_own_image.nFileIndexHigh && found.nFileIndexLow == s_own_image.nFileIndexLow;
}

/*
 * app が、動作中の zsh と同じ実行ファイルか (scoop の shim や、リンクを含む別のパスで指したものも含む)。
 * 別の版の zsh は作業場所の渡し方を知らず、無関係な場所で動き出すため、名前だけでは判断しない。
 */
int wzsh_is_own_program(const wchar_t *app) {
    wchar_t target[WZSH_PATH_CHARS];
    if (!wzsh_is_shell_path(app)) return 0;
    int shim = wzsh_find_scoop_target(app, target, WZSH_PATH_CHARS);
    if (shim == 2) return 0;
    return is_own_image(shim ? target : app) && is_own_image(g_self_exe_w);
}

/* program と同じフォルダにある env.exe を探す。別の場所の MSYS と混ぜると、互いの作業場所を引き継げない */
static int find_msys_env(const wchar_t *program, wchar_t *env_exe, size_t cap) {
    char dll[16];
    const wchar_t *leaf = wcsrchr(program, L'\\');
    if (!leaf) return 0;
    int n = _snwprintf(env_exe, cap, L"%.*ls\\env.exe", (int)(leaf - program), program);
    return n > 0 && (size_t)n < cap && wzsh_msys_runtime_of(env_exe, dll, sizeof(dll));
}

/* UTF-8 で "C:/..." の形にした写しを返す。戻り値は free() で解放する */
static char *dup_posix(const wchar_t *path) {
    size_t cap = path ? wcslen(path) * 3 + 1 : 0;
    char *out = cap ? (char *)malloc(cap) : NULL;
    if (out) wzsh_win32_to_posix_as_is(path, out, (int)cap);
    return out;
}

/* `env -C 作業場所 プログラム 引数...` の並びを、文字列ごと 1 つの領域に作る */
static char **build_env_argv(const char *dir, const char *program, char *const argv[]) {
    enum { ADDED = 4 };
    size_t argc = 0;
    while (argv[argc]) argc++;
    size_t slots = argc + ADDED + 1, dir_size = strlen(dir) + 1, program_size = strlen(program) + 1;
    char **out = (char **)calloc(1, slots * sizeof(char *) + dir_size + program_size);
    if (!out) return NULL;
    char *text = (char *)(out + slots);
    out[0] = "env";
    out[1] = "-C";
    out[2] = memcpy(text, dir, dir_size);
    out[3] = memcpy(text + dir_size, program, program_size);
    for (size_t i = 1; i < argc; i++) out[ADDED + i - 1] = argv[i];
    return out;
}

static int is_directory(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* Git の bin/bash.exe が本体を起動する前に行う環境変数の設定を、代わりに行う。program は <Git>/usr/bin にある本体 */
static void imitate_git_launcher(const wchar_t *program, wzsh_env_extra_t *extra) {
    static const wchar_t *const systems[] = { L"ucrt64", L"mingw64", L"clangarm64" };
    static const wchar_t *const names[] = { L"UCRT64", L"MINGW64", L"CLANGARM64" };
    int bin = (int)(wcsrchr(program, L'\\') - program), root = bin - (int)wcslen(L"\\usr\\bin");
    for (int i = 0; i < 3; i++) {
        wchar_t dir[WZSH_PATH_CHARS];
        int n = _snwprintf(dir, WZSH_PATH_CHARS, L"%.*ls\\%ls\\bin", root, program, systems[i]);
        if (n <= 0 || n >= WZSH_PATH_CHARS || !is_directory(dir)) continue;
        n = _snwprintf(extra->path_prefix, WZSH_PATH_CHARS, L"%ls;%.*ls;", dir, bin, program);
        if (n <= 0 || n >= WZSH_PATH_CHARS) extra->path_prefix[0] = L'\0';
        wcscpy(extra->msystem, names[i]);
        return;
    }
}

/*
 * 長い作業場所から app を起動するための引数の並びを返し、実際に起動する env.exe を env_exe に書く。
 * extra には、環境変数へ加えるものを書く。
 * 起動できないプログラムであれば、理由を示して NULL を返す。戻り値は free() で解放する。
 */
char **wzsh_wrap_for_long_cwd(const wchar_t *app, char *const argv[], wchar_t *env_exe, size_t cap,
                              wzsh_env_extra_t *extra) {
    wchar_t program[WZSH_PATH_CHARS];
    int kind = wzsh_find_msys_program(app, program, WZSH_PATH_CHARS);
    /* scoop の shim が足す引数は再現しない。env は '=' を含む引数を環境変数の設定とみなす */
    if (!kind || wzsh_find_scoop_target(app, env_exe, (int)cap) == 2 || wcschr(program, L'=') ||
        !find_msys_env(program, env_exe, cap)) {
        wzsh_refuse_long_cwd();
        return NULL;
    }
    if (kind == 2) imitate_git_launcher(program, extra);
    wchar_t *cwd = current_directory();
    char *dir = dup_posix(cwd), *name = dup_posix(program);
    char **wrapped = dir && name ? build_env_argv(dir, name, argv) : NULL;
    free(cwd);
    free(dir);
    free(name);
    if (!wrapped) errno = ENOMEM;
    return wrapped;
}
