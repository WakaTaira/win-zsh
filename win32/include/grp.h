/*
 * grp.h - POSIX グループ情報取得
 */
#ifndef WINZSH_GRP_H
#define WINZSH_GRP_H

#include "winzsh_types.h"

struct group {
    char *gr_name;
    char *gr_passwd;
    gid_t gr_gid;
    char **gr_mem;
};

struct group *wzsh_getgrnam(const char *name);
struct group *wzsh_getgrgid(gid_t gid);
struct group *wzsh_getgrent(void);
void wzsh_setgrent(void);
void wzsh_endgrent(void);
int wzsh_initgroups(const char *user, gid_t group);
int wzsh_getgroups(int size, gid_t list[]);

#ifndef WINZSH_SHIM_IMPL
#define getgrnam   wzsh_getgrnam
#define getgrgid   wzsh_getgrgid
#define getgrent   wzsh_getgrent
#define setgrent   wzsh_setgrent
#define endgrent   wzsh_endgrent
#define initgroups wzsh_initgroups
#define getgroups  wzsh_getgroups
#endif

#endif /* WINZSH_GRP_H */
