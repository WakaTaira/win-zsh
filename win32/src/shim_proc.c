/*
 * shim_proc.c - RtlCloneUserProcess による fork / Spawn Broker 経由の execve / waitpid / プロセスグループ
 */
#include "winzsh_internal.h"
#include <psapi.h>

#define WZSH_CONSOLE_IN_SENTINEL  0xFFFFFFFFFFFFFFFEULL
#define WZSH_CONSOLE_OUT_SENTINEL 0xFFFFFFFFFFFFFFFFULL
#define CLONE_RETRY_WAIT_MAX_MS 256

/*
 * 回収し終えた直近の子の記録。子は終了状態を公開してから実際に消えるまで僅かに生き続けるため、
 * その間の kill(pid, 0) が「まだ居る」と答えると、zsh は二度と来ない SIGCHLD を待ち続ける。
 * ハンドルを保持している間は PID が再利用されないので、記録にある PID は必ず回収済みの子を指す。
 */
#define REAPED_HISTORY 256
static struct { DWORD pid; HANDLE process; } s_reaped[REAPED_HISTORY];
static unsigned s_reaped_next;
static DWORD s_last_waited;     /* waitpid() が最後に返した、終了した子 */

static void remember_reaped_child(DWORD pid, HANDLE process) {
    if (!process) return;
    unsigned i = s_reaped_next++ % REAPED_HISTORY;
    if (s_reaped[i].process) CloseHandle(s_reaped[i].process);
    s_reaped[i].pid = pid;
    s_reaped[i].process = process;
}

/* fork した子では親のハンドルは無効値であるため、閉じずに記録だけを消す */
static void forget_reaped_children(void) {
    s_last_waited = 0;
    ZeroMemory(s_reaped, sizeof(s_reaped));
}

int wzsh_is_reaped_child(DWORD pid) {
    if (pid != 0 && pid == s_last_waited) return 1;
    for (int i = 0; i < REAPED_HISTORY; i++) {
        if (s_reaped[i].process && s_reaped[i].pid == pid) return 1;
    }
    return 0;
}

/* 追跡テーブルの空き位置を返す。必要なら広げ、広げられなければ -1 を返す */
static int find_free_child_index(void) {
    static int capacity;
    for (int i = 0; i < g_children_used; i++) {
        if (g_children[i].pid == 0) return i;
    }
    if (g_children_used == capacity) {
        int grown = capacity ? capacity * 2 : 64;
        void *moved = realloc(g_children, (size_t)grown * sizeof(*g_children));
        if (!moved) return -1;
        g_children = moved;
        capacity = grown;
    }
    return g_children_used++;
}

/* 追跡テーブルから 1 件を外す。ハンドルは閉じない */
static void forget_direct_child(int index) {
    g_children[index].hProcess = NULL;
    g_children[index].pid = 0;
    while (g_children_used > 0 && g_children[g_children_used - 1].pid == 0) g_children_used--;
}

/* 直接の子プロセスハンドルを追跡テーブルへ登録する */
static void register_direct_child(DWORD pid, HANDLE hProc) {
    if (!hProc || pid == 0) return;
    for (int i = 0; i < g_children_used; i++) {
        if (g_children[i].pid == pid) {
            if (g_children[i].hProcess && g_children[i].hProcess != hProc) {
                CloseHandle(g_children[i].hProcess);
            }
            g_children[i].hProcess = hProc;
            return;
        }
    }
    int index = find_free_child_index();
    if (index < 0) {
        CloseHandle(hProc);
        return;
    }
    g_children[index].pid = pid;
    g_children[index].hProcess = hProc;
}

/*
 * MSYS / Cygwin 製のプログラムは、シグナルで終わると「番号 * 256」を終了コードとして返す。
 * 下位 8bit だけを見ると 0 (成功) に化けるため、シグナルとして扱う。該当しなければ 0 を返す。
 */
static int signal_from_msys_exit_code(DWORD ec) {
    DWORD sig = ec >> 8;
    if ((ec & 0xff) != 0 || sig == 0 || sig > 31) return 0;
    switch (sig) {
    case 6:  return SIGABRT;
    case 30: return SIGUSR1;
    case 31: return SIGUSR2;
    default: return (int)sig;
    }
}

/*
 * Win32 の終了コードを POSIX の終了シグナルへ対応付ける。シグナル相当でなければ 0 を返す。
 * 端末が閉じられたことによる終了と Ctrl-C は、同じ終了コードになる。前者を SIGINT とみなすと、
 * zsh は利用者の割り込みと解釈し、trap の中の exit を取り消してしまう。
 */
static int signal_from_exit_code(DWORD ec) {
    switch (ec) {
    case EXIT_BY_CONSOLE_EVENT:
        return g_shm && g_shm->console_closing ? SIGHUP : SIGINT;
    case 0xC0000005U:                   /* STATUS_ACCESS_VIOLATION */
    case 0xC00000FDU: return SIGSEGV;   /* STATUS_STACK_OVERFLOW */
    case STATUS_QUOTA_EXCEEDED_CODE: return SIGXCPU;
    case 0xC000001DU: return SIGILL;
    case 0xC0000094U: return SIGFPE;
    case 0xC0000374U:                   /* STATUS_HEAP_CORRUPTION */
    case 0xC0000409U: return SIGABRT;   /* STATUS_STACK_BUFFER_OVERRUN (abort) */
    default: return signal_from_msys_exit_code(ec);
    }
}

/*
 * Win32 の 32bit 終了コードを、POSIX が伝えられる 8bit へ縮める。
 * クラッシュや Ctrl-C による終了は 128 + シグナル番号とする。それ以外で 65536 や HRESULT のように
 * 下位 8bit が 0 の失敗は 1 とし、成功 (0) に化けないようにする。
 */
static int posix_exit_byte(DWORD ec) {
    int sig = signal_from_exit_code(ec);
    if (sig) return 128 + sig;
    return (ec != 0 && (ec & 0xff) == 0) ? 1 : (int)(ec & 0xff);
}

int wzsh_exit_code_to_byte(DWORD exit_code) {
    return posix_exit_byte(exit_code);
}

/* スロットを終了状態へ遷移させる。既に終了が記録されていれば何もせず 0 を返す（ロック保持前提） */
static int mark_slot_exited(wzsh_proc_slot_t *slot, DWORD exit_code) {
    if (slot->state == WZSH_PROC_EXITED || slot->state == WZSH_PROC_SIGNALED) return 0;
    if (slot->term_sig == 0) slot->term_sig = signal_from_exit_code(exit_code);
    slot->exit_code = posix_exit_byte(exit_code);
    slot->state = slot->term_sig ? WZSH_PROC_SIGNALED : WZSH_PROC_EXITED;
    return 1;
}

/*
 * この環境で fork が使えないと分かったときは、理由を示して終わる。
 * 続けると、$(...) の結果が空のまま次のコマンドへ渡り、誤ったファイルを消すなどの事故になる。
 * 判断の根拠は、子が初期化を終えずに例外で落ち、かつセッションで一度も fork に成功していないことである。
 * 一度でも成功していれば、個別の異常とみなして通常の終了と同じに扱う。
 */
static void die_if_fork_is_broken(DWORD exit_code) {
    static int is_dying;
    /* NTSTATUS のエラーに限る。外から終了コード -1 で止められたものは含めない */
    int crashed = exit_code >= 0xC0000000U && exit_code < 0xD0000000U && exit_code != EXIT_BY_CONSOLE_EVENT;
    if (is_dying || g_shm->fork_works || !crashed) return;
    is_dying = 1;   /* 下の書き込みと終了処理の中からも、子の回収が呼ばれる */
    char msg[160];
    int len = snprintf(msg, sizeof(msg), "win-zsh: fork() does not work on this version of Windows "
                       "(the child crashed with 0x%08lX). Exiting.\n", (unsigned long)exit_code);
    wzsh_write(2, msg, (size_t)len);
    wzsh_exit_unflushed(1);
}

/* 終了済み直接子プロセスをノンブロッキングで検査し共有メモリの状態を確定させる */
void wzsh_reap_direct_children_nonblocking(void) {
    if (!g_shm) return;
    for (int i = 0; i < g_children_used; i++) {
        if (g_children[i].pid == 0 || !g_children[i].hProcess) continue;
        if (WaitForSingleObject(g_children[i].hProcess, 0) != WAIT_OBJECT_0) continue;
        DWORD ec = 0;
        GetExitCodeProcess(g_children[i].hProcess, &ec);
        DWORD cpid = g_children[i].pid;
        die_if_fork_is_broken(ec);

        wzsh_console_settle_exit_reason(ec);
        wzsh_shm_lock();
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(cpid);
        int slot_left_terminal = !g_is_forked_child && slot && slot->pgid != g_shm->fg_pgid && g_shm->fg_pgid == g_my_pgid;
        /*
         * SIGCHLD は状態が変わった瞬間に 1 度だけ保留する。未回収の子がいる間ずっと立て直すと、
         * zsh がシグナルを内部キューへ退避している区間の read() が EINTR を返し続けて進まなくなる。
         */
        if (slot && slot->ppid == g_my_pid && mark_slot_exited(slot, ec) && g_my_slot) {
            g_my_slot->pending_sigs |= (1ULL << SIGCHLD);
        }
        wzsh_shm_unlock();

        /* $(fzf) のように、前面のグループで動いている子がいれば、その設定を壊さない。次のジョブを始めるときに戻る */
        if (slot_left_terminal && !wzsh_has_foreground_child()) wzsh_console_reassert_modes();
        /* 回収した後も PID が再利用されないよう、ハンドルはしばらく保つ */
        remember_reaped_child(cpid, g_children[i].hProcess);
        forget_direct_child(i);
    }
}

__declspec(dllimport) void *NTAPI RtlGetCurrentPeb(void);

/* PEB の中で、カレントディレクトリのハンドルが置かれている場所を返す */
static HANDLE *cwd_handle(void) {
    /* x64 の PEB と RTL_USER_PROCESS_PARAMETERS の配置。ヘッダでは非公開 */
    enum { PEB_PROCESS_PARAMETERS = 0x20, PARAMS_CWD_HANDLE = 0x48 };
    char *peb = (char *)RtlGetCurrentPeb();
    char *params = *(char **)(void *)(peb + PEB_PROCESS_PARAMETERS);
    return (HANDLE *)(void *)(params + PARAMS_CWD_HANDLE);
}

/*
 * カレントディレクトリのハンドルを継承可能にする。
 * PEB が持つこのハンドルは既定では継承されず、クローン側では無効値を指して相対パスが開けなくなる。
 * 子の側で SetCurrentDirectoryW をやり直す方法は使えない。新しいハンドルが偶然に旧ハンドルと同じ値で
 * 割り当てられると、「旧ハンドルを閉じる」後始末が新しいハンドルを閉じてしまうためである。
 */
static void share_cwd_handle(void) {
    HANDLE cwd = *cwd_handle();
    if (cwd) SetHandleInformation(cwd, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
}

/*
 * 作業フォルダを手放す。終了を知らせてから実際に消えるまでの間も持っていると、待っていた親が
 * すぐにそのフォルダを消そうとして失敗する。以後は相対パスを使えないため、終了の直前にだけ呼ぶ。
 */
static void release_cwd_handle(void) {
    HANDLE *cwd = cwd_handle();
    if (*cwd) CloseHandle(*cwd);
    *cwd = NULL;
}

/*
 * 長いパスに対応したプログラムであることを示す、PEB の印。マニフェストの longPathAware から OS が付けるが、
 * RtlCloneUserProcess で写し取った子では消えており、260 文字以上のパスを開けない。親の値を子で付け直す。
 */
enum { PEB_BIT_FIELD = 3, PEB_LONG_PATH_AWARE = 0x80 };
static BYTE s_long_path_bit;

static void remember_long_path_bit(void) {
    s_long_path_bit = ((const BYTE *)RtlGetCurrentPeb())[PEB_BIT_FIELD] & PEB_LONG_PATH_AWARE;
}

static void restore_long_path_bit(void) {
    ((BYTE *)RtlGetCurrentPeb())[PEB_BIT_FIELD] |= s_long_path_bit;
}

/*
 * 親が共有メモリへ自分を登録し終えるまで待つ。登録前に親が消えた場合は、誰からも見えない子を残さず終了する。
 * 登録を済ませた直後に親が終わることもあるため、親の消滅を先に調べ、その後で登録の有無を確かめる。
 * birth_floor は fork 直前の採番値で、同じ PID を使っていた古いスロットとの区別に用いる。
 */
static void wait_for_registration(LONG birth_floor, DWORD parent_real_pid) {
    for (unsigned spins = 1;; spins++) {
        int parent_gone = spins % 100 == 0 && !wzsh_is_win32_pid_alive(parent_real_pid);
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_my_pid);
        if (slot && slot->birth_seq - birth_floor > 0) return;
        if (parent_gone) g_NtTerminateProcess(GetCurrentProcess(), 1);
        if (spins < 200) SwitchToThread();
        else Sleep(1);
    }
}

