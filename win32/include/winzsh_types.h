/*
 * winzsh_types.h - Windows 上で不足する POSIX 基本型の共通定義
 */
#ifndef WINZSH_TYPES_H
#define WINZSH_TYPES_H

#include <sys/types.h>
#include <stdint.h>
#include <time.h>

#ifndef _UID_T_DEFINED
#define _UID_T_DEFINED
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif

#ifndef _ID_T_DEFINED
#define _ID_T_DEFINED
typedef unsigned int id_t;
#endif

#ifndef WINZSH_MISC_TYPES_DEFINED
#define WINZSH_MISC_TYPES_DEFINED
typedef unsigned int nlink_t;
typedef long blksize_t;
typedef long long blkcnt_t;
typedef char *caddr_t;
typedef long suseconds_t;
typedef unsigned long long rlim_t;
typedef unsigned long nfds_t;
#endif

#ifndef WINZSH_SIGSET_DEFINED
#define WINZSH_SIGSET_DEFINED
typedef uint64_t sigset_t;
#endif

#endif /* WINZSH_TYPES_H */
