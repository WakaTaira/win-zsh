/*
 * shim_socket_client.c - ソケット API のうち、Broker に依頼するもの (shim_socket_broker.c を参照)
 */
#include "winzsh_socket_rpc.h"

int wzsh_h_errno;

/*
 * 途中で中断された接続の依頼。POSIX の connect() は EINTR の後も裏で接続を続け、本家は同じ引数で呼び直す。
 * Broker の応答を捨てずに覚えておき、呼び直されたら続きを待つ。
 */
typedef struct {
    HANDLE pipe;
    HANDLE sock;
    DWORD owner;                    /* 作ったプロセス。fork した子では無効である */
} pending_t;

static pending_t s_pending;

static void abandon_pending(void) {
    if (s_pending.pipe && s_pending.owner == g_real_pid) CloseHandle(s_pending.pipe);
    ZeroMemory(&s_pending, sizeof(s_pending));
}

/* 閉じたソケットと同じハンドル値が別のソケットに使われたとき、古い応答を受け取らないようにする */
void wzsh_socket_on_close(int fd) {
    if (g_fd_meta[fd].type == WZSH_FD_SOCKET && s_pending.pipe && s_pending.sock == wzsh_fd_get_handle(fd)) {
        abandon_pending();
    }
}

/*
 * プロセスの終了に任せて閉じると、AFD は最後の持ち主が落ちたとみなして接続を RST で切り、相手が
 * 未読のデータを失いうる。終了の前に明示的に閉じ、Linux と同じく送信済みのデータと FIN を届ける。
 */
void wzsh_socket_close_all(void) {
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].type == WZSH_FD_SOCKET) CloseHandle(wzsh_fd_get_handle(fd));
    }
}

/* 依頼を送り、応答を待つ接続を返す。送る途中で Broker が落ちた場合は、起動し直された Broker へ送り直す */
static HANDLE send_request(const wzsh_socket_req_t *req) {
    wzsh_broker_req_hdr_t hdr;
    ZeroMemory(&hdr, sizeof(hdr));
    hdr.op = WZSH_BROKER_REQ_SOCKET;
    hdr.requester_pid = g_real_pid;
    for (int i = 0; i < WZSH_BROKER_TRIES; i++) {
        DWORD n = 0;
        HANDLE pipe = wzsh_broker_connect();
        if (pipe == INVALID_HANDLE_VALUE) return NULL;
        if (WriteFile(pipe, &hdr, sizeof(hdr), &n, NULL) && WriteFile(pipe, req, sizeof(*req), &n, NULL)) return pipe;
        CloseHandle(pipe);
        wzsh_broker_wait_lost();
    }
    return NULL;
}

/*
 * 応答の前に Broker が落ちたとき、同じ依頼を繰り返してよいか。
 * 接続・割り当て・帯域外データの送信は、済んでいるか分からないまま繰り返せないため、失敗として返す。
 */
static int is_repeatable(const wzsh_socket_req_t *req) {
    return req->op != WZSH_SOCK_CONNECT && req->op != WZSH_SOCK_BIND && req->op != WZSH_SOCK_SEND_URGENT;
}

static int read_response(HANDLE pipe, wzsh_socket_resp_t *resp) {
    DWORD n = 0;
    return ReadFile(pipe, resp, sizeof(*resp), &n, NULL) && n == sizeof(*resp) ? 0 : -1;
}

/* 直ちに終わる操作を依頼する。戻り値は WSA エラー番号 */
static int call_broker(const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    for (int i = 0; i < WZSH_BROKER_TRIES; i++) {
        HANDLE pipe = send_request(req);
        if (!pipe) break;
        int rc = read_response(pipe, resp);
        CloseHandle(pipe);
        if (rc == 0) return resp->err;
        if (!is_repeatable(req)) break;
        wzsh_broker_wait_lost();
    }
    return WSASYSNOTREADY;
}

/* 応答を待ち続けるときのハンドラの実行。ハンドラの中の別の依頼に捨てられないよう、s_pending を預かっておく */
static int run_handlers_keeping_pending(void) {
    pending_t mine = s_pending;
    ZeroMemory(&s_pending, sizeof(s_pending));
    int handled = wzsh_check_signals();
    abandon_pending();
    s_pending = mine;
    return handled;
}

/*
 * s_pending の応答を待つ。シグナルのハンドラを実行し、stop_on_signal が真ならそこで WSAEINTR を返す。
 * 応答の前に Broker が落ちたら WSASYSNOTREADY を返す。
 * ハンドラが longjmp で抜けた場合や、別の依頼を始めた場合にも、s_pending を通じて後始末する。
 */