/* fork 直後の子プロセス側の初期化 */
static void init_forked_child(DWORD parent_pid, DWORD parent_real_pid, LONG birth_floor) {
    g_is_forked_child = 1;
    restore_long_path_bit();
    g_real_pid = GetCurrentProcessId();
    g_main_tid = GetCurrentThreadId();
    g_my_ppid = parent_pid;
    g_my_pid = g_real_pid;
    ZeroMemory(&g_children_usage, sizeof(g_children_usage));

    /*
     * 親が持つ子プロセスハンドルは非継承であり、この子の中では無効値である。
     * 偶然同じ値の別ハンドルを閉じないよう、CloseHandle は呼ばず記録だけを消す。
     */
    g_children_used = 0;
    forget_reaped_children();
    wzsh_pty_init_forked_child();

    wzsh_limits_init_forked_child();

    if (!g_shm) return;
    wait_for_registration(birth_floor, parent_real_pid);
    wzsh_shm_lock();
    g_my_slot = wzsh_shm_find_proc(g_my_pid);
    if (g_my_slot) g_my_pgid = g_my_slot->pgid;
    wzsh_shm_unlock();

    if (g_shm->console_owner_pid != 0 && wzsh_fd_has_console()) {
        if (wzsh_console_forget_ctrl_handler()) {
            wzsh_fd_release_console();
            wzsh_fd_drop_console();
            g_ctty = WZSH_CTTY_NONE;
            return;
        }
        wzsh_attach_console_of(parent_real_pid);
    }
}

/* 登録していない子を捨てる。子は登録を待っているため、まだ何も実行していない */
static void discard_clone(const WZSH_RTL_USER_PROCESS_INFORMATION *info) {
    TerminateProcess(info->ProcessHandle, 1);
    CloseHandle(info->ThreadHandle);
    CloseHandle(info->ProcessHandle);
}

/*
 * 資源不足 (STATUS_INSUFFICIENT_RESOURCES) で断られた複製を、作業メモリを手放してからやり直す。
 * 数時間にわたって大量に fork した Windows では、メモリに余裕があっても、特定のプロセスの複製だけが
 * 断られ続けることがある。待つだけでは 10 秒以上続くが、そのプロセスのメモリの状態が変わると通る (実測)。
 * 本当に資源が足りない場合に備えて、待ち時間を倍にしながら約 0.5 秒であきらめる。
 */
static NTSTATUS clone_with_retry(WZSH_RTL_USER_PROCESS_INFORMATION *info) {
    for (DWORD wait_ms = 1;; wait_ms *= 2) {
        ZeroMemory(info, sizeof(*info));
        info->Length = sizeof(*info);
        NTSTATUS st = g_RtlCloneUserProcess(RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES, NULL, NULL, NULL, info);
        if (st != STATUS_INSUFFICIENT_RESOURCES || wait_ms > CLONE_RETRY_WAIT_MAX_MS) return st;
        WZSH_TRACE("fork", "status=0x%08lx retry_ms=%lu", (unsigned long)st, (unsigned long)wait_ms);
        K32EmptyWorkingSet(GetCurrentProcess());
        Sleep(wait_ms);
    }
}

/*
 * コンソールの制御ハンドラが動いていない瞬間にプロセスを写し取る。確かめてから写し取るまでの間に
 * ハンドラが動いた場合は、子を捨ててやり直す。Ctrl-C が続いても進むよう、回数には上限がある。
 */
static NTSTATUS clone_process(WZSH_RTL_USER_PROCESS_INFORMATION *info) {
    for (int attempt = 0;; attempt++) {
        LONG events = wzsh_console_wait_ctrl_handler();
        NTSTATUS st = clone_with_retry(info);
        if (st != STATUS_SUCCESS || attempt >= 20 || !wzsh_console_was_interrupted(events)) return st;
        discard_clone(info);
    }
}

/*
 * fork() 実装: RtlCloneUserProcess によるネイティブ CoW プロセスクローン。
 * 子は、共有メモリのスロットを親が登録し終えるまで自分で待つ。
 * これにより、子が先に終了しても、PID が再利用されていても、親子関係は常に正しく記録される。
 * 停止状態で生成して親が起こす方式は使わない。起こす前に親が強制終了されると、子が永久に残るためである。
 */
pid_t wzsh_fork(void) {
    wzsh_stdio_flush_before_fork();
    wzsh_console_return_input();
    WZSH_RTL_USER_PROCESS_INFORMATION info;
    DWORD parent_pid = g_my_pid;
    DWORD parent_real_pid = g_real_pid;
    LONG birth_floor = g_shm ? g_shm->fifo_seq : 0;
    wzsh_interrupt_before_fork();
    share_cwd_handle();
    remember_long_path_bit();

    NTSTATUS st = clone_process(&info);
    if (st == STATUS_PROCESS_CLONED) {
        wzsh_clone_release_stale_locks();
        init_forked_child(parent_pid, parent_real_pid, birth_floor);
        wzsh_signal_reset_after_fork();
        wzsh_stdio_init_forked_child();
        if (g_shm) g_shm->fork_works = 1;
        WZSH_TRACE("forked", "parent=%lu", (unsigned long)parent_pid);
        return 0;
    }
    if (st != STATUS_SUCCESS) {
        WZSH_TRACE("fork", "status=0x%08lx", (unsigned long)st);
        errno = EAGAIN;
        return -1;
    }

    DWORD child_pid = (DWORD)(uintptr_t)info.ClientId.UniqueProcess;
    SetHandleInformation(info.ProcessHandle, HANDLE_FLAG_INHERIT, 0);
    wzsh_close_parent_pending_fifos(child_pid);
    wzsh_pty_release_slaves_after_fork();

    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_alloc_proc(child_pid, parent_pid, wzsh_getpgrp());
    if (slot && g_my_slot) {
        slot->ignored_sigs = g_my_slot->ignored_sigs;
        slot->caught_sigs = g_my_slot->caught_sigs;
        wzsh_interrupt_share_with_child(slot);
    }
    wzsh_shm_unlock();
    if (!slot) {
        /* プロセス表が満杯: 追跡できない子を走らせず、POSIX と同じく EAGAIN で失敗させる */
        discard_clone(&info);
        WZSH_TRACE("fork", "process table is full");
        errno = EAGAIN;
        return -1;
    }
    register_direct_child(child_pid, info.ProcessHandle);
    CloseHandle(info.ThreadHandle);
    WZSH_TRACE("fork", "child=%lu", (unsigned long)child_pid);
    return (pid_t)child_pid;
}

/* 終了状態を共有メモリへ記録し、親へ SIGCHLD を通知する */
static void publish_exit(DWORD exit_code) {
    if (!g_shm) return;
    wzsh_usage_t usage;
    wzsh_usage_of_process(GetCurrentProcess(), &usage);
    wzsh_usage_add(&usage, &g_children_usage);
    wzsh_console_settle_exit_reason(exit_code);

    DWORD notify = 0;
    wzsh_shm_lock();
    wzsh_shm_disown_children(g_my_pid);
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_my_pid);
    /* exec 先の zsh が既に終了を記録し、親が回収した後であれば slot は存在しない */
    if (slot && slot->state != WZSH_PROC_EXITED && slot->state != WZSH_PROC_SIGNALED) {
        slot->usage = usage;
        if (!slot->term_sig && wzsh_exits_by_interrupt(slot)) slot->term_sig = SIGINT;
        mark_slot_exited(slot, exit_code);
        wzsh_interrupt_note_early_exit(slot);
        wzsh_proc_slot_t *parent = wzsh_shm_find_proc(slot->ppid);
        if (parent && slot->ppid > 1) {
            parent->pending_sigs |= (1ULL << SIGCHLD);
            notify = slot->ppid;
        } else {
            InterlockedExchange(&slot->in_use, 0);
        }
    }
    wzsh_shm_unlock();
    if (notify) wzsh_notify_pid_event(notify);
}

/*
 * クリップボードへの書き込みを終え、反映を待つ。
 * 反映に失敗したのに成功として終わらないよう、終了コードを差し替えて返す。
 */
static DWORD finish_clipboard(DWORD exit_code) {
    if (wzsh_clipboard_has_args()) wzsh_clipboard_finish_args();
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (wzsh_clipboard_is_writer(fd)) wzsh_close(fd);
    }
    return wzsh_clipboard_take_failure() && exit_code == 0 ? 1 : exit_code;
}

/* 終了処理の本体。Win32 の終了コード (32bit) をシグナル相当の判定に使ってから下位 8bit で終了する */
static void __attribute__((noreturn)) exit_with_code(DWORD exit_code) {
    wzsh_console_return_input();
    wzsh_hangup_stopped_children();
    wzsh_pty_hang_up_owned_by(g_my_pid);
    exit_code = finish_clipboard(exit_code);
    if (!g_is_forked_child) wzsh_term_restore();
    wzsh_release_created_fifos();
    wzsh_remove_arg_copies();
    wzsh_socket_close_all();
    WZSH_TRACE("exit", "code=%d", posix_exit_byte(exit_code));
    release_cwd_handle();
    /* 終わったことを知った相手が、すぐにロックを取れるようにする */
    wzsh_lock_release_kept();
    publish_exit(exit_code);
    wzsh_console_release_descendants();
    g_NtTerminateProcess(GetCurrentProcess(), (NTSTATUS)posix_exit_byte(exit_code));
    ExitProcess((UINT)posix_exit_byte(exit_code));
}

/* _exit() / exit() 実装 */
void wzsh_exit(int status) {
    wzsh_stdio_flush_at_exit();
    exit_with_code((DWORD)(status & 0xff));
}

/* シグナルの既定動作による終了。stdio に残った出力は捨てる */
void wzsh_exit_unflushed(int status) {
    exit_with_code((DWORD)(status & 0xff));
}

/* --- 伸長可能な UTF-16 文字列 --- */
typedef struct {
    wchar_t *buf;
    size_t len;
    size_t cap;
} wstr_t;

static void wstr_putc(wstr_t *w, wchar_t c) {
    if (w->len + 2 > w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 1024;
        wchar_t *grown = (wchar_t *)realloc(w->buf, cap * sizeof(wchar_t));
        if (!grown) return;
        w->buf = grown;
        w->cap = cap;
    }
    w->buf[w->len++] = c;
    w->buf[w->len] = L'\0';
}

static void wstr_puts(wstr_t *w, const wchar_t *s) {
    while (*s) wstr_putc(w, *s++);
}

static void wstr_repeat(wstr_t *w, wchar_t c, size_t n) {
    while (n--) wstr_putc(w, c);
}

#define ARG_BREAKING_CHARS L" \t\n\v\""
/* MSYS / Cygwin / MinGW 製のプログラムが、引用符の外にあると自分で展開してしまう文字 */
#define ARG_EXPANDED_CHARS L"'*?[{}()"

/*
 * 相手のプログラムが展開しないよう、引用符で囲む必要があるか。
 * ~ と @ (引数を書いたファイルの指定) は先頭にあるときだけ展開される。
 * "/?" は Windows 付属コマンドの多くが、引用符で囲むとヘルプの指定と認めないため囲まない。
 */
