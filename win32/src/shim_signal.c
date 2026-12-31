/*
 * shim_signal.c - POSIX シグナル配送・マスク制御・NtSuspendProcess ジョブ停止・Ctrl-C/Ctrl-Z 捕捉
 */
#include "winzsh_internal.h"
#include "winzsh_tools.h"

static struct wzsh_sigaction s_actions[NSIG];
static sigset_t s_blocked_mask = 0;
static ULONGLONG s_alarm_deadline = 0;
/* この時刻まで SIGCHLD の配送を控える。0 なら控えない (check_one_signal を参照) */
static ULONGLONG s_hold_sigchld_until = 0;
#define SIGCHLD_HOLD_MS 100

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

int wzsh_slot_is_alive(const wzsh_proc_slot_t *s) {
    return s->in_use && s->state != WZSH_PROC_EXITED && s->state != WZSH_PROC_SIGNALED;
}

/* シグナルを自力で解釈できる zsh プロセスか (外部プログラムを待つだけの exec ラッパではないか) */
int wzsh_slot_is_shell(const wzsh_proc_slot_t *s) {
    return s->win32_exec_pid == 0 || s->exec_is_shell;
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

/*
 * コンソールの制御ハンドラが動いている間、OS は内部のロックを握っている。その間に fork すると、子では解放されない
 * ロックが写し取られ、子の FreeConsole() が戻らなくなる。そのため fork の側から、動いているかを調べられるようにする。
 */
static volatile LONG s_ctrl_handlers;       /* 動いているハンドラの数 */
static volatile LONG s_ctrl_events;         /* ハンドラが動き始めた回数 */
static volatile LONG s_terminating;         /* 終了を求める通知が届いた。ハンドラは終了まで戻らない */

/* 端末のクローズなどの通知を処理している最中か。この間はコンソールのハンドラの設定を変えられない */
int wzsh_console_is_terminating(void) {
    return s_terminating != 0;
}

/* fork の前に呼ぶ。Ctrl-C の配送はすぐに終わるため、待ってから fork する。戻り値は wzsh_console_was_interrupted() へ渡す */
LONG wzsh_console_wait_ctrl_handler(void) {
    LONG events = s_ctrl_events;
    for (int i = 0; i < 1000 && s_ctrl_handlers && !s_terminating; i++) {
        Sleep(1);
        events = s_ctrl_events;
    }
    return events;
}

/*
 * fork した直後の親で呼ぶ。待ち終えてから今までにハンドラが動いたなら 1 を返す。その子はロックを写し取っている
 * おそれがあるため、捨ててやり直す。終了を求める通知の処理中は、やり直しても変わらないため 0 を返す。
 */
int wzsh_console_was_interrupted(LONG since) {
    return !s_terminating && (s_ctrl_handlers != 0 || s_ctrl_events != since);
}

/* fork した子で呼ぶ。ハンドラの実行中に写し取られ、コンソールを操作できない場合に 1 を返す */
int wzsh_console_forget_ctrl_handler(void) {
    int unusable = s_ctrl_handlers != 0;
    s_ctrl_handlers = 0;
    return unusable;
}

/*
 * 自分への通知を記録し、シグナルを保留する。先に終わる対話シェルが、同じ HUP を送り終えていれば保留しない
 * (is_repeated_hangup)。通知を受けた端末は入力の終わりとして読めるため (is_console_lost)、trap より先にシェルが
 * 終わらないよう、記録と保留を同時に行う。
 */
static void take_hangup(int sig) {
    if (!g_my_slot) return;
    wzsh_shm_lock();
    if (sig != SIGHUP || g_my_slot->hangup_delivered < WZSH_HANGUP_HUP) {
        g_my_slot->hangup_delivered = sig == SIGHUP ? WZSH_HANGUP_HUP : WZSH_HANGUP_TERM;
        /* 待っている setsid が受け取ると、端末から切り離したはずのコマンドへ取り次いでしまう */
        if (!g_my_slot->awaits_session) g_my_slot->pending_sigs |= SIGBIT(sig);
    }
    wzsh_shm_unlock();
}

/*
 * 端末のクローズ・ログオフ・シャットダウンを処理する。ハンドラが戻ると即座に強制終了されるため、
 * メインスレッドが trap や履歴の保存を終えるまで待つ。OS が待つのは 5 秒までである。
 * どのプロセスも個別に強制終了されるため、代表に限らず、通知を受けた全員が自分へ送る。
 */
static BOOL handle_termination(DWORD ctrl_type) {
    if (ctrl_type == CTRL_CLOSE_EVENT) InterlockedExchange(&g_shm->console_closing, 1);
    InterlockedExchange(&s_terminating, 1);
    if (!is_superseded_wrapper()) {
        /* 自分が HUP で終わると、伝える者がいなくなり、前面のグループも替わる。先に子へ伝える */
        wzsh_hangup_forward(ctrl_type, g_my_pgid);
        take_hangup(wzsh_hangup_signal(ctrl_type, g_my_slot));
        if (g_my_slot && g_my_slot->awaits_session) return TRUE;
        wzsh_notify_pid_event(g_my_pid);
        wzsh_interrupt_pipe_write(g_my_pid);
    }
    Sleep(4000);
    return TRUE;
}

/*
 * Ctrl-C で終わった子と、端末が閉じられて終わった子は、終了コードでは区別できない。
 * 同じ通知が自分のセッションの代表へ届くのを少しだけ待ち、どちらであったかを確定させる。
 */
void wzsh_console_settle_exit_reason(DWORD exit_code) {
    enum { RECENT_MS = 1000, WAIT_MS = 50 };
    if (exit_code != EXIT_BY_CONSOLE_EVENT || !g_shm) return;
    ULONGLONG start = GetTickCount64();
    while (!g_shm->console_closing && GetTickCount64() - (ULONGLONG)g_shm->last_interrupt > RECENT_MS &&
           GetTickCount64() - start < WAIT_MS) {
        Sleep(1);
    }
}

/* コンソールの制御イベントを処理する */
static BOOL handle_console_event(DWORD ctrl_type, uint64_t received_at) {
    if (!g_shm) return FALSE;
    if (ctrl_type != CTRL_C_EVENT && ctrl_type != CTRL_BREAK_EVENT) return handle_termination(ctrl_type);
    InterlockedExchange64(&g_shm->last_interrupt, (LONG64)GetTickCount64());
    /* 割り込みは、セッションの代表 1 プロセスだけが配送を担い、重複配送を防ぐ */
    if (g_my_pid != g_shm->root_pid || is_superseded_wrapper()) return TRUE;
    wzsh_forward_console_interrupt(received_at);
    return TRUE;
}

/* コンソール Ctrl-C / Ctrl-Break / ウィンドウクローズハンドラ (専用スレッドで呼ばれる) */
static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    InterlockedIncrement(&s_ctrl_handlers);
    InterlockedIncrement(&s_ctrl_events);
    /* 外部プログラムの終了時刻と比べるため、他の処理より先に読む */
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    BOOL handled = handle_console_event(ctrl_type, (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime);
    InterlockedDecrement(&s_ctrl_handlers);
    return handled;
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
    s_hold_sigchld_until = 0;
    create_signal_event();
    wzsh_interrupt_init_forked_child();
}

/* 期限の来た alarm() を SIGALRM として保留する */
static void check_alarm_deadline(void) {
    if (s_alarm_deadline == 0 || GetTickCount64() < s_alarm_deadline) return;
    s_alarm_deadline = 0;
    wzsh_post_signal_to_self(SIGALRM);
}

/* 待機時間 limit を、alarm() の期限を越えない長さへ縮める */
DWORD wzsh_alarm_limit_wait(DWORD limit) {
    if (s_alarm_deadline == 0) return limit;
    ULONGLONG now = GetTickCount64();
    ULONGLONG left = s_alarm_deadline > now ? s_alarm_deadline - now : 0;
    return left < limit ? (DWORD)left : limit;
}

/* 今すぐ配送できる保留シグナルの集合 */
static uint64_t ready_signals(void) {
    uint64_t ready = g_my_slot->pending_sigs & ~s_blocked_mask;
    if (s_hold_sigchld_until && GetTickCount64() < s_hold_sigchld_until) ready &= ~SIGBIT(SIGCHLD);
    return ready;
}

int wzsh_has_ready_signal(void) {
    return g_my_slot && ready_signals() != 0;
}

/* 配送可能な保留シグナルを 1 つ取り出す。なければ 0 を返す（ロック保持前提） */
static int take_ready_signal(void) {
    uint64_t ready = ready_signals();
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
    if (g_my_slot && (sig != SIGINT || wzsh_interrupt_reports_signal())) g_my_slot->term_sig = sig;
    wzsh_shm_unlock();
    /* POSIX と同じく、stdio に残った出力は書かずに終わる。書くと、読まれないパイプで待ち続ける */
    wzsh_exit_unflushed(128 + sig);
}

static unsigned s_handler_runs;             /* 登録済みハンドラを実行した回数 */

/* 登録済みハンドラを、sigaction の指定どおりのマスクで実行する */
static void run_handler(int sig) {
    struct wzsh_sigaction act = s_actions[sig];
    sigset_t saved_mask = s_blocked_mask;
    s_blocked_mask |= act.sa_mask;
    if (!(act.sa_flags & SA_NODEFER)) s_blocked_mask |= SIGBIT(sig);
    if (act.sa_flags & SA_RESETHAND) s_actions[sig].sa_handler = SIG_DFL;
    if (sig == SIGINT) wzsh_interrupt_note_handler_run();
    s_handler_runs++;
    act.sa_handler(sig);
    s_blocked_mask = saved_mask;
}

/* 取り出したシグナルを配送する。登録ハンドラを実行したら 1 を返す */
static int dispatch_signal(int sig) {
    wzsh_sighandler_t fn = s_actions[sig].sa_handler;
    WZSH_TRACE("signal", "sig=%s action=%s", wzsh_trace_signal_name(sig),
               fn == SIG_DFL ? "default" : fn == SIG_IGN ? "ignore" : "handler");
    if (fn == SIG_DFL) {
        apply_default_action(sig);
        return 0;
    }
    if (fn == SIG_IGN) return 0;
    run_handler(sig);
    return 1;
}

/* シグナルの検査のたびに、待機中でも進めるべき処理を行う */
static void run_background_duties(void) {
    wzsh_reap_direct_children_nonblocking();
    check_alarm_deadline();
    if (g_shm->broker_wanted) wzsh_broker_answer_request();
}

/*
 * 保留中のアンブロック済みシグナルを取り出して登録ハンドラを実行する。
 * 再入の可否は POSIX と同じくマスクだけで制御する。ハンドラ (trap) の中で外部コマンドを
 * 待つ場合にも SIGCHLD が配送されなければならないためである。
 */
int wzsh_check_signals(void) {
    if (!g_shm || !g_my_slot || GetCurrentThreadId() != g_main_tid) return 0;
    run_background_duties();

    int dispatched = 0;
    for (;;) {
        wzsh_shm_lock();
        int sig = take_ready_signal();
        wzsh_shm_unlock();
        if (sig == 0) return dispatched;
        dispatched += dispatch_signal(sig);
    }
}

/*
 * sigsuspend() 用: ハンドラを 1 つ実行したところで戻る。残りは保留のまま次の待機へ回す。
 * zsh は待機から戻った後に「最後に届いたシグナル」を見て wait を中断するか決める。
 * trap の対象と、送信元の子の終了による SIGCHLD を続けて配送すると、後者が記録を上書きして中断されなくなる。
 * 同じ理由でハンドラの実行中も SIGCHLD の配送を控える。zsh は trap の処理中に SIGCHLD のブロックを
 * 自分で解除するため、マスクでは防げない。控えるのは、送信元が kill の直後に終わる分を避けられる
 * 短い時間だけとする。trap の中で kill -0 や $jobstates を見て子の終了を待つループは
 * sigsuspend() を通らないため、控え続けると終わらなくなる。
 */
static int check_one_signal(void) {
    if (!g_shm || !g_my_slot || GetCurrentThreadId() != g_main_tid) return 0;
    run_background_duties();

    int dispatched = 0;
    while (dispatched == 0) {
        wzsh_shm_lock();
        int sig = take_ready_signal();
        wzsh_shm_unlock();
        if (sig == 0) break;
        s_hold_sigchld_until = sig == SIGCHLD ? 0 : GetTickCount64() + SIGCHLD_HOLD_MS;
        dispatched = dispatch_signal(sig);
        s_hold_sigchld_until = 0;
    }
    return dispatched;
}

/* 実行ループから頻繁に呼ばれる軽量版。配送すべきものがあるときだけ本処理へ進む */
void wzsh_poll_signals_hook(void) {
    if (!g_my_slot) return;
    if (wzsh_limits_watching_cpu()) wzsh_limits_poll_cpu();
    wzsh_console_check_busy_widget();
    if ((g_my_slot->pending_sigs & ~s_blocked_mask) || s_alarm_deadline || g_shm->broker_wanted) wzsh_check_signals();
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
        if (signum == SIGXCPU) wzsh_limits_on_xcpu_action();
        if (signum == SIGINT) wzsh_interrupt_note_action(act->sa_handler);
    }
    return 0;
}

