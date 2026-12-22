/*
 * shim_lock.c - fcntl() による助言ロック
 *
 * LockFileEx のロックは「ハンドル単位・強制」であり、POSIX の「プロセス単位・助言」とは異なる。
 *   - 同じプロセスの別 FD からの再ロックが競合する
 *   - ロックした範囲への、他のハンドルからの読み書きまで拒否される
 *   - 複製されたハンドルを通じて fork した子にもロックが及ぶ
 * そこで、ロック専用に非継承のハンドルを開き直し、通常の読み書きが決して触れないファイル末尾の
 * 遥か先の 1 バイトだけをロックする。同一プロセス内の重複は (装置番号, ファイル番号) の表で吸収する。
 *
 * 制約: ロック範囲の指定は無視し、常にファイル全体のロックとして扱う (zsh は全体ロックしか使わない)。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"

#define MAX_LOCKS 64

typedef struct {
    HANDLE handle; /* NULL なら空き */
    uint64_t dev, ino;
    short type;
} file_lock_t;

static file_lock_t s_locks[MAX_LOCKS];
static int s_lock_count;
static DWORD s_owner_pid;

/* POSIX の規約どおり、fork した子はロックを受け継がない。ハンドルも非継承のため記録だけを消す */
static void forget_locks_of_parent(void) {
    if (s_owner_pid == g_real_pid) return;
    ZeroMemory(s_locks, sizeof(s_locks));
    s_lock_count = 0;
    s_owner_pid = g_real_pid;
}

static file_lock_t *find_lock(uint64_t dev, uint64_t ino) {
    for (int i = 0; i < MAX_LOCKS; i++) {
        if (s_locks[i].handle && s_locks[i].dev == dev && s_locks[i].ino == ino) return &s_locks[i];
    }
    return NULL;
}

static file_lock_t *free_slot(void) {
    for (int i = 0; i < MAX_LOCKS; i++) {
        if (!s_locks[i].handle) return &s_locks[i];
    }
    return NULL;
}

static void release(file_lock_t *lock) {
    CloseHandle(lock->handle); /* ロックはハンドルを閉じた時点で解除される */
    lock->handle = NULL;
    s_lock_count--;
}

/* ロック専用ハンドルを開いて即時ロックを試みる。競合時は NULL を返し errno を EAGAIN にする */
static HANDLE try_lock(int fd, short type) {
    HANDLE h = ReOpenFile(wzsh_fd_get_handle(fd), GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (h == INVALID_HANDLE_VALUE) {
        wzsh_win32_err_to_errno(GetLastError());
        return NULL;
    }
    OVERLAPPED far_beyond_eof;
    ZeroMemory(&far_beyond_eof, sizeof(far_beyond_eof));
    far_beyond_eof.OffsetHigh = 0x7fffffff;
    DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (type == F_WRLCK ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (LockFileEx(h, flags, 0, 1, 0, &far_beyond_eof)) return h;

    DWORD err = GetLastError();
    CloseHandle(h);
    if (err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING) errno = EAGAIN;
    else wzsh_win32_err_to_errno(err);
    return NULL;
}

int wzsh_fcntl_lock(int fd, int cmd, const struct flock *fl) {
    struct wzsh_stat st;
    forget_locks_of_parent();
    if (!fl) { errno = EFAULT; return -1; }
    if (wzsh_fstat_fn(fd, &st) != 0) return -1;

    file_lock_t *held = find_lock(st.st_dev, st.st_ino);
    if (held && held->type == fl->l_type) return 0;
    if (held) release(held);
    if (fl->l_type == F_UNLCK) return 0;

    file_lock_t *slot = free_slot();
    if (!slot) { errno = ENOLCK; return -1; }
    HANDLE h;
    for (unsigned idle = 0; !(h = try_lock(fd, fl->l_type)); idle++) {
        if (cmd != F_SETLKW || errno != EAGAIN) return -1;
        if (wzsh_check_signals() > 0) { errno = EINTR; return -1; }
        wzsh_wait_poll_tick(idle);
    }
    *slot = (file_lock_t){ h, st.st_dev, st.st_ino, fl->l_type };
    s_lock_count++;
    return 0;
}

/* POSIX では、そのファイルを指すどの FD を閉じてもプロセスのロックが解除される */
void wzsh_lock_on_close(int fd) {
    struct wzsh_stat st;
    if (s_lock_count == 0 || s_owner_pid != g_real_pid) return;
    if (g_fd_meta[fd].type != WZSH_FD_FILE || wzsh_fstat_fn(fd, &st) != 0) return;
    file_lock_t *held = find_lock(st.st_dev, st.st_ino);
    if (held) release(held);
}
