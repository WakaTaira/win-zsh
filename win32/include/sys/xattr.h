/*
 * sys/xattr.h - 拡張属性。NTFS の代替データストリームで表す (実装は shim_xattr.c)
 */
#ifndef WINZSH_SYS_XATTR_H
#define WINZSH_SYS_XATTR_H

#include "winzsh_types.h"

ssize_t wzsh_getxattr(const char *path, const char *name, void *value, size_t size);
ssize_t wzsh_lgetxattr(const char *path, const char *name, void *value, size_t size);
ssize_t wzsh_listxattr(const char *path, char *list, size_t size);
ssize_t wzsh_llistxattr(const char *path, char *list, size_t size);
int wzsh_setxattr(const char *path, const char *name, const void *value, size_t size, int flags);
int wzsh_lsetxattr(const char *path, const char *name, const void *value, size_t size, int flags);
int wzsh_removexattr(const char *path, const char *name);
int wzsh_lremovexattr(const char *path, const char *name);

#ifndef WINZSH_SHIM_IMPL
#define getxattr     wzsh_getxattr
#define lgetxattr    wzsh_lgetxattr
#define listxattr    wzsh_listxattr
#define llistxattr   wzsh_llistxattr
#define setxattr     wzsh_setxattr
#define lsetxattr    wzsh_lsetxattr
#define removexattr  wzsh_removexattr
#define lremovexattr wzsh_lremovexattr
#endif

#endif /* WINZSH_SYS_XATTR_H */
