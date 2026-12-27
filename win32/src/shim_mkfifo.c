/*
 * shim_mkfifo.c - ファイルとしての FIFO (mkfifo コマンドで作るもの)
 *
 * 目印には、システム属性と決まった中身を持つ小さなファイルを置く。Cygwin のシンボリックリンクと同じ形である。
 * WSL が FIFO に使う再解析ポイントは、Git Bash の rm と mv が扱えず、git add も失敗するため使わない。
 * 改名しても同じ FIFO であるよう、ファイル番号で見分ける。
 *
 * 通り道は 1 本の無名パイプであり、最初に開いた zsh の Broker (世話役) が両端を預かって、開いた者へ複製を配る。
 * 世話役は \\.\pipe\winzsh-mkfifo-<ファイル番号> で待ち受けるため、別の端末の zsh も同じ FIFO を開ける。
 * 端を開いた者が全員閉じたことは、カーネルが数えているハンドルの数で知り、自分の控えも閉じて相手に終わりを伝える。
 * 外部プログラムへ渡したり fork で増えたりした分も数えられる。知らせを受ける手段は無いため、一定の間隔で調べる。
 *
 * 読み手が全員閉じても書き手が残っていれば、次の読み手へ同じパイプを渡す。読み手のいない間に書かれたら、Linux と同じく
 * 書き手を失敗させるために閉じる。気付くのは書かれた後のため、失敗するのは次の書き込みからになる。
 *
 * Linux との違いが 2 つある。書き手が全員閉じると、読み手が開いたままの端は、その後に新しい書き手が来てもつながらない。
 * また、全員が 1 つのファイルオブジェクトを共有するため、誰かが読み書きで待つ間、同じ側の他の者は待たされ、中断もできない。
 */
#include "winzsh_internal.h"

#define FIFO_CAPACITY 65536
#define HOST_IDLE_MS 10000          /* 開いている者のいない FIFO の世話をやめるまでの時間 */
#define HOST_TRIES 20
#define REPLY_LIMIT_MS 3000

enum { OPEN_READ = 1, OPEN_WRITE = 2 };

typedef struct {
    DWORD pid;                      /* 複製を受け取るプロセス */
    int mode;                       /* OPEN_READ と OPEN_WRITE の組み合わせ */
    int nonblock;
} fifo_request_t;

/* 世話役は最初に fifo_reply_t を送り、相手側を開く者が現れたら続けて 1 バイトを送る */
typedef struct {
    DWORD win32_err;
    uint64_t read_end, write_end;   /* 要求元で有効なハンドル (無ければ 0) */
} fifo_reply_t;

__declspec(dllimport) NTSTATUS NTAPI NtQueryObject(HANDLE h, int cls, PVOID info, ULONG size, PULONG needed);

/* 世話役のパイプは非同期用に開いてあるため、完了を待つ形で読み書きする */
static int transfer(HANDLE pipe, void *buf, DWORD size, int is_write) {
    OVERLAPPED io = {0};
    DWORD done = 0;
    io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io.hEvent) return 0;
    BOOL ok = is_write ? WriteFile(pipe, buf, size, NULL, &io) : ReadFile(pipe, buf, size, NULL, &io);
    if (ok || GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(pipe, &io, &done, TRUE);
    CloseHandle(io.hEvent);
    return ok && done == size;
}

/* --- 目印 --- */

/* 目印の中身。FIFO を扱えないプログラムが読んだときに、何のファイルか分かる文にする */
static const char s_mark[] =
    "!<winzsh-fifo>\n"
    "This is a FIFO created by mkfifo of zsh for Windows. Other programs cannot open it by name;\n"
    "let zsh open it instead: command < name, or command > name\n";
#define MARK_SIZE ((DWORD)sizeof(s_mark) - 1)

/* 大きさだけを見て、目印でないと分かれば 0 を返す。ファイルを開くたびに中身を調べずに済ませる */
int wzsh_may_be_fifo_size(uint64_t size) {
    return size == MARK_SIZE;
}

/* 属性と大きさが目印と同じであるか。シンボリックリンクなら、リンク先を調べる */
static int looks_like_mark(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    BY_HANDLE_FILE_INFORMATION target;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) return 0;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) return 0;
        BOOL ok = GetFileInformationByHandle(h, &target);
        CloseHandle(h);
        if (!ok) return 0;
        info.dwFileAttributes = target.dwFileAttributes;
        info.nFileSizeHigh = target.nFileSizeHigh;
        info.nFileSizeLow = target.nFileSizeLow;
    }
    return (info.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) && !info.nFileSizeHigh && wzsh_may_be_fifo_size(info.nFileSizeLow);
}

