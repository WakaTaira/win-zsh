/*
 * sys/utsname.h - OS / ホストアーキテクチャ識別情報
 */
#ifndef WINZSH_SYS_UTSNAME_H
#define WINZSH_SYS_UTSNAME_H

struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

int wzsh_uname(struct utsname *buf);

#ifndef WINZSH_SHIM_IMPL
#define uname wzsh_uname
#endif

#endif /* WINZSH_SYS_UTSNAME_H */
