/*
 * shim_clipboard.c - クリップボードをファイルとして見せる /dev/clipboard (zsh 側)
 *
 * クローンした子では user32 を使えないため、実際の読み書きは補助プロセス (shim_clipboard_helper.c) が行い、
 * FD はその補助プロセスとつながるパイプにする。外部プログラムの標準入出力にも、そのまま使える。
 *
 * 読み取り: 開いた時点の内容がパイプから届く。
 * 書き込み: 書き込み側が (他プロセスの複製も含めて) すべて閉じると EOF になり、補助プロセスが反映する。
 *           最後の 1 つを閉じた zsh は反映を待つため、次のコマンドからは新しい内容が見える。
 * 引数:     外部プログラムの引数に書かれた場合は、一時ファイルを代わりに渡し、書き換えられていれば反映する。
 */
#include "winzsh_internal.h"
#include "winzsh_clipboard.h"

#define CLIP_TIMEOUT_MS 30000
#define CLIP_ARGS_MAX   8
#define CLIP_DIR_PREFIX L"winzsh-clip-"

static const struct {
    const char *path;
    const char *format;
    const wchar_t *leaf;            /* 引数の代わりに渡す一時ファイルの名前 */
} s_formats[] = {
    { "/dev/clipboard",         "text",    L"clipboard.txt" },
    { "/dev/clipboard/text",    "text",    L"clipboard.txt" },
    { "/dev/clipboard/png",     "png",     L"clipboard.png" },
    { "/dev/clipboard/html",    "html",    L"clipboard.html" },
    { "/dev/clipboard/files",   "files",   L"files.txt" },
    { "/dev/clipboard/formats", "formats", L"formats.txt" },
};

typedef struct {
    int format;
    int existed;
    wchar_t dir[MAX_PATH];
    wchar_t file[MAX_PATH + 32];
    WIN32_FILE_ATTRIBUTE_DATA before;
} clip_arg_t;

static clip_arg_t s_args[CLIP_ARGS_MAX];
static int s_arg_count;
static int s_commit_failed;

static int find_format(const char *path) {
    if (strncmp(path, "/dev/clipboard", 14) != 0) return -1;
    for (int i = 0; i < (int)(sizeof(s_formats) / sizeof(s_formats[0])); i++) {
        if (strcmp(path, s_formats[i].path) == 0) return i;
    }
    return -1;
}

int wzsh_is_clipboard_path(const char *path) {
    return find_format(path) >= 0;
}

/* --- 補助プロセス --- */

static HANDLE start_helper(const char *action, int format, HANDLE hIn, HANDLE hOut) {
    wchar_t cmd[MAX_PATH + 96];
    _snwprintf(cmd, MAX_PATH + 96, L"\"%ls\" " WZSH_CLIP_OPTION " %hs %hs", g_self_exe_w, action,
               s_formats[format].format);
    return wzsh_spawn_helper(cmd, hIn, hOut);
}

/* 中断や終了を求めるシグナルが届いているか調べる。ハンドラは実行しない */
static int interrupted(void) {
    const uint64_t stop = (1ULL << SIGINT) | (1ULL << SIGTERM) | (1ULL << SIGHUP) | (1ULL << SIGQUIT);
    return g_my_slot && (g_my_slot->pending_sigs & ~g_my_slot->ignored_sigs & stop) != 0;
}

/* 補助プロセスの終了を待ち、終了コードを返す。応答しなければ打ち切る */
static DWORD wait_helper(HANDLE hHelper) {
    ULONGLONG deadline = GetTickCount64() + CLIP_TIMEOUT_MS;
    while (WaitForSingleObject(hHelper, 20) == WAIT_TIMEOUT) {
        int stop = interrupted();
        if (!stop && GetTickCount64() < deadline) continue;
        g_NtTerminateProcess(hHelper, stop ? WZSH_CLIP_INTERRUPTED : WZSH_CLIP_BUSY);
        WaitForSingleObject(hHelper, 1000);
        break;
    }
    DWORD code = WZSH_CLIP_FAILED;
    GetExitCodeProcess(hHelper, &code);
    return code == STILL_ACTIVE ? WZSH_CLIP_BUSY : code;
}

static int errno_from_status(DWORD status) {
    if (status == WZSH_CLIP_NO_FORMAT) return ENOENT;
    if (status == WZSH_CLIP_INTERRUPTED) return EINTR;
    return status == WZSH_CLIP_BUSY ? EAGAIN : EIO;
}