/* path が FIFO の目印であるか。システム属性・大きさ・中身の順に確かめる */
int wzsh_is_fifo_file(const wchar_t *path) {
    char content[sizeof(s_mark)];
    DWORD got = 0;
    /* 名前付きパイプは、属性を調べるだけでも接続してしまい、本来の相手が開けなくなる */
    if (wcsncmp(path, L"\\\\.\\", 4) == 0 || wcsncmp(path, L"//./", 4) == 0) return 0;
    if (!looks_like_mark(path)) return 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BOOL ok = ReadFile(h, content, MARK_SIZE, &got, NULL);
    CloseHandle(h);
    return ok && got == MARK_SIZE && memcmp(content, s_mark, MARK_SIZE) == 0;
}

/* FIFO の目印を作る */
int wzsh_create_fifo_file(const char *path) {
    wchar_t wpath[WZSH_PATH_CHARS];
    int dev_fd = -1;
    DWORD done = 0;
    if (wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, &dev_fd) != WZSH_PATH_NORMAL) { errno = EEXIST; return -1; }
    HANDLE h = CreateFileW(wpath, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_SYSTEM, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        wzsh_win32_err_to_errno(err);
        /* 同じ名前のフォルダがあると、「既にある」ではなく「アクセス拒否」になる */
        if (err == ERROR_ACCESS_DENIED && GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) errno = EEXIST;
        return -1;
    }
    BOOL ok = WriteFile(h, s_mark, MARK_SIZE, &done, NULL) && done == MARK_SIZE;
    if (!ok) {
        FILE_DISPOSITION_INFO gone = { TRUE };
        SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof(gone));
        errno = ENOSPC;
    }
    CloseHandle(h);
    return ok ? 0 : -1;
}

/* FIFO の世話役が待ち受けるパイプの名前を作る */
static int host_name(const wchar_t *path, wchar_t *name, size_t cap) {
    FILE_ID_INFO id = {0};
    BY_HANDLE_FILE_INFORMATION info;
    uint64_t part[2];
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BOOL ok = GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id));
    if (!ok && (ok = GetFileInformationByHandle(h, &info))) {
        /* exFAT などは 128 ビットの番号を持たない */
        id.VolumeSerialNumber = info.dwVolumeSerialNumber;
        memcpy(&id.FileId, &info.nFileIndexHigh, 2 * sizeof(DWORD));
    }
    CloseHandle(h);
    if (!ok) return 0;
    memcpy(part, &id.FileId, sizeof(part));
    _snwprintf(name, cap, L"\\\\.\\pipe\\winzsh-mkfifo-%016llx-%016llx%016llx", (unsigned long long)id.VolumeSerialNumber,
               (unsigned long long)part[1], (unsigned long long)part[0]);
    return 1;
}

/* --- 開く側 --- */

/* 世話役につなぐ。いなければ自分の Broker に引き受けさせる。別の利用者が同じ名前で待ち受けていれば NULL を返す */
static HANDLE connect_host(const wchar_t *name) {
    for (int i = 0; i < HOST_TRIES; i++) {
        HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            if (wzsh_is_trusted_server(h)) return h;
            CloseHandle(h);
            return NULL;
        }
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(name, 50);
        } else if (err != ERROR_FILE_NOT_FOUND) {
            break;
        } else if (wzsh_broker_call_fifo_host(name) != 0) {
            Sleep(5);
        }
    }
    return INVALID_HANDLE_VALUE;
}

/*
 * 世話役からの応答を待つ。受け取れば 1、世話役が消えれば 0、シグナルで中断すれば errno を設定して -1 を返す。
 * シグナルを見るのは、hold_ms が過ぎてからにする。
 */
static int await_reply(HANDLE host, void *out, DWORD size, DWORD hold_ms) {
    ULONGLONG start = GetTickCount64();
    for (unsigned idle = 0;; ) {
        DWORD available = 0;
        if (!PeekNamedPipe(host, NULL, 0, NULL, &available, NULL)) return 0;
        if (available >= size) return wzsh_read_exact(host, out, size);
        if (GetTickCount64() - start >= hold_ms && wzsh_check_signals() > 0) {
            errno = EINTR;
            return -1;
        }
        wzsh_wait_poll_tick(idle++);
    }
}