static int arg_needs_guard(const wchar_t *arg) {
    if (wcscmp(arg, L"/?") == 0) return 0;
    return *arg == L'~' || *arg == L'@' || wcspbrk(arg, ARG_EXPANDED_CHARS) != NULL;
}

/*
 * 引数 1 個を CommandLineToArgvW 規約に従って追記する。空白などで区切りが崩れるか、guard が真なら引用符で囲む。
 * MSYS / Cygwin 製は、引用符の中の "\\" を、直後が引用符でなくても 1 個の "\" と読む。
 * double_backslash が真なら、引用符の中では常に 2 倍にする。
 */
static void wstr_put_arg(wstr_t *w, const wchar_t *arg, int guard, int double_backslash) {
    if (*arg && !guard && !wcspbrk(arg, ARG_BREAKING_CHARS)) {
        wstr_puts(w, arg);
        return;
    }
    wstr_putc(w, L'"');
    for (const wchar_t *p = arg; ; p++) {
        size_t bs = 0;
        while (*p == L'\\') { bs++; p++; }
        if (*p == L'\0') {
            wstr_repeat(w, L'\\', bs * 2);
            break;
        }
        wstr_repeat(w, L'\\', *p == L'"' ? bs * 2 + 1 : double_backslash ? bs * 2 : bs);
        wstr_putc(w, *p);
    }
    wstr_putc(w, L'"');
}

/*
 * .cmd / .bat への引数 1 個を追記する。
 * cmd.exe は & | < > ^ % を解釈するため、無害と分かっている文字以外を含む引数は必ず引用符で囲み、
 * % は空展開 (%%cd:~,%) を挟んで変数展開を止める (Rust 標準ライブラリの BatBadBut 対策と同じ方式)。
 * 改行は cmd.exe のコマンドラインでは表現できないため -1 を返す。
 */
static int wstr_put_batch_arg(wstr_t *w, const wchar_t *arg) {
    if (wcspbrk(arg, L"\r\n")) return -1;
    size_t alen = wcslen(arg);
    int quote = (alen == 0 || arg[alen - 1] == L'\\');
    for (const wchar_t *p = arg; *p && !quote; p++) {
        if (*p < 0x80 && !iswalnum(*p) && !wcschr(L"#$*+-./:?@\\_", *p)) quote = 1;
        if (*p >= 0x80 && iswspace(*p)) quote = 1;
    }
    if (quote) wstr_putc(w, L'"');
    size_t bs = 0;
    for (const wchar_t *p = arg; *p; p++) {
        if (*p == L'\\') {
            bs++;
        } else {
            if (*p == L'"') {
                wstr_repeat(w, L'\\', bs);
                wstr_putc(w, L'"');
            } else if (*p == L'%') {
                wstr_puts(w, L"%%cd:~,");
            }
            bs = 0;
        }
        wstr_putc(w, *p);
    }
    if (quote) {
        wstr_repeat(w, L'\\', bs);
        wstr_putc(w, L'"');
    }
    return 0;
}

/* .cmd / .bat のパスを追記する。cmd.exe は引用符の中でも %名前% を展開するため、引数と同じ方法で止める */
static void wstr_put_batch_path(wstr_t *w, const wchar_t *path) {
    wstr_putc(w, L'"');
    for (; *path; path++) {
        if (*path == L'%') wstr_puts(w, L"%%cd:~,");
        wstr_putc(w, *path);
    }
    wstr_putc(w, L'"');
}

/*
 * cmd.exe の /c の後ろに 1 つの引数で書かれたコマンドを追記する。
 * cmd.exe は \" を引用符のエスケープと読まず、文字の \ と引用符の終わりとみなす。そのため、中身は変えない。
 * 外側に付けた 1 組の引用符は、cmd.exe が外す。
 */
static void wstr_put_cmd_command(wstr_t *w, const wchar_t *command) {
    int quote = !*command || wcspbrk(command, ARG_BREAKING_CHARS) != NULL;
    if (quote) wstr_putc(w, L'"');
    wstr_puts(w, command);
    if (quote) wstr_putc(w, L'"');
}

/* POSIX PATH 文字列 (C:/a:/c/b:D:/c) を Win32 PATH 文字列 (C:\a;C:\b;D:\c) へ変換して追記する */
static void wstr_put_path_list(wstr_t *w, const char *src) {
    const char *p = src;
    int first = 1;
    while (*p) {
        while (*p == ':' || *p == ';') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ';' && !(*p == ':' && !wzsh_is_drive_colon(start, p))) p++;

        char elem[WZSH_PATH_BYTES];
        size_t elen = (size_t)(p - start);
        if (elen >= sizeof(elem)) continue;
        memcpy(elem, start, elen);
        elem[elen] = '\0';

        wchar_t welem[WZSH_PATH_CHARS];
        int dev_fd = -1;
        wzsh_path_to_win32_as_is(elem, welem, WZSH_PATH_CHARS, &dev_fd);
        if (!welem[0]) continue;
        if (!first) wstr_putc(w, L';');
        wstr_puts(w, welem);
        first = 0;
    }
}

static void wstr_end_entry(wstr_t *w) {
    wstr_putc(w, L'\0');
}

static void wstr_put_env(wstr_t *w, const wchar_t *name, const wchar_t *value) {
    wstr_puts(w, name);
    wstr_putc(w, L'=');
    wstr_puts(w, value);
    wstr_end_entry(w);
}

/* 現プロセスの Win32 環境変数を、環境ブロックへそのまま 1 件書き写す */
static void wstr_copy_win32_env(wstr_t *w, const wchar_t *name) {
    wchar_t val[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(name, val, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wstr_put_env(w, name, val);
}

/*
 * envp 配列から CreateProcessW 用の UTF-16 環境変数ブロックを構築する。戻り値は free() で解放する。
 * extra は、長い作業場所から起動するときに加えるもの (shim_long_cwd.c)。不要なら NULL
 */
wchar_t *wzsh_build_env_block(char *const envp[], const wzsh_env_extra_t *extra, uint32_t *out_wchars) {
    static const wzsh_env_extra_t none;
    if (!extra) extra = &none;
    wstr_t w = {0};
    int has_path = 0, has_msystem = 0;
    int has_sysroot = 0, has_comspec = 0;
    for (int i = 0; envp && envp[i]; i++) {
        const char *kv = envp[i];
        if (_strnicmp(kv, "SystemRoot=", 11) == 0) has_sysroot = 1;
        if (_strnicmp(kv, "COMSPEC=", 8) == 0) has_comspec = 1;
        if (strncmp(kv, "MSYSTEM=", 8) == 0) has_msystem = 1;
        if (strncmp(kv, "WINZSH_SHM_NAME=", 16) == 0 || strncmp(kv, WZSH_CWD_ENV "=", sizeof(WZSH_CWD_ENV)) == 0) continue;
        if (strncmp(kv, "PATH=", 5) == 0) {
            has_path = 1;
            wstr_puts(&w, L"PATH=");
            wstr_puts(&w, extra->path_prefix);
            wstr_put_path_list(&w, kv + 5);
        } else {
            wchar_t *wkv = wzsh_utf8_dup_wide(kv);
            if (!wkv) continue;
            wstr_puts(&w, wkv);
            free(wkv);
        }
        wstr_end_entry(&w);
    }
    /* SystemRoot を欠くと Winsock や CryptoAPI の初期化が失敗するため、env -i 相当でも必ず渡す */
    if (!has_sysroot) wstr_copy_win32_env(&w, L"SystemRoot");
    if (!has_comspec) wstr_copy_win32_env(&w, L"ComSpec");
    if (g_shm) {
        wstr_puts(&w, L"WINZSH_SHM_NAME=");
        wstr_puts(&w, g_shm->shm_name);
        wstr_end_entry(&w);
    }
    if (extra->handoff_cwd) wstr_put_env(&w, L"" WZSH_CWD_ENV, extra->handoff_cwd);
    if (extra->path_prefix[0] && !has_path) wstr_put_env(&w, L"PATH", extra->path_prefix);
    if (extra->msystem[0] && !has_msystem) wstr_put_env(&w, L"MSYSTEM", extra->msystem);
    if (w.len == 0) wstr_end_entry(&w);
    wstr_end_entry(&w);
    *out_wchars = (uint32_t)w.len;
    return w.buf;
}

/*
 * Windows 付属の bash.exe (WSL の起動口) であるか判定する。
 * WSL は C:/... のパスを解釈できないため、シバンの解釈系には使えない。
 */
static int is_wsl_launcher(const wchar_t *path) {
    static const wchar_t *const tails[] = { L"\\windowsapps\\bash.exe", L"\\system32\\bash.exe" };
    size_t len = wcslen(path);
    for (size_t i = 0; i < 2; i++) {
        size_t n = wcslen(tails[i]);
        if (len >= n && _wcsicmp(path + len - n, tails[i]) == 0) return 1;
    }
    return 0;
}

/* PATH 環境変数からコマンド名を検索して実在する実行ファイルパスを見つける。skip_wsl なら WSL の起動口は飛ばす */
static int search_command_in_path(const char *name, const char *path_env, int skip_wsl, char *out_posix, size_t cap) {
    if (strchr(name, '/') || strchr(name, '\\')) {
        strncpy(out_posix, name, cap - 1);
        out_posix[cap - 1] = '\0';
        return 0;
    }
    const char *p = path_env ? path_env : getenv("PATH");
    if (!p) return -1;

    static const char *exts[] = { "", ".exe", ".com", ".cmd", ".bat", NULL };
    while (*p) {
        while (*p == ':' || *p == ';') p++;
        if (!*p) break;
        const char *start = p;
        while (*p) {
            if (*p == ';') break;
            if (*p == ':' && !wzsh_is_drive_colon(start, p)) break;
            p++;
        }
        size_t dlen = (size_t)(p - start);
        if (dlen == 0) continue;

        for (int e = 0; exts[e]; e++) {
            char cand[WZSH_PATH_BYTES];
            snprintf(cand, sizeof(cand), "%.*s/%s%s", (int)dlen, start, name, exts[e]);
            wchar_t wcand[WZSH_PATH_CHARS];
            int dfd = -1;
            wzsh_path_to_win32(cand, wcand, WZSH_PATH_CHARS, &dfd);
            DWORD attr = GetFileAttributesW(wcand);
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                if (skip_wsl && is_wsl_launcher(wcand)) continue;
                strncpy(out_posix, cand, cap - 1);
                out_posix[cap - 1] = '\0';
                return 0;
            }
        }
    }
    return -1;
}

/*
 * scoop の shim (同じ場所の <名前>.shim) が指す実体のパスを path へ書き戻して 1 を返す。shim でなければ何もせず 0 を返す。
 * shim が固定の引数 (args) を足す場合は 2 を返す
 */
int wzsh_follow_scoop_shim(char *path, size_t cap) {
    char file[WZSH_PATH_BYTES], line[WZSH_PATH_BYTES];
    size_t len = strlen(path);
    if (len > 4 && _stricmp(path + len - 4, ".exe") == 0) len -= 4;
    snprintf(file, sizeof(file), "%.*s.shim", (int)len, path);
    int fd = wzsh_open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = wzsh_read(fd, line, sizeof(line) - 1);
    wzsh_close(fd);
    line[n > 0 ? n : 0] = '\0';
    char *start = strstr(line, "path = ");
    if (!start) return 0;
    int found = strstr(line, "args = ") ? 2 : 1;
    start += strlen("path = ");
    if (*start == '"') start++;
    start[strcspn(start, "\"\r\n")] = '\0';
    snprintf(path, cap, "%s", start);
    wzsh_slashes_to_posix(path);
    return found;
}

/* PATH に bash が無い場合に、Git for Windows 付属の bash を git の場所から割り出す */
static int find_git_bash(const char *path_env, char *out, size_t cap) {
    char git[WZSH_PATH_BYTES];
    if (search_command_in_path("git", path_env, 0, git, sizeof(git)) != 0) return -1;
    wzsh_follow_scoop_shim(git, sizeof(git));
    char *leaf = strrchr(git, '/');
    if (!leaf) return -1;
    *leaf = '\0';
    snprintf(out, cap, "%s/../bin/bash.exe", git);
    return wzsh_access(out, F_OK);
}

/* Unix でプログラムを置く場所のパスか */
static int is_unix_program_path(const char *path) {
    static const char *const places[] = { "/bin/", "/sbin/", "/usr/", "/opt/" };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        if (strncmp(path, places[i], strlen(places[i])) == 0) return 1;
    }
    return 0;
}

