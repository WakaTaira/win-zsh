/*
 * shim_socket_broker.c - ソケットの作成・接続・受け付けと名前解決の代行 (Broker 側)
 *
 * クローンした子では Winsock が動かない (socket() は WSAEPROVIDERFAILEDINIT、継承したソケットへの操作も
 * すべて WSAENOTSOCK になる)。そこで状態を変える操作は、正規のプロセスである Broker が Winsock で行い、
 * 出来たソケットのハンドルを要求元へ複製する。Winsock で作るため、接続状態などの付随情報が正しく記録され、
 * 外部プログラムへ渡しても通常のソケットとして使える。
 */
#include "winzsh_socket_rpc.h"
#include <mstcpip.h>

static BOOL CALLBACK start_winsock(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}

/* 最初の依頼が来るまで Winsock を初期化しない。使わない利用者の起動時間とメモリを増やさないためである */
static int ensure_winsock(void) {
    static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
    return InitOnceExecuteOnce(&s_once, start_winsock, NULL, NULL) ? 0 : WSASYSNOTREADY;
}

/* ソケットを要求元へ複製する。Broker 側は呼び出し元が閉じる */
static int give_socket(HANDLE hReq, SOCKET s, wzsh_socket_resp_t *resp) {
    HANDLE hBack = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)s, hReq, &hBack, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        return WSAEMFILE;
    }
    resp->handle = (uint64_t)(uintptr_t)hBack;
    return 0;
}

static int create_socket(HANDLE hReq, const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    /* 重なり I/O を使わない種類にする。理由は shim_socket.c を参照 */
    SOCKET s = WSASocketW(req->family, req->type, req->protocol, NULL, 0, 0);
    if (s == INVALID_SOCKET) return WSAGetLastError();
    int err = give_socket(hReq, s, resp);
    closesocket(s);
    return err;
}

/*
 * 他のプログラムによる同じポートの横取りを防ぐ。
 * これを付けないと、127.0.0.1 と 0.0.0.0 のように範囲の重なる待ち受けも、Linux と違って成功してしまう。
 */
static int bind_exclusively(SOCKET s, const wzsh_socket_req_t *req) {
    int on = 1;
    if (req->addr.ss_family != AF_UNIX &&
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on)) != 0) {
        return WSAGetLastError();
    }
    return bind(s, (const struct sockaddr *)&req->addr, req->addr_len) == 0 ? 0 : WSAGetLastError();
}

/*
 * 待ち行列があふれると、Linux は相手に再送させて待たせるが、Windows は接続を強制切断する。
 * 本家は長さ 1 を指定するため、同時に届いた接続が失われないよう広げる。
 */
#define MIN_BACKLOG 128

static int start_listening(SOCKET s, int backlog) {
    u_long on = 1;
    if (listen(s, backlog > MIN_BACKLOG ? backlog : MIN_BACKLOG) != 0) return WSAGetLastError();
    /* 複数のプロセスが同じソケットで受け付けるとき、取り合いに負けた側が accept() で止まらないようにする */
    return ioctlsocket(s, FIONBIO, &on) == 0 ? 0 : WSAGetLastError();
}

static int is_loopback(const struct sockaddr_storage *addr) {
    if (addr->ss_family == AF_INET) {
        return (ntohl(((const struct sockaddr_in *)addr)->sin_addr.s_addr) >> 24) == 127;
    }
    return addr->ss_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)addr)->sin6_addr);
}

/* 相手が同じ機械であれば、拒否されたときの再試行 (約 2 秒) を省く */
static void skip_syn_retries(SOCKET s) {
    TCP_INITIAL_RTO_PARAMETERS rto = { TCP_INITIAL_RTO_UNSPECIFIED_RTT, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS };
    DWORD n = 0;
    WSAIoctl(s, SIO_TCP_INITIAL_RTO, &rto, sizeof(rto), NULL, 0, &n, NULL, NULL);
}

static int connect_socket(SOCKET s, const wzsh_socket_req_t *req) {
    if (is_loopback(&req->addr)) skip_syn_retries(s);
    return connect(s, (const struct sockaddr *)&req->addr, req->addr_len) == 0 ? 0 : WSAGetLastError();
}

/* 接続要求が届いていることを確かめる。待ち受けていないソケットは WSAEINVAL とする */
static int check_acceptable(SOCKET s) {
    int listening = 0, len = sizeof(listening);
    if (getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, (char *)&listening, &len) != 0) return WSAGetLastError();
    if (!listening) return WSAEINVAL;
    fd_set set;
    struct timeval now = { 0, 0 };
    FD_ZERO(&set);
    FD_SET(s, &set);
    int n = select(0, &set, NULL, NULL, &now);
    return n > 0 ? 0 : n == 0 ? WSAEWOULDBLOCK : WSAGetLastError();
}

static int accept_connection(HANDLE hReq, SOCKET s, wzsh_socket_resp_t *resp) {
    int err = check_acceptable(s);
    if (err) return err;
    resp->addr_len = sizeof(resp->addr);
    SOCKET peer = accept(s, (struct sockaddr *)&resp->addr, &resp->addr_len);
    if (peer == INVALID_SOCKET) return WSAGetLastError();
    /* 待ち受け側のノンブロッキング設定を引き継がせない */
    u_long off = 0;
    ioctlsocket(peer, FIONBIO, &off);
    err = give_socket(hReq, peer, resp);
    closesocket(peer);
    return err;
}

