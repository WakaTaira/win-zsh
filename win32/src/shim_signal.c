/*
 * shim_signal.c - POSIX シグナル配送・マスク制御・NtSuspendProcess ジョブ停止・Ctrl-C/Ctrl-Z 捕捉
 */
#include "winzsh_internal.h"

static struct wzsh_sigaction s_actions[NSIG];
static sigset_t s_blocked_mask = 0;
static ULONGLONG s_alarm_deadline = 0;

int wzsh_sigemptyset(sigset_t *set) {
    if (!set) { errno = EINVAL; return -1; }
    *set = 0;
    return 0;
}

int wzsh_sigfillset(sigset_t *set) {
    if (!set) { errno = EINVAL; return -1; }
    *set = ~0ULL;
    return 0;
}

int wzsh_sigaddset(sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    *set |= (1ULL << signum);
    return 0;
}

int wzsh_sigdelset(sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    *set &= ~(1ULL << signum);
    return 0;
}

int wzsh_sigismember(const sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    return ((*set >> signum) & 1ULL) ? 1 : 0;
}

#define SIGBIT(sig) (1ULL << (sig))

/* 既定動作が「無視」であるシグナル */
#define DEFAULT_IGNORED_SIGS (SIGBIT(SIGCHLD) | SIGBIT(SIGURG) | SIGBIT(SIGWINCH) | SIGBIT(SIGCONT))

static int is_stop_signal(int sig) {
    return sig == SIGTSTP || sig == SIGSTOP || sig == SIGTTIN || sig == SIGTTOU;
}

static int slot_is_alive(const wzsh_proc_slot_t *s) {
    return s->in_use && s->state != WZSH_PROC_EXITED && s->state != WZSH_PROC_SIGNALED;
}

/* シグナルを自力で解釈できる zsh プロセスか (外部プログラムを待つだけの exec ラッパではないか) */
static int slot_is_shell(const wzsh_proc_slot_t *s) {
    return s->win32_exec_pid == 0 || s->exec_is_shell;
}

/*
 * 端末の Ctrl-C をフォアグラウンドのプロセスグループへ配る。
 * 外部プログラムには conhost が直接 CTRL_C_EVENT を届けるため、ここでは zsh プロセスと、
 * 別コンソールグループで起動された (Ctrl-C が届かない) 外部プログラムだけを扱う。
 */
static void forward_console_interrupt(void) {
    DWORD notify[WZSH_MAX_PROCS], breaks[WZSH_MAX_PROCS];
    int ncnt = 0, bcnt = 0;
    wzsh_shm_lock();
    DWORD fg = g_shm->fg_pgid ? g_shm->fg_pgid : g_my_pgid;
    for (int i = 0; i < WZSH_MAX_PROCS; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!slot_is_alive(s) || s->pgid != fg || (s->ignored_sigs & SIGBIT(SIGINT))) continue;
        if (slot_is_shell(s)) {
            s->pending_sigs |= SIGBIT(SIGINT);
            notify[ncnt++] = s->pid;
        } else if (s->exec_new_group) {
            breaks[bcnt++] = s->win32_exec_pid;
        }
    }
    wzsh_shm_unlock();
    for (int i = 0; i < ncnt; i++) wzsh_notify_pid_event(notify[i]);
    for (int i = 0; i < bcnt; i++) GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, breaks[i]);
}

/*
 * 自プロセスへシグナルを保留し、メインスレッドを起こす。ハンドラスレッドからも安全に呼べる。
 * kill() と違ってその場では配送しないため、待機中の呼び出し元は割り込みを EINTR として報告できる。
 */
void wzsh_post_signal_to_self(int sig) {
    wzsh_shm_lock();
    if (g_my_slot) g_my_slot->pending_sigs |= SIGBIT(sig);
    wzsh_shm_unlock();
    wzsh_notify_pid_event(g_my_pid);
}

/* exec 先の zsh に身元を譲り、終了を待っているだけのプロセスであるか */
static int is_superseded_wrapper(void) {
    return g_my_slot && g_my_slot->exec_is_shell && g_my_slot->win32_exec_pid != g_real_pid;
}