static void close_ends(const fifo_reply_t *ends) {
    if (ends->read_end) CloseHandle((HANDLE)(uintptr_t)ends->read_end);
    if (ends->write_end) CloseHandle((HANDLE)(uintptr_t)ends->write_end);
}

/* 世話役から端を受け取り、相手側を開く者が現れるまで待つ。戻り値は await_reply と同じ */
static int request_ends(const wchar_t *name, const fifo_request_t *request, fifo_reply_t *ends) {
    DWORD done = 0;
    char ready;
    HANDLE host = connect_host(name);
    if (host == INVALID_HANDLE_VALUE) return 0;
    if (!host) {
        errno = EACCES;
        return -1;
    }
    /* 応答はすぐに届く。その前に中断すると、複製されたハンドルを受け取れずに残してしまう */
    int got = WriteFile(host, request, sizeof(*request), &done, NULL) ? await_reply(host, ends, sizeof(*ends), REPLY_LIMIT_MS) : 0;
    if (got > 0 && ends->win32_err) {
        errno = ends->win32_err == ERROR_PIPE_NOT_CONNECTED ? ENXIO : EACCES;
        got = -1;
    } else if (got > 0) {
        got = await_reply(host, &ready, 1, 0);
        int err = errno;
        if (got <= 0) close_ends(ends);
        errno = err;
    }
    CloseHandle(host);
    return got;
}