/*
 * '/' で始まる解釈系を、書かれた場所のまま使えるか。/usr/bin などは、そのまま読むとドライブ直下のフォルダを指す。
 * そこには一般ユーザーもフォルダを作れるため、使わない。使うと、他人が置いたプログラムを動かしてしまう。
 */
static int is_usable_as_written(const char *interp) {
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    wzsh_path_to_win32(interp, wpath, WZSH_PATH_CHARS, &dfd);
    /* /bin/sh や /usr/bin/zsh は、動作中の zsh を指す */
    if (_wcsicmp(wpath, g_self_exe_w) == 0) return 1;
    return !is_unix_program_path(interp) && wzsh_access(interp, F_OK) == 0;
}

/*
 * シバンに書かれた解釈系の実体を探す。/bin/bash や /usr/bin/python のような Unix の置き場所は
 * Windows に無いため、PATH 上の同名コマンドを使う。ほかの場所も、書かれたとおりに無ければ同じにする。
 */
static int find_script_interpreter(const char *interp, const char *path_env, char *out, size_t cap) {
    int is_absolute = interp[0] == '/' || (isalpha((unsigned char)interp[0]) && interp[1] == ':');
    if (is_absolute && (interp[0] != '/' || is_usable_as_written(interp))) {
        snprintf(out, cap, "%s", interp);
        return 0;
    }
    const char *name = is_absolute ? strrchr(interp, '/') + 1 : interp;
    if (*name && search_command_in_path(name, path_env, 1, out, cap) == 0) return 0;
    if (strcmp(name, "bash") == 0 && find_git_bash(path_env, out, cap) == 0) return 0;
    errno = ENOENT;
    return -1;
}

static int is_regular_win32_file(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* 先頭 2 バイトが PE (MZ) であるか判定する */
static int has_pe_magic(const wchar_t *path) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char magic[2] = {0, 0};
    DWORD got = 0;
    ReadFile(h, magic, 2, &got, NULL);
    CloseHandle(h);
    return got == 2 && magic[0] == 'M' && magic[1] == 'Z';
}

/*
 * 実体ファイルを決定する。完全一致を最優先とするが、拡張子なしの非 PE ファイルと
 * 同名の .exe/.com/.cmd/.bat が並んでいる場合は後者を選ぶ。
 * (npm 等は Cygwin 用の sh スクリプト "npm" と "npm.cmd" を並べて配置しており、
 *  sh 側は cygpath や sed の存在を前提とするため、ネイティブ環境では動作しない)
 */
static int locate_executable(const wchar_t *wbase, wchar_t *wresolved, int wcap) {
    static const wchar_t *wexts[] = { L".exe", L".com", L".cmd", L".bat", NULL };
    const wchar_t *base = wcsrchr(wbase, L'\\');
    base = base ? base + 1 : wbase;
    int exact = is_regular_win32_file(wbase);
    if (exact && (wcschr(base, L'.') || has_pe_magic(wbase))) {
        _snwprintf(wresolved, wcap, L"%ls", wbase);
        return 0;
    }
    for (int i = 0; wexts[i]; i++) {
        _snwprintf(wresolved, wcap, L"%ls%ls", wbase, wexts[i]);
        if (is_regular_win32_file(wresolved)) return 0;
    }
    _snwprintf(wresolved, wcap, L"%ls", wbase);
    if (exact) return 0;
    errno = (GetFileAttributesW(wbase) != INVALID_FILE_ATTRIBUTES) ? EACCES : ENOENT;
    return -1;
}

/* Win32 ファイル実在確認と種別 (バッチ / PE / shebang) の判定 */
static int resolve_win32_executable_file(const char *pathname, wchar_t *wresolved, int wcap,
                                         int *out_is_batch, int *out_is_pe, char *shebang_line, size_t sb_cap) {
    *out_is_batch = 0;
    *out_is_pe = 0;
    shebang_line[0] = '\0';

    wchar_t wbase[WZSH_PATH_CHARS];
    int dfd = -1;
    if (wzsh_path_to_win32(pathname, wbase, WZSH_PATH_CHARS, &dfd) != WZSH_PATH_NORMAL) {
        errno = ENOENT;
        return -1;
    }
    if (!wbase[0] || wcslen(wbase) + 5 > (size_t)wcap) {
        errno = wbase[0] ? ENAMETOOLONG : wzsh_unusable_path_errno(pathname);
        return -1;
    }
    if (locate_executable(wbase, wresolved, wcap) != 0) return -1;

    size_t wlen = wcslen(wresolved);
    if (wlen > 4 && (_wcsicmp(wresolved + wlen - 4, L".cmd") == 0 ||
                     _wcsicmp(wresolved + wlen - 4, L".bat") == 0)) {
        *out_is_batch = 1;
        return 0;
    }

    /* 先頭バイトを読み取り PE (MZ) または Shebang (#!) を判定 */
    HANDLE hFile = CreateFileW(wresolved, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        /* winget などのストアアプリの別名は、中身を読めないが起動はできる */
        if (wzsh_is_app_exec_link(wresolved)) {
            *out_is_pe = 1;
            return 0;
        }
        wzsh_win32_err_to_errno(err);
        return -1;
    }
    char hdr[256] = {0};
    DWORD got = 0;
    ReadFile(hFile, hdr, sizeof(hdr) - 1, &got, NULL);
    CloseHandle(hFile);

    if (got >= 2 && hdr[0] == 'M' && hdr[1] == 'Z') {
        *out_is_pe = 1;
        return 0;
    }
    if (wlen > 4 && (_wcsicmp(wresolved + wlen - 4, L".exe") == 0 ||
                     _wcsicmp(wresolved + wlen - 4, L".com") == 0)) {
        *out_is_pe = 1;
        return 0;
    }
    if (got >= 2 && hdr[0] == '#' && hdr[1] == '!') {
        size_t l = 0;
        for (DWORD i = 2; i < got && hdr[i] != '\n' && hdr[i] != '\r' && l + 1 < sb_cap; i++) {
            shebang_line[l++] = hdr[i];
        }
        while (l > 0 && (shebang_line[l - 1] == ' ' || shebang_line[l - 1] == '\t')) l--;
        shebang_line[l] = '\0';
        return 0;
    }

    /* ENOEXEC を返すと、zsh は #! の無い台本とみなして中身を実行する。文書やデータでは、意図しない操作になる */
    errno = wzsh_is_document(wresolved) ? EACCES : ENOEXEC;
    return -1;
}

/* FD を Broker 渡し用のハンドル値 (またはコンソールセンチネル) へ変換する */
static uint64_t encode_fd_for_broker(int fd) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) return 0;
    if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN) {
        return WZSH_CONSOLE_IN_SENTINEL;
    }
    if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_OUT) {
        return WZSH_CONSOLE_OUT_SENTINEL;
    }
    HANDLE h = fd == 1 || fd == 2 ? wzsh_fd_write_handle(fd) : wzsh_fd_get_handle(fd);
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    return (uint64_t)(uintptr_t)h;
}

/* envp 配列から特定キーの値を取得する */
static const char *find_in_envp(char *const envp[], const char *key) {
    size_t klen = strlen(key);
    if (envp) {
        for (int i = 0; envp[i]; i++) {
            if (_strnicmp(envp[i], key, klen) == 0 && envp[i][klen] == '=') {
                return envp[i] + klen + 1;
            }
        }
    }
    return envp ? NULL : getenv(key);
}

/* env -S の文字列に含まれる ${NAME} を展開して out へ追記し、読み終えた位置を返す。書式の誤りなら NULL */
static const char *append_env_reference(const char *p, char **out, size_t *cap_left) {
    const char *end = strchr(p, '}');
    if (p[1] != '{' || !end || end == p + 2) return NULL;
    char name[256];
    size_t nlen = (size_t)(end - p - 2);
    if (nlen >= sizeof(name)) return NULL;
    memcpy(name, p + 2, nlen);
    name[nlen] = '\0';
    const char *value = getenv(name);
    size_t vlen = value ? strlen(value) : 0;
    if (vlen >= *cap_left) return NULL;
    if (vlen) memcpy(*out, value, vlen);
    *out += vlen;
    *cap_left -= vlen;
    return end + 1;
}

/* p が、未定義の変数を参照する正しい形の ${NAME} なら、その直後の位置を返す。それ以外は NULL */
static const char *skip_unset_env_reference(const char *p) {
    char name[256];
    const char *end = strchr(p, '}');
    if (p[0] != '$' || p[1] != '{' || !end || end == p + 2 || (size_t)(end - p - 2) >= sizeof(name)) return NULL;
    snprintf(name, sizeof(name), "%.*s", (int)(end - p - 2), p + 2);
    return getenv(name) ? NULL : end + 1;
}

/* env -S のバックスラッシュ表記が表す文字を返す。定義されていなければ -1 */
static int env_split_escape(char c) {
    switch (c) {
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'v': return '\v';
    case '#': case '$': case '"': case '\'': case '\\': return c;
    default:  return -1;
    }
}

#define ENV_SPLIT_CAP 32768

/*
 * env -S の文字列を、GNU env の規則 (引用符、バックスラッシュ、${NAME}) で単語へ分ける。
 * buf は ENV_SPLIT_CAP バイト、words は単語の先頭を受け取る。戻り値は単語数、書式の誤りなら -1。
 */
static int split_env_string(const char *p, char *buf, char **words, int max_words) {
    char *out = buf;
    size_t left = ENV_SPLIT_CAP - 1;
    int n = 0, in_word = 0;
    char quote = 0;
    while (*p) {
        if (left < 2) return -1;
        int escaped_space = p[0] == '\\' && p[1] == '_';
        if (!quote && (escaped_space || strchr(" \t\n\v\f\r", *p))) {
            if (in_word) { *out++ = '\0'; left--; }
            in_word = 0;
            p += escaped_space ? 2 : 1;
            continue;
        }
        if (!in_word) {
            if (*p == '#') break;
            if (p[0] == '\\' && p[1] == 'c') break;
            /* 引用符の外にある未定義の変数だけでは、空の引数を作らない */
            const char *after = skip_unset_env_reference(p);
            if (after) { p = after; continue; }
            if (n >= max_words) return -1;
            words[n++] = out;
            in_word = 1;
        }
        if (*p == quote || (!quote && (*p == '\'' || *p == '"'))) {
            quote = quote ? 0 : *p;
            p++;
        } else if (*p == '\\' && quote == '\'' && p[1] != '\\' && p[1] != '\'') {
            *out++ = *p++;
            left--;
        } else if (*p == '\\') {
            if (p[1] == 'c' && !quote) break;
            int c = p[1] == '_' ? ' ' : env_split_escape(p[1]);
            if (c < 0) return -1;
            *out++ = (char)c;
            left--;
            p += 2;
        } else if (*p == '$' && quote != '\'') {
            p = append_env_reference(p, &out, &left);
            if (!p) return -1;
        } else {
            *out++ = *p++;
            left--;
        }
    }
    *out = '\0';
    return quote ? -1 : n;
}

/*
 * env の -S (1 つの引数を単語へ分割する) を展開した引数列を返す。-S が無ければ argv をそのまま返す。
 * シバンは解釈系の後ろを 1 つの引数として渡すため、"#!/usr/bin/env -S python -u" はこの形で届く。
 * 書式の誤りなら NULL を返す。展開した場合の戻り値は 1 つの領域であり、free() で解放する。
 */