static const char *describe_status(DWORD status) {
    switch (status) {
    case WZSH_CLIP_BUSY:     return "clipboard is in use by another program";
    case WZSH_CLIP_INTERRUPTED: return "interrupted";
    case WZSH_CLIP_BAD_TEXT: return "not valid UTF-8 text";
    case WZSH_CLIP_BAD_PNG:  return "not a PNG image";
    case WZSH_CLIP_BAD_FILE: return "no such file in the list";
    default:                 return "can't set the clipboard";
    }
}

/* 反映の失敗を利用者へ伝える。閉じる処理の結果は zsh が見ないため、終了状態は別に取り出させる */
static void report_commit(DWORD status) {
    if (status == WZSH_CLIP_OK) return;
    char msg[128];
    int n = snprintf(msg, sizeof(msg), "zsh: /dev/clipboard: %s\n", describe_status(status));
    s_commit_failed = 1;
    wzsh_write(2, msg, (size_t)n);
}

int wzsh_clipboard_take_failure(void) {
    int failed = s_commit_failed;
    s_commit_failed = 0;
    return failed;
}

/* --- FD としての読み書き --- */

static int create_clip_pipe(HANDLE *out_read, HANDLE *out_write) {
    static LONG seq;
    wchar_t name[128];
    _snwprintf(name, 128, L"\\\\.\\pipe\\winzsh-clip-%lu-%ld-%llu", (unsigned long)g_real_pid, (long)++seq,
               (unsigned long long)GetTickCount64());
    return wzsh_create_pipe_pair(name, out_read, out_write);
}

/* 内容の先頭が届くか、補助プロセスが終わるまで待つ。読めない場合は errno を設定して -1 を返す */
static int wait_first_output(HANDLE hHelper, HANDLE hRead) {
    ULONGLONG deadline = GetTickCount64() + CLIP_TIMEOUT_MS;
    for (unsigned idle = 0;; idle++) {
        DWORD avail = 0;
        if (!PeekNamedPipe(hRead, NULL, 0, NULL, &avail, NULL)) break;
        if (avail > 0) return 0;
        if (interrupted() || GetTickCount64() > deadline) {
            errno = interrupted() ? EINTR : EAGAIN;
            g_NtTerminateProcess(hHelper, WZSH_CLIP_BUSY);
            return -1;
        }
        wzsh_wait_poll_tick(idle);
    }
    DWORD status = wait_helper(hHelper);
    if (status == WZSH_CLIP_OK) return 0;
    errno = errno_from_status(status);
    return -1;
}

