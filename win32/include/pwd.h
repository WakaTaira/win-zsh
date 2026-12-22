/*
 * pwd.h - POSIX ユーザーアカウント情報取得
 */
#ifndef WINZSH_PWD_H
#define WINZSH_PWD_H

#include "winzsh_types.h"

struct passwd {
    char *pw_name;
    char *pw_passwd;
    uid_t pw_uid;
    gid_t pw_gid;
    char *pw_gecos;
    char *pw_dir;
    char *pw_shell;
};

struct passwd *wzsh_getpwnam(const char *name);
struct passwd *wzsh_getpwuid(uid_t uid);
struct passwd *wzsh_getpwent(void);
void wzsh_setpwent(void);
void wzsh_endpwent(void);

#ifndef WINZSH_SHIM_IMPL
#define getpwnam wzsh_getpwnam
#define getpwuid wzsh_getpwuid
#define getpwent wzsh_getpwent
#define setpwent wzsh_setpwent
#define endpwent wzsh_endpwent
#endif

#endif /* WINZSH_PWD_H */