/* 既定の動作から変更 (捕捉または無視) されているシグナルであるか */
int wzsh_signal_is_overridden(int sig) {
    return s_actions[sig].sa_handler != SIG_DFL;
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
    if (g_shm->console_tio_ready && g_shm->console_tio.c_cc[VSUSP] == _POSIX_VDISABLE) return 0;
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
                wzsh_read_console_nowait(hConIn, &ir, 1, &peeked);
                triggered = 1;
                break;
            }
        }
        /* Ctrl-Z 以外の通常キー入力は子プロセスのため残す（モディファイア押下単体イベントのみ消費） */
        if (ir.EventType == KEY_EVENT &&
            (ir.Event.KeyEvent.wVirtualKeyCode == VK_CONTROL || !ir.Event.KeyEvent.bKeyDown)) {
            wzsh_read_console_nowait(hConIn, &ir, 1, &peeked);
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

/*
 * sigsuspend() 実装: 指定マスクでシグナルまたは子プロセス状態変化まで待機する。
 * ジョブを止める処理は、Broker を起動し直す間にもシグナルを配送する。そこで動いたハンドラも、待機を終える理由とする。
 * 見落とすと、zsh は既に受け取った SIGCHLD を待ち続ける。
 */
int wzsh_sigsuspend(const sigset_t *mask) {
    sigset_t old_mask = s_blocked_mask;
    ULONGLONG old_hold = s_hold_sigchld_until;
    s_hold_sigchld_until = 0;
    if (mask) {
        s_blocked_mask = *mask & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    }

    unsigned runs = s_handler_runs;
    ULONGLONG wait_start = GetTickCount64();
    for (;;) {
        wzsh_console_note_wait(wait_start);
        wzsh_peek_console_ctrl_z();
        if (s_handler_runs != runs || check_one_signal() > 0) {
            break;
        }
        wzsh_release_orphaned_fifos();

        HANDLE waits[64];
        DWORD wcnt = 0;
        if (g_my_sig_event) waits[wcnt++] = g_my_sig_event;
        for (int i = 0; i < g_children_used && wcnt < 64; i++) {
            if (g_children[i].pid != 0 && g_children[i].hProcess) {
                waits[wcnt++] = g_children[i].hProcess;
            }
        }
        WaitForMultipleObjects(wcnt, waits, FALSE, 25);
    }

    s_blocked_mask = old_mask;
    s_hold_sigchld_until = old_hold;
    errno = EINTR;
    return -1;
}

/* 単一プロセスの NT 一時停止 / 再開ヘルパー */
static void suspend_or_resume_win32_pid(DWORD target_pid, int do_suspend) {
    if (target_pid == 0) return;
    HANDLE hProc = wzsh_open_process(PROCESS_SUSPEND_RESUME, target_pid);
    if (!hProc) return;
    if (do_suspend) {
        g_NtSuspendProcess(hProc);
    } else {
        g_NtResumeProcess(hProc);
    }
    CloseHandle(hProc);
}

static void terminate_win32_pid(DWORD target_pid, UINT code) {
    HANDLE hProc = wzsh_open_process(PROCESS_TERMINATE, target_pid);
    if (!hProc) return;
    TerminateProcess(hProc, code);
    CloseHandle(hProc);
}

/* 共有メモリ管理外のネイティブ Win32 プロセスに対する kill */
static int signal_native_process(DWORD target_pid, int sig) {
    /* PID は 4 の倍数である。OpenProcess は端数を切り捨てるため、打ち間違えた番号でも近くの別のプロセスを開いてしまう */
    if (target_pid % 4 != 0) {
        errno = ESRCH;
        return -1;
    }
    DWORD access = PROCESS_QUERY_LIMITED_INFORMATION;
    if (sig != 0) access |= PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME;
    HANDLE hProc = wzsh_open_process(access, target_pid);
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
        /* ハンドルを開いている間は、PID が別のプロセスを指すことはない */
        int notified = wzsh_signal_is_notifiable(sig) && wzsh_broker_call_job_op(WZSH_BROKER_REQ_NOTIFY_PID, target_pid, sig) == 0;
        if (!notified) TerminateProcess(hProc, 128 + (UINT)sig);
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
    uint64_t held_sigs;     /* 停止中に届いていて、再開した後に届けるシグナル */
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
    /* 同じ端末の中からは止めない。再開させる者がいなくなるためである。別の端末から届いた分 (Broker が扱う) は止める */
    if (slot->pid == g_shm->root_pid && g_my_pid != 0) return;
    slot->state = WZSH_PROC_STOPPED;
    slot->stop_sig = sig;
    slot->stop_reported = 0;
    if (wzsh_slot_is_shell(slot)) {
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
        } else if (!wzsh_slot_is_shell(slot)) {
            fx->job_op = WZSH_BROKER_REQ_RESUME;
            fx->held_sigs = slot->held_sigs;
            slot->held_sigs = 0;
        }
        flag_parent(slot, fx);
    }
    if (slot->caught_sigs & SIGBIT(SIGCONT)) slot->pending_sigs |= SIGBIT(SIGCONT);
    fx->notify_target = 1;
}

