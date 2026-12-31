/*
 * shim_history.c - 履歴ファイルの保存
 *
 * zsh は、履歴を「ファイル名.new」に書き、元のファイルへの名前変更で置き換える。Linux には無い、次の 2 つの問題を扱う。
 *   アクセス権と隠し属性    新しいファイルはフォルダの設定を受け継ぐため、元のファイルから写す。
 *   共有違反                ほかのプログラムがファイルをつかんでいると、開くことも置き換えることもできない。
 *                           多くはすぐに終わるため、少しだけ待つ。
 */
#include "winzsh_internal.h"

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

/* 1 回の保存で待つ時間の合計と間隔。端末を閉じたとき、OS は約 5 秒で zsh を終わらせる */
enum { WAIT_TOTAL_MS = 1000, WAIT_STEP_MS = 25 };

static int s_wait_left_ms;

/* 履歴の保存を始める。may_wait が 0 なら、つかまれていても待たない。次のプロンプトでやり直せるときに使う */
void wzsh_history_save_begins(int may_wait) {
    s_wait_left_ms = may_wait ? WAIT_TOTAL_MS : 0;
}

/* 少し待つ。もう待てなければ 0 を返す */
static int wait_a_moment(void) {
    if (s_wait_left_ms <= 0) return 0;
    Sleep(WAIT_STEP_MS);
    s_wait_left_ms -= WAIT_STEP_MS;
    return 1;
}

typedef enum {
    HOLD_NONE,    /* この権限で開ける。調べるまでの間に放された場合を含む */
    HOLD_SHARING, /* ほかのプログラムがつかんでいる */
    HOLD_OTHER,   /* 権限が無いなど、待っても変わらない理由で開けない */
} hold_t;

static hold_t query_hold(const wchar_t *wpath, DWORD access) {
    HANDLE h = CreateFileW(wpath, access, SHARE_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION ? HOLD_SHARING : HOLD_OTHER;
    CloseHandle(h);
    return HOLD_NONE;
}

/* 権限の不足 (EACCES) と報告された path を、少し待ってから開き直してみるべきか */
static int should_open_again(const char *path) {
    wchar_t wpath[WZSH_PATH_CHARS];
    int again = wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, NULL) == WZSH_PATH_NORMAL &&
                query_hold(wpath, GENERIC_WRITE) != HOLD_OTHER && wait_a_moment();
    errno = EACCES;
    return again;
}

/* 履歴ファイルを開く。ほかのプログラムがつかんでいれば、放されるのを待つ */
int wzsh_history_open(const char *path, int flags, ...) {
    int fd = wzsh_open(path, flags);
    while (fd < 0 && errno == EACCES && should_open_again(path)) fd = wzsh_open(path, flags);
    return fd;
}

/* 長さ size のデータを書けるだけの領域を確保する。長さは変えない */
static BOOL reserve_space(HANDLE h, LARGE_INTEGER size) {
    FILE_ALLOCATION_INFO info = { .AllocationSize = size };
    LARGE_INTEGER now;
    if (!GetFileSizeEx(h, &now)) return FALSE;
    /* 今の長さより小さい値を指定すると、中身が切り詰められる */
    return now.QuadPart >= size.QuadPart || SetFileInformationByHandle(h, FileAllocationInfo, &info, sizeof(info));
}

static BOOL copy_contents(HANDLE in, HANDLE out) {
    char buf[16384];
    DWORD got, put;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(in, &size) || !reserve_space(out, size)) return FALSE;
    for (;;) {
        if (!ReadFile(in, buf, sizeof(buf), &got, NULL)) return FALSE;
        if (got == 0) return SetEndOfFile(out);
        if (!WriteFile(out, buf, got, &put, NULL) || put != got) return FALSE;
    }
}

/*
 * 名前の変更ができないときに、from の中身を to へ直接書く。先に to を空にすると、途中で止まったときに履歴が残らない。
 * そのため、上から書き、長さは最後に合わせる。from は、書き終わるまで残る。
 */
