/*
 * shim_fifo.c - プロセス置換 <(...) / >(...) を Windows の名前付きパイプで実現する
 *
 * Windows の名前付きパイプは「作った側が接続を待ち、開いた側が接続する」非対称な仕組みであり、
 * 1 インスタンスにつき 1 回しか開けない。一方、FIFO を受け取るプログラムの多くは、本来の読み書きの前に
 * 属性確認のために何度か開閉する (Rust 製は 1 回、MSYS 製の sort や wc は 3 回)。
 * そこで複数のインスタンスを用意しておき、実際に読み書きを始めた接続だけを本命として採用する。
 * 読み書きせずに閉じられた分は待ち受けに戻す。ただし、間を空けずに確認が続き、戻すほうが遅れて待ち受けを
 * 使い切ると、相手は「パイプがビジー」のエラーを受け取る (FIFO_LISTENERS)。
 *
 * 待つ側は、もう誰も開かないことを自分では判断できない。作り手の zsh が判断し、共有メモリの印で知らせる。
 */
#include "winzsh_internal.h"

#define FIFO_MAX 32
#define FIFO_INSTANCES 8            /* 作り手が用意する数。待つ側が FIFO_LISTENERS まで増やす */
/*
 * 待ち受けの数。Python の os.stat() は 1 回で 3 つの接続を使い、約 10 マイクロ秒で次に移る。待つ側が気付いて
 * 待ち受けに戻し始めるまでを、途切れずに受けられる数にする。戻す速さは、この確認の速さと同じ程度である。
 */
#define FIFO_LISTENERS 64
#define FIFO_SPIN 200               /* 確認のための接続を受けた後、眠らずに次を待つ回数 */
#define FIFO_BUFFER_SIZE 65536
/* 読み書きを始めない接続も、これだけ続けば本命とみなす (100ns 単位)。GetTickCount64 の刻みは約 16 ミリ秒あり、短いほうを測れない */
#define FIFO_IDLE_CLIENT_SPAN 500000    /* 50 ミリ秒 */
#define FIFO_IDLE_ZSH_SPAN 20000        /* 2 ミリ秒。相手が zsh の場合 */
#define FIFO_MAGIC_PROBE_SIZE 3     /* MSYS / Cygwin の stat() が実行形式の判定のために読む長さ */

/* 接続を待つ側へ fork で引き渡すサーバハンドル */
typedef struct {
    int in_use;
    DWORD creator_pid;
    DWORD creator_real_pid;
    int record;                 /* s_created での位置 */
    char posix_path[256];
    HANDLE server[FIFO_INSTANCES];
} pending_fifo_t;