/*
 * 外部プログラムを終わらせるシグナルを適用する（ロック保持前提）。INT・HUP・TERM は、相手が後始末をしたり、
 * 無視したりできる。何のシグナルで終わったかは、終わった時点で終了コードから決める (settle_program_exit)。
 */
static void signal_program(wzsh_proc_slot_t *slot, int sig, signal_effect_t *fx) {
    if (DEFAULT_IGNORED_SIGS & SIGBIT(sig)) return;
    if (slot->state == WZSH_PROC_STOPPED && sig != SIGKILL) {
        slot->held_sigs |= SIGBIT(sig);
    } else if (wzsh_signal_is_notifiable(sig)) {
        slot->notified_sig = sig;
        fx->job_op = WZSH_BROKER_REQ_NOTIFY;
    } else {
        slot->term_sig = sig;
        fx->job_op = WZSH_BROKER_REQ_KILL;
    }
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
    } else if (!wzsh_slot_is_shell(slot)) {
        signal_program(slot, sig, fx);
    } else if (sig == SIGKILL) {
        slot->term_sig = SIGKILL;
        if (slot->pid != g_my_pid) {
            terminate_win32_pid(slot->exec_is_shell ? slot->win32_exec_pid : slot->pid, 128 + SIGKILL);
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
        terminate_win32_pid(fx->exec_pid, 128 + (UINT)sig);
    } else if (fx->job_op == WZSH_BROKER_REQ_NOTIFY) {
        terminate_win32_pid(fx->exec_pid, EXIT_BY_CONSOLE_EVENT);
    } else {
        suspend_or_resume_win32_pid(fx->exec_pid, fx->job_op == WZSH_BROKER_REQ_SUSPEND);
    }
}

