/*
 * shim_pty.c - zsh/zpty 用の擬似端末と行規律
 *
 * ConPTY は画面を再描画してから出力するため、書いたバイト列がそのまま読めず、fork した zsh を
 * その中で走らせることもできない。zpty の利用者 (zsh-async、補完のテスト等) はどちらも必要とするため、
 * 2 本の名前付きパイプと共有メモリ上の termios で擬似端末を自前実装する。
 *
 *   マスター write() -> 行規律 (エコー・行編集・シグナル生成) -> in パイプ  -> スレーブ read()
 *   マスター read()  <- 出力変換 (\n -> \r\n)                <- out パイプ <- スレーブ write()
 *
 * 制約: スレーブに接続された外部プログラムからは、端末ではなくパイプに見える。
 */
#include "winzsh_internal.h"

#define PTY_PIPE_PREFIX L"\\winzsh-pty-"

/* このプロセスが保持する端点ハンドル。クローンされた子では同じ値がそのまま使える */
typedef struct {
    int id;                 /* 0 = 未使用 */
    HANDLE slave_read;
    HANDLE slave_write;
    HANDLE master_write;
    int slave_pending;      /* 作成直後で、まだスレーブ側を子へ渡していない */
    unsigned char *rx;      /* マスターが読み出す前の、変換済み出力とエコー */
    size_t rx_len;
    size_t rx_cap;
} pty_local_t;

static pty_local_t s_local[WZSH_MAX_PTYS];
int g_ctty = WZSH_CTTY_CONSOLE;

/* id から共有メモリ上の擬似端末を得る。既に破棄されていれば NULL を返す */
static wzsh_pty_t *pty_find(int id) {
    if (!g_shm || id <= 0) return NULL;
    wzsh_pty_t *p = &g_shm->ptys[id % WZSH_MAX_PTYS];
    return p->id == id ? p : NULL;
}

static pty_local_t *local_find(int id) {
    pty_local_t *l = &s_local[id % WZSH_MAX_PTYS];
    return id > 0 && l->id == id ? l : NULL;
}

/* 指定 FD が属する擬似端末を返す。擬似端末でなければ NULL を返す */
wzsh_pty_t *wzsh_pty_from_fd(int fd) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) return NULL;
    wzsh_fd_type_t t = g_fd_meta[fd].type;
    if (t != WZSH_FD_PTY_MASTER && t != WZSH_FD_PTY_SLAVE) return NULL;
    return pty_find(g_fd_meta[fd].pty_id);
}

int wzsh_pty_index(const wzsh_pty_t *pty) {
    return (int)(pty - g_shm->ptys);
}

static HANDLE dup_inheritable(HANDLE h) {
    HANDLE out = NULL;
    if (!h || !DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        return NULL;
    }
    return out;
}

/* ハンドルを FD として登録する。失敗時はハンドルを閉じて -1 を返す */
static int register_pty_fd(HANDLE h, wzsh_fd_type_t type, int id, int cloexec, int flags) {
    int fd = h ? _open_osfhandle((intptr_t)h, _O_BINARY) : -1;
    if (fd < 0) {
        if (h) CloseHandle(h);
        errno = h ? EMFILE : ENXIO;
        return -1;
    }
    wzsh_fd_register(fd, type, cloexec, flags);
    g_fd_meta[fd].pty_id = id;
    return fd;
}

/*
 * マスターを閉じる前に kill されたプロセスの擬似端末を解放する (共有ロックを保持して呼ぶこと)。
 * zsh-autosuggestions は、候補を計算中の子を打鍵のたびに kill するため、放置すると枠がすぐに尽きる。
 */
static void reclaim_orphaned_ptys(void) {
    for (int i = 0; i < WZSH_MAX_PTYS; i++) {
        wzsh_pty_t *p = &g_shm->ptys[i];
        if (p->id != 0 && !wzsh_is_win32_pid_alive(p->owner_pid)) p->id = 0;
    }
}

/* 共有メモリに擬似端末を 1 つ確保して初期化する。空きがなければ 0 を返す */
static int allocate_shared_pty(void) {
    int id = 0;
    wzsh_shm_lock();
    reclaim_orphaned_ptys();
    for (int i = 0; i < WZSH_MAX_PTYS && !id; i++) {
        wzsh_pty_t *p = &g_shm->ptys[i];
        if (p->id != 0) continue;
        /* 使い回された番号を古いスレーブが誤って参照しないよう、通し番号を混ぜた id にする */
        g_shm->pty_serial++;
        ZeroMemory(p, sizeof(*p));
        wzsh_default_termios(&p->tio);
        p->ws.ws_row = 24;
        p->ws.ws_col = 80;
        id = (int)(g_shm->pty_serial * WZSH_MAX_PTYS) + i;
        p->owner_pid = g_my_pid;
        p->id = id;
    }
    wzsh_shm_unlock();
    return id;
}