static int wait_pending(wzsh_socket_resp_t *resp, int stop_on_signal) {
    HANDLE pipe = s_pending.pipe;
    for (unsigned idle = 0;; idle++) {
        int handled = stop_on_signal ? wzsh_check_signals() : run_handlers_keeping_pending();
        if (s_pending.pipe != pipe || (handled > 0 && stop_on_signal)) return WSAEINTR;
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL) || avail > 0) break;
        wzsh_wait_poll_tick(idle);
    }
    int err = read_response(pipe, resp) == 0 ? resp->err : WSASYSNOTREADY;
    abandon_pending();
    return err;
}

/* 時間のかかりうる操作を依頼し、シグナルを処理しながら待つ */
static int call_broker_slowly(const wzsh_socket_req_t *req, HANDLE sock, wzsh_socket_resp_t *resp, int stop_on_signal) {
    for (int i = 0; i < WZSH_BROKER_TRIES; i++) {
        abandon_pending();
        HANDLE pipe = send_request(req);
        if (!pipe) break;
        s_pending.pipe = pipe;
        s_pending.sock = sock;
        s_pending.owner = g_real_pid;
        int err = wait_pending(resp, stop_on_signal);
        if (err != WSASYSNOTREADY || !is_repeatable(req)) return err;
        wzsh_broker_wait_lost();
    }
    return WSASYSNOTREADY;
}

static int fail_with(int wsa_err) {
    errno = wzsh_wsa_err_to_errno(wsa_err);
    return -1;
}

/* FD をソケットとして req に設定する。ソケットでなければ errno を設定して -1 を返す */
static int bind_request_to_fd(int fd, uint32_t op, wzsh_socket_req_t *req) {
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    if (!wzsh_socket_adopt(fd)) {
        errno = ENOTSOCK;
        return -1;
    }
    ZeroMemory(req, sizeof(*req));
    req->op = op;
    req->handle = (uint64_t)(uintptr_t)h;
    return 0;
}

/* Broker から受け取ったハンドルを FD にする */
static int open_socket_fd(uint64_t handle) {
    int fd = _open_osfhandle((intptr_t)handle, _O_BINARY);
    if (fd < 0) {
        CloseHandle((HANDLE)(uintptr_t)handle);
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(fd, WZSH_FD_SOCKET, 0, O_RDWR);
    return fd;
}

static void copy_address_out(const wzsh_socket_resp_t *resp, struct sockaddr *addr, int *len) {
    if (!addr || !len) return;
    int n = resp->addr_len < *len ? resp->addr_len : *len;
    if (n > 0) memcpy(addr, &resp->addr, (size_t)n);
    *len = resp->addr_len;
}

/* 長すぎるパスを、フォルダ部分の短い名前 (8.3 形式) で縮める。ファイル自体はまだ無くてよい */
static void shorten_directory(wchar_t *path, size_t cap) {
    wchar_t dir[WZSH_PATH_CHARS], leaf[WZSH_PATH_CHARS];
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash || slash == path) return;
    wcscpy(leaf, slash);
    *slash = L'\0';
    DWORD n = GetShortPathNameW(path, dir, WZSH_PATH_CHARS);
    *slash = L'\\';
    if (n > 0 && n < WZSH_PATH_CHARS && n + wcslen(leaf) < cap) _snwprintf(path, cap, L"%ls%ls", dir, leaf);
}

/*
 * UNIX ソケットのパスを Windows の絶対パスにする。相対パスは、Broker と作業場所が違うため渡せない。
 */
