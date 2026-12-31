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
 * flock(2) 相当のロックも同じ仕組みで扱い、fcntl() のロックと互いに排他とする。こちらの持ち主は
 * プロセスではなく「開いたファイル」であり、同じファイルを開き直した別の FD とは競合し、
 * 開き直した側を閉じても解除されない。
 *
 * 制約: ロック範囲の指定は無視し、常にファイル全体のロックとして扱う (zsh は全体ロックしか使わない)。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"
#include "winzsh_tools.h"

#define MAX_LOCKS 64

typedef struct {
    HANDLE handle; /* NULL なら空き */
    uint64_t dev, ino;
    short type;
    int owner_fd; /* flock() で得たロックなら、対象の「開いたファイル」を指す FD。fcntl() のロックなら -1 */
} file_lock_t;

static file_lock_t s_locks[MAX_LOCKS];
static int s_lock_count;
static file_lock_t s_inherited[MAX_LOCKS]; /* fork 元が flock() で保持しているロック。handle は使わない */
static int s_inherited_count;
static HANDLE s_kept[MAX_LOCKS];          /* プロセスの終了まで保つロックのハンドル */
static int s_kept_count;
static DWORD s_owner_pid;

__declspec(dllimport) NTSTATUS NTAPI NtCompareObjects(HANDLE first, HANDLE second);

/* 2 つの FD が同じ「開いたファイル」(dup や fork で共有したもの) を指すか */
static int same_description(int fd1, int fd2) {
    HANDLE h1 = wzsh_fd_get_handle(fd1), h2 = wzsh_fd_get_handle(fd2);
    if (h1 == INVALID_HANDLE_VALUE || h2 == INVALID_HANDLE_VALUE) return 0;
    return fd1 == fd2 || NtCompareObjects(h1, h2) == STATUS_SUCCESS;
}

/*
 * fork した子はロックを受け継がない。ハンドルも非継承のため記録だけを移す。
 * flock() のロックは、親が保持していることを子から知るために控えておく。
 */