/* コンソール Ctrl-C / Ctrl-Break / ウィンドウクローズハンドラ (専用スレッドで呼ばれる) */
static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (!g_shm) return FALSE;
    /* セッションの代表 1 プロセスだけが配送を担い、重複配送を防ぐ */
    if (g_my_pid != g_shm->root_pid || is_superseded_wrapper()) return TRUE;
    switch (ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        wzsh_console_discard_input();
        forward_console_interrupt();
        return TRUE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
        /* ハンドラが戻ると即座に強制終了されるため、メインスレッドが履歴保存等を終えるまで待つ */
        wzsh_post_signal_to_self(SIGHUP);
        Sleep(4000);
        return TRUE;
    default:
        return FALSE;
    }
}

/* 自 PID に対応するシグナル待機イベントを作成する */
static void create_signal_event(void) {
    g_my_sig_event = wzsh_open_signal_event(g_my_pid, 1);
}

/* 自プロセスのシグナル状態を初期化する。exec 元で無視されていたシグナルは無視のまま引き継ぐ */
void wzsh_signal_init_process(void) {
    uint64_t ignored = 0;
    wzsh_shm_lock();
    if (g_my_slot) {
        ignored = g_my_slot->ignored_sigs;
        g_my_slot->caught_sigs = 0;
    }
    wzsh_shm_unlock();
    for (int i = 0; i < NSIG; i++) {
        s_actions[i].sa_handler = (ignored & SIGBIT(i)) ? SIG_IGN : SIG_DFL;
        s_actions[i].sa_mask = 0;
        s_actions[i].sa_flags = 0;
    }
    s_blocked_mask = 0;
    create_signal_event();
    /* 「Ctrl-C を無視する」設定は子プロセスへ継承される。親がその状態でも割り込みを受け取れるよう解除する */
    SetConsoleCtrlHandler(NULL, FALSE);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
}

/* fork 後の子プロセスで新 PID 用のシグナルイベントを再作成する */
void wzsh_signal_reset_after_fork(void) {
    /* 親のイベントは非継承であり、この子の中では無効値であるため CloseHandle は呼ばない */
    s_alarm_deadline = 0;
    create_signal_event();
}

/* 期限の来た alarm() を SIGALRM として保留する */
static void check_alarm_deadline(void) {
    if (s_alarm_deadline == 0 || GetTickCount64() < s_alarm_deadline) return;
    s_alarm_deadline = 0;
    wzsh_post_signal_to_self(SIGALRM);
}

/* 配送可能な保留シグナルを 1 つ取り出す。なければ 0 を返す（ロック保持前提） */
static int take_ready_signal(void) {
    uint64_t ready = g_my_slot->pending_sigs & ~s_blocked_mask;
    for (int sig = 1; ready && sig < NSIG; sig++) {
        if (ready & SIGBIT(sig)) {
            g_my_slot->pending_sigs &= ~SIGBIT(sig);
            return sig;
        }
    }
    return 0;
}

/*
 * 自分自身を停止状態にし、SIGCONT が届くまで待つ。
 * NtSuspendProcess を自分へ使うと、停止直前に届いた再開要求を取りこぼして永久に止まるため、
 * 共有メモリの状態を見て待機する。
 */
static void stop_self(int sig) {
    /* セッションの代表シェルを止めると、再開させる者がいなくなる */
    if (g_my_pid == g_shm->root_pid || !g_my_slot) return;
    wzsh_shm_lock();
    DWORD parent = g_my_slot->ppid;
    g_my_slot->state = WZSH_PROC_STOPPED;
    g_my_slot->stop_sig = sig;
    g_my_slot->stop_reported = 0;
    g_my_slot->suspended_pid = 0;
    wzsh_proc_slot_t *ps = wzsh_shm_find_proc(parent);
    if (ps) ps->pending_sigs |= SIGBIT(SIGCHLD);
    wzsh_shm_unlock();
    if (parent > 1) wzsh_notify_pid_event(parent);
    while (g_my_slot->state == WZSH_PROC_STOPPED) {
        WaitForSingleObject(g_my_sig_event, 50);
    }
}

/* 既定動作を適用する */
static void apply_default_action(int sig) {
    if (DEFAULT_IGNORED_SIGS & SIGBIT(sig)) return;
    if (is_stop_signal(sig)) {
        stop_self(sig);
        return;
    }
    wzsh_shm_lock();
    if (g_my_slot) g_my_slot->term_sig = sig;
    wzsh_shm_unlock();
    wzsh_exit(128 + sig);
}

