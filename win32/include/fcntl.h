/*
 * fcntl.h - POSIX ファイル制御フラグ・ロック定義シャドウヘッダ
 */
#ifndef WINZSH_FCNTL_H
#define WINZSH_FCNTL_H

#include_next <fcntl.h>
#include "winzsh_types.h"

#ifndef O_NOCTTY
#define O_NOCTTY    0x08000
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK  0x10000
#endif
#ifndef O_NDELAY
#define O_NDELAY    O_NONBLOCK
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC   0x20000
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW  0x40000
#endif
#ifndef O_SYNC
#define O_SYNC      0x80000
#endif
#ifndef O_ACCMODE
#define O_ACCMODE   (O_RDONLY | O_WRONLY | O_RDWR)
#endif

#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_DUPFD_CLOEXEC 1030

#define FD_CLOEXEC      1

#define F_RDLCK         0
#define F_WRLCK         1
#define F_UNLCK         2

struct flock {
    short l_type;
    short l_whence;
    off_t l_start;
    off_t l_len;
    pid_t l_pid;
};

int wzsh_fcntl(int fd, int cmd, ...);
int wzsh_open(const char *pathname, int flags, ...);

#ifndef WINZSH_SHIM_IMPL
#define fcntl wzsh_fcntl
#define open  wzsh_open
#endif

#endif /* WINZSH_FCNTL_H */