static char **expand_env_split(char *const argv[]) {
    if (!argv[1] || strncmp(argv[1], "-S", 2) != 0) return (char **)argv;
    const char *text = argv[1][2] ? argv[1] + 2 : argv[2];
    int rest = argv[1][2] ? 2 : 3;
    if (!text) return NULL;
    int argc = rest;
    while (argv[argc]) argc++;
    int max_words = (int)(strlen(text) / 2) + 1;
    size_t slots = (size_t)(argc + max_words + 2);
    char **out = (char **)calloc(1, slots * sizeof(char *) + ENV_SPLIT_CAP);
    if (!out) return NULL;
    int n = split_env_string(text, (char *)(out + slots), out + 1, max_words);
    if (n < 0) {
        free(out);
        return NULL;
    }
    out[0] = argv[0];
    n++;
    for (int i = rest; i < argc; i++) out[n++] = argv[i];
    return out;
}

/* env の引数を解釈した結果 */
typedef struct {
    int clear_env;      /* -i */
    int first_assign;   /* NAME=VALUE の並びの先頭 */
    int first_command;  /* 実行するコマンドの位置 (無ければ終端) */
} env_args_t;

/* 内蔵の env が扱える引数だけで書かれているか調べ、位置を out へ書き出す。扱えなければ -1 を返す */
static int parse_env_args(char *const argv[], env_args_t *out) {
    int i = 1;
    out->clear_env = 0;
    for (; argv[i] && argv[i][0] == '-'; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "-") == 0) {
            out->clear_env = 1;
        } else if (strncmp(argv[i], "-u", 2) != 0 || (!argv[i][2] && !argv[++i])) {
            return -1;
        }
    }
    out->first_assign = i;
    while (argv[i] && strchr(argv[i], '=')) i++;
    out->first_command = i;
    return 0;
}

/* envp 形式の配列から、name (長さ nlen) の変数を取り除く */
static void remove_env_entry(char **env, const char *name, size_t nlen) {
    int n = 0;
    for (int i = 0; env[i]; i++) {
        if (strncmp(env[i], name, nlen) != 0 || env[i][nlen] != '=') env[n++] = env[i];
    }
    env[n] = NULL;
}

/* env の指定 (-i、-u、NAME=VALUE) を envp へ適用した新しい配列を返す。文字列は元の配列と共有する */
static char **build_env_for_command(char *const argv[], char *const envp[], const env_args_t *args) {
    int inherited = 0;
    while (envp && envp[inherited]) inherited++;
    int assigned = args->first_command - args->first_assign;
    char **env = (char **)calloc((size_t)(inherited + assigned + 1), sizeof(char *));
    if (!env) return NULL;
    if (!args->clear_env && inherited) memcpy(env, envp, (size_t)inherited * sizeof(char *));
    for (int i = 1; i < args->first_assign; i++) {
        if (strncmp(argv[i], "-u", 2) != 0) continue;
        const char *name = argv[i][2] ? argv[i] + 2 : argv[++i];
        remove_env_entry(env, name, strlen(name));
    }
    for (int i = args->first_assign; i < args->first_command; i++) {
        /* 同名の変数を残すと、Windows では先に並んだ古い値が使われる */
        remove_env_entry(env, argv[i], (size_t)(strchr(argv[i], '=') - argv[i]));
        int n = 0;
        while (env[n]) n++;
        env[n] = argv[i];
    }
    return env;
}

/* 内蔵の env がコマンドを起動できなかった理由を、GNU env と同じ形で示して終わる */
static void __attribute__((noreturn)) exit_env_failure(const char *command, int err) {
    /* 作業場所が長すぎるときは、断った側 (shim_long_cwd.c) が理由を示している */
    int refused = err == ENAMETOOLONG && wzsh_cwd_is_too_long();
    if (!refused) fprintf(stderr, "env: '%s': %s\n", command, wzsh_strerror(err));
    wzsh_exit(err == ENOENT || refused ? 127 : 126);
}

/*
 * 内蔵の env: 環境変数を調整し、コマンドへ置き換わる。扱えない指定なら EINVAL で戻る。
 * コマンドを起動できないとき、is_final が真なら理由を示して終わり、偽なら errno を設定して戻る。
 */
static int exec_builtin_env(char *const argv_in[], char *const envp[], int from_shebang, int is_final) {
    char **argv = expand_env_split(argv_in);
    env_args_t args;
    if (!argv || parse_env_args(argv, &args) != 0) {
        if (argv && argv != (char **)argv_in) free(argv);
        errno = EINVAL;
        return -1;
    }
    char **new_env = build_env_for_command(argv, envp, &args);
    char *const *command = argv + args.first_command;
    int rc = -1;
    if (!new_env) {
        errno = ENOMEM;
    } else if (!*command) {
        for (int i = 0; new_env[i]; i++) printf("%s\n", new_env[i]);
        wzsh_exit(0);
    } else {
        char target[WZSH_PATH_BYTES];
        const char *path_val = find_in_envp(new_env, "PATH");
        int found = from_shebang ? find_script_interpreter(*command, path_val, target, sizeof(target))
                                 : search_command_in_path(*command, path_val, 0, target, sizeof(target));
        if (found == 0) {
            rc = wzsh_execve(target, command, new_env);
        } else {
            errno = ENOENT;
        }
    }
    int saved_errno = errno;
    if (is_final) exit_env_failure(*command ? *command : "env", saved_errno);
    free(new_env);
    if (argv != (char **)argv_in) free(argv);
    errno = saved_errno;
    return rc;
}

static int execve_depth(const char *pathname, char *const argv[], char *const envp[], int depth);

/* /usr/bin/env の実行。内蔵の env が扱えない指定は、PATH にある env へ渡す */
static int exec_env(char *const argv[], char *const envp[], int depth) {
    char external[WZSH_PATH_BYTES];
    exec_builtin_env(argv, envp, depth > 0, 1);
    if (search_command_in_path("env", find_in_envp(envp, "PATH"), 0, external, sizeof(external)) == 0) {
        return execve_depth(external, argv, envp, depth + 1);
    }
    fprintf(stderr, "env: unsupported option or invalid syntax (only -i, -u, -S and -- are available)\n");
    wzsh_exit(125);
}

/*
 * 外部の env コマンドへの呼び出しを、内蔵の env で代行できるか判定する。
 * PATH=... を引数で渡すと、MSYS 製は "C:" のコロンで、ネイティブ製は ':' 区切りで解釈を誤る。
 * 代行すれば、環境ブロックを作る時点で正しい形へ変換される。扱えない指定は本来の env に任せる。
 */
static int can_replace_external_env(const char *pathname, char *const argv[]) {
    const char *leaf = pathname;
    for (const char *p = pathname; *p; p++) if (*p == '/' || *p == '\\') leaf = p + 1;
    if (_stricmp(leaf, "env") != 0 && _stricmp(leaf, "env.exe") != 0) return 0;
    env_args_t args;
    if (parse_env_args(argv, &args) != 0 || !argv[args.first_command]) return 0;
    for (int i = args.first_assign; i < args.first_command; i++) {
        if (strncmp(argv[i], "PATH=", 5) == 0) return 1;
    }
    return 0;
}

/*
 * 引数に含まれるプロセス置換のパス (//./pipe/...) を \\.\pipe\... の綴りへ改める。
 * MSYS 製のプログラム (Git for Windows 付属の diff や cat など) は後者でしか名前付きパイプを開けない。
 */
static void backslash_procsubst_paths(wchar_t *arg) {
    static const wchar_t prefix[] = L"" WZSH_PROCSUBST_PREFIX;
    for (wchar_t *p = wcsstr(arg, prefix); p; p = wcsstr(p + 1, prefix)) {
        for (size_t i = 0; prefix[i]; i++) if (p[i] == L'/') p[i] = L'\\';
    }
}

/*
 * 外部プログラム向けに、相手が理解できない仮想パス引数 (/tmp/..., /dev/null, /dev/fd/N) を実パスへ変換する。
 * MSYS 製は自前の /dev/null を持ち、NUL を渡すと同じ名前の普通のファイルを作るため、/dev/null は変換しない。
 * maps_drive が真なら、/c/... の形のパスも変換する (shim_drive_arg.c)。戻り値は free() で解放する。
 */
static wchar_t *translate_arg(const char *arg, int is_shell, wzsh_exe_kind_t kind, int maps_drive, int use_backslash) {
    int is_null = kind == WZSH_EXE_NATIVE && strcmp(arg, "/dev/null") == 0;
    int is_path = strcmp(arg, "/tmp") == 0 || strncmp(arg, "/tmp/", 5) == 0 || (maps_drive && wzsh_is_drive_arg(arg));
    if (is_shell) return wzsh_utf8_dup_wide(arg);
    wchar_t *fd_name;
    if (wzsh_translate_fd_arg(arg, kind, use_backslash, &fd_name) != 0 || fd_name) return fd_name;
    if (wzsh_is_clipboard_path(arg)) {
        wchar_t *file = wzsh_clipboard_make_arg(arg);
        if (file && !use_backslash) {
            for (wchar_t *p = file; *p; p++) if (*p == L'\\') *p = L'/';
        }
        return file;
    }
    if (!is_null && !is_path) {
        wchar_t *plain = wzsh_utf8_dup_wide(arg);
        if (plain) backslash_procsubst_paths(plain);
        return plain;
    }
    size_t cap = strlen(arg) + MAX_PATH + 2;
    wchar_t *out = (wchar_t *)malloc(cap * sizeof(wchar_t));
    if (!out) return NULL;
    int dfd = -1;
    wzsh_path_to_win32_as_is(arg, out, (int)cap, &dfd);
    if (is_path && !use_backslash) {
        for (wchar_t *p = out; *p; p++) if (*p == L'\\') *p = L'/';
    }
    return out;
}

/* 相手が理解できない書き方 (/c/... や /tmp/...) の arg0 が、起動する wapp を指すなら、その Win32 のパスを返す。違えば NULL */
static wchar_t *native_argv0(const wchar_t *wapp, const char *arg0) {
    if (arg0[0] != '/') return NULL;
    wchar_t *path = (wchar_t *)malloc(WZSH_PATH_CHARS * sizeof(wchar_t));
    if (!path) return NULL;
    int dfd = -1;
    wzsh_path_to_win32_as_is(arg0, path, WZSH_PATH_CHARS, &dfd);
    size_t len = wcslen(path);
    /* 拡張子は省いて書ける */
    if (len && _wcsnicmp(path, wapp, len) == 0 && (!wapp[len] || wapp[len] == L'.')) return path;
    free(path);
    return NULL;
}

/*
 * argv[0] を決定する。cmd.exe 等はコマンドライン先頭のパスに含まれる '/' もスイッチと解釈するため、
 * 外部プログラムへ渡すときだけ '\\' 区切りへ直す。空なら実行ファイルのパスで代用する。
 * argv[0] から自分の場所を求めるプログラム (python など) のため、/c/... は C:\... に直す。
 * exec -a などで付けた、実行ファイルを指さない名前は変えない。
 */
static wchar_t *make_argv0(const wchar_t *wapp, const char *arg0, int is_shell) {
    if (!arg0 || (!arg0[0] && !is_shell)) return _wcsdup(wapp);
    wchar_t *w = is_shell ? NULL : native_argv0(wapp, arg0);
    if (w) return w;
    w = wzsh_utf8_dup_wide(arg0);
    for (wchar_t *p = w; p && *p && !is_shell; p++) {
        if (*p == L'/') *p = L'\\';
    }
    return w;
}

/* パスの最後の要素が name であるか */
static int has_leaf(const wchar_t *path, const wchar_t *name) {
    const wchar_t *leaf = wcsrchr(path, L'\\');
    return _wcsicmp(leaf ? leaf + 1 : path, name) == 0;
}

/*
 * コマンドラインを argv へ分解せず、書かれたまま解釈するプログラムか判定する。
 * cmd.exe の "for %i in (*)" や wsl.exe の "~" は、引用符が付くと意味が変わる。
 */
static int reads_raw_cmdline(const wchar_t *wapp) {
    return has_leaf(wapp, L"cmd.exe") || has_leaf(wapp, L"wsl.exe") || is_wsl_launcher(wapp);
}

/*
 * cmd.exe の /c か /k の後ろに、コマンドが 1 つの引数で書かれていれば、その位置を返す。それ以外は 0 を返す。
 * コマンドが複数の引数に分かれていれば、それぞれは cmd.exe が起動するプログラムへの引数である。
 */