/* FIFO の目印を開き、FD を返す。path が目印でなければ WZSH_FIFO_NOT_MINE を返す */
int wzsh_open_fifo_file(const wchar_t *path, int flags, int cloexec) {
    wchar_t name[128];
    fifo_reply_t ends = {0};
    int acc = flags & O_ACCMODE, got = 0;
    if (!wzsh_is_fifo_file(path) || !host_name(path, name, 128)) return WZSH_FIFO_NOT_MINE;
    fifo_request_t request = { g_real_pid, acc == O_RDONLY ? OPEN_READ : acc == O_WRONLY ? OPEN_WRITE : OPEN_READ | OPEN_WRITE,
                               (flags & O_NONBLOCK) != 0 };
    /* 世話役の端末が閉じられると接続が切れる。別の Broker が引き継ぐため、やり直す */
    for (int i = 0; i < HOST_TRIES && !got; i++) got = request_ends(name, &request, &ends);
    if (got <= 0) {
        if (!got) errno = EIO;
        return -1;
    }
    HANDLE main_end = (HANDLE)(uintptr_t)(ends.read_end ? ends.read_end : ends.write_end);
    int fd = _open_osfhandle((intptr_t)main_end, _O_BINARY);
    if (fd < 0) {
        close_ends(&ends);
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(fd, WZSH_FD_PIPE, cloexec, flags);
    if (ends.read_end) g_fd_meta[fd].fifo_write = (HANDLE)(uintptr_t)ends.write_end;
    return fd;
}

/* 読み書き両用で開いた FD の、書き込み側を手放す。dup した FD は同じものを指すため、最後の 1 つのときだけ閉じる */
void wzsh_fifo_release(int fd) {
    HANDLE h = g_fd_meta[fd].fifo_write;
    if (!h) return;
    g_fd_meta[fd].fifo_write = NULL;
    for (int i = 0; i < WZSH_MAX_FDS; i++) {
        if (g_fd_meta[i].fifo_write == h) return;
    }
    CloseHandle(h);
}

/*
 * 両用の FD は、CRT の FD の表では片方の端しか渡せない。子の zsh へは、FD n の書き込み側を、使われることのない
 * 大きな番号 (末尾から数えて n 番目) の FD として渡し、子が起動時に n と組み合わせる。
 */
static int partner_fd(int fd) {
    return WZSH_MAX_FDS - 1 - fd;
}

void wzsh_fifo_give_write_ends(wzsh_broker_req_hdr_t *hdr) {
    uint32_t count = hdr->extra_handle_count;
    for (uint32_t i = 0; i < count && hdr->extra_handle_count < WZSH_BROKER_MAX_HANDLES; i++) {
        int fd = hdr->extra_fds[i], partner = partner_fd(fd);
        if (!g_fd_meta[fd].fifo_write || partner <= fd || g_fd_meta[partner].type != WZSH_FD_NONE) continue;
        hdr->extra_fds[hdr->extra_handle_count] = partner;
        hdr->extra_handles[hdr->extra_handle_count++] = (uint64_t)(uintptr_t)g_fd_meta[fd].fifo_write;
    }
}

/* fd が、一方の向きだけに使えるパイプの端であるか */
static int is_pipe_end(int fd, ACCESS_MASK has, ACCESS_MASK lacks) {
    struct { ULONG attributes, access, handles, pointers, reserved[10]; } info;
    return g_fd_meta[fd].type == WZSH_FD_PIPE &&
           NtQueryObject(wzsh_fd_get_handle(fd), 0, &info, sizeof(info), NULL) == STATUS_SUCCESS &&
           (info.access & has) && !(info.access & lacks);
}

/* 親の zsh から受け継いだ両用の FD を、元の組み合わせに戻す */
void wzsh_fifo_adopt_write_ends(void) {
    for (int fd = 3; fd < partner_fd(fd); fd++) {
        int partner = partner_fd(fd);
        HANDLE copy = NULL, self = GetCurrentProcess();
        if (g_fd_meta[partner].type == WZSH_FD_NONE || !is_pipe_end(fd, FILE_READ_DATA, FILE_WRITE_DATA) ||
            !is_pipe_end(partner, FILE_WRITE_DATA, FILE_READ_DATA) ||
            !DuplicateHandle(self, wzsh_fd_get_handle(partner), self, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
            continue;
        }
        wzsh_close(partner);
        g_fd_meta[fd].fifo_write = copy;
    }
}

/* --- 世話役 (Broker の中で動く) --- */

static volatile LONG s_hosts_in_use;    /* 端を預かっている世話役の数 */

typedef struct client {
    struct client *next;
    HANDLE pipe;
    int mode;                       /* 0 = 要求がまだ届いていない */
} client_t;

typedef struct {
    HANDLE listener;
    OVERLAPPED connecting;
    HANDLE read_end, write_end;     /* 控え。閉じた後は NULL */
    int had_reader, had_writer;     /* 今のパイプになってから、開いた者がいたか */
    int readerless;                 /* 書き手を残して、読み手が全員閉じた */
    DWORD unread;                   /* そのときに読み残されていた量 */
    int in_use;                     /* s_hosts_in_use に数えているか */
    client_t *clients;
    ULONGLONG active_at;            /* 最後に動きのあった時刻 */
} host_t;

/* h と同じ端を指すハンドルの、全プロセスでの数 */
static ULONG count_handles(HANDLE h) {
    struct { ULONG attributes, access, handles, pointers, reserved[10]; } info;
    return NtQueryObject(h, 0, &info, sizeof(info), NULL) == STATUS_SUCCESS ? info.handles : 2;
}

static void drop(HANDLE *h) {
    if (*h) CloseHandle(*h);
    *h = NULL;
}

static DWORD unread_bytes(HANDLE read_end) {
    DWORD available = 0;
    PeekNamedPipe(read_end, NULL, 0, NULL, &available, NULL);
    return available;
}

/* 相手側を待っている者に、開き直させる。待っている間に渡した端が使えなくなったときに呼ぶ */
static void dismiss_waiters(host_t *f) {
    for (client_t *c = f->clients; c; c = c->next) if (c->mode > 0) c->mode = -1;
}

/*
 * 書き手を残して読み手がいなくなった間の扱い。その後に書かれるか、書き手がいっぱいのパイプで待っていれば、読み取り側を
 * 閉じて書き手に EPIPE を伝える。書かれないうちに次の読み手が来れば、同じパイプを使い続ける。
 */
static void watch_readerless(host_t *f) {
    DWORD now = unread_bytes(f->read_end);
    if (now <= f->unread && now < FIFO_CAPACITY - 4096) return;
    drop(&f->read_end);
    f->readerless = 0;
    dismiss_waiters(f);
}

/* 開いた者が全員閉じた端は、控えも閉じる。読み手には終わりが、書き手には EPIPE が伝わる */
static void drop_abandoned_ends(host_t *f) {
    if (f->write_end && f->had_writer && count_handles(f->write_end) == 1) drop(&f->write_end);
    if (f->read_end && f->had_reader && count_handles(f->read_end) == 1) {
        if (f->write_end && f->had_writer) {
            f->had_reader = 0;
            f->readerless = 1;
            f->unread = unread_bytes(f->read_end);
        } else {
            drop(&f->read_end);
        }
    }
    if (!f->write_end && f->read_end && !f->had_reader) drop(&f->read_end);
    if (f->read_end && f->readerless) watch_readerless(f);
    if (!f->read_end && f->write_end && !f->had_writer) drop(&f->write_end);
    /* 用意しただけで、誰にも渡さなかったもの (読み手のいない FIFO を O_NONBLOCK で書こうとした場合など) */
    if (!f->had_reader && !f->had_writer) {
        drop(&f->read_end);
        drop(&f->write_end);
    }
}

/* 誰かが端を開いている間は、Broker が終わらないように数える */
static void count_use(host_t *f) {
    int in_use = f->read_end || f->write_end;
    if (in_use == f->in_use) return;
    f->in_use = in_use;
    if (in_use) InterlockedIncrement(&s_hosts_in_use);
    else InterlockedDecrement(&s_hosts_in_use);
}

/*
 * Broker の終了前に、預かっている FIFO を開いている者がいなくなるまで待つ。控えが消えると、別の端末で開いたままの
 * 者がいても、後から開く者とつなげなくなる。
 */
void wzsh_fifo_host_drain(void) {
    while (s_hosts_in_use > 0) Sleep(5);
}

/* 両端がそろったパイプを用意する。片方でも閉じられていれば、新しく作り直す */
static int prepare_pipe(host_t *f) {
    drop_abandoned_ends(f);
    if (f->read_end && f->write_end) return 1;
    drop(&f->read_end);
    drop(&f->write_end);
    f->had_reader = f->had_writer = f->readerless = 0;
    return CreatePipe(&f->read_end, &f->write_end, NULL, FIFO_CAPACITY);
}

static uint64_t give_end(HANDLE process, HANDLE end) {
    HANDLE copy = NULL;
    /* fork した子が受け継げるよう、継承できる複製にする */
    DuplicateHandle(GetCurrentProcess(), end, process, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS);
    return (uint64_t)(uintptr_t)copy;
}

/* 要求に応じて端を配る。続きを待つなら 1、これで終わりなら 0 を返す */
static int serve_request(host_t *f, client_t *c) {
    fifo_request_t request;
    fifo_reply_t reply = {0};
    if (!transfer(c->pipe, &request, sizeof(request), 0)) return 0;
    HANDLE process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, request.pid);
    if (!process || !prepare_pipe(f)) {
        reply.win32_err = GetLastError();
    } else if (request.nonblock && request.mode == OPEN_WRITE && !f->had_reader) {
        reply.win32_err = ERROR_PIPE_NOT_CONNECTED;
    } else {
        if (request.mode & OPEN_READ) reply.read_end = give_end(process, f->read_end);
        if (request.mode & OPEN_WRITE) reply.write_end = give_end(process, f->write_end);
        f->had_reader |= reply.read_end != 0;
        if (f->had_reader) f->readerless = 0;
        f->had_writer |= reply.write_end != 0;
        if (!reply.read_end && !reply.write_end) reply.win32_err = ERROR_ACCESS_DENIED;
    }
    if (process) CloseHandle(process);
    c->mode = request.nonblock ? OPEN_READ | OPEN_WRITE : request.mode;
    return transfer(c->pipe, &reply, sizeof(reply), 1) && !reply.win32_err;
}

/* 相手側を開いた者がいれば、待っている者へ知らせる。知らせたら 1 を返す */
static int release_waiter(const host_t *f, client_t *c) {
    char ready = 1;
    if (!c->mode || !((c->mode & OPEN_READ) || f->had_reader) || !((c->mode & OPEN_WRITE) || f->had_writer)) return 0;
    transfer(c->pipe, &ready, 1, 1);
    return 1;
}

/* 終えた接続を閉じる。相手が読み終える前に切断すると応答が失われるため、FlushFileBuffers で受け取りを待つ */
static DWORD WINAPI finish_client(LPVOID param) {
    HANDLE pipe = (HANDLE)param;
    FlushFileBuffers(pipe);
    CloseHandle(pipe);
    return 0;
}

static void close_client(client_t *c) {
    HANDLE thread = CreateThread(NULL, 0, finish_client, c->pipe, 0, NULL);
    if (thread) CloseHandle(thread);
    else CloseHandle(c->pipe);
    free(c);
}

/* 届いた要求に応じ、待ち終えた接続と切れた接続を片付ける */
static void serve_clients(host_t *f) {
    for (client_t *c = f->clients; c; c = c->next) {
        DWORD available = 0;
        if (c->mode || !PeekNamedPipe(c->pipe, NULL, 0, NULL, &available, NULL) || available < sizeof(fifo_request_t)) continue;
        f->active_at = GetTickCount64();
        if (!serve_request(f, c)) c->mode = -1;
    }
    /* 開いてすぐ閉じる相手を見落とさないよう、控えの数を調べる前に知らせる */
    for (client_t **at = &f->clients; *at; ) {
        client_t *c = *at;
        if (c->mode != -1 && PeekNamedPipe(c->pipe, NULL, 0, NULL, NULL, NULL) && !release_waiter(f, c)) {
            at = &c->next;
            continue;
        }
        *at = c->next;
        close_client(c);
    }
}

static HANDLE create_listener(const wchar_t *name, DWORD extra) {
    return CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | extra,
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 512, 512, 0, NULL);
}

