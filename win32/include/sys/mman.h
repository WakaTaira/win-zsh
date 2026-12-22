/*
 * sys/mman.h - POSIX メモリマップファイル互換定義
 */
#ifndef WINZSH_SYS_MMAN_H
#define WINZSH_SYS_MMAN_H

#include "../winzsh_types.h"

#define PROT_NONE   0x0
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS

#define MAP_FAILED    ((void *)-1)

#define MS_ASYNC      1
#define MS_SYNC       2
#define MS_INVALIDATE 4

void *wzsh_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int wzsh_munmap(void *addr, size_t length);
int wzsh_msync(void *addr, size_t length, int flags);

#ifndef WINZSH_SHIM_IMPL
#define mmap   wzsh_mmap
#define munmap wzsh_munmap
#define msync  wzsh_msync
#endif

#endif /* WINZSH_SYS_MMAN_H */