/* posix_openpt() 実装: マスター側 FD を返す */
int wzsh_posix_openpt(int flags) {
    int id = g_shm ? allocate_shared_pty() : 0;
    if (!id) { errno = EAGAIN; return -1; }

    pty_local_t *l = &s_local[id % WZSH_MAX_PTYS];
    free(l->rx);
    ZeroMemory(l, sizeof(*l));
    wchar_t name[128];
    HANDLE master_read = NULL;
    _snwprintf(name, 128, L"\\\\.\\pipe%ls%lu-%d-in", PTY_PIPE_PREFIX, (unsigned long)g_shm->root_pid, id);
    int ok = wzsh_create_pipe_pair(name, &l->slave_read, &l->master_write) == 0;
    _snwprintf(name, 128, L"\\\\.\\pipe%ls%lu-%d-out", PTY_PIPE_PREFIX, (unsigned long)g_shm->root_pid, id);
    ok = ok && wzsh_create_pipe_pair(name, &master_read, &l->slave_write) == 0;
    int fd = ok ? register_pty_fd(master_read, WZSH_FD_PTY_MASTER, id, 0, flags) : -1;
    if (fd < 0) {
        g_shm->ptys[id % WZSH_MAX_PTYS].id = 0;
        if (l->slave_read) CloseHandle(l->slave_read);
        if (l->slave_write) CloseHandle(l->slave_write);
        if (l->master_write) CloseHandle(l->master_write);
        ZeroMemory(l, sizeof(*l));
        return -1;
    }
    l->id = id;
    l->slave_pending = 1;
    return fd;
}

int wzsh_grantpt(int fd)  { return wzsh_pty_from_fd(fd) ? 0 : -1; }
int wzsh_unlockpt(int fd) { return wzsh_pty_from_fd(fd) ? 0 : -1; }

char *wzsh_ptsname(int fd) {
    static char name[32];
    wzsh_pty_t *p = wzsh_pty_from_fd(fd);
    if (!p) { errno = ENOTTY; return NULL; }
    snprintf(name, sizeof(name), "/dev/pts/%d", wzsh_pty_index(p));
    return name;
}

/*
 * /dev/pts/N と (擬似端末が制御端末であるときの) /dev/tty を開く。
 * 対象外のパスでは WZSH_PTY_NOT_MINE を返し、通常の open() 処理に委ねる。
 */
int wzsh_pty_open(const char *path, int flags) {
    int id = 0;
    if (strncmp(path, "/dev/pts/", 9) == 0 && g_shm) {
        int idx = atoi(path + 9);
        if (idx >= 0 && idx < WZSH_MAX_PTYS) id = g_shm->ptys[idx].id;
    } else if (strcmp(path, "/dev/tty") == 0 && g_ctty != WZSH_CTTY_CONSOLE) {
        id = g_ctty;
    } else {
        return WZSH_PTY_NOT_MINE;
    }
    pty_local_t *l = local_find(id);
    if (!l || !pty_find(id)) { errno = ENXIO; return -1; }
    HANDLE src = (flags & O_ACCMODE) == O_WRONLY ? l->slave_write : l->slave_read;
    return register_pty_fd(dup_inheritable(src), WZSH_FD_PTY_SLAVE, id, (flags & O_CLOEXEC) ? 1 : 0, flags);
}

/* スレーブ FD の読み取り用または書き込み用ハンドルを、継承可能な複製として返す */
HANDLE wzsh_pty_dup_slave_handle(int fd, int for_write) {
    pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
    return l ? dup_inheritable(for_write ? l->slave_write : l->slave_read) : NULL;
}

/* fork 直後の親で呼ばれる: 子へ渡し終えたスレーブ側を閉じ、子の終了がマスターに EOF として見えるようにする */
void wzsh_pty_release_slaves_after_fork(void) {
    for (int i = 0; i < WZSH_MAX_PTYS; i++) {
        pty_local_t *l = &s_local[i];
        if (!l->id || !l->slave_pending) continue;
        CloseHandle(l->slave_read);
        CloseHandle(l->slave_write);
        l->slave_read = l->slave_write = NULL;
        l->slave_pending = 0;
    }
}