static int query_local_address(SOCKET s, wzsh_socket_resp_t *resp) {
    resp->addr_len = sizeof(resp->addr);
    return getsockname(s, (struct sockaddr *)&resp->addr, &resp->addr_len) == 0 ? 0 : WSAGetLastError();
}

static int send_urgent(SOCKET s, char byte) {
    return send(s, &byte, 1, MSG_OOB) == 1 ? 0 : WSAGetLastError();
}

/* 要求元のソケットを一時的に複製して操作する。操作の後は、要求元の側だけが残る */
static int operate_socket(HANDLE hReq, const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    HANDLE dup = NULL;
    if (!DuplicateHandle(hReq, (HANDLE)(uintptr_t)req->handle, GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        return WSAEBADF;
    }
    SOCKET s = (SOCKET)dup;
    int err;
    switch (req->op) {
    case WZSH_SOCK_BIND:        err = bind_exclusively(s, req); break;
    case WZSH_SOCK_LISTEN:      err = start_listening(s, req->backlog); break;
    case WZSH_SOCK_CONNECT:     err = connect_socket(s, req); break;
    case WZSH_SOCK_ACCEPT:      err = accept_connection(hReq, s, resp); break;
    case WZSH_SOCK_GETSOCKNAME: err = query_local_address(s, resp); break;
    case WZSH_SOCK_SETSOCKOPT:
        err = setsockopt(s, req->level, req->name, (const char *)&req->value, sizeof(req->value)) == 0
              ? 0 : WSAGetLastError();
        break;
    case WZSH_SOCK_SEND_URGENT: err = send_urgent(s, (char)req->value); break;
    default:                    err = WSAEOPNOTSUPP; break;
    }
    /* closesocket() は Winsock 内部の表も掃除する。CloseHandle では、値が再利用されたときに古い情報が残る */
    if (closesocket(s) != 0) CloseHandle(dup);
    return err;
}

/* 求めたアドレスを、IPv4 なら 4 バイト、IPv6 なら 16 バイトで resp に並べる */
static void collect_addresses(const ADDRINFOW *list, wzsh_socket_resp_t *resp) {
    for (const ADDRINFOW *ai = list; ai && resp->count < WZSH_SOCK_MAX_ADDRS; ai = ai->ai_next) {
        BYTE *out = resp->addrs[resp->count];
        if (ai->ai_family == AF_INET) {
            memcpy(out, &((struct sockaddr_in *)(void *)ai->ai_addr)->sin_addr, 4);
        } else if (ai->ai_family == AF_INET6) {
            memcpy(out, &((struct sockaddr_in6 *)(void *)ai->ai_addr)->sin6_addr, 16);
        } else {
            continue;
        }
        resp->count++;
    }
}

static int resolve_name(const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    wchar_t name[WZSH_SOCK_TEXT_MAX];
    ADDRINFOW hints = { .ai_flags = AI_CANONNAME, .ai_family = req->family, .ai_socktype = SOCK_STREAM };
    ADDRINFOW *list = NULL;
    wzsh_utf8_to_wide(req->text, name, WZSH_SOCK_TEXT_MAX);
    int err = GetAddrInfoW(name, NULL, &hints, &list);
    if (err) return err;
    collect_addresses(list, resp);
    if (list && list->ai_canonname) wzsh_wide_to_utf8(list->ai_canonname, resp->text, WZSH_SOCK_TEXT_MAX);
    FreeAddrInfoW(list);
    return resp->count ? 0 : WSANO_DATA;
}

static int resolve_address(const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    wchar_t name[WZSH_SOCK_TEXT_MAX];
    int err = GetNameInfoW((const struct sockaddr *)&req->addr, req->addr_len, name, WZSH_SOCK_TEXT_MAX, NULL, 0,
                           NI_NAMEREQD);
    if (err) return err;
    wzsh_wide_to_utf8(name, resp->text, WZSH_SOCK_TEXT_MAX);
    return 0;
}

static int resolve_service(const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    struct servent *found = getservbyname(req->text, "tcp");
    if (!found) return WSANO_DATA;
    resp->port = (uint16_t)found->s_port;
    snprintf(resp->text, sizeof(resp->text), "%s", found->s_name);
    return 0;
}

static int perform(DWORD requester_pid, const wzsh_socket_req_t *req, wzsh_socket_resp_t *resp) {
    int err = ensure_winsock();
    if (err) return err;
    switch (req->op) {
    case WZSH_SOCK_RESOLVE: return resolve_name(req, resp);
    case WZSH_SOCK_REVERSE: return resolve_address(req, resp);
    case WZSH_SOCK_SERVICE: return resolve_service(req, resp);
    default: break;
    }
    HANDLE hReq = OpenProcess(PROCESS_DUP_HANDLE, FALSE, requester_pid);
    if (!hReq) return WSAEACCES;
    err = req->op == WZSH_SOCK_CREATE ? create_socket(hReq, req, resp) : operate_socket(hReq, req, resp);
    CloseHandle(hReq);
    return err;
}

/* 接続 1 本分の依頼を読み取り、結果を返す */
void wzsh_socket_broker_serve(HANDLE hPipe, DWORD requester_pid) {
    wzsh_socket_req_t req;
    wzsh_socket_resp_t resp;
    DWORD n = 0;
    if (!ReadFile(hPipe, &req, sizeof(req), &n, NULL) || n != sizeof(req)) return;
    ZeroMemory(&resp, sizeof(resp));
    req.text[sizeof(req.text) - 1] = '\0';
    resp.err = perform(requester_pid, &req, &resp);
    WriteFile(hPipe, &resp, sizeof(resp), &n, NULL);
}