/* 登録済みハンドラを、sigaction の指定どおりのマスクで実行する */
static void run_handler(int sig) {
    struct wzsh_sigaction act = s_actions[sig];
    sigset_t saved_mask = s_blocked_mask;
    s_blocked_mask |= act.sa_mask;
    if (!(act.sa_flags & SA_NODEFER)) s_blocked_mask |= SIGBIT(sig);
    if (act.sa_flags & SA_RESETHAND) s_actions[sig].sa_handler = SIG_DFL;
    act.sa_handler(sig);
    s_blocked_mask = saved_mask;
}

/*
 * 保留中のアンブロック済みシグナルを取り出して登録ハンドラを実行する。
 * 再入の可否は POSIX と同じくマスクだけで制御する。ハンドラ (trap) の中で外部コマンドを
 * 待つ場合にも SIGCHLD が配送されなければならないためである。
 */
int wzsh_check_signals(void) {
    if (!g_shm || !g_my_slot || GetCurrentThreadId() != g_main_tid) return 0;
    wzsh_reap_direct_children_nonblocking();
    check_alarm_deadline();

    wzsh_shm_lock();
    int sig = take_ready_signal();
    wzsh_shm_unlock();

    int dispatched = 0;
    while (sig != 0) {
        wzsh_sighandler_t fn = s_actions[sig].sa_handler;
        if (fn == SIG_DFL) {
            apply_default_action(sig);
        } else if (fn != SIG_IGN) {
            run_handler(sig);
            dispatched++;
        }
        wzsh_shm_lock();
        sig = take_ready_signal();
        wzsh_shm_unlock();
    }
    return dispatched;
}

/* 実行ループから頻繁に呼ばれる軽量版。配送すべきものがあるときだけ本処理へ進む */
void wzsh_poll_signals_hook(void) {
    if (!g_my_slot) return;
    if ((g_my_slot->pending_sigs & ~s_blocked_mask) || s_alarm_deadline) wzsh_check_signals();
}