/* 子プロセス側の初期化: 継承したスレーブはこの子が使うため、次の fork で閉じる対象から外す */
void wzsh_pty_init_forked_child(void) {
    for (int i = 0; i < WZSH_MAX_PTYS; i++) s_local[i].slave_pending = 0;
}

/* FD を閉じる直前に呼ばれる: マスターの最後の FD であれば書き込み側も閉じ、擬似端末を破棄する */
void wzsh_pty_on_close(int fd) {
    if (g_fd_meta[fd].type != WZSH_FD_PTY_MASTER) return;
    int id = g_fd_meta[fd].pty_id;
    for (int i = 0; i < WZSH_MAX_FDS; i++) {
        if (i != fd && g_fd_meta[i].type == WZSH_FD_PTY_MASTER && g_fd_meta[i].pty_id == id) return;
    }
    pty_local_t *l = local_find(id);
    if (l && l->master_write) {
        CloseHandle(l->master_write);
        l->master_write = NULL;
        free(l->rx);
        l->rx = NULL;
        l->rx_len = l->rx_cap = 0;
    }
    wzsh_pty_t *p = pty_find(id);
    if (p && p->owner_pid == g_my_pid) p->id = 0;
}

/*
 * exec の前に呼ぶ。制御端末と、標準入出力のうち擬似端末であるものを、exec 先の zsh へ伝える。
 * 制御端末のハンドルは、ラッパとして残るこのプロセスから、相手が複製して受け取る。
 */
void wzsh_pty_hand_over(void) {
    if (!g_my_slot) return;
    const pty_local_t *ctty = local_find(g_ctty);
    g_my_slot->ctty_pty = ctty ? ctty->id : 0;
    g_my_slot->ctty_holder = g_real_pid;
    g_my_slot->ctty_read = ctty ? (uint64_t)(uintptr_t)ctty->slave_read : 0;
    g_my_slot->ctty_write = ctty ? (uint64_t)(uintptr_t)ctty->slave_write : 0;
    for (int fd = 0; fd <= 2; fd++) {
        g_my_slot->stdio_ptys[fd] = g_fd_meta[fd].type == WZSH_FD_PTY_SLAVE ? g_fd_meta[fd].pty_id : 0;
    }
}

static HANDLE dup_from_process(HANDLE process, uint64_t value) {
    HANDLE out = NULL;
    if (!value || !DuplicateHandle(process, (HANDLE)(uintptr_t)value, GetCurrentProcess(), &out, 0, TRUE,
                                   DUPLICATE_SAME_ACCESS)) {
        return NULL;
    }
    return out;
}

/* 標準入出力がどれも端末でなくても /dev/tty を開けるよう、ラッパの制御端末を引き継ぐ */
static void adopt_ctty(const wzsh_proc_slot_t *slot) {
    if (!pty_find(slot->ctty_pty)) return;
    HANDLE wrapper = OpenProcess(PROCESS_DUP_HANDLE, FALSE, slot->ctty_holder);
    if (!wrapper) return;
    pty_local_t *l = &s_local[slot->ctty_pty % WZSH_MAX_PTYS];
    l->id = slot->ctty_pty;
    l->slave_read = dup_from_process(wrapper, slot->ctty_read);
    l->slave_write = dup_from_process(wrapper, slot->ctty_write);
    g_ctty = l->id;
    CloseHandle(wrapper);
}

/*
 * exec で起動された zsh で、制御端末を引き継ぎ、標準入出力のうち擬似端末であるものを端末として登録し直す。
 * パイプの名前からは判定しない。他のプロセスが読み取りを待っている間、名前の照会が戻らないためである。
 */
void wzsh_pty_adopt(void) {
    if (!g_my_slot) return;
    adopt_ctty(g_my_slot);
    for (int fd = 0; fd <= 2; fd++) {
        int id = g_my_slot->stdio_ptys[fd];
        if (!id || g_fd_meta[fd].type != WZSH_FD_PIPE || !pty_find(id)) continue;

        pty_local_t *l = &s_local[id % WZSH_MAX_PTYS];
        l->id = id;
        /* 端末の FD は、標準入力なら読み取り側、それ以外なら書き込み側のハンドルになっている */
        HANDLE *end = fd == 0 ? &l->slave_read : &l->slave_write;
        if (!*end) *end = dup_inheritable(wzsh_fd_get_handle(fd));
        g_fd_meta[fd].type = WZSH_FD_PTY_SLAVE;
        g_fd_meta[fd].pty_id = id;
    }
}