static int convert_unix_path(wzsh_socket_req_t *req) {
    struct { u_short family; char path[108]; } un;
    wchar_t wide[WZSH_PATH_CHARS], full[WZSH_PATH_CHARS];
    memcpy(&un, &req->addr, sizeof(un));
    un.path[sizeof(un.path) - 1] = '\0';
    if (wzsh_path_to_win32(un.path, wide, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL || !wide[0]) {
        errno = EINVAL;
        return -1;
    }
    DWORD n = GetFullPathNameW(wide, WZSH_PATH_CHARS, full, NULL);
    if (n < WZSH_PATH_CHARS && wcslen(full) >= sizeof(un.path)) shorten_directory(full, WZSH_PATH_CHARS);
    ZeroMemory(un.path, sizeof(un.path));
    if (n == 0 || n >= WZSH_PATH_CHARS ||
        WideCharToMultiByte(CP_UTF8, 0, full, -1, un.path, sizeof(un.path), NULL, NULL) == 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(&req->addr, &un, sizeof(un));
    req->addr_len = sizeof(un);
    return 0;
}

static int copy_address_in(wzsh_socket_req_t *req, const struct sockaddr *addr, int len) {
    if (!addr || len <= 0 || len > (int)sizeof(req->addr)) {
        errno = EINVAL;
        return -1;
    }
    memcpy(&req->addr, addr, (size_t)len);
    req->addr_len = len;
    return req->addr.ss_family == AF_UNIX ? convert_unix_path(req) : 0;
}

/*
 * ztcp -l は、待ち受けるアドレスを選べず常に 0.0.0.0 を使う。環境変数 WINZSH_LISTEN_ADDRESS があれば置き換える。
 * 127.0.0.1 を指定すると、同じ機械からしか接続できず、ファイアウォールの確認画面も出ない。
 */
static int override_wildcard(wzsh_socket_req_t *req) {
    struct sockaddr_in *in = (struct sockaddr_in *)&req->addr;
    const char *want = getenv("WINZSH_LISTEN_ADDRESS");
    if (in->sin_family != AF_INET || in->sin_addr.s_addr != INADDR_ANY || !want || !*want) return 0;
    if (InetPtonA(AF_INET, want, &in->sin_addr) == 1) return 0;
    errno = EADDRNOTAVAIL;
    return -1;
}

int wzsh_socket(int family, int type, int protocol) {
    wzsh_socket_req_t req = { .op = WZSH_SOCK_CREATE, .family = family, .type = type, .protocol = protocol };
    wzsh_socket_resp_t resp;
    int err = call_broker(&req, &resp);
    return err ? fail_with(err) : open_socket_fd(resp.handle);
}

int wzsh_bind(int fd, const struct sockaddr *addr, int len) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_BIND, &req) != 0 || copy_address_in(&req, addr, len) != 0 ||
        override_wildcard(&req) != 0) {
        return -1;
    }
    int err = call_broker(&req, &resp);
    return err ? fail_with(err) : 0;
}

int wzsh_listen(int fd, int backlog) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_LISTEN, &req) != 0) return -1;
    req.backlog = backlog;
    int err = call_broker(&req, &resp);
    return err ? fail_with(err) : 0;
}

int wzsh_connect(int fd, const struct sockaddr *addr, int len) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_CONNECT, &req) != 0 || copy_address_in(&req, addr, len) != 0) return -1;
    HANDLE sock = wzsh_fd_get_handle(fd);
    int resumed = s_pending.pipe && s_pending.owner == g_real_pid && s_pending.sock == sock;
    /*
     * 同じ機械の中で終わる UNIX ソケットへの接続は、中断を知らせずに終わりまで待つ。Linux ではまず中断されないため、
     * 本家の zsocket は EINTR を接続の失敗とみなす。
     */
    int stop_on_signal = addr->sa_family != AF_UNIX;
    int err = resumed ? wait_pending(&resp, stop_on_signal) : call_broker_slowly(&req, sock, &resp, stop_on_signal);
    if (err == 0) return 0;
    fail_with(err);
    /* UNIX ソケットでは、ファイルが無い場合と待ち受けが無い場合を Winsock が区別しない */
    if (errno == ECONNREFUSED && addr->sa_family == AF_UNIX) {
        struct { u_short family; char path[108]; } un;
        struct wzsh_stat st;
        memcpy(&un, addr, sizeof(un));
        if (wzsh_stat_fn(un.path, &st) == 0) errno = ECONNREFUSED;
    }
    return -1;
}

int wzsh_accept(int fd, struct sockaddr *addr, int *len) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_ACCEPT, &req) != 0) return -1;
    for (;;) {
        int err = call_broker(&req, &resp);
        if (err == 0) break;
        if (err != WSAEWOULDBLOCK) return fail_with(err);
        if (wzsh_socket_wait_readable(fd) != 0) return -1;
    }
    copy_address_out(&resp, addr, len);
    return open_socket_fd(resp.handle);
}

int wzsh_getsockname(int fd, struct sockaddr *addr, int *len) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_GETSOCKNAME, &req) != 0) return -1;
    int err = call_broker(&req, &resp);
    if (err) return fail_with(err);
    copy_address_out(&resp, addr, len);
    return 0;
}

int wzsh_setsockopt(int fd, int level, int name, const void *value, int len) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_SETSOCKOPT, &req) != 0) return -1;
    if (!value || len != sizeof(req.value)) {
        errno = EINVAL;
        return -1;
    }
    req.level = level;
    req.name = name;
    memcpy(&req.value, value, sizeof(req.value));
    int err = call_broker(&req, &resp);
    return err ? fail_with(err) : 0;
}

/*
 * zsh/zftp が転送の中止を伝えるときにだけ使う。帯域外データは ReadFile / WriteFile では送れないため依頼する。
 */