int wzsh_sigaction(int signum, const struct wzsh_sigaction *act, struct wzsh_sigaction *oldact) {
    if (signum <= 0 || signum >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (oldact) *oldact = s_actions[signum];
    if (act && signum != SIGKILL && signum != SIGSTOP) {
        s_actions[signum] = *act;
        if (g_shm) {
            wzsh_shm_lock();
            wzsh_proc_slot_t *me = wzsh_shm_find_proc(g_my_pid);
            if (me) {
                if (act->sa_handler == SIG_IGN) {
                    me->ignored_sigs |= (1ULL << signum);
                    me->pending_sigs &= ~(1ULL << signum);
                } else {
                    me->ignored_sigs &= ~(1ULL << signum);
                }
                if (act->sa_handler == SIG_IGN || act->sa_handler == SIG_DFL) {
                    me->caught_sigs &= ~(1ULL << signum);
                } else {
                    me->caught_sigs |= (1ULL << signum);
                }
            }
            wzsh_shm_unlock();
        }
    }
    return 0;
}

wzsh_sighandler_t wzsh_signal(int signum, wzsh_sighandler_t handler) {
    struct wzsh_sigaction act, oact;
    act.sa_handler = handler;
    act.sa_mask = 0;
    act.sa_flags = 0;
    if (wzsh_sigaction(signum, &act, &oact) < 0) return SIG_ERR;
    return oact.sa_handler;
}

int wzsh_sigprocmask(int how, const sigset_t *set, sigset_t *oldset) {
    if (oldset) *oldset = s_blocked_mask;
    if (set) {
        sigset_t clean = *set & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
        if (how == SIG_BLOCK) {
            s_blocked_mask |= clean;
        } else if (how == SIG_UNBLOCK) {
            s_blocked_mask &= ~clean;
        } else if (how == SIG_SETMASK) {
            s_blocked_mask = clean;
        } else {
            errno = EINVAL;
            return -1;
        }
        /* シグナルブロック解除直後に保留シグナルがあれば即座にディスパッチ */
        wzsh_check_signals();
    }
    return 0;
}

int wzsh_sigpending(sigset_t *set) {
    if (!set) { errno = EINVAL; return -1; }
    *set = 0;
    if (g_shm) {
        wzsh_shm_lock();
        wzsh_proc_slot_t *me = wzsh_shm_find_proc(g_my_pid);
        if (me) *set = me->pending_sigs & s_blocked_mask;
        wzsh_shm_unlock();
    }
    return 0;
}

/*
 * フォアグラウンドジョブ実行中に CONIN$ (非 raw モード時のみ) から Ctrl-Z を検知し、
 * UNIX TTY 行規律の VSUSP 同様に SIGTSTP をプロセスグループへ送出する。
 */
int wzsh_peek_console_ctrl_z(void) {
    if (!g_shm || g_shm->console_owner_pid == 0 || g_ctty != WZSH_CTTY_CONSOLE) return 0;
    DWORD fg = g_shm->fg_pgid;
    if (fg == 0 || fg == g_my_pgid) return 0;

    HANDLE hConIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hConIn == INVALID_HANDLE_VALUE) return 0;

    DWORD mode = 0;
    if (!GetConsoleMode(hConIn, &mode) || !(mode & ENABLE_PROCESSED_INPUT)) {
        /* vim 等の raw モード TUI アプリ実行中は入力を一切覗かない */
        CloseHandle(hConIn);
        return 0;
    }

    INPUT_RECORD ir;
    DWORD peeked = 0;
    int triggered = 0;
    while (PeekConsoleInputW(hConIn, &ir, 1, &peeked) && peeked > 0) {
        if (ir.EventType == KEY_EVENT && ir.Event.KeyEvent.bKeyDown) {
            WORD vk = ir.Event.KeyEvent.wVirtualKeyCode;
            WCHAR ch = ir.Event.KeyEvent.uChar.UnicodeChar;
            DWORD ks = ir.Event.KeyEvent.dwControlKeyState;
            BOOL ctrl = (ks & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
            if (ch == 0x1A || (ctrl && vk == 'Z')) {
                ReadConsoleInputW(hConIn, &ir, 1, &peeked);
                triggered = 1;
                break;
            }
        }
        /* Ctrl-Z 以外の通常キー入力は子プロセスのため残す（モディファイア押下単体イベントのみ消費） */
        if (ir.EventType == KEY_EVENT &&
            (ir.Event.KeyEvent.wVirtualKeyCode == VK_CONTROL || !ir.Event.KeyEvent.bKeyDown)) {
            ReadConsoleInputW(hConIn, &ir, 1, &peeked);
            continue;
        }
        break;
    }
    CloseHandle(hConIn);

    if (triggered) {
        wzsh_killpg((pid_t)fg, SIGTSTP);
        return 1;
    }
    return 0;
}

/* sigsuspend() 実装: 指定マスクでシグナルまたは子プロセス状態変化まで待機 */
int wzsh_sigsuspend(const sigset_t *mask) {
    sigset_t old_mask = s_blocked_mask;
    if (mask) {
        s_blocked_mask = *mask & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    }

    for (;;) {
        wzsh_peek_console_ctrl_z();
        if (wzsh_check_signals() > 0) {
            break;
        }
        wzsh_release_orphaned_fifos();

        HANDLE waits[64];
        DWORD wcnt = 0;
        if (g_my_sig_event) waits[wcnt++] = g_my_sig_event;
        for (int i = 0; i < WZSH_MAX_DIRECT_CHILDREN && wcnt < 64; i++) {
            if (g_children[i].pid != 0 && g_children[i].hProcess) {
                waits[wcnt++] = g_children[i].hProcess;
            }
        }
        WaitForMultipleObjects(wcnt, waits, FALSE, 25);
    }

    s_blocked_mask = old_mask;
    errno = EINTR;
    return -1;
}

/* 単一プロセスの NT 一時停止 / 再開ヘルパー */
static void suspend_or_resume_win32_pid(DWORD target_pid, int do_suspend) {
    if (target_pid == 0) return;
    HANDLE hProc = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, target_pid);
    if (!hProc) return;
    if (do_suspend) {
        g_NtSuspendProcess(hProc);
    } else {
        g_NtResumeProcess(hProc);
    }
    CloseHandle(hProc);
}

static void terminate_win32_pid(DWORD target_pid, int sig) {
    HANDLE hProc = OpenProcess(PROCESS_TERMINATE, FALSE, target_pid);
    if (!hProc) return;
    TerminateProcess(hProc, 128 + (UINT)sig);
    CloseHandle(hProc);
}

