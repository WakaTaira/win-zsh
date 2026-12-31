/*
 * shim_fifo.c - プロセス置換 <(...) / >(...) を Windows の名前付きパイプで実現する
 *
 * Windows の名前付きパイプは「作った側が接続を待ち、開いた側が接続する」非対称な仕組みであり、
 * 1 インスタンスにつき 1 回しか開けない。一方、FIFO を受け取るプログラムの多くは、本来の読み書きの前に
 * 属性確認のために何度か開閉する (Rust 製は 1 回、MSYS 製の sort や wc は 3 回)。
 * そこで複数のインスタンスを用意しておき、実際に読み書きを始めた接続だけを本命として採用する。
 */
#include "winzsh_internal.h"

#define FIFO_MAX 32
#define FIFO_INSTANCES 8
#define FIFO_BUFFER_SIZE 65536
#define FIFO_IDLE_CLIENT_MS 50      /* 読み書きを始めない接続も、これだけ続けば本命とみなす */
#define FIFO_MAGIC_PROBE_SIZE 3     /* MSYS / Cygwin の stat() が実行形式の判定のために読む長さ */
#define FIFO_EMPTY_WRITER_MS 25     /* 何も書かずに閉じた接続の後、次の接続を待つ時間 */

/* 接続を待つ側へ fork で引き渡すサーバハンドル */
typedef struct {
    int in_use;
    DWORD creator_pid;
    char posix_path[256];
    HANDLE server[FIFO_INSTANCES];
} pending_fifo_t;

/* 自分が作り、まだ後始末していないパイプの記録。相手の現れない接続待ちを終わらせるために使う */
typedef struct {
    DWORD creator_pid;
    LONG seq;
    wchar_t name[128];
} created_fifo_t;

typedef struct {
    ULONG type, configuration, max_instances, current_instances;
    ULONG inbound_quota, read_data_available, outbound_quota, write_quota_available;
    ULONG state, end;
} pipe_local_info_t;

enum { PIPE_LOCAL_INFORMATION_CLASS = 24 };
enum { PIPE_STATE_LISTENING = 2, PIPE_STATE_CONNECTED = 3 };

static pending_fifo_t s_pending[FIFO_MAX];
static created_fifo_t s_created[FIFO_MAX];

static LONG next_seq(void) {
    return g_shm ? InterlockedIncrement(&g_shm->fifo_seq) : (LONG)GetTickCount();
}

/* プロセス置換用のユニークな //./pipe/... パスを生成して返す。乱数を得られなくても、作成時に名前の重なりを検出する */
char *wzsh_alloc_namedpipe_path(void) {
    static char buf[128];
    char token[WZSH_PIPE_TOKEN_CHARS] = "";
    wzsh_make_pipe_token(token);
    snprintf(buf, sizeof(buf), WZSH_PROCSUBST_PREFIX "%lu-%ld-%s", (unsigned long)g_my_pid, (long)next_seq(), token);
    return buf;
}

static int is_pipe_path(const char *path) {
    return strncmp(path, "//./pipe/", 9) == 0 || strncmp(path, "\\\\.\\pipe\\", 9) == 0;
}

static void pipe_path_to_wide(const char *path, wchar_t out[128]) {
    wchar_t leaf[100];
    wzsh_utf8_to_wide(path + 9, leaf, 100);
    _snwprintf(out, 128, L"\\\\.\\pipe\\%ls", leaf);
}

static void close_servers(pending_fifo_t *f, HANDLE keep) {
    for (int k = 0; k < FIFO_INSTANCES; k++) {
        if (f->server[k] && f->server[k] != keep) CloseHandle(f->server[k]);
        f->server[k] = NULL;
    }
    f->in_use = 0;
}

static void remember_created(const wchar_t *name) {
    for (int i = 0; i < FIFO_MAX; i++) {
        if (s_created[i].creator_pid == g_my_pid) continue;
        s_created[i].creator_pid = g_my_pid;
        s_created[i].seq = next_seq();
        wcsncpy(s_created[i].name, name, 127);
        return;
    }
}

