/*
 * winzsh_tools.h - zsh/win/tools モジュールが使う互換層の機能
 */
#ifndef WINZSH_TOOLS_H
#define WINZSH_TOOLS_H

#include <stdint.h>

/* --- flock(2) 相当の助言ロック (shim_lock.c) --- */
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
int wzsh_flock(int fd, int operation);
/* fd のロックを、fd を閉じた後も、このプロセスが終わるまで保つ。exec した先のプログラムが動いている間も保たれる */
void wzsh_flock_keep(int fd);

/* --- プロセスの一覧 (shim_tools.c) --- */
#define WZSH_PS_CMDLINE 1       /* cmdline を取得する */
#define WZSH_PS_OWNER   2       /* mine を取得する */

typedef struct {
    int pid, ppid;              /* zsh から見える番号 ($! や kill の対象と一致する)。親が終わっていれば ppid は 0 か 1 */
    int mine;                   /* このシェルと同じ利用者のプロセスか */
    uint64_t started;           /* 開始時刻 (100ns 単位) */
    char *name;                 /* 実行ファイル名 (UTF-8) */
    char *cmdline;              /* 引用符を外し、空白で区切った引数の列 (UTF-8)。読めなければ NULL */
    char *args;                 /* cmdline のうち、プログラム名より後ろの部分 */
} wzsh_process_t;

int wzsh_list_processes(int what, wzsh_process_t **out);
void wzsh_free_processes(wzsh_process_t *list, int count);

/* 自分と同じプロセスグループに属する、自分以外の zsh プロセスとその外部プログラムへシグナルを送る。
 * child は、呼び出し元が既に送った子の PID (無ければ 0) で、重ねて送らない。child があれば、グループが違っても、
 * 別のセッションのコマンドを待っている自分の子孫の setsid を含める */
void wzsh_signal_group_others(int sig, int child);
/* 端末の Ctrl-C を配った回数を返す */
long wzsh_count_interrupts(void);
/* *seen を数えた後に、端末の Ctrl-C が自分のグループへ配られたか。1 回の Ctrl-C につき 1 度だけ真を返す */
int wzsh_interrupted_by_terminal(long *seen);

/*
 * 端末の Ctrl-C を、それが届かない相手へ取り次ぐ。別のグループで待つ setsid と、Ctrl-C を無視して動く外部プログラムが
 * 当たる。相手は、whole が真なら子 child を含む自分の子孫、偽なら child だけである。
 */
void wzsh_relay_terminal_interrupt(int child, int whole);

/* fork 元のプロセスがまだ動いているか */
int wzsh_parent_is_alive(void);
/* 以後に自分と子孫が起動する外部プログラムを、その子もまとめて止められるようにする。普通は、MSYS 製の子が対象から抜ける */
void wzsh_contain_programs(void);

/* pid と、その子孫のうち自分と同じプロセスグループに属するものへシグナルを送る */
void wzsh_signal_with_descendants(int pid, int sig);

/* --- 独立したセッションの開始 (shim_session.c) --- */
typedef struct {
    int pid;                    /* 新しいセッションの代表。kill() で合図を送れる */
    void *process;
} wzsh_session_t;

/*
 * 端末から切り離した新しいセッションで program を実行する。program が NULL なら、argv を渡した zsh を動かす。
 * owned が真なら、呼び出し元のプロセスが強制終了されたときに、新しいセッションの代表も終わらせる。
 * その場合は、先に wzsh_session_mark_waiting() を呼んでおくこと。
 */
int wzsh_session_start(const char *program, char *const argv[], int owned, wzsh_session_t *out);
void wzsh_session_release_fds(void);        /* 待つ間、パイプの相手を妨げないよう、自分の FD をすべて閉じる */
void wzsh_session_mark_waiting(void);       /* 自分を、待つプロセスとして記録する。シグナルの設定を変える前に呼ぶ */
int wzsh_session_signal(const wzsh_session_t *session, int sig);     /* kill() と同じ。起動の途中なら EAGAIN で失敗する */
int wzsh_session_poll(const wzsh_session_t *session, int *code);     /* 終わっていれば 1 を返し、終了コードを置く */
int wzsh_is_own_program_path(const char *path);

/* --- 端末 --- */
int wzsh_tty_is_console(int fd);
void wzsh_default_termios(struct termios *tio);

#endif /* WINZSH_TOOLS_H */
