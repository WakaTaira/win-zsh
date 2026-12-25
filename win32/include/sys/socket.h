/*
 * sys/socket.h - POSIX ソケット API のシャドウヘッダ
 *
 * winsock2.h は windows.h を通じて wchar_t などの差し替えと衝突するため、必要な定義だけを自前で持つ。
 * 定数の値と構造体の配置は Winsock と同じである。
 */
#ifndef WINZSH_SYS_SOCKET_H
#define WINZSH_SYS_SOCKET_H

#include "../winzsh_socket.h"

#define AF_UNSPEC   0
#define AF_UNIX     1
#define AF_INET     2
#define AF_INET6    23
#define PF_UNIX     AF_UNIX
#define PF_INET     AF_INET
#define PF_INET6    AF_INET6

#define SOCK_STREAM 1

#define SOL_SOCKET   0xffff
#define SO_OOBINLINE 0x0100
/* SO_LINGER は定義しない。Broker が複製を閉じるときにも働き、使用中の接続を切断してしまうためである */

#define MSG_OOB      0x1

struct sockaddr {
    uint16_t sa_family;
    char sa_data[14];
};

#define socket      wzsh_socket
#define bind        wzsh_bind
#define listen      wzsh_listen
#define connect     wzsh_connect
#define accept      wzsh_accept
#define getsockname wzsh_getsockname
#define setsockopt  wzsh_setsockopt
#define send        wzsh_send

#endif /* WINZSH_SYS_SOCKET_H */