static BOOL overwrite(const wchar_t *from, const wchar_t *to) {
    HANDLE in = CreateFileW(from, GENERIC_READ, SHARE_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE out = CreateFileW(to, GENERIC_WRITE, SHARE_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    BOOL ok = in != INVALID_HANDLE_VALUE && out != INVALID_HANDLE_VALUE && copy_contents(in, out);
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    return ok;
}

/*
 * 履歴ファイル to を、書き終えた from で置き換える。
 * is_saved は、履歴が既に to に入っており、古い行を減らすためだけの置き換えであることを表す。このときは、
 * つかまれていれば何もせずに成功とする。行は、次の保存で減らせる。
 */
int wzsh_history_replace(const char *from, const char *to, int is_saved) {
    wchar_t wfrom[WZSH_PATH_CHARS], wto[WZSH_PATH_CHARS];
    if (wzsh_rename(from, to) == 0) return 0;
    int err = errno;
    if (wzsh_path_to_win32(from, wfrom, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL ||
        wzsh_path_to_win32(to, wto, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL) {
        errno = err;
        return -1;
    }
    /* 作ったばかりの from を、ウイルス対策などが調べていることもある */
    int is_held = query_hold(wto, DELETE) == HOLD_SHARING || query_hold(wfrom, DELETE) == HOLD_SHARING;
    if (!is_saved) {
        while (is_held && wait_a_moment()) {
            if (wzsh_rename(from, to) == 0) return 0;
        }
    }
    if (is_saved ? is_held : overwrite(wfrom, wto)) {
        wzsh_unlink(from);
        return 0;
    }
    errno = err;
    return -1;
}

/* h のアクセス権を、malloc した記述子で返す。読み取れなければ NULL を返す */
static PSECURITY_DESCRIPTOR read_access_list(HANDLE h) {
    DWORD size = 0;
    GetKernelObjectSecurity(h, DACL_SECURITY_INFORMATION, NULL, 0, &size);
    PSECURITY_DESCRIPTOR sd = size ? malloc(size) : NULL;
    if (sd && GetKernelObjectSecurity(h, DACL_SECURITY_INFORMATION, sd, size, &size)) return sd;
    free(sd);
    return NULL;
}

/*
 * 元のファイルのアクセス権を写す。フォルダから継承しない設定も引き継ぐ。
 * GetSecurityInfo() と SetNamedSecurityInfoW() は、初めて使うときに ntmarta.dll を読み込む。親が使う前に
 * fork した子では、読み込めずに失敗するため、使わない。
 */
static void copy_access_list(HANDLE from, const wchar_t *to) {
    SECURITY_DESCRIPTOR_CONTROL control;
    DWORD revision;
    PSECURITY_DESCRIPTOR sd = read_access_list(from);
    if (!sd) return;
    /* 継承を反映済みという印は、書き込むときに REQ を付けなければ消える */
    if (GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_AUTO_INHERITED))
        SetSecurityDescriptorControl(sd, SE_DACL_AUTO_INHERIT_REQ, SE_DACL_AUTO_INHERIT_REQ);
    HANDLE h = CreateFileW(to, WRITE_DAC, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        SetKernelObjectSecurity(h, DACL_SECURITY_INFORMATION, sd);
        CloseHandle(h);
    }
    free(sd);
}

/* 隠しファイルなどの属性を写す。読み取り専用は、次の書き込みを妨げるため写さない */
static void copy_attributes(HANDLE from, const wchar_t *to) {
    const DWORD KEPT = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
    FILE_BASIC_INFO info;
    if (!GetFileInformationByHandleEx(from, FileBasicInfo, &info, sizeof(info)) || !(info.FileAttributes & KEPT)) return;
    DWORD attr = GetFileAttributesW(to);
    if (attr != INVALID_FILE_ATTRIBUTES) SetFileAttributesW(to, attr | (info.FileAttributes & KEPT));
}

/*
 * ファイル from のアクセス権と属性を、置き換えに使う to へ写す。from がリンクなら、リンク先のものを写す。
 * アクセス権を持たないファイルシステムもあるため、失敗しても知らせない。
 */
void wzsh_copy_protection(const char *from, const char *to) {
    wchar_t wfrom[WZSH_PATH_CHARS], wto[WZSH_PATH_CHARS];
    if (wzsh_path_to_win32(from, wfrom, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL ||
        wzsh_path_to_win32(to, wto, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL) return;
    HANDLE h = CreateFileW(wfrom, READ_CONTROL | FILE_READ_ATTRIBUTES, SHARE_ALL, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    copy_access_list(h, wto);
    copy_attributes(h, wto);
    CloseHandle(h);
}
