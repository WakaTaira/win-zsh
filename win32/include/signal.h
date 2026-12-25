/*
 * signal.h - POSIX シグナル定義および sigaction / sigprocmask シャドウヘッダ
 */
#ifndef WINZSH_SIGNAL_H
#define WINZSH_SIGNAL_H

#include_next <signal.h>
#include "winzsh_types.h"

/* MSVCRT 既定値 (SIGINT=2, SIGILL=4, SIGFPE=8, SIGSEGV=11, SIGTERM=15, SIGABRT=22) と衝突しない限り Linux に合わせた番号割当 (SIGTTIN と SIGTTOU だけ異なる) */
#ifndef SIGHUP
#define SIGHUP    1
#endif
#ifndef SIGQUIT
#define SIGQUIT   3
#endif
#ifndef SIGTRAP
#define SIGTRAP   5
#endif
#ifndef SIGBUS
#define SIGBUS    7
#endif
#ifndef SIGKILL
#define SIGKILL   9
#endif
#ifndef SIGUSR1
#define SIGUSR1   10
#endif
#ifndef SIGUSR2
#define SIGUSR2   12
#endif
#ifndef SIGPIPE
#define SIGPIPE   13
#endif
#ifndef SIGALRM
#define SIGALRM   14
#endif
#ifndef SIGCHLD
#define SIGCHLD   17
#endif
#ifndef SIGCONT
#define SIGCONT   18
#endif
#ifndef SIGSTOP
#define SIGSTOP   19
#endif
#ifndef SIGTSTP
#define SIGTSTP   20
#endif
#ifndef SIGTTIN
#define SIGTTIN   30
#endif
#ifndef SIGTTOU
#define SIGTTOU   31
#endif
#ifndef SIGURG
#define SIGURG    23
#endif
#ifndef SIGXCPU
#define SIGXCPU   24
#endif
#ifndef SIGXFSZ
#define SIGXFSZ   25
#endif
#ifndef SIGVTALRM
#define SIGVTALRM 26
#endif
#ifndef SIGPROF
#define SIGPROF   27
#endif
#ifndef SIGWINCH
#define SIGWINCH  28
#endif
#ifndef SIGIO
#define SIGIO     29
#endif
#ifndef SIGPOLL
#define SIGPOLL   SIGIO
#endif

#undef NSIG
#define NSIG 32

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

#define SA_NOCLDSTOP 0x0001
#define SA_NOCLDWAIT 0x0002
#define SA_SIGINFO   0x0004
#define SA_ONSTACK   0x0008
#define SA_RESTART   0x0010
#define SA_NODEFER   0x0020
#define SA_RESETHAND 0x0040
#define SA_INTERRUPT 0x0080

typedef void (*wzsh_sighandler_t)(int);

struct wzsh_sigaction {
    wzsh_sighandler_t sa_handler;
    sigset_t sa_mask;
    int sa_flags;
};

int wzsh_sigemptyset(sigset_t *set);
int wzsh_sigfillset(sigset_t *set);
int wzsh_sigaddset(sigset_t *set, int signum);
int wzsh_sigdelset(sigset_t *set, int signum);
int wzsh_sigismember(const sigset_t *set, int signum);

int wzsh_sigaction(int signum, const struct wzsh_sigaction *act, struct wzsh_sigaction *oldact);
int wzsh_sigprocmask(int how, const sigset_t *set, sigset_t *oldset);
int wzsh_sigsuspend(const sigset_t *mask);
int wzsh_sigpending(sigset_t *set);
wzsh_sighandler_t wzsh_signal(int signum, wzsh_sighandler_t handler);

int wzsh_kill(pid_t pid, int sig);
int wzsh_killpg(pid_t pgrp, int sig);
int wzsh_raise(int sig);

#ifndef WINZSH_SHIM_IMPL
#define sigemptyset wzsh_sigemptyset
#define sigfillset  wzsh_sigfillset
#define sigaddset   wzsh_sigaddset
#define sigdelset   wzsh_sigdelset
#define sigismember wzsh_sigismember
#define sigaction   wzsh_sigaction
#define sigprocmask wzsh_sigprocmask
#define sigsuspend  wzsh_sigsuspend
#define sigpending  wzsh_sigpending
#define signal      wzsh_signal
#define kill        wzsh_kill
#define killpg      wzsh_killpg
#define raise       wzsh_raise
#endif

#endif /* WINZSH_SIGNAL_H */
