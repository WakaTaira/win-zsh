/*
 * sys/select.h - POSIX select 多重化 I/O シャドウヘッダ
 */
#ifndef WINZSH_SYS_SELECT_H
#define WINZSH_SYS_SELECT_H

#include <sys/time.h>
#include "../winzsh_types.h"

#define WZSH_FD_SETSIZE 1024

typedef struct wzsh_fd_set {
    uint64_t bits[WZSH_FD_SETSIZE / 64];
} wzsh_fd_set;

#define WZSH_FD_ZERO(s) do { \
    for (int _i = 0; _i < (WZSH_FD_SETSIZE / 64); _i++) (s)->bits[_i] = 0; \
} while (0)
#define WZSH_FD_SET(fd, s) do { \
    if ((fd) >= 0 && (fd) < WZSH_FD_SETSIZE) (s)->bits[(fd) >> 6] |= (1ULL << ((fd) & 63)); \
} while (0)
#define WZSH_FD_CLR(fd, s) do { \
    if ((fd) >= 0 && (fd) < WZSH_FD_SETSIZE) (s)->bits[(fd) >> 6] &= ~(1ULL << ((fd) & 63)); \
} while (0)
#define WZSH_FD_ISSET(fd, s) \
    (((fd) >= 0 && (fd) < WZSH_FD_SETSIZE) ? (((s)->bits[(fd) >> 6] >> ((fd) & 63)) & 1) : 0)

int wzsh_select(int nfds, wzsh_fd_set *readfds, wzsh_fd_set *writefds,
                wzsh_fd_set *exceptfds, struct timeval *timeout);

#ifndef WINZSH_SHIM_IMPL
#undef fd_set
#undef FD_SETSIZE
#undef FD_ZERO
#undef FD_SET
#undef FD_CLR
#undef FD_ISSET
#define fd_set     wzsh_fd_set
#define FD_SETSIZE WZSH_FD_SETSIZE
#define FD_ZERO    WZSH_FD_ZERO
#define FD_SET     WZSH_FD_SET
#define FD_CLR     WZSH_FD_CLR
#define FD_ISSET   WZSH_FD_ISSET
#define select     wzsh_select
#endif

#endif /* WINZSH_SYS_SELECT_H */