/* 自分が作り、まだ後始末していないパイプの記録。相手の現れない接続待ちを終わらせるために使う */
typedef struct {
    DWORD creator_pid;          /* 0 = 空き */
    DWORD waiter_pid;           /* 相手が開くのを待つ子 */
    LONG seq;
    int shell_done;             /* このパイプを渡したコマンドを始め終えた。以後、自分が開くことは無い */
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
static created_fifo_t *s_created;
static int s_created_cap;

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

static void close_servers(pending_fifo_t *f) {
    for (int k = 0; k < FIFO_INSTANCES; k++) {
        if (f->server[k]) CloseHandle(f->server[k]);
        f->server[k] = NULL;
    }
    f->in_use = 0;
}

/* 記録の空きを探す。無ければ表を広げる。広げられなければ -1 を返す */
static int find_free_record(void) {
    for (int i = 0; i < s_created_cap; i++) {
        if (s_created[i].creator_pid != g_my_pid) return i;
    }
    int old = s_created_cap, grown = old ? old * 2 : 8;
    created_fifo_t *moved = (created_fifo_t *)realloc(s_created, (size_t)grown * sizeof(*moved));
    if (!moved) return -1;
    ZeroMemory(moved + old, (size_t)(grown - old) * sizeof(*moved));
    s_created = moved;
    s_created_cap = grown;
    return old;
}

/*
 * 接続を受け付けている間は、待ち受けに戻す呼び出しが相手を待って止まらないよう、待たない設定にしておく。
 * 採用したものは、読み書きの前に、待つ設定へ直す。
 */
static void set_waiting(HANDLE h, int waits) {
    DWORD mode = PIPE_READMODE_BYTE | (waits ? PIPE_WAIT : PIPE_NOWAIT);
    SetNamedPipeHandleState(h, &mode, NULL, NULL);
}

static HANDLE create_instance(const wchar_t *name, int is_first) {
    HANDLE h = wzsh_create_named_pipe(name, PIPE_ACCESS_DUPLEX | (is_first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT, PIPE_UNLIMITED_INSTANCES,
                                      FIFO_BUFFER_SIZE, TRUE);
    return h == INVALID_HANDLE_VALUE ? NULL : h;
}

/*
 * すべてのインスタンスを待ち受け状態で作る。1 つも作れなければ -1 を返す。
 * 同じ名前を先に作った者がいれば、その権限に従うことになるため失敗させる。
 */
static int create_servers(pending_fifo_t *f, const wchar_t *name) {
    for (int k = 0; k < FIFO_INSTANCES; k++) {
        f->server[k] = create_instance(name, k == 0);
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
    int record = find_free_record();
    if (record < 0) { errno = ENOMEM; return -1; }

    created_fifo_t c = { .creator_pid = g_my_pid, .seq = next_seq() };
    pipe_path_to_wide(path, c.name);
    if (create_servers(f, c.name) != 0) return -1;

    s_created[record] = c;
    f->in_use = 1;
    f->creator_pid = g_my_pid;
    f->creator_real_pid = g_real_pid;
    f->record = record;
    strncpy(f->posix_path, path, sizeof(f->posix_path) - 1);
    WZSH_TRACE("mkfifo", "path=\"%s\"", path);
    return 0;
}

int wzsh_mknod(const char *path, mode_t mode, dev_t dev) {
    (void)dev;
    if (S_ISFIFO(mode)) return wzsh_mkfifo(path, mode);
    errno = ENOSYS;
    return -1;
}

/*
 * fork 完了直後に親プロセス側で余剰なサーバハンドルを閉じ、子終了時の即座の EOF を保証する。
 * パイプは、その中身を担う子を fork する直前に作られる。そのため、child が待つ子である。
 */
void wzsh_close_parent_pending_fifos(DWORD child) {
    for (int i = 0; i < FIFO_MAX; i++) {
        pending_fifo_t *f = &s_pending[i];
        if (!f->in_use || f->creator_pid != g_my_pid) continue;
        s_created[f->record].waiter_pid = child;
        close_servers(f);
    }
}

/* 指定パスのサーバハンドルを自プロセスが抱えていれば解放する。解放したなら 1 を返す */
int wzsh_release_pending_fifo_by_path(const char *path) {
    if (!path) return 0;
    for (int i = 0; i < FIFO_MAX; i++) {
        if (!s_pending[i].in_use || strcmp(s_pending[i].posix_path, path) != 0) continue;
        close_servers(&s_pending[i]);
        return 1;
    }
    return 0;
}

/* --- 相手の現れない接続待ちの解放 --- */

/* もう誰も開かないことを、待っている子へ知らせる。待つ側は EOF / EPIPE へ進む。既に相手がいれば何も起きない */
static void release_waiter(created_fifo_t *f) {
    int waiting = 0;
    f->creator_pid = 0;
    if (!g_shm || !f->waiter_pid) return;
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(f->waiter_pid);
    if (slot && slot->ppid == g_my_pid) {
        waiting = InterlockedOr(&slot->flags, WZSH_FLAG_FIFO_RELEASED) & WZSH_FLAG_FIFO_WAITING;
    }
    wzsh_shm_unlock();
    if (waiting) wzsh_notify_pid_event(f->waiter_pid);
}

/* 自プロセスの終了時に、作ったパイプすべての待ち手を解放する */
void wzsh_release_created_fifos(void) {
    for (int i = 0; i < s_created_cap; i++) {
        if (s_created[i].creator_pid == g_my_pid) release_waiter(&s_created[i]);
    }
}

/* path が、自分の作ったパイプの名前であれば、その記録を返す */
static created_fifo_t *find_created(const char *path) {
    wchar_t name[128];
    if (!is_pipe_path(path)) return NULL;
    pipe_path_to_wide(path, name);
    for (int i = 0; i < s_created_cap; i++) {
        if (s_created[i].creator_pid == g_my_pid && _wcsicmp(name, s_created[i].name) == 0) return &s_created[i];
    }
    return NULL;
}

/* 本家が /dev/fd/N の FD を手放す時点で呼ばれる。以後にパイプを開くのは、既に生まれている子だけである */
void wzsh_fifo_shell_done(const char *path) {
    created_fifo_t *f = find_created(path);
    if (f) f->shell_done = 1;
}

/* unlink() のうちパイプ名に対する処理。対象がパイプであれば 1 を返す */
int wzsh_unlink_fifo(const char *path) {
    int was_pending = wzsh_release_pending_fifo_by_path(path);
    if (!is_pipe_path(path)) return was_pending;
    created_fifo_t *f = find_created(path);
    if (f) release_waiter(f);
    return 1;
}

/*
 * パイプの作成後に生まれた子がすべて接続待ちであるかを調べる (ロック保持前提)。
 * 自分も開かないと決まった後にこの状態になれば、パイプを開き得るプロセスはもう存在しない。
 */
static int only_waiters_remain(LONG seq) {
    int waiters = 0;
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *p = &g_shm->procs[i];
        if (!p->in_use || p->ppid != g_my_pid || p->birth_seq - seq <= 0) continue;
        if (p->state != WZSH_PROC_RUNNING && p->state != WZSH_PROC_STOPPED) continue;
        if (!(p->flags & WZSH_FLAG_FIFO_WAITING)) return 0;
        waiters++;
    }
    return waiters > 0;
}

/*
 * 子の終了を待つ間に呼ぶ。`true >(cat)` のように誰も開かなかったパイプの待ち手を解放する
 * (zsh は待ち手自身の終了を待ってからパイプを unlink するため、ここで解放しないと互いに待ち続ける)。
 * 関数の中で別のジョブを待っているときは、この後で自分が開くことがあるため、解放しない。
 */
void wzsh_release_orphaned_fifos(void) {
    if (!g_shm || !g_my_slot) return;
    for (int i = 0; i < s_created_cap; i++) {
        if (s_created[i].creator_pid != g_my_pid || !s_created[i].shell_done) continue;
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

/*
 * 接続相手が同じセッションの zsh であるか。zsh は属性確認のためだけにパイプを開くことがない。ただし、`: < $1` のように
 * 開いてすぐ閉じることはあるため、少しの間は開いたままであることを確かめてから採用する (FIFO_IDLE_ZSH_SPAN)。
 */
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

/* 相手が MSYS / Cygwin 製であるか。調べられなければ、そうみなす */
static int client_is_msys(HANDLE h) {
    wchar_t image[WZSH_PATH_CHARS];
    char dll[16];
    ULONG pid = 0;
    DWORD len = WZSH_PATH_CHARS;
    if (!GetNamedPipeClientProcessId(h, &pid)) return 1;
    HANDLE process = wzsh_open_process(PROCESS_QUERY_LIMITED_INFORMATION, pid);
    if (!process) return 1;
    BOOL known = QueryFullProcessImageNameW(process, 0, image, &len);
    CloseHandle(process);
    return !known || wzsh_msys_runtime_of(image, dll, sizeof(dll));
}

/*
 * 実行形式を判定するための読み取りか。中身を渡すと本命へ届かなくなるため、失敗させる必要がある。
 * MSYS 製のプログラムが本当に 3 バイトだけを読む場合とは見分けられない。
 */
static int is_magic_probe(HANDLE h, const pipe_local_info_t *info) {
    return pending_read_size(info) == FIFO_MAGIC_PROBE_SIZE && client_is_msys(h);
}

/* 接続を待つ側の状態。1 つのプロセスが待つパイプは 1 本だけである */
typedef struct {
    HANDLE server[FIFO_LISTENERS];
    uint64_t connected_at[FIFO_LISTENERS];      /* 最初に接続を確認した時刻 (0 = 未接続) */
    wchar_t name[128];
    ULONGLONG order[FIFO_LISTENERS];            /* 待ち受けを始めた順。相手は、最も古い待ち受けにつながる */
    ULONGLONG last_order;
    HANDLE watcher;                             /* 次の接続を待つスレッド (NULL = 動いていない) */
    int watched;                                /* watcher が待つインスタンス。待つ間は、問い合わせると止まる */
    HANDLE creator;                             /* 作り手のプロセス */
    int we_write;
    int listening, connected;                   /* 直前の 1 巡で数えた、待ち受け中と接続中のインスタンス */
    int reopened;                               /* 直前の 1 巡で待ち受けに戻したか */
} acceptor_t;

static acceptor_t s_acceptor;

/* 閉じられた接続を待ち受けに戻す。作り直すより速く、続けて確認する相手にも追い付ける */
static void listen_again(acceptor_t *a, int k) {
    DisconnectNamedPipe(a->server[k]);
    ConnectNamedPipe(a->server[k], NULL);
    a->order[k] = ++a->last_order;
    a->connected_at[k] = 0;
    a->reopened = 1;
    a->listening++;
}

/* --- 接続をすぐに知るための見張り --- */

static DWORD WINAPI wait_for_connection(LPVOID server) {
    ConnectNamedPipe((HANDLE)server, NULL);
    return 0;
}

/*
 * 次に接続される、最も古い待ち受けを別のスレッドで見張る。間隔を空けて調べるだけでは、続けて確認する相手が、
 * 眠っている間に待ち受けを使い切る。始められなければ、間隔を空けて調べる動作だけになる。
 * 採用したハンドルはそのままプログラムの標準入出力になるため、非同期の入出力 (OVERLAPPED) では開けない。
 */
static void start_watching(acceptor_t *a) {
    int oldest = -1;
    if (a->watcher) return;
    for (int k = 0; k < FIFO_LISTENERS; k++) {
        if (!a->server[k] || a->connected_at[k]) continue;
        if (oldest < 0 || a->order[k] < a->order[oldest]) oldest = k;
    }
    if (oldest < 0) return;
    a->watched = oldest;
    set_waiting(a->server[oldest], 1);
    a->watcher = CreateThread(NULL, 65536, wait_for_connection, a->server[oldest], STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!a->watcher) set_waiting(a->server[oldest], 0);
}

/* 終わった見張りを片付ける */
static void end_watch(acceptor_t *a) {
    CloseHandle(a->watcher);
    a->watcher = NULL;
    set_waiting(a->server[a->watched], 0);
}

/* 見張りが接続を知らせていれば、片付けて 1 を返す */
static int take_watch_result(acceptor_t *a) {
    if (!a->watcher || WaitForSingleObject(a->watcher, 0) != WAIT_OBJECT_0) return 0;
    end_watch(a);
    return 1;
}

/* 自分で一瞬だけ接続し、待ち受けを 1 つ終わらせる。相手は、読み書きせずに閉じた接続と同じに扱われる */
static void touch_oldest_listener(const acceptor_t *a) {
    HANDLE h = CreateFileW(a->name, FILE_READ_ATTRIBUTES, 0, NULL, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

/*
 * 見張りをやめる。以後に新しい相手を待つことは無い。
 * CancelSynchronousIo は、混んでいるときに呼び出しから戻らなくなることがあるため (実測)、自分で接続して待ちを終わらせる。
 * 接続は最も古い待ち受け、つまり見張りの対象につながる。先に本物の相手がつながっていれば、待ちはもう終わっている。
 */
static void stop_watching(acceptor_t *a) {
    enum { WATCH_END_MS = 10 };
    if (!a->watcher) return;
    do {
        touch_oldest_listener(a);
    } while (WaitForSingleObject(a->watcher, WATCH_END_MS) == WAIT_TIMEOUT);
    end_watch(a);
}

/*
 * まだ読み書きを始めていない接続 idle を採用する前に、読み書きを始めた接続が他に無いかを調べ直す。
 * 1 巡する間に書き手の接続と終了が起きると、中身のある方を通り過ぎていることがある。
 */
static int prefer_started_client(acceptor_t *a, int idle) {
    stop_watching(a);
    for (int k = 0; k < FIFO_LISTENERS; k++) {
        pipe_local_info_t info;
        if (!a->server[k] || !query_pipe(a->server[k], &info) || info.state == PIPE_STATE_LISTENING) continue;
        if (client_has_started(&info, a->we_write) && !is_magic_probe(a->server[k], &info)) return k;
    }
    return idle;
}

/* 全インスタンスを 1 巡調べ、本命の接続があればその番号を、無ければ -1 を返す */
static int find_active_client(acceptor_t *a) {
    uint64_t now = wzsh_monotonic_100ns();
    a->listening = a->connected = a->reopened = 0;
    for (int k = 0; k < FIFO_LISTENERS; k++) {
        pipe_local_info_t info;
        if (a->watcher && k == a->watched) { a->listening++; continue; }
        if (!a->server[k] || !query_pipe(a->server[k], &info)) continue;
        if (info.state == PIPE_STATE_LISTENING) { a->listening++; continue; }
        if (is_magic_probe(a->server[k], &info)) {
            /* 切断すると、相手の読み取りは失敗する。閉じるだけでは EOF に見え、本当の読み取りだったときに空の入力と取り違える */
            listen_again(a, k);
            continue;
        }
        if (client_has_started(&info, a->we_write)) return k;
        if (info.state != PIPE_STATE_CONNECTED) { listen_again(a, k); continue; }
        if (!a->connected_at[k]) a->connected_at[k] = now;
        a->connected++;
        if (now - a->connected_at[k] >= (client_is_zsh(a->server[k]) ? FIFO_IDLE_ZSH_SPAN : FIFO_IDLE_CLIENT_SPAN)) {
            return prefer_started_client(a, k);
        }
    }
    return -1;
}

/* もう誰も開かないと、作り手が知らせてきたか。作り手が強制終了された場合も、知らせが来ないため同じに扱う */
static int is_released(const acceptor_t *a) {
    if (g_my_slot && (g_my_slot->flags & WZSH_FLAG_FIFO_RELEASED)) return 1;
    return a->creator && WaitForSingleObject(a->creator, 0) == WAIT_OBJECT_0;
}

/* 本命の接続が現れるまで待ち、その番号を返す。もう現れなければ -1 を返す */
static int wait_for_client(acceptor_t *a) {
    int spin = 0;
    for (unsigned idle = 0;; ) {
        /* 知らせの前に書かれて閉じられた接続を見落とさないよう、知らせの有無を先に調べる */
        int released = is_released(a);
        if (released) stop_watching(a);
        int noticed = take_watch_result(a);
        int k = find_active_client(a);
        if (k >= 0) return k;
        if (!a->connected && (released || !a->listening)) return -1;
        if (noticed || a->reopened) {
            idle = 0;
            spin = FIFO_SPIN;
        }
        wzsh_check_signals();
        if (spin > 0) {
            spin--;
            SwitchToThread();
        } else {
            if (!released) start_watching(a);
            wzsh_wait_poll_tick_or(idle++, a->watcher);
        }
    }
}

/* fork で引き取ったインスタンスで待ち始める。続けて何度も確認する相手に備え、待ち受けを増やす */
static void start_accepting(acceptor_t *a, pending_fifo_t *f, int we_write) {
    ZeroMemory(a, sizeof(*a));
    a->we_write = we_write;
    a->creator = wzsh_open_process(SYNCHRONIZE, f->creator_real_pid);
    pipe_path_to_wide(f->posix_path, a->name);
    for (int k = 0; k < FIFO_LISTENERS; k++) {
        a->server[k] = k < FIFO_INSTANCES ? f->server[k] : create_instance(a->name, 0);
        a->order[k] = ++a->last_order;
    }
    f->in_use = 0;
}

static void finish_accepting(acceptor_t *a, HANDLE keep) {
    stop_watching(a);
    for (int k = 0; k < FIFO_LISTENERS; k++) {
        if (a->server[k] && a->server[k] != keep) CloseHandle(a->server[k]);
    }
    if (a->creator) CloseHandle(a->creator);
}

/* 本命の接続を返す。もう誰も開かなければ NULL を返す */
static HANDLE accept_client(pending_fifo_t *f, int we_write) {
    acceptor_t *a = &s_acceptor;
    if (g_my_slot) InterlockedOr(&g_my_slot->flags, WZSH_FLAG_FIFO_WAITING);
    start_accepting(a, f, we_write);
    int k = wait_for_client(a);
    if (g_my_slot) InterlockedAnd(&g_my_slot->flags, ~WZSH_FLAG_FIFO_WAITING);
    HANDLE active = k >= 0 ? a->server[k] : NULL;
    finish_accepting(a, active);
    if (active) set_waiting(active, 1);
    if (g_my_slot) g_my_slot->feeds_procsubst = active && we_write;
    return active;
}

/* 相手側が既に閉じているパイプの FD を返す。読めば EOF、書けば EPIPE になる */
static int open_ended_pipe(int we_write, int cloexec) {
    int ends[2];
    if (wzsh_pipe(ends) != 0) return -1;
    wzsh_close(ends[!we_write]);
    g_fd_meta[ends[we_write]].cloexec = cloexec;
    return ends[we_write];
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
        int we_write = (flags & O_ACCMODE) == O_WRONLY;
        HANDLE h = accept_client(f, we_write);
        if (!h) return open_ended_pipe(we_write, cloexec);
        int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
        if (fd < 0) { CloseHandle(h); errno = EMFILE; return -1; }
        wzsh_fd_register(fd, WZSH_FD_FIFO_SERVER, cloexec, flags);
        return fd;
    }
    return WZSH_FIFO_NOT_MINE;
}
