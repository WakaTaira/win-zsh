/*
 * winzsh_socket.h - ソケット API の宣言。zsh 本体と互換層 (shim_socket*.c) の双方が読み込む
 *
 * クローンした子では Winsock が動かないため、I/O は NT ハンドルとして行い、
 * 接続の確立や名前解決は Broker に依頼する。詳細は shim_socket.c と shim_socket_broker.c を参照。
 */
#ifndef WINZSH_SOCKET_H
#define WINZSH_SOCKET_H

#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

struct sockaddr;

/* 名前解決の結果。Winsock の同名構造体とは配置が異なる */
struct wzsh_hostent {
    char *h_name;
    char **h_aliases;
    int h_addrtype;
    int h_length;
    char **h_addr_list;
};

struct wzsh_servent {
    char *s_name;
    char **s_aliases;
    int s_port;                     /* ネットワークバイト順 */
    char *s_proto;
};

extern int wzsh_h_errno;

int wzsh_socket(int family, int type, int protocol);
int wzsh_bind(int fd, const struct sockaddr *addr, int len);
int wzsh_listen(int fd, int backlog);
int wzsh_connect(int fd, const struct sockaddr *addr, int len);
int wzsh_accept(int fd, struct sockaddr *addr, int *len);
int wzsh_getsockname(int fd, struct sockaddr *addr, int *len);
int wzsh_setsockopt(int fd, int level, int name, const void *value, int len);
ssize_t wzsh_send(int fd, const void *buf, size_t len, int flags);
struct wzsh_hostent *wzsh_gethostbyname2(const char *name, int family);
struct wzsh_hostent *wzsh_gethostbyaddr(const void *addr, int len, int family);
struct wzsh_servent *wzsh_getservbyname(const char *name, const char *proto);
struct wzsh_servent *wzsh_getservbyport(int port, const char *proto);
const char *wzsh_inet_ntoa(const void *addr);
int wzsh_socket_fgetc(FILE *fp);

#endif /* WINZSH_SOCKET_H */
