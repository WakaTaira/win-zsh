/*
 * netdb.h - ホスト名とサービス名の解決
 */
#ifndef WINZSH_NETDB_H
#define WINZSH_NETDB_H

#include <winzsh_socket.h>

#define hostent wzsh_hostent
#define servent wzsh_servent
#define h_errno wzsh_h_errno

struct protoent {
    char *p_name;
    char **p_aliases;
    int p_proto;
};

#define HOST_NOT_FOUND 1
#define TRY_AGAIN      2
#define NO_RECOVERY    3
#define NO_DATA        4

#define gethostbyname2 wzsh_gethostbyname2
#define gethostbyaddr  wzsh_gethostbyaddr
#define getservbyname  wzsh_getservbyname
#define getservbyport  wzsh_getservbyport
/* 呼び出し元は TCP の有無を確かめるだけである */
#define getprotobyname(name) (&(struct protoent){ (char *)(name), NULL, 6 })

#endif /* WINZSH_NETDB_H */
