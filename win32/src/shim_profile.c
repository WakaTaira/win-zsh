/*
 * shim_profile.c - 利用者の名前、プロファイル、一時フォルダの場所
 *
 * fork した子では、GetTempPathW を呼べない。環境変数 TMP・TEMP・USERPROFILE がどれも無いと Windows フォルダの
 * 場所を返そうとし、子に無い csrss の共有領域を読んで落ちる。そのため、場所は起動時に決めて覚える。
 */
#include "winzsh_internal.h"

wchar_t g_temp_dir_w[MAX_PATH + 1];
char g_account_name[128];
char g_account_home[MAX_PATH * 3];

/* 利用者のプロファイルの場所を OS から求める。環境変数が無いときに使う。DLL を読み込むため、fork の前に呼ぶ */
int wzsh_query_profile_dir(wchar_t *out, DWORD cap) {
    typedef BOOL (WINAPI *get_dir_t)(HANDLE, LPWSTR, LPDWORD);
    HMODULE userenv = LoadLibraryExW(L"userenv.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!userenv) return 0;
    get_dir_t get_dir = (get_dir_t)(void *)GetProcAddress(userenv, "GetUserProfileDirectoryW");
    HANDLE token = NULL;
    int found = 0;
    if (get_dir && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        found = get_dir(token, out, &cap) != 0;
        CloseHandle(token);
    }
    FreeLibrary(userenv);
    return found;
}

/* GetTempPathW が見る環境変数のどれかに、値があるか */
static int has_temp_variable(void) {
    static const wchar_t *const names[] = { L"TMP", L"TEMP", L"USERPROFILE" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (GetEnvironmentVariableW(names[i], NULL, 0) > 1) return 1;
    }
    return 0;
}

static int use_system_answer(void) {
    DWORD len = GetTempPathW(MAX_PATH + 1, g_temp_dir_w);
    if (len > 0 && len <= MAX_PATH) return 1;
    g_temp_dir_w[0] = L'\0';
    return 0;
}

static int use_profile(void) {
    static const wchar_t tail[] = L"\\AppData\\Local\\Temp\\";
    wchar_t profile[MAX_PATH];
    if (!wzsh_query_profile_dir(profile, MAX_PATH) || wcslen(profile) + wcslen(tail) > MAX_PATH) return 0;
    _snwprintf(g_temp_dir_w, MAX_PATH + 1, L"%ls%ls", profile, tail);
    DWORD attr = GetFileAttributesW(g_temp_dir_w);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* 一時フォルダの場所を決める。末尾には \ が付く。env -i のように環境変数が無いときは、普段の場所をプロファイルから求める */
void wzsh_temp_dir_init(void) {
    if (has_temp_variable() && use_system_answer()) return;
    if (!use_profile()) use_system_answer();
}

/* 空でない環境変数の値を out へ写す。無ければ 0 を返す */
static int copy_variable(const char *name, char *out, size_t cap) {
    const char *value = getenv(name);
    if (!value || !*value) return 0;
    snprintf(out, cap, "%s", value);
    return 1;
}

static void decide_account_name(void) {
    wchar_t name[128];
    DWORD len = 128;
    if (copy_variable("USERNAME", g_account_name, sizeof(g_account_name))) return;
    if (copy_variable("USER", g_account_name, sizeof(g_account_name))) return;
    if (GetUserNameW(name, &len)) wzsh_wide_to_utf8(name, g_account_name, sizeof(g_account_name));
    if (!g_account_name[0]) strcpy(g_account_name, "user");
}

static void decide_account_home(void) {
    wchar_t profile[MAX_PATH];
    if (copy_variable("USERPROFILE", g_account_home, sizeof(g_account_home)) ||
        copy_variable("HOME", g_account_home, sizeof(g_account_home))) {
        wzsh_slashes_to_posix(g_account_home);
    } else if (wzsh_query_profile_dir(profile, MAX_PATH)) {
        wzsh_win32_to_posix(profile, g_account_home, sizeof(g_account_home));
    } else {
        strcpy(g_account_home, "/tmp");
    }
}

/*
 * 環境変数 HOME や USER が無いときに使う、利用者の名前とホームを決めて覚える。
 * OS への問い合わせは時間がかかり、fork した子ではできないため、起動時に、環境変数で分からないときだけ行う。
 */
void wzsh_account_init(void) {
    decide_account_name();
    decide_account_home();
}
