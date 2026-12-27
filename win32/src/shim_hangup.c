/*
 * shim_hangup.c - 端末のクローズ・ログオフ・シャットダウンを、セッションの全 zsh へシグナルとして届ける
 *
 * 通常は、OS の通知を受けた zsh が自分と前面のグループの子へ届ける (shim_signal.c の handle_termination)。
 * ただし Windows 11 24H2 より前の conhost は、終わりかけのプログラムへ通知を送れないと、残りの zsh へ送るのを
 * やめて終了する。そのままでは、端末を失った zsh が裏に残り続ける。Linux のカーネルが端末の消失を必ず知らせるのに
 * 合わせ、Broker が conhost の終了を見張り、通知を受け損ねた zsh へ届ける。
 */
#include "winzsh_internal.h"
#include <winternl.h>

#define SIGBIT(sig) (1ULL << (sig))
#define PROCESS_CONSOLE_HOST_PROCESS ((PROCESSINFOCLASS)49)
#define CONSOLE_HOST_FLAGS 3        /* 値の下位 2 ビットは PID ではない */

/*
 * 終了を求める通知に対応するシグナル。シャットダウンは、init が全プロセスへ送る SIGTERM に当たる。
 * 対話シェルは SIGTERM を無視するため、systemd と同じく SIGHUP で終わらせる。
 */
int wzsh_hangup_signal(DWORD ctrl_type, const wzsh_proc_slot_t *target) {
    int term_ignored = target && (target->ignored_sigs & SIGBIT(SIGTERM));
    return ctrl_type == CTRL_SHUTDOWN_EVENT && !term_ignored ? SIGTERM : SIGHUP;
}

/* 条件に合う zsh にシグナルを保留し、起こす。無視しているものも、端末を失ったことに気付けるよう起こす */
static void post_to(DWORD ctrl_type, int (*matches)(const wzsh_proc_slot_t *slot, DWORD fg), DWORD fg) {
    static DWORD targets[WZSH_MAX_PROCS];
    int count = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!wzsh_slot_is_alive(s) || !matches(s, fg)) continue;
        int sig = wzsh_hangup_signal(ctrl_type, s);
        if (!(s->ignored_sigs & SIGBIT(sig))) s->pending_sigs |= SIGBIT(sig);
        s->hangup_delivered = sig == SIGHUP ? WZSH_HANGUP_HUP : WZSH_HANGUP_TERM;
        targets[count++] = s->pid;
    }
    wzsh_shm_unlock();
    for (int i = 0; i < count; i++) {
        wzsh_notify_pid_event(targets[i]);
        wzsh_interrupt_pipe_write(targets[i]);
    }
}

/* 前面のグループにいる、fork した zsh か。外部プログラムと、代表や入れ子の zsh は、自分で通知を受け取るため除く */
static int is_foreground_clone(const wzsh_proc_slot_t *s, DWORD fg) {
    return s->pgid == fg && !s->win32_exec_pid && !s->starter_pid;
}

/*
 * 前面のグループにいる、fork した zsh へも伝える。OS は、クローンした子には制御イベントを通知しないためである。
 * 通知は入れ子の内側から順に届き、内側が終わると前面のグループも替わる。そのため、最初の 1 回だけ行う。
 */
void wzsh_hangup_forward(DWORD ctrl_type, DWORD own_pgid) {
    if (InterlockedExchange(&g_shm->termination_forwarded, 1) != 0) return;
    g_shm->hangup_seq = g_shm->fifo_seq;
    post_to(ctrl_type, is_foreground_clone, g_shm->fg_pgid ? g_shm->fg_pgid : own_pgid);
}

/* --- Broker 側: 端末の消失の見張り --- */

/* 通知を受け取るはずの代表や入れ子の zsh のうち、受け損ねたものか。後始末の trap から後で起動したものは除く */
static int is_missed_shell(const wzsh_proc_slot_t *s, DWORD fg) {
    (void)fg;
    return s->starter_pid && !s->awaits_session && !s->hangup_delivered && s->birth_seq - g_shm->hangup_seq <= 0;
}

/* このプロセスがつながっている端末の本体 (conhost) を開く。端末が無ければ NULL を返す */
static HANDLE open_console_host(void) {
    ULONG_PTR host = 0;
    if (NtQueryInformationProcess(GetCurrentProcess(), PROCESS_CONSOLE_HOST_PROCESS, &host, sizeof(host), NULL) != 0) {
        return NULL;
    }
    DWORD pid = (DWORD)(host & ~(ULONG_PTR)CONSOLE_HOST_FLAGS);
    return pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
}

static DWORD WINAPI watch_console_host(LPVOID param) {
    HANDLE host = (HANDLE)param;
    WaitForSingleObject(host, INFINITE);
    CloseHandle(host);
    InterlockedExchange(&g_shm->console_closing, 1);
    wzsh_hangup_forward(CTRL_CLOSE_EVENT, g_shm->root_pid);
    post_to(CTRL_CLOSE_EVENT, is_missed_shell, 0);
    return 0;
}

/* Broker の開始時に呼ぶ。端末から離れた後に起動し直された Broker では、見張る相手がいない */
void wzsh_hangup_watch_console(void) {
    if (!g_shm || g_shm->console_owner_pid == 0 || g_shm->console_closing) return;
    HANDLE host = open_console_host();
    if (!host) return;
    HANDLE thread = CreateThread(NULL, 0, watch_console_host, host, 0, NULL);
    if (thread) CloseHandle(thread);
    else CloseHandle(host);
}