/* --- マスター側の受信キュー --- */

static void rx_append(pty_local_t *l, const void *data, size_t n) {
    if (l->rx_len + n > l->rx_cap) {
        size_t cap = (l->rx_len + n) * 2 + 256;
        unsigned char *grown = (unsigned char *)realloc(l->rx, cap);
        if (!grown) return;
        l->rx = grown;
        l->rx_cap = cap;
    }
    memcpy(l->rx + l->rx_len, data, n);
    l->rx_len += n;
}

/* 出力変換 (\n -> \r\n) を施して受信キューへ積む */
static void rx_append_output(pty_local_t *l, const unsigned char *cur, const unsigned char *end, int expand) {
    while (cur < end) {
        const unsigned char *nl = expand ? (const unsigned char *)memchr(cur, '\n', (size_t)(end - cur)) : NULL;
        rx_append(l, cur, (size_t)((nl ? nl : end) - cur));
        if (!nl) return;
        rx_append(l, "\r\n", 2);
        cur = nl + 1;
    }
}

/* スレーブの出力を受信キューへ取り込む。相手側がすべて閉じていれば 0 を返す */
static int rx_pump(wzsh_pty_t *p, pty_local_t *l, HANDLE h) {
    int expand = (p->tio.c_oflag & OPOST) && (p->tio.c_oflag & ONLCR);
    for (;;) {
        DWORD avail = 0, got = 0;
        unsigned char buf[4096];
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return 0;
        if (avail == 0) return 1;
        if (!ReadFile(h, buf, avail < sizeof(buf) ? avail : sizeof(buf), &got, NULL)) return 0;
        rx_append_output(l, buf, buf + got, expand);
    }
}

/* マスター側の read() */
ssize_t wzsh_pty_master_read(int fd, void *buf, size_t count) {
    for (unsigned idle = 0;; idle++) {
        if (wzsh_check_signals() > 0) { errno = EINTR; return -1; }
        pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
        wzsh_pty_t *p = wzsh_pty_from_fd(fd);
        if (!l || !p) { errno = EIO; return -1; }
        int open = rx_pump(p, l, wzsh_fd_get_handle(fd));
        if (l->rx_len > 0) {
            size_t n = count < l->rx_len ? count : l->rx_len;
            memcpy(buf, l->rx, n);
            memmove(l->rx, l->rx + n, l->rx_len - n);
            l->rx_len -= n;
            return (ssize_t)n;
        }
        if (!open) { errno = EIO; return -1; }
        if (g_fd_meta[fd].fl_flags & O_NONBLOCK) { errno = EAGAIN; return -1; }
        wzsh_wait_poll_tick(idle);
    }
}

/* --- 行規律 (マスターへの書き込み = キー入力) --- */

static void echo_byte(wzsh_pty_t *p, pty_local_t *l, unsigned char c) {
    if (!(p->tio.c_lflag & ECHO)) return;
    if (c == '\n') {
        rx_append(l, "\r\n", 2);
    } else if ((p->tio.c_lflag & ECHOCTL) && (c < 0x20 || c == 0x7F) && c != '\t') {
        unsigned char caret[2] = { '^', (unsigned char)(c ^ 0x40) };
        rx_append(l, caret, 2);
    } else {
        rx_append(l, &c, 1);
    }
}

static void send_to_slave(pty_local_t *l, const unsigned char *data, size_t n) {
    DWORD written = 0;
    if (n) WriteFile(l->master_write, data, (DWORD)n, &written, NULL);
}

/* 組み立て中の行をスレーブへ送り出す */
static void flush_line(wzsh_pty_t *p, pty_local_t *l) {
    unsigned char line[sizeof(p->line)];
    wzsh_shm_lock();
    size_t n = p->line_len;
    memcpy(line, p->line, n);
    p->line_len = 0;
    wzsh_shm_unlock();
    send_to_slave(l, line, n);
}

/*
 * 組み立て中の行は、入力するマスターと、カノニカルモードを解除したスレーブの両方が触る。
 * 長さと中身が食い違わないよう、必ず共有ロックの中で変更する。
 */
static void clear_line(wzsh_pty_t *p) {
    wzsh_shm_lock();
    p->line_len = 0;
    wzsh_shm_unlock();
}

