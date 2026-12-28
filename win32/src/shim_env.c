/*
 * shim_env.c - 自前の UTF-8 環境変数表
 *
 * MSVCRT の環境変数は (1) ANSI コードページで保持される、(2) 空文字列の値を保持できない、
 * (3) 名前の大文字小文字を区別しない、という点で POSIX と異なる。
 * そのため environ / getenv / setenv / unsetenv をこの表へ差し替え、
 * 外部プロセスへは execve() 時に UTF-16 の環境ブロックとして渡す。
 */
#include "winzsh_internal.h"

char **wzsh_environ = NULL;
static size_t s_env_cap = 0;

/* 名前の一致する要素の添字を返す。見つからなければ -1 */
static int env_index(const char *name, size_t nlen) {
    for (int i = 0; wzsh_environ && wzsh_environ[i]; i++) {
        if (strncmp(wzsh_environ[i], name, nlen) == 0 && wzsh_environ[i][nlen] == '=') return i;
    }
    return -1;
}

/* 末尾へ 1 要素追加する。文字列の所有権はこの表へ移る */
static int env_append(char *kv) {
    size_t n = 0;
    while (wzsh_environ && wzsh_environ[n]) n++;
    if (n + 2 > s_env_cap) {
        size_t cap = s_env_cap ? s_env_cap * 2 : 128;
        char **grown = (char **)realloc(wzsh_environ, cap * sizeof(char *));
        if (!grown) return -1;
        wzsh_environ = grown;
        s_env_cap = cap;
    }
    wzsh_environ[n] = kv;
    wzsh_environ[n + 1] = NULL;
    return 0;
}

/*
 * cmd.exe の書式 ($P や $G) で書かれた PROMPT かどうか。
 * cmd.exe は、利用者が設定していなくても、子へ PROMPT=$P$G を渡す。
 */
static int is_cmd_prompt(const char *kv) {
    if (_strnicmp(kv, "PROMPT=", 7) != 0) return 0;
    for (const char *p = strchr(kv, '$'); p; p = strchr(p + 1, '$')) {
        int code = toupper((unsigned char)p[1]);
        /* $PWD のような変数の参照は、zsh の書式とみなす */
        if ((code == 'P' || code == 'G') && !isalnum((unsigned char)p[2]) && p[2] != '_') return 1;
    }
    return 0;
}

/*
 * Win32 の環境ブロックから表を作る。"Path" は "PATH" へ、"Temp" 等の大文字小文字は原形のまま取り込む。
 * "=C:=C:\..." 形式の隠し変数は cmd.exe のドライブ別カレント情報であり、POSIX には不要なため除く。
 * cmd.exe の書式の PROMPT も、zsh のプロンプトとして取り込むと文字のまま表示されるため除く。
 */
void wzsh_env_init(void) {
    wchar_t *block = GetEnvironmentStringsW();
    if (!block) return;
    for (const wchar_t *e = block; *e; e += wcslen(e) + 1) {
        if (*e == L'=') continue;
        char *kv = wzsh_wide_dup_utf8(e);
        if (!kv) continue;
        if (is_cmd_prompt(kv)) {
            free(kv);
            continue;
        }
        if (_strnicmp(kv, "PATH=", 5) == 0) memcpy(kv, "PATH", 4);
        env_append(kv);
    }
    FreeEnvironmentStringsW(block);
    if (!wzsh_environ) {
        wzsh_environ = (char **)calloc(1, sizeof(char *));
        s_env_cap = 1;
    }
}

char *wzsh_getenv(const char *name) {
    if (!name) return NULL;
    size_t nlen = strlen(name);
    int i = env_index(name, nlen);
    return (i < 0) ? NULL : wzsh_environ[i] + nlen + 1;
}

int wzsh_setenv(const char *name, const char *value, int overwrite) {
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    size_t nlen = strlen(name), vlen = value ? strlen(value) : 0;
    int i = env_index(name, nlen);
    if (i >= 0 && !overwrite) return 0;
    char *kv = (char *)malloc(nlen + vlen + 2);
    if (!kv) { errno = ENOMEM; return -1; }
    memcpy(kv, name, nlen);
    kv[nlen] = '=';
    if (vlen) memcpy(kv + nlen + 1, value, vlen);
    kv[nlen + 1 + vlen] = '\0';
    if (i >= 0) {
        free(wzsh_environ[i]);
        wzsh_environ[i] = kv;
        return 0;
    }
    if (env_append(kv) != 0) {
        free(kv);
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

int wzsh_unsetenv(const char *name) {
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    size_t nlen = strlen(name);
    int i;
    while ((i = env_index(name, nlen)) >= 0) {
        free(wzsh_environ[i]);
        for (; wzsh_environ[i]; i++) wzsh_environ[i] = wzsh_environ[i + 1];
    }
    return 0;
}

int wzsh_putenv(char *string) {
    char *eq = string ? strchr(string, '=') : NULL;
    if (!string) { errno = EINVAL; return -1; }
    if (!eq) return wzsh_unsetenv(string);
    *eq = '\0';
    int rc = wzsh_setenv(string, eq + 1, 1);
    *eq = '=';
    return rc;
}




/*
 * `command -p` 用の既定パス。Windows には POSIX 標準コマンドの置き場所が無いため、System32 に加えて、
 * 起動時の PATH で最初に cat.exe が見つかるディレクトリ (Git for Windows、uutils 等) を標準の場所とみなす。
 */
char *wzsh_default_path(void) {
    static char path[MAX_PATH * 3 + 64];
    if (path[0]) return path;
    strcpy(path, "/c/Windows/System32:/c/Windows");
    wchar_t found[MAX_PATH], *leaf = NULL;
    wchar_t *search = (wchar_t *)malloc(32768 * sizeof(wchar_t));
    if (search && GetEnvironmentVariableW(L"PATH", search, 32768) &&
        SearchPathW(search, L"cat.exe", NULL, MAX_PATH, found, &leaf) && leaf && isalpha(found[0])) {
        leaf[-1] = L'\0';
        char dir[MAX_PATH * 3];
        wzsh_win32_to_posix(found, dir, sizeof(dir));
        size_t len = strlen(path);
        /* 本家は '/' で始まる要素だけを採用するため C:/dir ではなく /c/dir の形で渡す */
        if (dir[1] == ':') snprintf(path + len, sizeof(path) - len, ":/%c%s", tolower((unsigned char)dir[0]), dir + 2);
    }
    free(search);
    return path;
}
