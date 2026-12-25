/*
 * sys/stat.h - NTFS 64bit ファイルID (st_ino) / ナノ秒時刻 / シンボリックリンク対応 stat
 */
#ifndef WINZSH_SYS_STAT_H
#define WINZSH_SYS_STAT_H

#include_next <sys/stat.h>
#include "../winzsh_types.h"

#undef S_IFMT
#undef S_IFIFO
#undef S_IFCHR
#undef S_IFDIR
#undef S_IFBLK
#undef S_IFREG
#undef S_IFLNK
#undef S_IFSOCK

#define S_IFMT   0170000
#define S_IFIFO  0010000
#define S_IFCHR  0020000
#define S_IFDIR  0040000
#define S_IFBLK  0060000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000

#undef S_ISFIFO
#undef S_ISCHR
#undef S_ISDIR
#undef S_ISBLK
#undef S_ISREG
#undef S_ISLNK
#undef S_ISSOCK

#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

#ifndef S_ISUID
#define S_ISUID 04000
#endif
#ifndef S_ISGID
#define S_ISGID 02000
#endif
#ifndef S_ISVTX
#define S_ISVTX 01000
#endif

#undef S_IRUSR
#undef S_IWUSR
#undef S_IXUSR
#undef S_IRWXU
#undef S_IRGRP
#undef S_IWGRP
#undef S_IXGRP
#undef S_IRWXG
#undef S_IROTH
#undef S_IWOTH
#undef S_IXOTH
#undef S_IRWXO

#define S_IRUSR 00400
#define S_IWUSR 00200
#define S_IXUSR 00100
#define S_IRWXU 00700
#define S_IRGRP 00040
#define S_IWGRP 00020
#define S_IXGRP 00010
#define S_IRWXG 00070
#define S_IROTH 00004
#define S_IWOTH 00002
#define S_IXOTH 00001
#define S_IRWXO 00007

struct wzsh_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    unsigned int st_mode;
    nlink_t st_nlink;
    uid_t st_uid;
    gid_t st_gid;
    uint64_t st_rdev;
    int64_t st_size;
    blksize_t st_blksize;
    blkcnt_t st_blocks;
    struct timespec st_atim;
    struct timespec st_mtim;
    struct timespec st_ctim;
};

#undef st_atime
#undef st_mtime
#undef st_ctime
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec

int wzsh_stat_fn(const char *path, struct wzsh_stat *buf);
int wzsh_lstat_fn(const char *path, struct wzsh_stat *buf);
int wzsh_fstat_fn(int fd, struct wzsh_stat *buf);
/* 実行ビットを求めない stat / lstat。実行ビットの判定はファイルを開いて読むため、不要なら省くほうが速い */
int wzsh_stat_noexec(const char *path, struct wzsh_stat *buf);
int wzsh_lstat_noexec(const char *path, struct wzsh_stat *buf);
int wzsh_chmod(const char *path, mode_t mode);
int wzsh_fchmod(int fd, mode_t mode);
int wzsh_mkdir(const char *path, mode_t mode);
int wzsh_mkfifo(const char *path, mode_t mode);
int wzsh_mknod(const char *path, mode_t mode, dev_t dev);
mode_t wzsh_umask(mode_t mask);

#ifndef WINZSH_SHIM_IMPL
/* struct stat と stat() 関数の双方に対応するため wzsh_stat 名を共有 */
int wzsh_stat(const char *path, struct wzsh_stat *buf);
#undef stat
#define stat   wzsh_stat
#define lstat  wzsh_lstat_fn
#undef fstat
#define fstat  wzsh_fstat_fn
#define chmod  wzsh_chmod
#define fchmod wzsh_fchmod
#undef mkdir
#define mkdir(p, m) wzsh_mkdir((p), (m))
#define mkfifo wzsh_mkfifo
#define mknod  wzsh_mknod
#define umask  wzsh_umask
#endif

#endif /* WINZSH_SYS_STAT_H */