ssize_t wzsh_send(int fd, const void *buf, size_t len, int flags) {
    if (flags == 0) return wzsh_write(fd, buf, len);
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    if (bind_request_to_fd(fd, WZSH_SOCK_SEND_URGENT, &req) != 0) return -1;
    if (flags != MSG_OOB || len != 1) {
        errno = EOPNOTSUPP;
        return -1;
    }
    req.value = *(const unsigned char *)buf;
    int err = call_broker(&req, &resp);
    return err ? fail_with(err) : 1;
}

/* --- 名前解決。結果は C の標準と同じく、次の呼び出しまで有効な静的領域に置く --- */

static struct wzsh_hostent *fail_lookup(int err) {
    wzsh_h_errno = err == WSATRY_AGAIN ? 2 : err == WSANO_RECOVERY ? 3 : err == WSANO_DATA ? 4 : 1;
    return NULL;
}

struct wzsh_hostent *wzsh_gethostbyname2(const char *name, int family) {
    static wzsh_socket_resp_t s_resp;
    static char *s_addrs[WZSH_SOCK_MAX_ADDRS + 1], *s_none[1];
    static struct wzsh_hostent s_entry;
    wzsh_socket_req_t req = { .op = WZSH_SOCK_RESOLVE, .family = family };
    /* Windows は、空の名前をこの機械自身と解釈する */
    if (!*name || strlen(name) >= sizeof(req.text)) return fail_lookup(WSAHOST_NOT_FOUND);
    strcpy(req.text, name);
    int err = call_broker_slowly(&req, NULL, &s_resp, 0);
    if (err) return fail_lookup(err);
    for (int i = 0; i <= s_resp.count; i++) s_addrs[i] = i < s_resp.count ? (char *)s_resp.addrs[i] : NULL;
    if (!s_resp.text[0]) strcpy(s_resp.text, name);
    s_entry = (struct wzsh_hostent){ s_resp.text, s_none, family, family == AF_INET6 ? 16 : 4, s_addrs };
    return &s_entry;
}

struct wzsh_hostent *wzsh_gethostbyaddr(const void *addr, int len, int family) {
    static wzsh_socket_resp_t s_resp;
    static char *s_none[1];
    static struct wzsh_hostent s_entry;
    wzsh_socket_req_t req = { .op = WZSH_SOCK_REVERSE, .addr_len = sizeof(struct sockaddr_in) };
    struct sockaddr_in *in = (struct sockaddr_in *)&req.addr;
    if (family != AF_INET || len != 4) return fail_lookup(WSANO_RECOVERY);
    in->sin_family = AF_INET;
    memcpy(&in->sin_addr, addr, 4);
    /* Windows はどちらにもこの機械の名前を返すため、hosts に従う Linux の結果へ合わせる */
    if (in->sin_addr.s_addr == INADDR_ANY) return fail_lookup(WSAHOST_NOT_FOUND);
    if (in->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
        strcpy(s_resp.text, "localhost");
    } else {
        int err = call_broker_slowly(&req, NULL, &s_resp, 0);
        if (err) return fail_lookup(err);
    }
    s_entry = (struct wzsh_hostent){ s_resp.text, s_none, family, len, s_none };
    return &s_entry;
}

struct wzsh_servent *wzsh_getservbyname(const char *name, const char *proto) {
    static wzsh_socket_resp_t s_resp;
    static char *s_none[1];
    static struct wzsh_servent s_serv;
    wzsh_socket_req_t req = { .op = WZSH_SOCK_SERVICE };
    if (strlen(name) >= sizeof(req.text)) return NULL;
    /* 番号は services に載っていない。問い合わせを省く */
    if (name[strspn(name, "0123456789")] == '\0') return NULL;
    strcpy(req.text, name);
    if (call_broker(&req, &s_resp) != 0) return NULL;
    s_serv = (struct wzsh_servent){ s_resp.text, s_none, s_resp.port, (char *)proto };
    return &s_serv;
}

/* 呼び出し元の zsh/zftp はポート番号しか使わない。services に無い番号のサーバーにも接続できるよう、常に成功させる */
struct wzsh_servent *wzsh_getservbyport(int port, const char *proto) {
    static char s_name[8];
    static char *s_none[1];
    static struct wzsh_servent s_serv;
    snprintf(s_name, sizeof(s_name), "%u", (unsigned)ntohs((uint16_t)port));
    s_serv = (struct wzsh_servent){ s_name, s_none, port, (char *)proto };
    return &s_serv;
}

const char *wzsh_inet_ntoa(const void *addr) {
    static char s_text[INET_ADDRSTRLEN];
    return InetNtopA(AF_INET, addr, s_text, sizeof(s_text));
}