static int adopt_pipe(HANDLE h, int crt_flags, int cloexec, int flags) {
    int fd = _open_osfhandle((intptr_t)h, crt_flags | _O_BINARY);
    if (fd < 0) {
        CloseHandle(h);
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(fd, WZSH_FD_PIPE, cloexec, flags & ~(O_CREAT | O_TRUNC | O_APPEND | O_EXCL));
    return fd;
}

static int open_reader(int format, int cloexec, int flags) {
    HANDLE hRead, hWrite;
    if (create_clip_pipe(&hRead, &hWrite) != 0) return -1;
    HANDLE hHelper = start_helper("get", format, NULL, hWrite);
    CloseHandle(hWrite);
    int rc = hHelper ? wait_first_output(hHelper, hRead) : -1;
    int saved = errno;
    if (hHelper) CloseHandle(hHelper);
    if (rc == 0) return adopt_pipe(hRead, _O_RDONLY, cloexec, flags);
    CloseHandle(hRead);
    errno = saved;
    return -1;
}

static int open_writer(int format, int cloexec, int flags) {
    int append = (flags & O_APPEND) != 0;
    const char *name = s_formats[format].format;
    if (strcmp(name, "formats") == 0) {
        errno = EACCES;
        return -1;
    }
    if (append && strcmp(name, "text") != 0) {
        errno = EINVAL;
        return -1;
    }
    HANDLE hRead, hWrite;
    if (create_clip_pipe(&hRead, &hWrite) != 0) return -1;
    HANDLE hHelper = start_helper(append ? "append" : "set", format, hRead, NULL);
    int saved = errno;
    CloseHandle(hRead);
    if (!hHelper) {
        CloseHandle(hWrite);
        errno = saved;
        return -1;
    }
    int fd = adopt_pipe(hWrite, 0, cloexec, flags);
    if (fd < 0) {
        CloseHandle(hHelper);
        return -1;
    }
    /* fork した子が最後の 1 つを閉じる場合にも反映を待てるよう、継承させる */
    SetHandleInformation(hHelper, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    g_fd_meta[fd].clip_commit = hHelper;
    return fd;
}

/* open() のうち /dev/clipboard に対する処理。対象外のパスなら WZSH_DEVICE_NOT_MINE を返す */
int wzsh_clipboard_open(const char *path, int flags, int cloexec) {
    int format = find_format(path);
    if (format < 0) return WZSH_DEVICE_NOT_MINE;
    switch (flags & O_ACCMODE) {
    case O_RDONLY: return open_reader(format, cloexec, flags);
    case O_WRONLY: return open_writer(format, cloexec, flags);
    default:
        errno = EINVAL;     /* 1 つの FD での読み書き (<>) は、反映の時点を決められない */
        return -1;
    }
}

/* --- 閉じるときの反映 --- */

typedef struct {
    ULONG attributes;
    ACCESS_MASK access;
    ULONG handle_count;
    ULONG pointer_count;
    ULONG reserved[10];
} object_basic_info_t;

__declspec(dllimport) NTSTATUS NTAPI NtQueryObject(HANDLE h, int cls, PVOID info, ULONG size, PULONG needed);

/* 同じパイプの書き込み側を、他のプロセスも含めて誰も持っていないか調べる */
static int is_last_handle(HANDLE h) {
    object_basic_info_t info;
    return NtQueryObject(h, 0, &info, sizeof(info), NULL) == STATUS_SUCCESS && info.handle_count == 1;
}

int wzsh_clipboard_is_writer(int fd) {
    return g_fd_meta[fd].clip_commit != NULL;
}

/* 書き込み側の FD を 1 つでも持っているか判定する */
int wzsh_clipboard_has_writer(void) {
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].clip_commit) return 1;
    }
    return 0;
}

/*
 * FD を閉じる直前に呼ぶ。このプロセスで最後の複製であれば、待つべき補助プロセスを返す。
 * 他のプロセスにまだ書き手が残っている場合は、反映がいつになるか分からないため待たない。
 */
HANDLE wzsh_clipboard_before_close(int fd) {
    HANDLE hHelper = g_fd_meta[fd].clip_commit;
    if (!hHelper) return NULL;
    for (int i = 0; i < WZSH_MAX_FDS; i++) {
        if (i != fd && g_fd_meta[i].clip_commit == hHelper) return NULL;
    }
    if (is_last_handle(wzsh_fd_get_handle(fd))) return hHelper;
    CloseHandle(hHelper);
    return NULL;
}

/* FD を閉じた直後に呼ぶ。反映を待ち、失敗していれば伝える */
void wzsh_clipboard_after_close(HANDLE hHelper) {
    if (!hHelper) return;
    int saved = errno;
    DWORD status = wait_helper(hHelper);
    CloseHandle(hHelper);
    report_commit(status);
    errno = saved;
}

/* --- 外部プログラムの引数 --- */

/* 一時フォルダを中のファイルごと消す。中にはフォルダを作らない前提である */
static void discard_dir(const wchar_t *dir) {
    wchar_t path[MAX_PATH * 2];
    WIN32_FIND_DATAW found;
    _snwprintf(path, MAX_PATH * 2, L"%ls\\*", dir);
    HANDLE hFind = FindFirstFileW(path, &found);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            _snwprintf(path, MAX_PATH * 2, L"%ls\\%ls", dir, found.cFileName);
            DeleteFileW(path);
        } while (FindNextFileW(hFind, &found));
        FindClose(hFind);
    }
    RemoveDirectoryW(dir);
}

/* 強制終了されたプロセスが残した一時フォルダを片付ける */
static void sweep_stale_dirs(const wchar_t *temp) {
    wchar_t path[MAX_PATH * 2];
    WIN32_FIND_DATAW found;
    _snwprintf(path, MAX_PATH * 2, L"%ls" CLIP_DIR_PREFIX L"*", temp);
    HANDLE hFind = FindFirstFileW(path, &found);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        DWORD pid = wcstoul(found.cFileName + wcslen(CLIP_DIR_PREFIX), NULL, 10);
        if (pid == 0 || wzsh_is_win32_pid_alive(pid)) continue;
        _snwprintf(path, MAX_PATH * 2, L"%ls%ls", temp, found.cFileName);
        discard_dir(path);
    } while (FindNextFileW(hFind, &found));
    FindClose(hFind);
}

