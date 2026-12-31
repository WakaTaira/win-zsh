/*
 * unistd.h - POSIX システムコール互換シャドウヘッダ
 */
#ifndef WINZSH_UNISTD_H
#define WINZSH_UNISTD_H

#include_next <unistd.h>
#include "winzsh_types.h"

#ifndef STDIN_FILENO
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

#ifndef _SC_OPEN_MAX
#define _SC_OPEN_MAX 4
#define _SC_CLK_TCK  2
#define _SC_PAGESIZE 30
#define _SC_NGROUPS_MAX 3
#endif

#ifndef _PC_PATH_MAX
#define _PC_PATH_MAX 4
#define _PC_NAME_MAX 3
#endif

pid_t wzsh_fork(void);
int wzsh_execve(const char *pathname, char *const argv[], char *const envp[]);
void wzsh_exit(int status) __attribute__((noreturn));

int wzsh_pipe(int pipefd[2]);
int wzsh_dup(int oldfd);
int wzsh_dup2(int oldfd, int newfd);
int wzsh_close(int fd);
ssize_t wzsh_read(int fd, void *buf, size_t count);
ssize_t wzsh_write(int fd, const void *buf, size_t count);
off_t wzsh_lseek(int fd, off_t offset, int whence);
int wzsh_ftruncate(int fd, off_t length);
int wzsh_isatty(int fd);
char *wzsh_ttyname(int fd);

int wzsh_access(const char *pathname, int mode);
int wzsh_chdir(const char *path);
int wzsh_fchdir(int fd);
char *wzsh_getcwd(char *buf, size_t size);
int wzsh_unlink(const char *pathname);
int wzsh_rmdir(const char *pathname);
int wzsh_link(const char *oldpath, const char *newpath);
int wzsh_symlink(const char *target, const char *linkpath);
ssize_t wzsh_readlink(const char *pathname, char *buf, size_t bufsiz);
int wzsh_chown(const char *pathname, uid_t owner, gid_t group);
int wzsh_fchown(int fd, uid_t owner, gid_t group);
int wzsh_lchown(const char *pathname, uid_t owner, gid_t group);

pid_t wzsh_getpid(void);
pid_t wzsh_getppid(void);
pid_t wzsh_getpgrp(void);
int wzsh_setpgid(pid_t pid, pid_t pgid);
int wzsh_setpgrp(void);
pid_t wzsh_setsid(void);
pid_t wzsh_tcgetpgrp(int fd);
int wzsh_tcsetpgrp(int fd, pid_t pgrp);

uid_t wzsh_getuid(void);
uid_t wzsh_geteuid(void);
gid_t wzsh_getgid(void);
gid_t wzsh_getegid(void);
int wzsh_setuid(uid_t uid);
int wzsh_seteuid(uid_t euid);
int wzsh_setreuid(uid_t ruid, uid_t euid);
int wzsh_setresuid(uid_t ruid, uid_t euid, uid_t suid);
int wzsh_setgid(gid_t gid);
int wzsh_setegid(gid_t egid);
int wzsh_setregid(gid_t rgid, gid_t egid);
int wzsh_setresgid(gid_t rgid, gid_t egid, gid_t sgid);

char *wzsh_getlogin(void);
int wzsh_gethostname(char *name, size_t len);
unsigned int wzsh_sleep(unsigned int seconds);
unsigned int wzsh_alarm(unsigned int seconds);
long wzsh_pathconf(const char *path, int name);
long wzsh_sysconf(int name);
int wzsh_nice(int inc);
void wzsh_sync(void);

/*
 * 組み込みの read が 1 行の中で先に読んだ分。区切りの後ろは読まないため、行を読み終えたときには必ず空になる。
 * read の呼び出しごとに用意する。静的な領域に置くと、trap などの中の別の read と混ざる。
 */
struct wzsh_readahead {
    int delim;                      /* 区切りのバイト。-1 なら先読みしない */
    size_t pos, len;
    char data[4096];
};
void wzsh_readahead_init(struct wzsh_readahead *ahead, int delim);
int wzsh_read_byte(int fd, char *c, struct wzsh_readahead *ahead);

#ifndef WINZSH_SHIM_IMPL
#define fork      wzsh_fork
#define vfork     wzsh_fork
#define execve    wzsh_execve
#undef _exit
#define _exit     wzsh_exit
#define pipe      wzsh_pipe
#define dup       wzsh_dup
#define dup2      wzsh_dup2
#define close     wzsh_close
#define read      wzsh_read
#define write     wzsh_write
#undef lseek
#define lseek     wzsh_lseek
#undef ftruncate
#define ftruncate wzsh_ftruncate
#define isatty    wzsh_isatty
#define ttyname   wzsh_ttyname
#define access    wzsh_access
#define chdir     wzsh_chdir
#define fchdir    wzsh_fchdir
#define getcwd    wzsh_getcwd
#define unlink    wzsh_unlink
#define rmdir     wzsh_rmdir
#define link      wzsh_link
#define symlink   wzsh_symlink
#define readlink  wzsh_readlink
#define chown     wzsh_chown
#define fchown    wzsh_fchown
#define lchown    wzsh_lchown
#define getpid    wzsh_getpid
#define getppid   wzsh_getppid
#define getpgrp   wzsh_getpgrp
#define setpgid   wzsh_setpgid
#define setsid    wzsh_setsid
#define tcgetpgrp wzsh_tcgetpgrp
#define tcsetpgrp wzsh_tcsetpgrp
#define getuid    wzsh_getuid
#define geteuid   wzsh_geteuid
#define getgid    wzsh_getgid
#define getegid   wzsh_getegid
#define setuid    wzsh_setuid
#define seteuid   wzsh_seteuid
#define setreuid  wzsh_setreuid
#define setresuid wzsh_setresuid
#define setgid    wzsh_setgid
#define setegid   wzsh_setegid
#define setregid  wzsh_setregid
#define setresgid wzsh_setresgid
#define getlogin  wzsh_getlogin
#define gethostname wzsh_gethostname
#define sleep     wzsh_sleep
#define alarm     wzsh_alarm
#define pathconf  wzsh_pathconf
#define sysconf   wzsh_sysconf
#define nice      wzsh_nice
#define sync      wzsh_sync
#endif

#endif /* WINZSH_UNISTD_H */