/* 共有メモリ管理外のネイティブ Win32 プロセスに対する kill */
static int signal_native_process(DWORD target_pid, int sig) {
    DWORD access = PROCESS_QUERY_LIMITED_INFORMATION;
    if (sig != 0) access |= PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME;
    HANDLE hProc = OpenProcess(access, FALSE, target_pid);
    if (!hProc) {
        errno = (GetLastError() == ERROR_ACCESS_DENIED) ? EPERM : ESRCH;
        return -1;
    }
    DWORD ec = 0;
    int alive = GetExitCodeProcess(hProc, &ec) && ec == STILL_ACTIVE;
    if (alive && is_stop_signal(sig)) {
        g_NtSuspendProcess(hProc);
    } else if (alive && sig == SIGCONT) {
        g_NtResumeProcess(hProc);
    } else if (alive && sig != 0 && !(DEFAULT_IGNORED_SIGS & SIGBIT(sig))) {
        TerminateProcess(hProc, 128 + (UINT)sig);
    }
    CloseHandle(hProc);
    if (!alive) errno = ESRCH;
    return alive ? 0 : -1;
}

/* ロックを離してから実行する Win32 側の操作 */
typedef struct {
    int self_stop;          /* 自分自身を停止する */
    uint32_t job_op;        /* 外部プログラムの Job への操作 (0 = なし) */
    DWORD exec_pid;         /* 上記の対象実 PID */
    DWORD notify_parent;    /* SIGCHLD を知らせる親 */
    int notify_target;      /* 対象のシグナルイベントを起こす */
} signal_effect_t;

/* 親へ子の状態変化を知らせる（ロック保持前提） */
static void flag_parent(const wzsh_proc_slot_t *slot, signal_effect_t *fx) {
    wzsh_proc_slot_t *ps = wzsh_shm_find_proc(slot->ppid);
    if (!ps || slot->ppid <= 1) return;
    ps->pending_sigs |= SIGBIT(SIGCHLD);
    fx->notify_parent = slot->ppid;
}

/* 停止シグナルを適用する（ロック保持前提） */
static void stop_slot(wzsh_proc_slot_t *slot, int sig, signal_effect_t *fx) {
    if (slot->state == WZSH_PROC_STOPPED) return;
    if (slot->pid == g_my_pid) {
        fx->self_stop = 1;
        return;
    }
    if (slot->pid == g_shm->root_pid) return;
    slot->state = WZSH_PROC_STOPPED;
    slot->stop_sig = sig;
    slot->stop_reported = 0;
    if (slot_is_shell(slot)) {
        /* 対象が共有メモリのロックを握ったまま止まらないよう、必ずこちらがロックを保持した状態で止める */
        slot->suspended_pid = slot->exec_is_shell ? slot->win32_exec_pid : slot->pid;
        suspend_or_resume_win32_pid(slot->suspended_pid, 1);
    } else {
        slot->suspended_pid = 0;
        fx->job_op = WZSH_BROKER_REQ_SUSPEND;
    }
    flag_parent(slot, fx);
}

/* SIGCONT を適用する（ロック保持前提） */
static void continue_slot(wzsh_proc_slot_t *slot, signal_effect_t *fx) {
    if (slot->state == WZSH_PROC_STOPPED) {
        slot->state = WZSH_PROC_RUNNING;
        slot->cont_reported = 0;
        if (slot->suspended_pid) {
            suspend_or_resume_win32_pid(slot->suspended_pid, 0);
            slot->suspended_pid = 0;
        } else if (!slot_is_shell(slot)) {
            fx->job_op = WZSH_BROKER_REQ_RESUME;
        }
        flag_parent(slot, fx);
    }
    if (slot->caught_sigs & SIGBIT(SIGCONT)) slot->pending_sigs |= SIGBIT(SIGCONT);
    fx->notify_target = 1;
}

/* シグナルの作用を共有メモリへ反映し、残りの操作を fx へ書き出す（ロック保持前提） */
static void apply_signal_to_slot(wzsh_proc_slot_t *slot, int sig, signal_effect_t *fx) {
    int unblockable = sig == SIGKILL || sig == SIGSTOP || sig == SIGCONT;
    if (!unblockable && (slot->ignored_sigs & SIGBIT(sig))) return;
    fx->exec_pid = slot->win32_exec_pid;
    if (sig == SIGCONT) {
        continue_slot(slot, fx);
    } else if (is_stop_signal(sig) && !(slot->caught_sigs & SIGBIT(sig))) {
        stop_slot(slot, sig, fx);
    } else if (!slot_is_shell(slot)) {
        if (DEFAULT_IGNORED_SIGS & SIGBIT(sig)) return;
        slot->term_sig = sig;
        fx->job_op = WZSH_BROKER_REQ_KILL;
    } else if (sig == SIGKILL) {
        slot->term_sig = SIGKILL;
        if (slot->pid != g_my_pid) {
            terminate_win32_pid(slot->exec_is_shell ? slot->win32_exec_pid : slot->pid, sig);
        }
    } else {
        slot->pending_sigs |= SIGBIT(sig);
        fx->notify_target = 1;
    }
}