static int find_cmd_command(const wchar_t *wapp, char *const argv[]) {
    if (!has_leaf(wapp, L"cmd.exe") || !argv[0]) return 0;
    for (int i = 1; argv[i] && argv[i][0] == '/'; i++) {
        /* "/d/c" のように、続けて書いた形もある */
        const char *last = strrchr(argv[i], '/');
        if (_stricmp(last, "/c") != 0 && _stricmp(last, "/k") != 0) continue;
        return argv[i + 1] && !argv[i + 2] ? i + 1 : 0;
    }
    return 0;
}

/*
 * 出力を MSYS / Cygwin 製の子にも書かせる、Windows 製のプログラムか判定する。
 * git は、フックやエイリアスを付属の MSYS 製の sh で動かす。
 */
static int runs_msys_children(const wchar_t *wapp) {
    return has_leaf(wapp, L"git.exe");
}

/* PE 実行ファイル用のコマンドラインを組み立てる */
static int build_pe_cmdline(wstr_t *w, const wchar_t *wapp, char *const argv[], int is_shell, wzsh_exe_kind_t kind) {
    int raw = reads_raw_cmdline(wapp);
    int command = find_cmd_command(wapp, argv);
    /* cmd.exe は '/' をスイッチと読み、WSL は /c/... を Linux の中のパスとみなす */
    int maps_drive = kind == WZSH_EXE_NATIVE && !raw;
    errno = ENOMEM;
    wchar_t *arg = make_argv0(wapp, argv[0], is_shell);
    for (int i = 0; arg; ) {
        if (command && i == command) wstr_put_cmd_command(w, arg);
        else wstr_put_arg(w, arg, !raw && arg_needs_guard(arg), kind != WZSH_EXE_NATIVE);
        free(arg);
        if (!argv[0] || !argv[++i]) return 0;
        wstr_putc(w, L' ');
        errno = ENOMEM;
        arg = translate_arg(argv[i], is_shell, kind, maps_drive, 0);
    }
    return -1;
}

/* バッチファイル用に cmd.exe のコマンドラインを組み立てる */
static int build_batch_cmdline(wstr_t *w, const wchar_t *comspec, const wchar_t *wapp, char *const argv[]) {
    wstr_putc(w, L'"');
    wstr_puts(w, comspec);
    wstr_puts(w, L"\" /e:ON /v:OFF /d /s /c \"");
    wstr_put_batch_path(w, wapp);
    for (int i = 1; argv[0] && argv[i]; i++) {
        errno = ENOMEM;
        wchar_t *arg = translate_arg(argv[i], 0, WZSH_EXE_NATIVE, 1, 1);
        if (!arg) return -1;
        wstr_putc(w, L' ');
        int rc = wstr_put_batch_arg(w, arg);
        free(arg);
        if (rc != 0) { errno = EINVAL; return -1; }
    }
    wstr_putc(w, L'"');
    return 0;
}

/* 停止状態で起動したプロセス。resume_spawned() で走らせる */
typedef struct {
    HANDLE pipe;                    /* 走らせたことを Broker へ伝える接続 */
    HANDLE process;
    HANDLE job;
    DWORD pid;
} spawned_t;

typedef enum { SPAWN_OK, SPAWN_FAILED, SPAWN_BROKER_LOST } spawn_result_t;

/* 応答を受け取ったことを伝え、Job の寿命が Broker から切り離されるのを待つ */
static int wait_until_ready(HANDLE hPipe, wzsh_broker_ready_t *ready) {
    DWORD n = 0;
    return WriteFile(hPipe, "", 1, &n, NULL) &&
           ReadFile(hPipe, ready, sizeof(*ready), &n, NULL) && n == sizeof(*ready);
}

/* 接続 1 本で起動を依頼する。SPAWN_FAILED のときは errno を設定する */
static spawn_result_t try_spawn(HANDLE hPipe, const wzsh_broker_req_hdr_t *hdr, const wchar_t *cmdline,
                                const wchar_t *env_blk, spawned_t *out) {
    DWORD n = 0;
    wzsh_broker_resp_t resp = {0};
    wzsh_broker_ready_t ready = {0};
    BOOL ok = WriteFile(hPipe, hdr, sizeof(*hdr), &n, NULL) &&
              WriteFile(hPipe, cmdline, hdr->cmdline_len * sizeof(wchar_t), &n, NULL) &&
              WriteFile(hPipe, env_blk, hdr->env_wchars * sizeof(wchar_t), &n, NULL) &&
              ReadFile(hPipe, &resp, sizeof(resp), &n, NULL) && n == sizeof(resp);
    if (!ok) return SPAWN_BROKER_LOST;
    if (resp.win32_err != 0) {
        wzsh_win32_err_to_errno(resp.win32_err);
        return SPAWN_FAILED;
    }
    HANDLE process = (HANDLE)(uintptr_t)resp.h_process_in_requester;
    if (!wait_until_ready(hPipe, &ready)) {
        TerminateProcess(process, 1);
        CloseHandle(process);
        return SPAWN_BROKER_LOST;
    }
    *out = (spawned_t){ hPipe, process, (HANDLE)(uintptr_t)ready.h_job_in_requester, resp.child_pid };
    return SPAWN_OK;
}

/*
 * Broker に起動を依頼し、停止状態のプロセスを受け取る。途中で Broker が落ちた場合は、
 * まだ何も実行されていないため、起動し直された Broker へ依頼し直す。失敗時は errno を設定して -1 を返す。
 */
static int request_spawn(const wzsh_broker_req_hdr_t *hdr, const wchar_t *cmdline, const wchar_t *env_blk,
                         spawned_t *out) {
    for (int i = 0; i < WZSH_BROKER_TRIES; i++) {
        HANDLE hPipe = wzsh_broker_connect();
        if (hPipe == INVALID_HANDLE_VALUE) break;
        spawn_result_t result = try_spawn(hPipe, hdr, cmdline, env_blk, out);
        if (result == SPAWN_OK) return 0;
        CloseHandle(hPipe);
        if (result == SPAWN_FAILED) return -1;
        wzsh_broker_wait_lost();
    }
    errno = EAGAIN;
    return -1;
}

/* 停止状態のプロセスを走らせ、Broker へ伝える */
static void resume_spawned(const spawned_t *s) {
    DWORD n = 0;
    g_NtResumeProcess(s->process);
    WriteFile(s->pipe, "", 1, &n, NULL);
    CloseHandle(s->pipe);
}

/*
 * 起動した側と寿命を共にしないプロセスの Job の識別子。exec ラッパの識別子 (実在の PID) とも、先に起動したものとも
 * 重ならない値にする。同じ値だと、登録し直すときに先の Job が閉じる。PID は 4 の倍数であるため、4 で割っても重ならない。
 */
static DWORD next_helper_job_key(void) {
    static unsigned s_serial;
    return WZSH_HELPER_JOB_KEY | (((g_real_pid / 4) << 8 | (s_serial++ & 0xff)) & ~WZSH_HELPER_JOB_KEY);
}

/*
 * 互換層の補助プロセス (zsh.exe --winzsh-...) を、標準入出力だけを渡して起動する。
 * 端末の Ctrl-C の対象にも、ジョブ制御の対象にもしない。失敗時は NULL と errno を返す。
 */
HANDLE wzsh_spawn_helper(wchar_t *cmdline, HANDLE hIn, HANDLE hOut) {
    wzsh_broker_req_hdr_t *hdr = (wzsh_broker_req_hdr_t *)calloc(1, sizeof(*hdr));
    spawned_t spawned = {0};
    wzsh_env_extra_t extra = {0};
    wchar_t *long_cwd = hdr ? wzsh_choose_spawn_cwd(hdr->cwd, MAX_PATH) : NULL;
    extra.handoff_cwd = long_cwd;
    uint32_t env_wchars = 0;
    wchar_t *env_blk = wzsh_build_env_block(environ, &extra, &env_wchars);
    int refused = long_cwd && !wzsh_is_own_program(g_self_exe_w);
    free(long_cwd);
    if (refused) errno = ENAMETOOLONG;
    if (hdr && env_blk && !refused) {
        hdr->op = WZSH_BROKER_REQ_SPAWN;
        hdr->requester_pid = g_real_pid;
        hdr->job_key = next_helper_job_key();
        hdr->new_group = 1;
        hdr->h_stdin = (uint64_t)(uintptr_t)hIn;
        hdr->h_stdout = (uint64_t)(uintptr_t)hOut;
        wcscpy(hdr->app_path, g_self_exe_w);
        hdr->cmdline_len = (uint32_t)wcslen(cmdline);
        hdr->env_wchars = env_wchars;
        if (request_spawn(hdr, cmdline, env_blk, &spawned) == 0) resume_spawned(&spawned);
        if (spawned.job) CloseHandle(spawned.job);
    }
    int saved = errno;
    free(env_blk);
    free(hdr);
    errno = saved;
    return spawned.process;
}

/*
 * パイプの相手に EOF / SIGPIPE が即座に伝わるよう、待つ側の FD をすべて閉じる。例外は次の 3 つである。
 * クリップボードを使う場合は、終了後の反映とその失敗の報告に要る FD を残す。
 * ソケットは、外部プログラムが最後の持ち主として終了すると接続が RST で切れるため、
 * プログラムの終了まで持ち続け、自身の終了処理 (wzsh_socket_close_all) で閉じる。
 * 両用で開いた FIFO (cmd <>p) は、外部プログラムへ片方の端しか渡せない。もう片方を代わりに持ち続けないと、
 * 書き手がまだ来ていないのに、読み取りが終わりになる。子の zsh (runs_shell) には両端が渡る。
 */
void wzsh_close_fds_while_waiting(int runs_shell) {
    int keep_stderr = wzsh_clipboard_has_writer() || wzsh_clipboard_has_args();
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (wzsh_clipboard_is_writer(fd) || (fd == 2 && keep_stderr)) continue;
        int keep = (g_fd_meta[fd].type == WZSH_FD_SOCKET || (g_fd_meta[fd].fifo_write && !runs_shell)) && !g_fd_meta[fd].cloexec;
        if (g_fd_meta[fd].type != WZSH_FD_NONE && !keep) wzsh_close(fd);
    }
}

/*
 * 外部プログラムを終わらせたシグナルを記録し、終了コードに反映して返す。limit_sig は、資源制限を超えたときのシグナルである。
 * 制御イベントによる終了コードはどれも同じであるため、最後に届けたシグナルで終わったものとする。
 */
static DWORD settle_program_exit(wzsh_proc_slot_t *slot, DWORD exit_code, int limit_sig) {
    int sig = limit_sig;
    if (!g_shm) return sig ? 128 + (DWORD)sig : exit_code;
    wzsh_shm_lock();
    int known = slot && slot->pid == g_my_pid;
    if (!sig && known && !slot->term_sig && exit_code == EXIT_BY_CONSOLE_EVENT) sig = slot->notified_sig;
    if (sig && known) slot->term_sig = sig;
    wzsh_shm_unlock();
    return sig ? 128 + (DWORD)sig : exit_code;
}

/* 以後に起動する外部プログラムの子が、Job から抜け出すことを禁じるか。fork した子と、exec 先の win-zsh にも引き継ぐ */
static uint32_t s_contain_programs;

void wzsh_contain_programs(void) {
    s_contain_programs = 1;
}

/*
 * 外部プロセスを走らせ、その終了をもって自身も終了する (Win32 には exec が無いため、
 * クローンされた zsh 自身がラッパとして残り、PID と終了状態を代表する)。
 */
