/*
 * sys/param.h - システム定数シャドウヘッダ
 */
#ifndef WINZSH_SYS_PARAM_H
#define WINZSH_SYS_PARAM_H

#include_next <sys/param.h>

#ifndef MAXPATHLEN
#define MAXPATHLEN 4096
#endif
#ifndef NOFILE
#define NOFILE 1024
#endif

#endif /* WINZSH_SYS_PARAM_H */
