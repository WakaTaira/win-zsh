/*
 * winzsh_socket_rpc.h - ソケット操作の依頼 (shim_socket_client.c) と代行 (shim_socket_broker.c) の間の電文
 */
#ifndef WINZSH_SOCKET_RPC_H
#define WINZSH_SOCKET_RPC_H

#include "winzsh_internal.h"
#include "winzsh_socket.h"

typedef enum {
    WZSH_SOCK_CREATE = 1,
    WZSH_SOCK_BIND,
    WZSH_SOCK_LISTEN,
    WZSH_SOCK_CONNECT,
    WZSH_SOCK_ACCEPT,
    WZSH_SOCK_GETSOCKNAME,
    WZSH_SOCK_SETSOCKOPT,
    WZSH_SOCK_SEND_URGENT,          /* value の下位 1 バイトを帯域外データとして送る */
    WZSH_SOCK_RESOLVE,              /* text の名前からアドレスを求める */
    WZSH_SOCK_REVERSE,              /* addr から名前を求める */
    WZSH_SOCK_SERVICE               /* text のサービス名からポート番号を求める */
} wzsh_socket_op_t;

#define WZSH_SOCK_MAX_ADDRS 16
#define WZSH_SOCK_TEXT_MAX  1025    /* NI_MAXHOST */

typedef struct {
    uint32_t op;
    int32_t family;
    int32_t type;
    int32_t protocol;
    int32_t level;                  /* setsockopt */
    int32_t name;
    int32_t value;
    int32_t backlog;
    int32_t addr_len;
    uint64_t handle;                /* 要求元でのハンドル値 */
    struct sockaddr_storage addr;
    char text[WZSH_SOCK_TEXT_MAX];
} wzsh_socket_req_t;

typedef struct {
    int32_t err;                    /* WSA エラー番号。成功なら 0 */
    int32_t addr_len;
    int32_t port;                   /* ネットワークバイト順 */
    int32_t count;                  /* addrs の有効数 */
    uint64_t handle;                /* 要求元へ複製したハンドル値 */
    struct sockaddr_storage addr;
    BYTE addrs[WZSH_SOCK_MAX_ADDRS][16];
    char text[WZSH_SOCK_TEXT_MAX];
} wzsh_socket_resp_t;

void wzsh_socket_broker_serve(HANDLE hPipe, DWORD requester_pid);
int wzsh_wsa_err_to_errno(int err);

#endif /* WINZSH_SOCKET_RPC_H */
