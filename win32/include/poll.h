/*
 * poll.h - POSIX poll I/O 多重化
 */
#ifndef WINZSH_POLL_H
#define WINZSH_POLL_H

#include "winzsh_types.h"

#undef POLLIN
#undef POLLPRI
#undef POLLOUT
#undef POLLERR
#undef POLLHUP
#undef POLLNVAL
#undef POLLRDNORM
#undef POLLWRNORM

#define POLLIN   0x0001
#define POLLPRI  0x0002
#define POLLOUT  0x0004
#define POLLERR  0x0008
#define POLLHUP  0x0010
#define POLLNVAL 0x0020
#define POLLRDNORM POLLIN
#define POLLWRNORM POLLOUT

struct wzsh_pollfd {
    int fd;
    short events;
    short revents;
};

int wzsh_poll(struct wzsh_pollfd *fds, nfds_t nfds, int timeout);

#ifndef WINZSH_SHIM_IMPL
#define pollfd wzsh_pollfd
#define poll   wzsh_poll
#endif

#endif /* WINZSH_POLL_H */