static void __attribute__((noreturn)) run_as_exec_wrapper(const spawned_t *spawned, const wzsh_broker_req_hdr_t *hdr,
                                                          wzsh_fd_type_t feed_type, HANDLE hFeed) {
    HANDLE hChild = spawned->process;
    /* 停止状態の子が動き出す前に対応関係を公開する。zsh が起動した場合はこの値で自分のスロットを見つける */
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_my_pid);
    if (slot) {
        slot->win32_exec_pid = spawned->pid;
        slot->wrapper_pid = g_real_pid;
        slot->exec_job = (uint64_t)(uintptr_t)spawned->job;
        slot->exec_new_group = (int)hdr->new_group;
        slot->interrupted_at = 0;
        slot->held_sigs = 0;
        slot->notified_sig = 0;
        slot->exec_is_shell = 0;
        slot->caught_sigs = 0;
        /* 入力待ちの間に動いたトラップからの exec では、待ち終えた記録が付かない */
        slot->terminal_reads = 0;
        slot->suspended_pid = 0;
        if (s_contain_programs) InterlockedOr(&slot->flags, WZSH_FLAG_CONTAINS);
        wzsh_limits_export(slot);
    }
    uint64_t pending = slot ? slot->pending_sigs & ~slot->ignored_sigs : 0;
    wzsh_shm_unlock();
    /* 起動処理中に届いていたシグナルは、置き換わった後のプログラムへ改めて配送する */
    for (int sig = 1; sig < NSIG; sig++) {
        if (((pending >> sig) & 1ULL) && sig != SIGCHLD) wzsh_kill((pid_t)g_my_pid, sig);
    }

    wzsh_mark_job_shell(0);
    wzsh_lock_keep_for_exec();
    wzsh_close_fds_while_waiting(_wcsicmp(hdr->app_path, g_self_exe_w) == 0);

    wzsh_stack_release_unused();
    resume_spawned(spawned);
    WZSH_TRACE("exec-start", "win32_pid=%lu", (unsigned long)GetProcessId(hChild));
    if (hFeed) wzsh_device_feed_run(feed_type, hFeed, hChild);
    HANDLE hWhole = hdr->contained ? spawned->job : NULL;
    int limit_sig = wzsh_limits_wait_child(hChild, hWhole, hdr->cpu_limit_100ns);
    wzsh_finish_fd_args();
    DWORD exit_code = 0;
    GetExitCodeProcess(hChild, &exit_code);
    WZSH_TRACE("exec-end", "win32_pid=%lu win32_code=0x%lx", (unsigned long)GetProcessId(hChild), (unsigned long)exit_code);
    exit_code = settle_program_exit(slot, exit_code, limit_sig);
    wzsh_usage_t usage;
    wzsh_usage_of_program(hChild, spawned->job, &usage);
    wzsh_usage_add(&g_children_usage, &usage);
    wzsh_interrupt_note_program_end(hChild, spawned->job, hdr->app_path);
    CloseHandle(hChild);
    exit_with_code(exit_code);
}

/* 起動するプログラムを絶対パスで書き込む。CreateProcessW は 260 文字以上のパスを "\\\\?\\" 付きでしか受け取らない */
static void set_app_path(wzsh_broker_req_hdr_t *hdr, const wchar_t *app) {
    enum { PREFIX = 4 };
    DWORD len = GetFullPathNameW(app, WZSH_PATH_CHARS - PREFIX, hdr->app_path, NULL);
    if (len == 0 || len >= WZSH_PATH_CHARS - PREFIX) {
        wcsncpy(hdr->app_path, app, WZSH_PATH_CHARS - 1);
    } else if (len >= MAX_PATH && hdr->app_path[1] == L':') {
        wmemmove(hdr->app_path + PREFIX, hdr->app_path, len + 1);
        wmemcpy(hdr->app_path, L"\\\\?\\", PREFIX);
    }
}

/* 起動要求ヘッダを現在の FD・シグナル状態から組み立てる。作業場所は呼び出し元が決める */
static void fill_spawn_request(wzsh_broker_req_hdr_t *hdr, const wchar_t *app) {
    ZeroMemory(hdr, sizeof(*hdr));
    hdr->op = WZSH_BROKER_REQ_SPAWN;
    hdr->requester_pid = g_real_pid;
    hdr->job_key = g_my_pid;
    /*
     * 端末の Ctrl-C はコンソールの全プロセスへ届く。フォアグラウンドでないジョブと、
     * SIGINT を無視するよう設定された非対話シェルの `cmd &` は、別グループにして保護する。
     */
    int sigint_ignored = g_my_slot && ((g_my_slot->ignored_sigs >> SIGINT) & 1ULL);
    int background = g_ctty != WZSH_CTTY_CONSOLE;
    if (!background) background = g_shm->fg_pgid != 0 && g_shm->fg_pgid != (DWORD)wzsh_getpgrp();
    hdr->new_group = (background || sigint_ignored) ? 1U : 0U;
    hdr->console_lost = g_shm->console_closing ? 1U : 0U;
    hdr->h_stdin  = encode_fd_for_broker(0);
    hdr->h_stdout = encode_fd_for_broker(1);
    hdr->h_stderr = encode_fd_for_broker(2);
    /* Broker の作業フォルダは要求元と異なるため、相対パス (./tool など) は絶対パスにして渡す */
    set_app_path(hdr, app);
    wzsh_limits_fill_spawn(hdr, _wcsicmp(app, g_self_exe_w) == 0);
    for (int fd = 3; fd < WZSH_MAX_FDS && hdr->extra_handle_count < WZSH_BROKER_MAX_HANDLES; fd++) {
        if (g_fd_meta[fd].type == WZSH_FD_NONE || g_fd_meta[fd].cloexec) continue;
        uint64_t hv = encode_fd_for_broker(fd);
        if (!hv) continue;
        hdr->extra_fds[hdr->extra_handle_count] = fd;
        hdr->extra_handles[hdr->extra_handle_count++] = hv;
    }
}

static HANDLE open_null_device(void) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    return CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
}

/*
 * 起動要求の中の、コンソールを指すハンドルを NUL に替える。新しいセッションからは、元の端末を使えない。
 * 閉じてある標準入出力も同じにする。空けておくと、新しい zsh が見えないコンソールを開いて使ってしまう。
 */
static void replace_console_handles(wzsh_broker_req_hdr_t *hdr, HANDLE null) {
    uint64_t *std[] = { &hdr->h_stdin, &hdr->h_stdout, &hdr->h_stderr };
    for (int i = 0; i < 3 + (int)hdr->extra_handle_count; i++) {
        uint64_t *h = i < 3 ? std[i] : &hdr->extra_handles[i - 3];
        int closed = i < 3 && !*h;
        if (closed || *h == WZSH_CONSOLE_IN_SENTINEL || *h == WZSH_CONSOLE_OUT_SENTINEL) *h = (uint64_t)(uintptr_t)null;
    }
}

/*
 * 起動要求の中の、閉じてある標準入出力 (<&- など) を NUL に替える。空けておくと、起動した zsh は端末につなぎ直してしまう。
 * 替えたものがあれば、起動した後に閉じるハンドルを返す。
 */
static HANDLE fill_closed_stdio(wzsh_broker_req_hdr_t *hdr) {
    if (hdr->h_stdin && hdr->h_stdout && hdr->h_stderr) return NULL;
    HANDLE null = open_null_device();
    if (null == INVALID_HANDLE_VALUE) return NULL;
    uint64_t *std[] = { &hdr->h_stdin, &hdr->h_stdout, &hdr->h_stderr };
    for (int i = 0; i < 3; i++) {
        if (!*std[i]) *std[i] = (uint64_t)(uintptr_t)null;
    }
    return null;
}

/*
 * 自分と同じ zsh.exe を argv で起動し、端末からも今のセッションからも切り離して走らせる。
 * 失敗時は NULL と errno を返す。
 */
HANDLE wzsh_spawn_session(char *const argv[], DWORD *pid) {
    wzsh_broker_req_hdr_t hdr;
    wstr_t cmdline = {0};
    wzsh_env_extra_t extra = {0};
    spawned_t spawned = {0};
    uint32_t env_wchars = 0;
    if (build_pe_cmdline(&cmdline, g_self_exe_w, argv, 1, WZSH_EXE_NATIVE) != 0 || cmdline.len >= WZSH_CMDLINE_MAX) {
        free(cmdline.buf);
        errno = E2BIG;
        return NULL;
    }
    HANDLE null = open_null_device();
    if (null == INVALID_HANDLE_VALUE) {
        wzsh_win32_err_to_errno(GetLastError());
        free(cmdline.buf);
        return NULL;
    }
    wzsh_stdio_flush_before_fork();
    fill_spawn_request(&hdr, g_self_exe_w);
    replace_console_handles(&hdr, null);
    wzsh_append_give_to_shell(&hdr, 1);
    hdr.new_session = 1;
    hdr.job_key = next_helper_job_key();
    wchar_t *long_cwd = wzsh_choose_spawn_cwd(hdr.cwd, MAX_PATH);
    extra.handoff_cwd = long_cwd;
    wchar_t *env_blk = wzsh_build_env_block(environ, &extra, &env_wchars);
    free(long_cwd);
    hdr.cmdline_len = (uint32_t)cmdline.len;
    hdr.env_wchars = env_wchars;
    if (request_spawn(&hdr, cmdline.buf, env_blk, &spawned) == 0) resume_spawned(&spawned);
    int saved = errno;
    if (spawned.job) CloseHandle(spawned.job);
    CloseHandle(null);
    free(env_blk);
    free(cmdline.buf);
    errno = saved;
    *pid = spawned.pid;
    return spawned.process;
}

/* PowerShell スクリプトを起動するためのシバン相当の行を作る。PowerShell 7 が無ければ付属の 5.1 を使う */
static void use_powershell(char *line, size_t cap, const char *path_env) {
    char found[WZSH_PATH_BYTES];
    int has_pwsh = search_command_in_path("pwsh", path_env, 0, found, sizeof(found)) == 0;
    snprintf(line, cap, "/usr/bin/env -S %s -NoProfile -File", has_pwsh ? "pwsh" : "powershell");
}