/* 行へ 1 バイト足す。これ以上入らなければ 1 を返す */
static int append_to_line(wzsh_pty_t *p, unsigned char c) {
    wzsh_shm_lock();
    if (p->line_len < sizeof(p->line)) p->line[p->line_len++] = c;
    int full = p->line_len == sizeof(p->line);
    wzsh_shm_unlock();
    return full;
}

/* 行末の 1 文字 (UTF-8 の複数バイトを含む) を取り除く。行が空なら 0 を返す */
static int remove_last_char(wzsh_pty_t *p) {
    wzsh_shm_lock();
    int removed = p->line_len > 0;
    if (removed) {
        while (--p->line_len > 0 && (p->line[p->line_len] & 0xC0) == 0x80) { }
    }
    wzsh_shm_unlock();
    return removed;
}

/* c が有効な制御文字 which に一致するか判定する */
static int is_cc(const wzsh_pty_t *p, unsigned char c, int which) {
    return c != _POSIX_VDISABLE && c == p->tio.c_cc[which];
}

/* シグナルを生成するキーであれば対応するシグナル番号を返す */
static int signal_for_key(const wzsh_pty_t *p, unsigned char c) {
    if (!(p->tio.c_lflag & ISIG)) return 0;
    if (is_cc(p, c, VINTR)) return SIGINT;
    if (is_cc(p, c, VQUIT)) return SIGQUIT;
    if (is_cc(p, c, VSUSP)) return SIGTSTP;
    return 0;
}

/* 行末の 1 文字を消し、画面からも消す。行が空なら 0 を返す */
static int erase_last_char(wzsh_pty_t *p, pty_local_t *l) {
    if (!remove_last_char(p)) return 0;
    if (p->tio.c_lflag & ECHO) rx_append(l, "\b \b", 3);
    return 1;
}

/* カノニカルモードの 1 バイト処理 */
static void canonical_input(wzsh_pty_t *p, pty_local_t *l, unsigned char c) {
    if (is_cc(p, c, VERASE)) {
        erase_last_char(p, l);
    } else if (is_cc(p, c, VKILL)) {
        while (erase_last_char(p, l)) { }
    } else if (is_cc(p, c, VEOF)) {
        if (p->line_len > 0) {
            flush_line(p, l);
        } else {
            InterlockedIncrement(&p->eof_count);
        }
    } else {
        int full = append_to_line(p, c);
        echo_byte(p, l, c);
        if (c == '\n' || full) flush_line(p, l);
    }
}

/* 入力 1 バイトを行規律に通す */
static void process_input_byte(wzsh_pty_t *p, pty_local_t *l, unsigned char c) {
    int sig = signal_for_key(p, c);
    if (sig) {
        if (!(p->tio.c_lflag & NOFLSH)) clear_line(p);
        echo_byte(p, l, c);
        if (p->fg_pgid) wzsh_killpg((pid_t)p->fg_pgid, sig);
        return;
    }
    if ((p->tio.c_iflag & IXON) && (is_cc(p, c, VSTART) || is_cc(p, c, VSTOP))) return;
    if (c == '\r') {
        if (p->tio.c_iflag & IGNCR) return;
        if (p->tio.c_iflag & ICRNL) c = '\n';
    } else if (c == '\n' && (p->tio.c_iflag & INLCR)) {
        c = '\r';
    }
    if (p->tio.c_lflag & ICANON) {
        canonical_input(p, l, c);
    } else {
        if (p->line_len > 0) flush_line(p, l);
        send_to_slave(l, &c, 1);
        echo_byte(p, l, c);
    }
}

/* マスター側の write() */
ssize_t wzsh_pty_master_write(int fd, const void *buf, size_t count) {
    pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
    wzsh_pty_t *p = wzsh_pty_from_fd(fd);
    if (!l || !p || !l->master_write) { errno = EIO; return -1; }
    /* エコーより前にスレーブが出力していた分を先に並べる */
    rx_pump(p, l, wzsh_fd_get_handle(fd));
    for (size_t i = 0; i < count; i++) process_input_byte(p, l, ((const unsigned char *)buf)[i]);
    return (ssize_t)count;
}

/* --- スレーブ側 --- */

/* 行編集の途中でカノニカルモードが解除された場合に、残っていた入力を取り出す */
static size_t take_partial_line(wzsh_pty_t *p, unsigned char *buf, size_t count) {
    wzsh_shm_lock();
    size_t n = count < p->line_len ? count : p->line_len;
    memcpy(buf, p->line, n);
    memmove(p->line, p->line + n, p->line_len - n);
    p->line_len -= (uint32_t)n;
    wzsh_shm_unlock();
    return n;
}