/* 次の接続を待ち始める。既につながっていれば、待ちの完了と同じ状態にする */
static void start_listening(host_t *f) {
    ResetEvent(f->connecting.hEvent);
    if (!ConnectNamedPipe(f->listener, &f->connecting) && GetLastError() == ERROR_PIPE_CONNECTED) SetEvent(f->connecting.hEvent);
}

/*
 * つながった接続を一覧へ移し、次の待ち受けを始める。待ち受けの無い瞬間を作らないよう、次を用意してから移す。
 */
static void accept_client(host_t *f, const wchar_t *name) {
    client_t *c = (client_t *)calloc(1, sizeof(*c));
    HANDLE next = create_listener(name, 0);
    if (c) {
        c->pipe = f->listener;
        c->next = f->clients;
        f->clients = c;
    } else {
        CloseHandle(f->listener);
    }
    f->listener = next;
    f->active_at = GetTickCount64();
    if (next != INVALID_HANDLE_VALUE) start_listening(f);
}

/* 次に調べるまで待つ。動きのあった直後は細かく、しばらく動きが無ければ間隔を延ばす。つながったら 1 を返す */
static int wait_for_connection(host_t *f, HANDLE timer) {
    int busy = f->clients || f->read_end || f->write_end;
    ULONGLONG quiet = GetTickCount64() - f->active_at;
    LARGE_INTEGER due;
    HANDLE waits[2] = { f->connecting.hEvent, timer };
    if (!busy) return WaitForSingleObject(waits[0], HOST_IDLE_MS) == WAIT_OBJECT_0;
    due.QuadPart = quiet < 200 ? -10000 : quiet < 2000 ? -50000 : -200000;
    SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
    return WaitForMultipleObjects(2, waits, FALSE, 1000) == WAIT_OBJECT_0;
}

