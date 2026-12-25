/*
 * sys/un.h - UNIX ドメインソケットのアドレス
 */
#ifndef WINZSH_SYS_UN_H
#define WINZSH_SYS_UN_H

#include <stdint.h>

struct sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

#endif /* WINZSH_SYS_UN_H */