static void forget_locks_of_parent(void) {
    if (s_owner_pid == g_real_pid) return;
    for (int i = 0; i < MAX_LOCKS && s_inherited_count < MAX_LOCKS; i++) {
        if (s_locks[i].handle && s_locks[i].owner_fd >= 0) s_inherited[s_inherited_count++] = s_locks[i];
    }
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

/* fork 元が fd と同じ「開いたファイル」で保持していたロックの記録を返す */
static file_lock_t *find_inherited(int fd) {
    for (int i = 0; i < s_inherited_count; i++) {
        if (same_description(s_inherited[i].owner_fd, fd)) return &s_inherited[i];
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

/* ロックを取得して表へ登録する。wait が 0 なら競合時に EAGAIN で失敗する */
static int acquire(int fd, const struct wzsh_stat *st, short type, int owner_fd, int wait) {
    file_lock_t *slot = free_slot();
    if (!slot) { errno = ENOLCK; return -1; }
    HANDLE h;
    for (unsigned idle = 0; !(h = try_lock(fd, type)); idle++) {
        if (!wait || errno != EAGAIN) return -1;
        if (wzsh_check_signals() > 0) { errno = EINTR; return -1; }
        wzsh_wait_poll_tick(idle);
    }
    *slot = (file_lock_t){ h, st->st_dev, st->st_ino, type, owner_fd };
    s_lock_count++;
    return 0;
}

int wzsh_fcntl_lock(int fd, int cmd, const struct flock *fl) {
    struct wzsh_stat st;
    forget_locks_of_parent();
    if (!fl) { errno = EFAULT; return -1; }
    if (wzsh_fstat_fn(fd, &st) != 0) return -1;

    file_lock_t *held = find_lock(st.st_dev, st.st_ino);
    if (held && held->owner_fd >= 0) {
        if (fl->l_type == F_UNLCK) return 0;
        errno = cmd == F_SETLKW ? EDEADLK : EAGAIN;
        return -1;
    }
    if (held && held->type == fl->l_type) return 0;
    if (held) release(held);
    if (fl->l_type == F_UNLCK) return 0;
    return acquire(fd, &st, fl->l_type, -1, cmd == F_SETLKW);
}

static int is_locked_by_other(int fd) {
    HANDLE h = try_lock(fd, F_WRLCK);
    if (h) CloseHandle(h);
    return !h && errno == EAGAIN;
}

/*
 * flock(2) 相当。本来はサブシェルと元のシェルが 1 つのロックを共有するが、Windows のロックは
 * プロセスをまたげない。サブシェルで得たロックは、そのサブシェルが終わると解除される。
 * 元のシェルが保持しているロックは変えられないため、ENOTSUP で失敗させる。
 */
int wzsh_flock(int fd, int operation) {
    struct wzsh_stat st;
    forget_locks_of_parent();
    if (wzsh_fd_get_handle(fd) == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (g_fd_meta[fd].type != WZSH_FD_FILE) { errno = EINVAL; return -1; }
    if (wzsh_fstat_fn(fd, &st) != 0) return -1;

    int wait = !(operation & LOCK_NB);
    short type = (operation & LOCK_UN) ? F_UNLCK : (operation & LOCK_SH) ? F_RDLCK : F_WRLCK;
    file_lock_t *held = find_lock(st.st_dev, st.st_ino);
    if (held && (held->owner_fd < 0 || !same_description(held->owner_fd, fd))) {
        if (type == F_UNLCK) return 0;
        errno = wait ? EDEADLK : EAGAIN;
        return -1;
    }
    if (find_inherited(fd) && is_locked_by_other(fd)) { errno = ENOTSUP; return -1; }
    if (held && held->type == type) return 0;
    if (held) release(held);
    return type == F_UNLCK ? 0 : acquire(fd, &st, type, fd, wait);
}

/* ロックを、FD を閉じても解除されないようにする。記録を消し、ハンドルだけを残す */
static void keep_until_exit(file_lock_t *lock) {
    if (s_kept_count < MAX_LOCKS) s_kept[s_kept_count++] = lock->handle;
    lock->handle = NULL;
    s_lock_count--;
}

void wzsh_flock_keep(int fd) {
    struct wzsh_stat st;
    if (wzsh_fstat_fn(fd, &st) != 0) return;
    file_lock_t *held = find_lock(st.st_dev, st.st_ino);
    if (!held) return;
    keep_until_exit(held);
}

void wzsh_lock_release_kept(void) {
    if (s_owner_pid != g_real_pid) return; /* fork 元のハンドルである */
    while (s_kept_count > 0) CloseHandle(s_kept[--s_kept_count]);
}

/* fd と同じ「開いたファイル」を指す、fd 以外の FD を返す。無ければ -1 */
static int another_fd_of(int fd) {
    for (int i = 0; i < WZSH_MAX_FDS; i++) {
        if (i != fd && g_fd_meta[i].type == WZSH_FD_FILE && same_description(i, fd)) return i;
    }
    return -1;
}

/* fork 元のロックの記録から、閉じられる FD への参照を外す */
static void forget_inherited_fd(int fd) {
    for (int i = 0; i < s_inherited_count; i++) {
        if (s_inherited[i].owner_fd != fd) continue;
        s_inherited[i].owner_fd = another_fd_of(fd);
        if (s_inherited[i].owner_fd < 0) s_inherited[i--] = s_inherited[--s_inherited_count];
    }
}

/*
 * FD を閉じるときのロックの解除。fcntl() のロックは、そのファイルを指すどの FD を閉じても解除される。
 * flock() のロックは、ロックした「開いたファイル」を指す最後の FD を閉じたときに解除される。
 */
void wzsh_lock_on_close(int fd) {
    struct wzsh_stat st;
    if (s_lock_count == 0 && s_inherited_count == 0) return;
    forget_locks_of_parent();
    if (g_fd_meta[fd].type != WZSH_FD_FILE) return;
    forget_inherited_fd(fd);
    if (s_lock_count == 0 || wzsh_fstat_fn(fd, &st) != 0) return;
    file_lock_t *held = find_lock(st.st_dev, st.st_ino);
    if (!held) return;
    if (held->owner_fd >= 0) {
        if (held->owner_fd != fd) return;
        held->owner_fd = another_fd_of(fd);
        if (held->owner_fd >= 0) return;
    }
    release(held);
}

/*
 * execve() のラッパになる直前に呼ぶ。POSIX では exec した先のプログラムがロックを持ち続けるため、
 * この後で FD を閉じても解除されないようにする。
 */
void wzsh_lock_keep_for_exec(void) {
    if (s_lock_count == 0) return;
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].type == WZSH_FD_FILE && g_fd_meta[fd].cloexec) wzsh_lock_on_close(fd);
    }
    for (int i = 0; i < MAX_LOCKS; i++) {
        if (s_locks[i].handle) keep_until_exit(&s_locks[i]);
    }
    s_inherited_count = 0;
}