typedef struct {
    HANDLE listener;
    wchar_t name[128];
} host_start_t;

static DWORD WINAPI run_host(LPVOID param) {
    host_start_t *start = (host_start_t *)param;
    host_t f = { .listener = start->listener, .active_at = GetTickCount64() };
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    f.connecting.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    start_listening(&f);
    while (f.listener != INVALID_HANDLE_VALUE) {
        if (wait_for_connection(&f, timer)) accept_client(&f, start->name);
        else if (!f.clients && !f.read_end && !f.write_end) break;
        serve_clients(&f);
        drop_abandoned_ends(&f);
        count_use(&f);
    }
    while (f.clients) {
        client_t *c = f.clients;
        f.clients = c->next;
        close_client(c);
    }
    drop(&f.read_end);
    drop(&f.write_end);
    count_use(&f);
    if (f.listener != INVALID_HANDLE_VALUE) {
        DWORD done;
        CancelIo(f.listener);
        GetOverlappedResult(f.listener, &f.connecting, &done, TRUE);
        CloseHandle(f.listener);
    }
    CloseHandle(f.connecting.hEvent);
    CloseHandle(timer);
    free(start);
    return 0;
}

/* FIFO の世話を始める。既に別の Broker が引き受けていれば、それも成功とみなす */
DWORD wzsh_fifo_host_start(const wchar_t *name) {
    host_start_t *start = (host_start_t *)calloc(1, sizeof(*start));
    if (!start) return ERROR_OUTOFMEMORY;
    wcsncpy(start->name, name, 127);
    start->listener = create_listener(name, FILE_FLAG_FIRST_PIPE_INSTANCE);
    if (start->listener == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(start);
        return err == ERROR_ACCESS_DENIED || err == ERROR_PIPE_BUSY ? 0 : err;
    }
    HANDLE thread = CreateThread(NULL, 0, run_host, start, 0, NULL);
    if (thread) {
        CloseHandle(thread);
        return 0;
    }
    DWORD err = GetLastError();
    CloseHandle(start->listener);
    free(start);
    return err;
}