/*
 * すべてのインスタンスを待ち受け状態で作る。1 つも作れなければ -1 を返す。
 * 同じ名前を先に作った者がいれば、その権限に従うことになるため失敗させる。
 */
static int create_servers(pending_fifo_t *f, const wchar_t *name) {
    for (int k = 0; k < FIFO_INSTANCES; k++) {
        HANDLE h = wzsh_create_named_pipe(name, PIPE_ACCESS_DUPLEX | (k == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                          PIPE_TYPE_BYTE | PIPE_READMODE_BYTE, FIFO_INSTANCES, FIFO_BUFFER_SIZE, TRUE);
        f->server[k] = h == INVALID_HANDLE_VALUE ? NULL : h;
        if (k == 0 && !f->server[0]) {
            wzsh_win32_err_to_errno(GetLastError());
            return -1;
        }
    }
    return 0;
}

/* mkfifo() 実装。zsh がプロセス置換のために作るもの以外は、ファイルとして作る (shim_mkfifo.c) */
int wzsh_mkfifo(const char *path, mode_t mode) {
    (void)mode;
    if (!path) { errno = EINVAL; return -1; }
    if (!is_pipe_path(path)) return wzsh_create_fifo_file(path);

    pending_fifo_t *f = NULL;
    for (int i = 0; i < FIFO_MAX && !f; i++) {
        if (!s_pending[i].in_use) f = &s_pending[i];
    }
    if (!f) { errno = ENFILE; return -1; }

    wchar_t name[128];
    pipe_path_to_wide(path, name);
    if (create_servers(f, name) != 0) return -1;

    f->in_use = 1;
    f->creator_pid = g_my_pid;
    strncpy(f->posix_path, path, sizeof(f->posix_path) - 1);
    remember_created(name);
    WZSH_TRACE("mkfifo", "path=\"%s\"", path);
    return 0;
}

int wzsh_mknod(const char *path, mode_t mode, dev_t dev) {
    (void)dev;
    if (S_ISFIFO(mode)) return wzsh_mkfifo(path, mode);
    errno = ENOSYS;
    return -1;
}

/* fork 完了直後に親プロセス側で余剰なサーバハンドルを閉じ、子終了時の即座の EOF を保証する */
void wzsh_close_parent_pending_fifos(void) {
    for (int i = 0; i < FIFO_MAX; i++) {
        if (s_pending[i].in_use && s_pending[i].creator_pid == g_my_pid) close_servers(&s_pending[i], NULL);
    }
}

/* 指定パスのサーバハンドルを自プロセスが抱えていれば解放する。解放したなら 1 を返す */
int wzsh_release_pending_fifo_by_path(const char *path) {
    if (!path) return 0;
    for (int i = 0; i < FIFO_MAX; i++) {
        if (!s_pending[i].in_use || strcmp(s_pending[i].posix_path, path) != 0) continue;
        close_servers(&s_pending[i], NULL);
        return 1;
    }
    return 0;
}

/* --- 相手の現れない接続待ちの解放 --- */

/* 待ち受け中の全インスタンスへ空の接続を行う。待つ側は本命が来ないと分かり、EOF / EPIPE へ進む */
static void release_waiter(created_fifo_t *f) {
    for (int i = 0; i < FIFO_INSTANCES; i++) {
        HANDLE h = CreateFileW(f->name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (h == INVALID_HANDLE_VALUE) break;
        CloseHandle(h);
    }
    f->creator_pid = 0;
}

/* 自プロセスの終了時に、作ったパイプすべての待ち手を解放する */
void wzsh_release_created_fifos(void) {
    for (int i = 0; i < FIFO_MAX; i++) {
        if (s_created[i].creator_pid == g_my_pid) release_waiter(&s_created[i]);
    }
}

/* unlink() のうちパイプ名に対する処理。対象がパイプであれば 1 を返す */
int wzsh_unlink_fifo(const char *path) {
    int was_pending = wzsh_release_pending_fifo_by_path(path);
    if (!is_pipe_path(path)) return was_pending;
    wchar_t name[128];
    pipe_path_to_wide(path, name);
    for (int i = 0; i < FIFO_MAX; i++) {
        if (s_created[i].creator_pid == g_my_pid && _wcsicmp(name, s_created[i].name) == 0) {
            release_waiter(&s_created[i]);
        }
    }
    return 1;
}

/*
 * パイプの作成後に生まれた子がすべて接続待ちであるかを調べる (ロック保持前提)。
 * 自分が子を待って眠る間にこの状態になれば、パイプを開き得るプロセスはもう存在しない。
 */
static int only_waiters_remain(LONG seq) {
    int waiters = 0;
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *p = &g_shm->procs[i];
        if (!p->in_use || p->ppid != g_my_pid || p->birth_seq - seq <= 0) continue;
        if (p->state != WZSH_PROC_RUNNING && p->state != WZSH_PROC_STOPPED) continue;
        if (!p->fifo_waiting) return 0;
        waiters++;
    }
    return waiters > 0;
}

/*
 * 子の終了を待つ間に呼ぶ。`true >(cat)` のように誰も開かなかったパイプの待ち手を解放する
 * (zsh は待ち手自身の終了を待ってからパイプを unlink するため、ここで解放しないと互いに待ち続ける)。
 */
void wzsh_release_orphaned_fifos(void) {
    if (!g_shm || !g_my_slot) return;
    for (int i = 0; i < FIFO_MAX; i++) {
        if (s_created[i].creator_pid != g_my_pid) continue;
        wzsh_shm_lock();
        /* 未処理の SIGCHLD があれば、待機から戻った自分自身がこの後でパイプを開く可能性がある */
        int child_pending = (g_my_slot->pending_sigs >> SIGCHLD) & 1ULL;
        int orphaned = !child_pending && only_waiters_remain(s_created[i].seq);
        wzsh_shm_unlock();
        if (orphaned) release_waiter(&s_created[i]);
    }
}

/* --- 接続の受付 --- */

static int query_pipe(HANDLE h, pipe_local_info_t *info) {
    ULONG_PTR io_status[2];     /* IO_STATUS_BLOCK 相当 */
    return g_NtQueryInformationFile(h, io_status, info, sizeof(*info), PIPE_LOCAL_INFORMATION_CLASS) >= 0;
}

/* 接続相手が同じセッションの zsh であるか。zsh は属性確認のためだけにパイプを開くことがない */
static int client_is_zsh(HANDLE h) {
    ULONG pid = 0;
    if (!g_shm || !GetNamedPipeClientProcessId(h, &pid)) return 0;
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *p = &g_shm->procs[i];
        if (!p->in_use) continue;
        if (p->pid == pid || (p->win32_exec_pid == pid && p->exec_is_shell)) return 1;
    }
    return 0;
}