/*
 * プロセス表にある PID へシグナルを配送する。表に無ければ 0 を返す。
 * 別の端末から届いたシグナルを配るため、Broker の中でも動く (その場合の g_my_pid は 0 である)。
 */
int wzsh_signal_session_process(DWORD target_pid, int sig) {
    signal_effect_t fx = {0};
    if (!g_shm) return 0;
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(target_pid);
    if (slot && wzsh_shm_drop_stale_slot(slot)) slot = NULL;
    if (slot && sig != 0 && wzsh_slot_is_alive(slot)) apply_signal_to_slot(slot, sig, &fx);
    wzsh_shm_unlock();
    if (!slot) return 0;

    if (fx.job_op) apply_job_effect(target_pid, &fx, sig);
    for (int held = 1; held < NSIG; held++) {
        if (fx.held_sigs & SIGBIT(held)) wzsh_signal_session_process(target_pid, held);
    }
    if (fx.notify_target) {
        wzsh_notify_pid_event(target_pid);
        if (target_pid != g_my_pid) wzsh_interrupt_pipe_write(target_pid);
    }
    if (fx.notify_parent) wzsh_notify_pid_event(fx.notify_parent);
    if (target_pid == g_my_pid) {
        if (sig == SIGKILL) wzsh_exit(128 + SIGKILL);
        if (fx.self_stop) stop_self(sig);
        /* 自分宛てのシグナルは kill() から戻る前に配送する (POSIX の規定) */
        wzsh_check_signals();
    }
    return 1;
}