static int make_arg_dir(clip_arg_t *arg) {
    wchar_t temp[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, temp);
    if (n == 0 || n > MAX_PATH - 64) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (s_arg_count == 0) sweep_stale_dirs(temp);
    _snwprintf(arg->dir, MAX_PATH, L"%ls" CLIP_DIR_PREFIX L"%lu-%d", temp, (unsigned long)g_real_pid, s_arg_count);
    discard_dir(arg->dir);
    if (!CreateDirectoryW(arg->dir, NULL)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    _snwprintf(arg->file, MAX_PATH + 32, L"%ls\\%ls", arg->dir, s_formats[arg->format].leaf);
    return 0;
}

/* 今の内容を一時ファイルへ書き出す。その形式が無ければファイルを作らず、読んだプログラムに失敗させる */
static int export_arg(clip_arg_t *arg) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE hOut = CreateFileW(arg->file, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (hOut == INVALID_HANDLE_VALUE) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    HANDLE hHelper = start_helper("get", arg->format, NULL, hOut);
    int saved = errno;
    CloseHandle(hOut);
    if (!hHelper) {
        errno = saved;
        return -1;
    }
    DWORD status = wait_helper(hHelper);
    CloseHandle(hHelper);
    if (status == WZSH_CLIP_NO_FORMAT) return DeleteFileW(arg->file) ? 0 : -1;
    if (status != WZSH_CLIP_OK) {
        errno = errno_from_status(status);
        return -1;
    }
    arg->existed = GetFileAttributesExW(arg->file, GetFileExInfoStandard, &arg->before);
    return 0;
}

/* 引数の /dev/clipboard を一時ファイルへ置き換える。戻り値は free() で解放する。失敗なら NULL と errno を返す */
wchar_t *wzsh_clipboard_make_arg(const char *path) {
    if (s_arg_count == CLIP_ARGS_MAX) {
        errno = E2BIG;
        return NULL;
    }
    clip_arg_t *arg = &s_args[s_arg_count];
    ZeroMemory(arg, sizeof(*arg));
    arg->format = find_format(path);
    if (make_arg_dir(arg) != 0) return NULL;
    if (export_arg(arg) != 0) {
        int saved = errno;
        discard_dir(arg->dir);
        errno = saved;
        return NULL;
    }
    s_arg_count++;
    return _wcsdup(arg->file);
}

static int arg_was_written(const clip_arg_t *arg) {
    WIN32_FILE_ATTRIBUTE_DATA now;
    if (!GetFileAttributesExW(arg->file, GetFileExInfoStandard, &now)) return 0;
    return !arg->existed || now.nFileSizeLow != arg->before.nFileSizeLow || now.nFileSizeHigh != arg->before.nFileSizeHigh ||
           CompareFileTime(&now.ftLastWriteTime, &arg->before.ftLastWriteTime) != 0;
}

static DWORD import_arg(const clip_arg_t *arg) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (strcmp(s_formats[arg->format].format, "formats") == 0) return WZSH_CLIP_FAILED;
    HANDLE hIn = CreateFileW(arg->file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                             OPEN_EXISTING, 0, NULL);
    if (hIn == INVALID_HANDLE_VALUE) return WZSH_CLIP_FAILED;
    HANDLE hHelper = start_helper("set", arg->format, hIn, NULL);
    CloseHandle(hIn);
    if (!hHelper) return WZSH_CLIP_FAILED;
    DWORD status = wait_helper(hHelper);
    CloseHandle(hHelper);
    return status;
}

/* 外部プログラムの終了後に、書き換えられた一時ファイルを反映して片付ける */
void wzsh_clipboard_finish_args(void) {
    for (int i = 0; i < s_arg_count; i++) {
        if (arg_was_written(&s_args[i])) report_commit(import_arg(&s_args[i]));
        discard_dir(s_args[i].dir);
    }
    s_arg_count = 0;
}

int wzsh_clipboard_has_args(void) {
    return s_arg_count > 0;
}
