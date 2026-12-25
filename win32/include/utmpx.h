/*
 * utmpx.h - ログオン中の利用者の一覧 (実装は shim_logins.c)
 */
#ifndef WINZSH_UTMPX_H
#define WINZSH_UTMPX_H

#include "winzsh_types.h"
#include <time.h>

/* 実在しないファイル名。stat() は、常に更新直後の普通のファイルとして答える */
#define _PATH_UTMPX "/var/run/utmpx"

#define USER_PROCESS 7

struct utmpx {
    int ut_type;
    char ut_user[128];
    char ut_line[32];               /* "session" とセッション番号 */
    char ut_host[64];               /* リモート接続の接続元の名前。手元の利用者は空 */
    time_t ut_xtime;
};

struct utmpx *wzsh_getutxent(void);
void wzsh_setutxent(void);
void wzsh_endutxent(void);

#ifndef WINZSH_SHIM_IMPL
#define getutxent wzsh_getutxent
#define setutxent wzsh_setutxent
#define endutxent wzsh_endutxent
#endif

#endif /* WINZSH_UTMPX_H */