/* PID 1 つへシグナルを送る。同じ端末のプロセス、別の端末の zsh、その他のプログラムの順に探す */
static int deliver_signal(DWORD target_pid, int sig) {
    if (wzsh_signal_session_process(target_pid, sig)) return 0;
    if (wzsh_is_reaped_child(target_pid)) {
        errno = ESRCH;
        return -1;
    }
    int relayed = wzsh_relay_kill(target_pid, sig);
    return relayed == WZSH_RELAY_NOT_ZSH ? signal_native_process(target_pid, sig) : relayed;
}

static int kill_group(pid_t pgrp, int sig);

static int send_signal(pid_t pid, int sig) {
    if (sig < 0 || sig >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (pid > 0) {
        return deliver_signal((DWORD)pid, sig);
    }
    if (pid == 0) {
        return kill_group(wzsh_getpgrp(), sig);
    }
    if (pid == -1) {
        errno = EPERM;
        return -1;
    }
    return kill_group(-pid, sig);
}

static void trace_kill(pid_t target, int sig, int result) {
    if (result == 0) wzsh_trace("kill", "target=%d sig=%s result=0", (int)target, wzsh_trace_signal_name(sig));
    else wzsh_trace("kill", "target=%d sig=%s result=-1 error=\"%s\"", (int)target, wzsh_trace_signal_name(sig), wzsh_strerror(errno));
}

/* 自分を終わらせるシグナルでは戻らない。その場合は signal の行だけが残る */
int wzsh_kill(pid_t pid, int sig) {
    int rc = send_signal(pid, sig);
    if (g_trace_enabled) trace_kill(pid, sig, rc);
    return rc;
}

/*
 * 端末が閉じられた対話シェルは、終わる前に自分のジョブへも HUP を送る。相手が同じ通知を既に受け取っていれば、
 * trap が 2 回動かないよう、その 1 回に限って省く。省くべきなら 1 を返す（ロック保持前提）
 */
static int is_repeated_hangup(wzsh_proc_slot_t *s, int sig) {
    int notified = g_my_slot && g_my_slot->hangup_delivered != WZSH_HANGUP_NONE;
    /* 自分のグループへは、trap の中から送り直すことがある (kill -HUP 0) */
    if (sig != SIGHUP || !notified || s->pgid == g_my_pgid || !wzsh_slot_is_shell(s)) return 0;
    if (s->hangup_delivered < WZSH_HANGUP_HUP) {
        s->hangup_delivered = WZSH_HANGUP_HUP;
        return 0;
    }
    if (s->hangup_delivered != WZSH_HANGUP_HUP) return 0;
    s->hangup_delivered = WZSH_HANGUP_HUP_REPEATED;
    return 1;
}

/* プロセス表にあるプロセスグループの全員へ配送する。該当者が居なければ 0 を返す。Broker の中でも動く */
int wzsh_signal_session_group(DWORD pgid, int sig) {
    if (!g_shm) return 0;
    DWORD targets[WZSH_MAX_PROCS];
    int count = 0, found = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!wzsh_slot_is_alive(s) || s->pgid != pgid || wzsh_shm_drop_stale_slot(s)) continue;
        found = 1;
        if (!is_repeated_hangup(s, sig)) targets[count++] = s->pid;
    }
    wzsh_shm_unlock();

    int self_hit = 0;
    for (int i = 0; i < count; i++) {
        if (targets[i] == g_my_pid) {
            self_hit = 1;
        } else {
            wzsh_signal_session_process(targets[i], sig);
        }
    }
    if (self_hit) {
        wzsh_signal_session_process(g_my_pid, sig);
    }
    return found;
}