/* execve() 実装: パス/PATHEXT/Shebang 解決 + Win32 Spawn Broker 起動 + 終了待機 */
static int execve_depth(const char *pathname, char *const argv[], char *const envp[], int depth) {
    if (!pathname || !argv || depth > 5) {
        errno = ELOOP;
        return -1;
    }

    /* /usr/bin/env または /bin/env の直接処理 */
    if (strcmp(pathname, "/usr/bin/env") == 0 || strcmp(pathname, "/bin/env") == 0) {
        return exec_env(argv, envp ? envp : environ, depth);
    }
    /* コマンドが見つからない場合などは、エラー表示を含めて本来の env に任せる */
    if (can_replace_external_env(pathname, argv)) exec_builtin_env(argv, envp ? envp : environ, 0, 0);

    wchar_t wapp[WZSH_PATH_CHARS];
    int is_batch = 0, is_pe = 0;
    char shebang[256];
    int resolved = resolve_win32_executable_file(pathname, wapp, WZSH_PATH_CHARS, &is_batch, &is_pe, shebang, sizeof(shebang));
    const wchar_t *ext = resolved == 0 || errno == ENOEXEC ? wcsrchr(wapp, L'.') : NULL;
    int is_ps1 = ext && _wcsicmp(ext, L".ps1") == 0 && !shebang[0];
    if (resolved != 0 && !is_ps1) return -1;

    /* PowerShell スクリプトは、シバンが無くても PowerShell に渡す */
    if (is_ps1) use_powershell(shebang, sizeof(shebang), find_in_envp(envp, "PATH"));

    /* Shebang (#!) スクリプトの再帰展開 */
    if (!is_pe && !is_batch && shebang[0]) {
        char *p = shebang;
        while (*p == ' ' || *p == '\t') p++;
        char *interp = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        char *opt_arg = NULL;
        if (*p) {
            *p++ = '\0';
            while (*p == ' ' || *p == '\t') p++;
            if (*p) opt_arg = p;
        }

        char resolved_interp[WZSH_PATH_BYTES];
        if (strcmp(interp, "/usr/bin/env") == 0 || strcmp(interp, "/bin/env") == 0) {
            strcpy(resolved_interp, "/usr/bin/env");
        } else if (find_script_interpreter(interp, find_in_envp(envp, "PATH"), resolved_interp, sizeof(resolved_interp)) != 0) {
            return -1;
        }

        char real_script_posix[WZSH_PATH_BYTES];
        wzsh_win32_to_posix_as_is(wapp, real_script_posix, sizeof(real_script_posix));

        int old_argc = 0;
        while (argv[old_argc]) old_argc++;
        char **new_argv = (char **)calloc((size_t)(old_argc + 4), sizeof(char *));
        int na = 0;
        new_argv[na++] = resolved_interp;
        if (opt_arg) new_argv[na++] = opt_arg;
        new_argv[na++] = real_script_posix;
        for (int i = 1; i < old_argc; i++) new_argv[na++] = argv[i];
        new_argv[na] = NULL;

        int rc = execve_depth(resolved_interp, new_argv, envp, depth + 1);
        free(new_argv);
        return rc;
    }

    wchar_t wexec_app[WZSH_PATH_CHARS];
    wstr_t cmdline = {0};
    wzsh_exe_kind_t kind = WZSH_EXE_NATIVE;
    int built;
    int too_long_cwd = wzsh_cwd_is_too_long();
    uint32_t contained = s_contain_programs;
    int is_shell = 0;
    wzsh_env_extra_t extra = {0};
    if (is_batch) {
        if (too_long_cwd) return wzsh_refuse_long_cwd();
        if (!GetEnvironmentVariableW(L"COMSPEC", wexec_app, WZSH_PATH_CHARS)) {
            wcscpy(wexec_app, L"C:\\Windows\\System32\\cmd.exe");
        }
        built = build_batch_cmdline(&cmdline, wexec_app, wapp, argv);
    } else {
        wcscpy(wexec_app, wapp);
        const wchar_t *leaf = wcsrchr(wapp, L'\\');
        is_shell = _wcsicmp(wapp, g_self_exe_w) == 0 || (leaf && _wcsicmp(leaf + 1, L"zsh.exe") == 0);
        if (!is_shell && !reads_raw_cmdline(wapp)) kind = wzsh_classify_executable(wapp);
        wzsh_note_fd_args(wapp, argv);
        char **wrapped = NULL;
        if (too_long_cwd && wzsh_is_own_program(wapp)) {
            wcscpy(wexec_app, g_self_exe_w);
        } else if (too_long_cwd) {
            wrapped = wzsh_wrap_for_long_cwd(wapp, argv, wexec_app, WZSH_PATH_CHARS, &extra);
            contained = 1;
            if (!wrapped) return -1;
            kind = WZSH_EXE_MSYS;
        }
        built = build_pe_cmdline(&cmdline, wexec_app, wrapped ? wrapped : argv, is_shell, kind);
        free(wrapped);
    }
    if (built != 0 || cmdline.len >= WZSH_CMDLINE_MAX) {
        /* 途中で切り詰めて別の意味のコマンドを実行しないよう、上限超過は明示的に失敗させる */
        int err = built == 0 ? E2BIG : errno;
        free(cmdline.buf);
        wzsh_finish_fd_args();
        errno = err;
        return -1;
    }

    wzsh_stdio_flush_before_fork();
    wzsh_broker_req_hdr_t hdr;
    fill_spawn_request(&hdr, wexec_app);
    HANDLE null = is_shell ? fill_closed_stdio(&hdr) : NULL;
    hdr.contained = contained;
    if (is_shell) wzsh_append_give_to_shell(&hdr, _wcsicmp(wexec_app, g_self_exe_w) == 0);
    else if (kind != WZSH_EXE_NATIVE || runs_msys_children(wexec_app)) wzsh_append_give_to_msys(&hdr);
    wzsh_fd_type_t feed_type = g_fd_meta[0].type;
    HANDLE hFeedRead = NULL;
    HANDLE hFeed = wzsh_is_device_type(feed_type) ? wzsh_device_feed_create(&hFeedRead) : NULL;
    if (hFeed) hdr.h_stdin = (uint64_t)(uintptr_t)hFeedRead;
    uint32_t env_wchars = 0;
    wchar_t *long_cwd = wzsh_choose_spawn_cwd(hdr.cwd, MAX_PATH);
    int to_self = _wcsicmp(hdr.app_path, g_self_exe_w) == 0;
    if (to_self) extra.handoff_cwd = long_cwd;
    if (to_self) wzsh_fifo_give_write_ends(&hdr);
    wchar_t *env_blk = wzsh_build_env_block(envp ? envp : environ, &extra, &env_wchars);
    free(long_cwd);
    hdr.cmdline_len = (uint32_t)cmdline.len;
    hdr.env_wchars = env_wchars;
    spawned_t spawned = {0};
    wzsh_console_prepare_for_program(to_self);
    wzsh_pty_hand_over();
    if (g_my_slot) {
        g_my_slot->exec_ignores_interrupt = kind != WZSH_EXE_NATIVE && feed_type != WZSH_FD_CONSOLE_IN;
    }
    int failed = request_spawn(&hdr, cmdline.buf, env_blk, &spawned);
    int saved_errno = errno;
    if (null) CloseHandle(null);
    free(cmdline.buf);
    free(env_blk);
    if (hFeed) CloseHandle(hFeedRead);
    if (failed) {
        if (hFeed) CloseHandle(hFeed);
        wzsh_finish_fd_args();
        errno = saved_errno;
        return -1;
    }
    run_as_exec_wrapper(&spawned, &hdr, feed_type, hFeed);
}

int wzsh_execve(const char *pathname, char *const argv[], char *const envp[]) {
    wzsh_console_return_input();
    if (g_trace_enabled) wzsh_trace_exec(pathname, argv);
    if (wzsh_was_refused(pathname, argv)) return -1;
    int rc = execve_depth(pathname, argv, envp, 0);
    wzsh_note_refused(pathname, argv);
    WZSH_TRACE("exec-failed", "error=\"%s\"", wzsh_strerror(errno));
    return rc;
}

/* waitpid マッチ判定ヘルパー */
static int match_wait_target(const wzsh_proc_slot_t *slot, pid_t target_pid) {
    if (!slot->in_use || slot->ppid != g_my_pid) return 0;
    if (target_pid == -1) return 1;
    if (target_pid > 0) return (pid_t)slot->pid == target_pid;
    if (target_pid == 0) return slot->pgid == g_my_pgid;
    return (pid_t)slot->pgid == -target_pid;
}

/* 直近に回収した子の使用量 (wait3 の rusage 用) */
static wzsh_usage_t s_last_usage;

/* 終了したスロットを回収し、使用量を累計へ移す（ロック保持前提） */
static void consume_exited_slot(wzsh_proc_slot_t *slot) {
    s_last_usage = slot->usage;
    wzsh_usage_add(&g_children_usage, &s_last_usage);
    InterlockedExchange(&slot->in_use, 0);
}

/* waitpid() 実装: 終了・一時停止 (WUNTRACED)・再開 (WCONTINUED) を捕捉する */
pid_t wzsh_waitpid(pid_t pid, int *status, int options) {
    if (!g_shm) {
        errno = ECHILD;
        return -1;
    }

    for (;;) {
        wzsh_reap_direct_children_nonblocking();

        int has_matching_child = 0;
        pid_t found_pid = 0;
        int encoded_status = 0;

        wzsh_shm_lock();
        for (int i = 0; i < g_shm->procs_used; i++) {
            wzsh_proc_slot_t *slot = &g_shm->procs[i];
            if (!match_wait_target(slot, pid)) continue;
            has_matching_child = 1;

            if (slot->state == WZSH_PROC_EXITED) {
                found_pid = (pid_t)slot->pid;
                encoded_status = (slot->exit_code & 0xff) << 8;
                consume_exited_slot(slot);
                break;
            }
            if (slot->state == WZSH_PROC_SIGNALED) {
                found_pid = (pid_t)slot->pid;
                encoded_status = (slot->term_sig & 0x7f);
                consume_exited_slot(slot);
                break;
            }
            if ((options & WUNTRACED) && slot->state == WZSH_PROC_STOPPED && !slot->stop_reported) {
                found_pid = (pid_t)slot->pid;
                encoded_status = ((slot->stop_sig & 0xff) << 8) | 0x7f;
                slot->stop_reported = 1;
                break;
            }
            if ((options & WCONTINUED) && slot->state == WZSH_PROC_RUNNING && !slot->cont_reported) {
                found_pid = (pid_t)slot->pid;
                encoded_status = 0xffff;
                slot->cont_reported = 1;
                break;
            }
        }
        wzsh_shm_unlock();

        if (found_pid > 0) {
            /* 終了済みなら直接追跡配列からも除去 */
            if (WIFEXITED(encoded_status) || WIFSIGNALED(encoded_status)) {
                s_last_waited = (DWORD)found_pid;
                wzsh_console_reset_after_child();
                for (int i = 0; i < g_children_used; i++) {
                    if (g_children[i].pid == (DWORD)found_pid) {
                        remember_reaped_child((DWORD)found_pid, g_children[i].hProcess);
                        forget_direct_child(i);
                    }
                }
            }
            if (status) *status = encoded_status;
            if (g_trace_enabled) wzsh_trace_wait(found_pid, encoded_status);
            return found_pid;
        }

        if (!has_matching_child) {
            errno = ECHILD;
            return -1;
        }

        if (options & WNOHANG) {
            return 0;
        }

        /* ブロッキング待機: シグナルイベントと直接子プロセス終了を同時監視 */
        HANDLE waits[64];
        DWORD wcnt = 0;
        if (g_my_sig_event) waits[wcnt++] = g_my_sig_event;
        for (int i = 0; i < g_children_used && wcnt < 64; i++) {
            if (g_children[i].pid != 0 && g_children[i].hProcess) {
                waits[wcnt++] = g_children[i].hProcess;
            }
        }
        WaitForMultipleObjects(wcnt, waits, FALSE, 25);
        if (wzsh_send_terminal_key_signal()) {
            continue;
        }
        if (wzsh_check_signals() > 0) {
            errno = EINTR;
            return -1;
        }
    }
}

pid_t wzsh_wait3(int *status, int options, struct rusage *rusage) {
    ZeroMemory(&s_last_usage, sizeof(s_last_usage));
    pid_t pid = wzsh_waitpid(-1, status, options);
    if (rusage) wzsh_usage_to_rusage(&s_last_usage, rusage);
    return pid;
}

pid_t wzsh_wait(int *status) {
    return wzsh_waitpid(-1, status, 0);
}

pid_t wzsh_getpid(void) {
    return (pid_t)g_my_pid;
}

pid_t wzsh_getppid(void) {
    return (pid_t)g_my_ppid;
}

pid_t wzsh_getpgrp(void) {
    /* 親が setpgid() で変更している場合があるため、共有メモリの値を正とする */
    if (g_my_slot && g_my_slot->in_use && g_my_slot->pid == g_my_pid) g_my_pgid = g_my_slot->pgid;
    return (pid_t)g_my_pgid;
}

int wzsh_setpgid(pid_t pid, pid_t pgid) {
    DWORD tpid = (pid == 0) ? g_my_pid : (DWORD)pid;
    DWORD tpgid = (pgid == 0) ? tpid : (DWORD)pgid;
    WZSH_TRACE("setpgid", "pid=%lu pgid=%lu", (unsigned long)tpid, (unsigned long)tpgid);
    if (tpid == g_my_pid) {
        g_my_pgid = tpgid;
    }
    if (g_shm) {
        wzsh_shm_lock();
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(tpid);
        if (slot) {
            if (tpid == g_my_pid && !g_is_forked_child && slot->pgid != tpgid) slot->left_pgid = slot->pgid;
            slot->pgid = tpgid;
        }
        wzsh_shm_unlock();
        if (!slot) {
            errno = ESRCH;
            return -1;
        }
        if (tpid == g_my_pid) wzsh_interrupt_after_join();
    }
    return 0;
}

int wzsh_setpgrp(void) {
    return wzsh_setpgid(0, 0);
}

pid_t wzsh_setsid(void) {
    if (wzsh_getpgrp() == (pid_t)g_my_pid) {
        errno = EPERM;
        return -1;
    }
    wzsh_setpgid(0, 0);
    g_ctty = WZSH_CTTY_NONE;
    return (pid_t)g_my_pid;
}