/*
 * 相手側で待っている読み取りの要求量を返す (無ければ 0)。
 * NPFS は、相手の読み取りが待っている間、その要求量をこちらの書き込み可能量から差し引いて報告する。
 */
static ULONG pending_read_size(const pipe_local_info_t *info) {
    if (info->state != PIPE_STATE_CONNECTED) return 0;
    return info->outbound_quota - info->write_quota_available;
}

/* 接続済みの相手が、いま待っている読み取りの要求量を返す。相手が居なくなっていれば -1 */
long wzsh_fifo_wanted_bytes(HANDLE server) {
    pipe_local_info_t info;
    if (!query_pipe(server, &info) || info.state != PIPE_STATE_CONNECTED) return -1;
    return (long)pending_read_size(&info);
}

/* 相手が本来の読み書きを始めたか */
static int client_has_started(const pipe_local_info_t *info, int we_write) {
    return we_write ? pending_read_size(info) > 0 : info->read_data_available > 0;
}

typedef struct {
    ULONGLONG connected_at[FIFO_INSTANCES];     /* 最初に接続を確認した時刻 (0 = 未接続) */
    ULONGLONG last_activity;
    int listening;
    int connected;
} accept_state_t;

/*
 * まだ読み書きを始めていない接続 idle を採用する前に、読み書きを始めた接続が他に無いかを調べ直す。
 * 書き手が終わると、作り手の zsh が残りのインスタンスへ空の接続を行う (release_waiter)。1 巡する間に
 * 書き手の接続と終了、空の接続が続けて起きると、中身のある方を通り過ぎた後で空の接続に当たる。
 * 空の接続が見えた時点で書き込みは済んでいるため、調べ直せば必ず中身のある方が見つかる。
 */