/*
 * 自分が、pgid のグループを外とつないでいるか。グループの外にいる親と、代表のシェルが当たる。
 * 同じグループの親を持つサブシェルは、終わってもグループの状態を変えない（ロック保持前提）
 */
static int links_group_outside(DWORD pgid) {
    if (pgid != g_my_pgid || g_my_pid == g_shm->root_pid) return 1;
    const wzsh_proc_slot_t *parent = g_my_slot && g_my_slot->ppid > 1 ? wzsh_shm_find_proc(g_my_slot->ppid) : NULL;
    return parent && wzsh_slot_is_alive(parent) && parent->pgid != pgid;
}

/* 自分が終わると、pgid のグループが孤立するか。グループの外にいて再開させられる親が、他に残らなければ孤立する（ロック保持前提） */
static int becomes_orphaned(DWORD pgid) {
    if (!links_group_outside(pgid)) return 0;
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!wzsh_slot_is_alive(s) || s->pgid != pgid || s->pid == g_my_pid || s->ppid == g_my_pid) continue;
        const wzsh_proc_slot_t *parent = s->ppid > 1 ? wzsh_shm_find_proc(s->ppid) : NULL;
        if (parent && wzsh_slot_is_alive(parent) && parent->pgid != pgid) return 0;
    }
    return 1;
}

