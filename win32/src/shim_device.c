/*
 * shim_device.c - Windows に相当するものが無いデバイス (/dev/zero, /dev/full, /dev/random, /dev/urandom)
 *
 * 実体は NUL を開いたハンドルであり、読み書きの内容は FD の種別を見て互換層が作る。
 * 外部プログラムは NUL しか見えないため、標準入力に使われたときだけ、exec ラッパがパイプへ内容を流す。
 */
#include "winzsh_internal.h"

#define WZSH_FEED_CHUNK 65536

static const struct {
    const char *path;
    wzsh_fd_type_t type;
} s_devices[] = {
    { "/dev/zero",    WZSH_FD_DEV_ZERO },
    { "/dev/full",    WZSH_FD_DEV_FULL },
    { "/dev/random",  WZSH_FD_DEV_RANDOM },
    { "/dev/urandom", WZSH_FD_DEV_RANDOM },
};

/* パスが指すデバイスの種別を返す。該当しなければ WZSH_FD_NONE */
wzsh_fd_type_t wzsh_device_type(const char *path) {
    if (strncmp(path, "/dev/", 5) != 0) return WZSH_FD_NONE;
    for (size_t i = 0; i < sizeof(s_devices) / sizeof(s_devices[0]); i++) {
        if (strcmp(path, s_devices[i].path) == 0) return s_devices[i].type;
    }
    return WZSH_FD_NONE;
}

int wzsh_is_device_type(wzsh_fd_type_t type) {
    return type == WZSH_FD_DEV_ZERO || type == WZSH_FD_DEV_FULL || type == WZSH_FD_DEV_RANDOM;
}

/*
 * デバイスを開く。対象外のパスなら WZSH_DEVICE_NOT_MINE を返す。
 * /dev/full は読み取り専用で開き、stdio や外部プログラムが直接書いた場合にも失敗させる。
 */
int wzsh_device_open(const char *path, int flags, int cloexec) {
    wzsh_fd_type_t type = wzsh_device_type(path);
    if (type == WZSH_FD_NONE) return WZSH_DEVICE_NOT_MINE;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    DWORD access = type == WZSH_FD_DEV_FULL ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
    HANDLE h = CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
    if (fd < 0) {
        CloseHandle(h);
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(fd, type, cloexec, flags);
    return fd;
}

ssize_t wzsh_device_read(wzsh_fd_type_t type, void *buf, size_t count) {
    if (count > 0x7fffffff) count = 0x7fffffff;
    if (type == WZSH_FD_DEV_RANDOM) return wzsh_getrandom(buf, count, 0);
    memset(buf, 0, count);
    return (ssize_t)count;
}

ssize_t wzsh_device_write(wzsh_fd_type_t type, size_t count) {
    if (type == WZSH_FD_DEV_FULL) {
        errno = ENOSPC;
        return -1;
    }
    return (ssize_t)count;
}

/*
 * 外部プログラムの標準入力へデバイスの内容を流すためのパイプを作る。
 * 読み取り側を out_read に置き、書き込み側を返す。
 */
HANDLE wzsh_device_feed_create(HANDLE *out_read) {
    wchar_t name[96];
    _snwprintf(name, 96, L"\\\\.\\pipe\\winzsh-dev-%lu-%llu", (unsigned long)GetCurrentProcessId(),
               (unsigned long long)GetTickCount64());
    HANDLE hWrite = CreateNamedPipeW(name, PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED,
                                     PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                     1, WZSH_FEED_CHUNK, WZSH_FEED_CHUNK, 0, NULL);
    if (hWrite == INVALID_HANDLE_VALUE) return NULL;
    *out_read = CreateFileW(name, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (*out_read != INVALID_HANDLE_VALUE) return hWrite;
    CloseHandle(hWrite);
    return NULL;
}

/* 1 回分を書き込む。相手が読み終えるか、プロセスが終了するまで待つ。続けられなければ 0 を返す */
static int feed_once(HANDLE hWrite, HANDLE hEvent, HANDLE hChild, const void *buf) {
    OVERLAPPED ov;
    ZeroMemory(&ov, sizeof(ov));
    ov.hEvent = hEvent;
    DWORD written = 0;
    if (WriteFile(hWrite, buf, WZSH_FEED_CHUNK, NULL, &ov)) return 1;
    if (GetLastError() != ERROR_IO_PENDING) return 0;
    HANDLE waits[2] = { hChild, hEvent };
    if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) {
        CancelIo(hWrite);
        GetOverlappedResult(hWrite, &ov, &written, TRUE);
        return 0;
    }
    return GetOverlappedResult(hWrite, &ov, &written, FALSE);
}

/* 子が読むのをやめるか終了するまで、デバイスの内容を流し続ける */
void wzsh_device_feed_run(wzsh_fd_type_t type, HANDLE hWrite, HANDLE hChild) {
    static unsigned char buf[WZSH_FEED_CHUNK];
    HANDLE hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    while (hEvent && wzsh_device_read(type, buf, sizeof(buf)) > 0 && feed_once(hWrite, hEvent, hChild, buf)) {
    }
    if (hEvent) CloseHandle(hEvent);
    CloseHandle(hWrite);
}