/* 届いているデータを読む。カノニカルモードでは 1 行を超えて読まない。切断されたか、他の読み手が先に読んだときは 0 を返す */
static ssize_t read_available(HANDLE h, int canonical, unsigned char *buf, DWORD want) {
    DWORD got = 0;
    if (canonical) {
        if (!PeekNamedPipe(h, buf, want, &got, NULL, NULL)) return 0;
        unsigned char *nl = (unsigned char *)memchr(buf, '\n', got);
        want = nl ? (DWORD)(nl - buf) + 1 : got;
    }
    return ReadFile(h, buf, want, &got, NULL) ? (ssize_t)got : 0;
}

ssize_t wzsh_pty_slave_read(int fd, void *buf, size_t count) {
    pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
    if (!l || !l->slave_read) { errno = EIO; return -1; }
    ULONGLONG start = GetTickCount64();
    for (unsigned idle = 0;; idle++) {
        if (wzsh_check_signals() > 0) { errno = EINTR; return -1; }
        wzsh_pty_t *p = wzsh_pty_from_fd(fd);
        DWORD avail = 0;
        /* マスターが閉じられた: 端末の切断として EOF を返す */
        if (!PeekNamedPipe(l->slave_read, NULL, 0, NULL, &avail, NULL)) return 0;
        int canonical = p && (p->tio.c_lflag & ICANON);
        /* 0 バイトをそのまま返すと入力の終わりと誤解される。取り合いに負けただけなら待ち直す */
        if (avail > 0) {
            ssize_t got = read_available(l->slave_read, canonical, (unsigned char *)buf,
                                         avail < count ? avail : (DWORD)count);
            if (got != 0) return got;
            continue;
        }
        if (canonical && p->eof_count > 0) {
            InterlockedDecrement(&p->eof_count);
            return 0;
        }
        if (p && !canonical && p->line_len > 0) {
            size_t taken = take_partial_line(p, (unsigned char *)buf, count);
            if (taken > 0) return (ssize_t)taken;
            continue;
        }
        if (g_fd_meta[fd].fl_flags & O_NONBLOCK) { errno = EAGAIN; return -1; }
        if (p && !canonical && p->tio.c_cc[VMIN] == 0 &&
            GetTickCount64() - start >= p->tio.c_cc[VTIME] * 100ULL) {
            return 0;
        }
        wzsh_wait_poll_tick(idle);
    }
}

/* スレーブ側の write()。出力変換はマスターが読むときに行うため、ここではそのまま送る */
ssize_t wzsh_pty_slave_write(int fd, const void *buf, size_t count) {
    pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
    if (!l || !l->slave_write) { errno = EIO; return -1; }
    ssize_t written = wzsh_pipe_write(fd, l->slave_write, buf, count);
    if (written < 0 && errno != EINTR) errno = EIO;
    return written;
}

/* poll()/FIONREAD 用: 読み取り可能なバイト数を返す。切断されている場合は -1 を返す */
int wzsh_pty_readable(int fd) {
    pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
    wzsh_pty_t *p = wzsh_pty_from_fd(fd);
    if (!l || !p) return -1;
    if (g_fd_meta[fd].type == WZSH_FD_PTY_MASTER) {
        int open = rx_pump(p, l, wzsh_fd_get_handle(fd));
        return l->rx_len ? (int)l->rx_len : open ? 0 : -1;
    }
    DWORD avail = 0;
    if (!l->slave_read || !PeekNamedPipe(l->slave_read, NULL, 0, NULL, &avail, NULL)) return -1;
    if (p->tio.c_lflag & ICANON) return p->eof_count > 0 && !avail ? 1 : (int)avail;
    return (int)(avail + p->line_len);
}

/* 未読の入力を捨てる (TCSAFLUSH / tcflush) */
void wzsh_pty_discard_input(int fd) {
    pty_local_t *l = local_find(g_fd_meta[fd].pty_id);
    wzsh_pty_t *p = wzsh_pty_from_fd(fd);
    if (!l || !p || g_fd_meta[fd].type != WZSH_FD_PTY_SLAVE) return;
    unsigned char sink[1024];
    DWORD avail = 0, got = 0;
    clear_line(p);
    while (PeekNamedPipe(l->slave_read, NULL, 0, NULL, &avail, NULL) && avail > 0) {
        if (!ReadFile(l->slave_read, sink, avail < sizeof(sink) ? avail : sizeof(sink), &got, NULL)) break;
    }
}
