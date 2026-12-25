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

/* --- プロセスの一覧 (shim_tools.c) --- */
#define WZSH_PS_CMDLINE 1       /* cmdline を取得する */
#define WZSH_PS_OWNER   2       /* mine を取得する */

typedef struct {
    int pid, ppid;              /* zsh から見える番号 ($! や kill の対象と一致する) */
    int mine;                   /* このシェルと同じ利用者のプロセスか */
    uint64_t started;           /* 開始時刻 (100ns 単位) */
    char *name;                 /* 実行ファイル名 (UTF-8) */
    char *cmdline;              /* 引用符を外し、空白で区切った引数の列 (UTF-8)。読めなければ NULL */
    char *args;                 /* cmdline のうち、プログラム名より後ろの部分 */
} wzsh_process_t;

int wzsh_list_processes(int what, wzsh_process_t **out);
void wzsh_free_processes(wzsh_process_t *list, int count);

/* 自分と同じプロセスグループに属する、自分以外の zsh プロセスとその外部プログラムへシグナルを送る */
void wzsh_signal_group_others(int sig);

/* pid と、その子孫のうち自分と同じプロセスグループに属するものへシグナルを送る */
void wzsh_signal_with_descendants(int pid, int sig);

/* --- 端末 --- */
int wzsh_tty_is_console(int fd);
void wzsh_default_termios(struct termios *tio);

#endif /* WINZSH_TOOLS_H */