/* 自分の終了で孤立するグループのうち、停止中の者がいるものを重複なく並べ、その数を返す。自分のグループにはサブシェルの残した者も含む */
static int list_stopped_groups(DWORD groups[WZSH_MAX_PROCS]) {
    int count = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!s->in_use || s->state != WZSH_PROC_STOPPED || (s->ppid != g_my_pid && s->pgid != g_my_pgid)) continue;
        int known = 0;
        while (known < count && groups[known] != s->pgid) known++;
        if (known == count && becomes_orphaned(s->pgid)) groups[count++] = s->pgid;
    }
    wzsh_shm_unlock();
    return count;
}

/* pgid が、別のセッションのコマンドを待つ setsid だけのグループか */
static int is_waiting_setsid_group(DWORD pgid) {
    wzsh_shm_lock();
    const wzsh_proc_slot_t *s = wzsh_shm_find_proc(pgid);
    int waiting = s && s->pgid == pgid && s->awaits_session;
    wzsh_shm_unlock();
    return waiting;
}

/*
 * 終了するときに呼ぶ。停止したまま残るジョブは、再開させる者がいなくなる。
 * POSIX のカーネルが孤立したプロセスグループにするのと同じく、SIGHUP と SIGCONT を 1 回ずつ送る。
 */
void wzsh_hangup_stopped_children(void) {
    if (!g_shm) return;
    DWORD groups[WZSH_MAX_PROCS];
    int count = list_stopped_groups(groups);
    for (int i = 0; i < count; i++) {
        if (groups[i] == g_my_pgid) {
            wzsh_signal_group_others(SIGHUP, 0);
            wzsh_signal_group_others(SIGCONT, 0);
        } else {
            /* setsid が受け取ると、止まっていないコマンドへ取り次いでしまう。再開だけさせて、待つ役目に戻す */
            if (!is_waiting_setsid_group(groups[i])) wzsh_signal_session_group(groups[i], SIGHUP);
            wzsh_signal_session_group(groups[i], SIGCONT);
        }
    }
}

static int kill_group(pid_t pgrp, int sig) {
    if (pgrp <= 0 || sig < 0 || sig >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (wzsh_signal_session_group((DWORD)pgrp, sig)) return 0;
    /* zsh は、子を回収するたびにそのグループの消滅を確かめる。毎回すべての端末へ問い合わせないよう、ここで答える */
    if (wzsh_is_reaped_child((DWORD)pgrp)) {
        errno = ESRCH;
        return -1;
    }
    return wzsh_relay_killpg((DWORD)pgrp, sig);
}

int wzsh_killpg(pid_t pgrp, int sig) {
    int rc = kill_group(pgrp, sig);
    if (g_trace_enabled) trace_kill(-pgrp, sig, rc);
    return rc;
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
