/*
 * sys/wait.h - POSIX プロセス待機・終了ステータスマクロ
 */
#ifndef WINZSH_SYS_WAIT_H
#define WINZSH_SYS_WAIT_H

#include "../winzsh_types.h"
#include "resource.h"

#define WNOHANG    1
#define WUNTRACED  2
#define WCONTINUED 8

/*
 * ステータスエンコーディング (POSIX 準拠):
 * - 通常終了: (exit_code & 0xff) << 8
 * - シグナル終了: (sig & 0x7f)
 * - 一時停止: ((stop_sig & 0xff) << 8) | 0x7f
 * - 再開 (WIFCONTINUED): 0xffff
 */
#define WIFEXITED(s)    (((s) & 0x7f) == 0)
#define WEXITSTATUS(s)  (((s) >> 8) & 0xff)
#define WIFSIGNALED(s)  (((s) & 0x7f) != 0 && ((s) & 0x7f) != 0x7f && (s) != 0xffff)
#define WTERMSIG(s)     ((s) & 0x7f)
#define WCOREDUMP(s)    (((s) & 0x80) != 0)
#define WIFSTOPPED(s)   (((s) & 0xff) == 0x7f)
#define WSTOPSIG(s)     (((s) >> 8) & 0xff)
#define WIFCONTINUED(s) ((s) == 0xffff)

pid_t wzsh_wait(int *status);
pid_t wzsh_waitpid(pid_t pid, int *status, int options);
pid_t wzsh_wait3(int *status, int options, struct rusage *rusage);

#ifndef WINZSH_SHIM_IMPL
#define wait    wzsh_wait
#define waitpid wzsh_waitpid
#define wait3   wzsh_wait3
#endif

#endif /* WINZSH_SYS_WAIT_H */