/* 外部プログラムの Job へ操作を適用する。Job が使えない場合は実プロセス単体へ適用する */
static void apply_job_effect(DWORD job_key, const signal_effect_t *fx, int sig) {
    if (wzsh_broker_call_job_op(fx->job_op, job_key, sig) == 0) return;
    if (fx->job_op == WZSH_BROKER_REQ_KILL) {
        terminate_win32_pid(fx->exec_pid, sig);
    } else {
        suspend_or_resume_win32_pid(fx->exec_pid, fx->job_op == WZSH_BROKER_REQ_SUSPEND);
    }
}

/* PID 1 つへシグナルを配送する */
static int deliver_signal(DWORD target_pid, int sig) {
    signal_effect_t fx = {0};
    int found = 0;
    if (g_shm) {
        wzsh_shm_lock();
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(target_pid);
        if (slot) {
            found = 1;
            if (sig != 0 && slot_is_alive(slot)) apply_signal_to_slot(slot, sig, &fx);
        }
        wzsh_shm_unlock();
    }
    if (!found && wzsh_is_reaped_child(target_pid)) {
        errno = ESRCH;
        return -1;
    }
    if (!found) return signal_native_process(target_pid, sig);

    if (fx.job_op) apply_job_effect(target_pid, &fx, sig);
    if (fx.notify_target) wzsh_notify_pid_event(target_pid);
    if (fx.notify_parent) wzsh_notify_pid_event(fx.notify_parent);
    if (target_pid == g_my_pid) {
        if (sig == SIGKILL) wzsh_exit(128 + SIGKILL);
        if (fx.self_stop) stop_self(sig);
        /* 自分宛てのシグナルは kill() から戻る前に配送する (POSIX の規定) */
        wzsh_check_signals();
    }
    return 0;
}

int wzsh_kill(pid_t pid, int sig) {
    if (sig < 0 || sig >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (pid > 0) {
        return deliver_signal((DWORD)pid, sig);
    }
    if (pid == 0) {
        return wzsh_killpg(wzsh_getpgrp(), sig);
    }
    if (pid == -1) {
        errno = EPERM;
        return -1;
    }
    return wzsh_killpg(-pid, sig);
}

int wzsh_killpg(pid_t pgrp, int sig) {
    if (pgrp <= 0 || sig < 0 || sig >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (!g_shm) {
        errno = ESRCH;
        return -1;
    }

    DWORD targets[WZSH_MAX_PROCS];
    int count = 0;
    wzsh_shm_lock();
    for (int i = 0; i < WZSH_MAX_PROCS; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (s->in_use && s->pgid == (DWORD)pgrp &&
            s->state != WZSH_PROC_EXITED && s->state != WZSH_PROC_SIGNALED) {
            targets[count++] = s->pid;
        }
    }
    wzsh_shm_unlock();

    if (count == 0) {
        errno = ESRCH;
        return -1;
    }

    int self_hit = 0;
    for (int i = 0; i < count; i++) {
        if (targets[i] == g_my_pid) {
            self_hit = 1;
        } else {
            deliver_signal(targets[i], sig);
        }
    }
    if (self_hit) {
        deliver_signal(g_my_pid, sig);
    }
    return 0;
}

int wzsh_raise(int sig) {
    return wzsh_kill((pid_t)g_my_pid, sig);
}

/*
 * alarm() 実装。スレッドプールのタイマーはクローンされた子の中で動作しないため、
 * 期限だけを記録し、各待機点が周期的に行うシグナル検査の中で判定する。
 */
unsigned int wzsh_alarm(unsigned int seconds) {
    ULONGLONG now = GetTickCount64();
    unsigned int remaining = 0;
    if (s_alarm_deadline > now) remaining = (unsigned int)((s_alarm_deadline - now + 999) / 1000);
    s_alarm_deadline = seconds ? now + (ULONGLONG)seconds * 1000ULL : 0;
    return remaining;
}