static int prefer_started_client(const pending_fifo_t *f, int idle, int we_write) {
    for (int k = 0; k < FIFO_INSTANCES; k++) {
        pipe_local_info_t info;
        if (!f->server[k] || !query_pipe(f->server[k], &info) || info.state == PIPE_STATE_LISTENING) continue;
        if (pending_read_size(&info) != FIFO_MAGIC_PROBE_SIZE && client_has_started(&info, we_write)) return k;
    }
    return idle;
}

/* 全インスタンスを 1 巡調べ、本命の接続があればその番号を、無ければ -1 を返す */
static int find_active_client(const pending_fifo_t *f, accept_state_t *st, int we_write) {
    ULONGLONG now = GetTickCount64();
    st->listening = st->connected = 0;
    for (int k = 0; k < FIFO_INSTANCES; k++) {
        pipe_local_info_t info;
        if (!f->server[k] || !query_pipe(f->server[k], &info)) continue;
        if (info.state == PIPE_STATE_LISTENING) { st->listening++; continue; }
        if (pending_read_size(&info) == FIFO_MAGIC_PROBE_SIZE) {
            /* 形式判定のための読み取りに中身を渡すと本命へ届かなくなるため、切断して失敗させる */
            DisconnectNamedPipe(f->server[k]);
            continue;
        }
        if (client_has_started(&info, we_write)) return k;
        if (!st->connected_at[k]) st->connected_at[k] = st->last_activity = now;
        if (info.state != PIPE_STATE_CONNECTED) continue;
        st->connected++;
        if (client_is_zsh(f->server[k]) || now - st->connected_at[k] >= FIFO_IDLE_CLIENT_MS) {
            return prefer_started_client(f, k, we_write);
        }
    }
    return -1;
}

/* 本命の接続が現れるまで待つ。現れないと判断した場合は切断済みのインスタンス (EOF / EPIPE になる) を返す */
static int wait_for_client(const pending_fifo_t *f, int we_write) {
    accept_state_t st = {0};
    for (unsigned idle = 0;; ) {
        int k = find_active_client(f, &st, we_write);
        if (k >= 0) return k;
        if (!st.connected) {
            if (!st.listening) return 0;
            if (!we_write && st.last_activity && GetTickCount64() - st.last_activity >= FIFO_EMPTY_WRITER_MS) return 0;
        }
        wzsh_check_signals();
        wzsh_wait_poll_tick(idle++);
    }
}

static HANDLE accept_client(pending_fifo_t *f, int we_write) {
    if (g_my_slot) g_my_slot->fifo_waiting = 1;
    HANDLE active = f->server[wait_for_client(f, we_write)];
    if (g_my_slot) {
        g_my_slot->fifo_waiting = 0;
        g_my_slot->feeds_procsubst = we_write;
    }
    close_servers(f, active);
    return active;
}

/*
 * open() のうち、fork 前に作られたパイプのサーバ側を引き取る処理。
 * 該当しないパスであれば WZSH_FIFO_NOT_MINE を返す。
 */
int wzsh_fifo_open_server(const char *path, int flags, int cloexec) {
    if (!g_is_forked_child) return WZSH_FIFO_NOT_MINE;
    for (int i = 0; i < FIFO_MAX; i++) {
        pending_fifo_t *f = &s_pending[i];
        if (!f->in_use || f->creator_pid == g_my_pid || strcmp(f->posix_path, path) != 0) continue;
        HANDLE h = accept_client(f, (flags & O_ACCMODE) == O_WRONLY);
        int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
        if (fd < 0) { CloseHandle(h); errno = EMFILE; return -1; }
        wzsh_fd_register(fd, WZSH_FD_FIFO_SERVER, cloexec, flags);
        return fd;
    }
    return WZSH_FIFO_NOT_MINE;
}
