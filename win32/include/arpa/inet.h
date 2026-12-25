/*
 * arpa/inet.h - アドレスの文字列変換。inet_ntop などは winzsh_compat.h が宣言する
 */
#ifndef WINZSH_ARPA_INET_H
#define WINZSH_ARPA_INET_H

#include <netinet/in.h>

#define inet_ntoa(addr) ((char *)wzsh_inet_ntoa(&(addr)))

#endif /* WINZSH_ARPA_INET_H */
