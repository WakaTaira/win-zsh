/*
 * shim_proc.c - RtlCloneUserProcess による fork / Spawn Broker 経由の execve / waitpid / プロセスグループ
 */
#include "winzsh_internal.h"

#define WZSH_CONSOLE_IN_SENTINEL  0xFFFFFFFFFFFFFFFEULL
#define WZSH_CONSOLE_OUT_SENTINEL 0xFFFFFFFFFFFFFFFFULL

/*
 * 回収し終えた直近の子の記録。子は終了状態を公開してから実際に消えるまで僅かに生き続けるため、
 * その間の kill(pid, 0) が「まだ居る」と答えると、zsh は二度と来ない SIGCHLD を待ち続ける。
 * ハンドルを保持している間は PID が再利用されないので、記録にある PID は必ず回収済みの子を指す。
 */
#define REAPED_HISTORY 32
static struct { DWORD pid; HANDLE process; } s_reaped[REAPED_HISTORY];
static unsigned s_reaped_next;

static void remember_reaped_child(DWORD pid, HANDLE process) {
    if (!process) return;
    unsigned i = s_reaped_next++ % REAPED_HISTORY;
    if (s_reaped[i].process) CloseHandle(s_reaped[i].process);
    s_reaped[i].pid = pid;
    s_reaped[i].process = process;
}

/* fork した子では親のハンドルは無効値であるため、閉じずに記録だけを消す */
static void forget_reaped_children(void) {
    ZeroMemory(s_reaped, sizeof(s_reaped));
}

int wzsh_is_reaped_child(DWORD pid) {
    for (int i = 0; i < REAPED_HISTORY; i++) {
        if (s_reaped[i].process && s_reaped[i].pid == pid) return 1;
    }
    return 0;
}

/* 直接の子プロセスハンドルを追跡テーブルへ登録する */
static void register_direct_child(DWORD pid, HANDLE hProc) {
    if (!hProc || pid == 0) return;
    for (int i = 0; i < WZSH_MAX_DIRECT_CHILDREN; i++) {
        if (g_children[i].pid == pid) {
            if (g_children[i].hProcess && g_children[i].hProcess != hProc) {
                CloseHandle(g_children[i].hProcess);
            }
            g_children[i].hProcess = hProc;
            return;
        }
    }
    for (int i = 0; i < WZSH_MAX_DIRECT_CHILDREN; i++) {
        if (g_children[i].pid == 0) {
            g_children[i].pid = pid;
            g_children[i].hProcess = hProc;
            return;
        }
    }
    CloseHandle(hProc);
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
 */
static int signal_from_exit_code(DWORD ec) {
    switch (ec) {
    case 0xC000013AU: return SIGINT;    /* STATUS_CONTROL_C_EXIT */
    case 0xC0000005U:                   /* STATUS_ACCESS_VIOLATION */
    case 0xC00000FDU: return SIGSEGV;   /* STATUS_STACK_OVERFLOW */
    case 0xC000001DU: return SIGILL;
    case 0xC0000094U: return SIGFPE;
    case 0xC0000374U:                   /* STATUS_HEAP_CORRUPTION */
    case 0xC0000409U: return SIGABRT;   /* STATUS_STACK_BUFFER_OVERRUN (abort) */
    default: return signal_from_msys_exit_code(ec);
    }
}

/* スロットを終了状態へ遷移させる。既に終了が記録されていれば何もせず 0 を返す（ロック保持前提） */
static int mark_slot_exited(wzsh_proc_slot_t *slot, DWORD exit_code) {
    if (slot->state == WZSH_PROC_EXITED || slot->state == WZSH_PROC_SIGNALED) return 0;
    if (slot->term_sig == 0) slot->term_sig = signal_from_exit_code(exit_code);
    slot->exit_code = (int)(exit_code & 0xff);
    slot->state = slot->term_sig ? WZSH_PROC_SIGNALED : WZSH_PROC_EXITED;
    return 1;
}

/* 終了済み直接子プロセスをノンブロッキングで検査し共有メモリの状態を確定させる */
void wzsh_reap_direct_children_nonblocking(void) {
    if (!g_shm) return;
    for (int i = 0; i < WZSH_MAX_DIRECT_CHILDREN; i++) {
        if (g_children[i].pid == 0 || !g_children[i].hProcess) continue;
        if (WaitForSingleObject(g_children[i].hProcess, 0) != WAIT_OBJECT_0) continue;
        DWORD ec = 0;
        GetExitCodeProcess(g_children[i].hProcess, &ec);
        DWORD cpid = g_children[i].pid;

        wzsh_shm_lock();
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(cpid);
        /*
         * SIGCHLD は状態が変わった瞬間に 1 度だけ保留する。未回収の子がいる間ずっと立て直すと、
         * zsh がシグナルを内部キューへ退避している区間の read() が EINTR を返し続けて進まなくなる。
         */
        if (slot && slot->ppid == g_my_pid && mark_slot_exited(slot, ec) && g_my_slot) {
            g_my_slot->pending_sigs |= (1ULL << SIGCHLD);
        }
        wzsh_shm_unlock();

        /* PID の再利用を防ぐため、状態を記録し終えるまでハンドルを閉じない */
        CloseHandle(g_children[i].hProcess);
        g_children[i].hProcess = NULL;
        g_children[i].pid = 0;
    }
}

/* --- CPU 時間の集計 (time 予約語・times 組み込み用) --- */
static uint64_t s_children_utime, s_children_stime;

static uint64_t filetime_ticks(FILETIME ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

static void ticks_to_timeval(uint64_t ticks, struct timeval *tv) {
    tv->tv_sec = (long)(ticks / 10000000ULL);
    tv->tv_usec = (long)((ticks % 10000000ULL) / 10ULL);
}

void wzsh_children_cpu_times(struct timeval *utime, struct timeval *stime) {
    ticks_to_timeval(s_children_utime, utime);
    ticks_to_timeval(s_children_stime, stime);
}

/* プロセスの CPU 時間を子孫分の累計へ加算する */
static void add_process_times(HANDLE hProc, uint64_t *utime, uint64_t *stime) {
    FILETIME ct, et, kt, ut;
    if (GetProcessTimes(hProc, &ct, &et, &kt, &ut)) {
        *utime += filetime_ticks(ut);
        *stime += filetime_ticks(kt);
    }
}

/*
 * カレントディレクトリのハンドルを継承可能にする。
 * PEB が持つこのハンドルは既定では継承されず、クローン側では無効値を指して相対パスが開けなくなる。
 * 子の側で SetCurrentDirectoryW をやり直す方法は使えない。新しいハンドルが偶然に旧ハンドルと同じ値で
 * 割り当てられると、「旧ハンドルを閉じる」後始末が新しいハンドルを閉じてしまうためである。
 */
__declspec(dllimport) void *NTAPI RtlGetCurrentPeb(void);

static void share_cwd_handle(void) {
    /* x64 の PEB と RTL_USER_PROCESS_PARAMETERS の配置。ヘッダでは非公開 */
    enum { PEB_PROCESS_PARAMETERS = 0x20, PARAMS_CWD_HANDLE = 0x48 };
    char *peb = (char *)RtlGetCurrentPeb();
    char *params = *(char **)(void *)(peb + PEB_PROCESS_PARAMETERS);
    HANDLE cwd = *(HANDLE *)(void *)(params + PARAMS_CWD_HANDLE);
    if (cwd) SetHandleInformation(cwd, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
}

/*
 * 親が共有メモリへ自分を登録し終えるまで待つ。登録前に親が消えた場合は、誰からも見えない子を残さず終了する。
 * birth_floor は fork 直前の採番値で、同じ PID を使っていた古いスロットとの区別に用いる。
 */
static void wait_for_registration(LONG birth_floor, DWORD parent_real_pid) {
    for (unsigned spins = 1;; spins++) {
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_my_pid);
        if (slot && slot->birth_seq - birth_floor > 0) return;
        if (spins < 200) SwitchToThread();
        else Sleep(1);
        if (spins % 100 == 0 && !wzsh_is_win32_pid_alive(parent_real_pid)) {
            g_NtTerminateProcess(GetCurrentProcess(), 1);
        }
    }
}

/* fork 直後の子プロセス側の初期化 */
static void init_forked_child(DWORD parent_pid, DWORD parent_real_pid, LONG birth_floor) {
    g_is_forked_child = 1;
    g_real_pid = GetCurrentProcessId();
    g_main_tid = GetCurrentThreadId();
    g_my_ppid = parent_pid;
    g_my_pid = g_real_pid;
    s_children_utime = s_children_stime = 0;

    /*
     * 親が持つ子プロセスハンドルは非継承であり、この子の中では無効値である。
     * 偶然同じ値の別ハンドルを閉じないよう、CloseHandle は呼ばず記録だけを消す。
     */
    ZeroMemory(g_children, sizeof(g_children));
    forget_reaped_children();
    wzsh_pty_init_forked_child();

    if (!g_shm) return;
    wait_for_registration(birth_floor, parent_real_pid);
    wzsh_shm_lock();
    g_my_slot = wzsh_shm_find_proc(g_my_pid);
    if (g_my_slot) g_my_pgid = g_my_slot->pgid;
    wzsh_shm_unlock();

    if (g_shm->console_owner_pid != 0 && wzsh_fd_has_console()) {
        wzsh_fd_release_console();
        FreeConsole();
        if (!AttachConsole(parent_real_pid)) AttachConsole(g_shm->console_owner_pid);
        wzsh_fd_rebind_console_after_fork();
    }
}

/*
 * fork() 実装: RtlCloneUserProcess によるネイティブ CoW プロセスクローン。
 * 子は、共有メモリのスロットを親が登録し終えるまで自分で待つ。
 * これにより、子が先に終了しても、PID が再利用されていても、親子関係は常に正しく記録される。
 * 停止状態で生成して親が起こす方式は使わない。起こす前に親が強制終了されると、子が永久に残るためである。
 */
pid_t wzsh_fork(void) {
    fflush(NULL);
    WZSH_RTL_USER_PROCESS_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    info.Length = sizeof(info);

    DWORD parent_pid = g_my_pid;
    DWORD parent_real_pid = g_real_pid;
    LONG birth_floor = g_shm ? g_shm->fifo_seq : 0;
    share_cwd_handle();

    NTSTATUS st = g_RtlCloneUserProcess(RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES, NULL, NULL, NULL, &info);
    if (st == STATUS_PROCESS_CLONED) {
        init_forked_child(parent_pid, parent_real_pid, birth_floor);
        wzsh_signal_reset_after_fork();
        return 0;
    }
    if (st != STATUS_SUCCESS) {
        errno = EAGAIN;
        return -1;
    }

    DWORD child_pid = (DWORD)(uintptr_t)info.ClientId.UniqueProcess;
    SetHandleInformation(info.ProcessHandle, HANDLE_FLAG_INHERIT, 0);
    wzsh_close_parent_pending_fifos();
    wzsh_pty_release_slaves_after_fork();

    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_alloc_proc(child_pid, parent_pid, wzsh_getpgrp());
    if (slot && g_my_slot) {
        slot->ignored_sigs = g_my_slot->ignored_sigs;
        slot->caught_sigs = g_my_slot->caught_sigs;
    }
    wzsh_shm_unlock();
    if (!slot) {
        /* プロセス表が満杯: 追跡できない子を走らせず、POSIX と同じく EAGAIN で失敗させる */
        TerminateProcess(info.ProcessHandle, 1);
        CloseHandle(info.ThreadHandle);
        CloseHandle(info.ProcessHandle);
        errno = EAGAIN;
        return -1;
    }
    register_direct_child(child_pid, info.ProcessHandle);
    CloseHandle(info.ThreadHandle);
    return (pid_t)child_pid;
}

/* 終了状態を共有メモリへ記録し、親へ SIGCHLD を通知する */
static void publish_exit(DWORD exit_code) {
    if (!g_shm) return;
    uint64_t ut = s_children_utime, stm = s_children_stime;
    add_process_times(GetCurrentProcess(), &ut, &stm);

    DWORD notify = 0;
    wzsh_shm_lock();
    wzsh_shm_disown_children(g_my_pid);
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_my_pid);
    /* exec 先の zsh が既に終了を記録し、親が回収した後であれば slot は存在しない */
    if (slot && slot->state != WZSH_PROC_EXITED && slot->state != WZSH_PROC_SIGNALED) {
        slot->utime_100ns = ut;
        slot->stime_100ns = stm;
        mark_slot_exited(slot, exit_code);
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

/* 終了処理の本体。Win32 の終了コード (32bit) をシグナル相当の判定に使ってから下位 8bit で終了する */
static void __attribute__((noreturn)) exit_with_code(DWORD exit_code) {
    if (!g_is_forked_child) wzsh_term_restore();
    wzsh_release_created_fifos();
    publish_exit(exit_code);
    wzsh_console_release_descendants();
    g_NtTerminateProcess(GetCurrentProcess(), (NTSTATUS)(exit_code & 0xff));
    ExitProcess(exit_code & 0xff);
}

/* _exit() / exit() 実装 */
void wzsh_exit(int status) {
    fflush(NULL);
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

/* 引数 1 個を CommandLineToArgvW 規約に従ってクォートして追記する */
static void wstr_put_arg(wstr_t *w, const wchar_t *arg) {
    if (*arg && !wcspbrk(arg, L" \t\n\v\"")) {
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
        wstr_repeat(w, L'\\', (*p == L'"') ? bs * 2 + 1 : bs);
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

/* POSIX PATH 文字列 (C:/a:/c/b:D:/c) を Win32 PATH 文字列 (C:\a;C:\b;D:\c) へ変換して追記する */
static void wstr_put_path_list(wstr_t *w, const char *src) {
    const char *p = src;
    int first = 1;
    while (*p) {
        while (*p == ':' || *p == ';') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ';' && !(*p == ':' && !wzsh_is_drive_colon(start, p))) p++;

        char elem[MAX_PATH * 3];
        size_t elen = (size_t)(p - start);
        if (elen >= sizeof(elem)) continue;
        memcpy(elem, start, elen);
        elem[elen] = '\0';

        wchar_t welem[MAX_PATH * 2];
        int dev_fd = -1;
        wzsh_path_to_win32(elem, welem, MAX_PATH * 2, &dev_fd);
        if (!first) wstr_putc(w, L';');
        wstr_puts(w, welem);
        first = 0;
    }
}

static void wstr_end_entry(wstr_t *w) {
    wstr_putc(w, L'\0');
}

/* 現プロセスの Win32 環境変数を、環境ブロックへそのまま 1 件書き写す */
static void wstr_copy_win32_env(wstr_t *w, const wchar_t *name) {
    wchar_t val[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(name, val, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wstr_puts(w, name);
    wstr_putc(w, L'=');
    wstr_puts(w, val);
    wstr_end_entry(w);
}

/* envp 配列から CreateProcessW 用の UTF-16 環境変数ブロックを構築する。戻り値は free() で解放する */
wchar_t *wzsh_build_env_block(char *const envp[], uint32_t *out_wchars) {
    wstr_t w = {0};
    int has_sysroot = 0, has_comspec = 0;
    for (int i = 0; envp && envp[i]; i++) {
        const char *kv = envp[i];
        if (_strnicmp(kv, "SystemRoot=", 11) == 0) has_sysroot = 1;
        if (_strnicmp(kv, "COMSPEC=", 8) == 0) has_comspec = 1;
        if (strncmp(kv, "WINZSH_SHM_NAME=", 16) == 0) continue;
        if (strncmp(kv, "PATH=", 5) == 0) {
            wstr_puts(&w, L"PATH=");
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
            char cand[MAX_PATH * 3];
            snprintf(cand, sizeof(cand), "%.*s/%s%s", (int)dlen, start, name, exts[e]);
            wchar_t wcand[MAX_PATH * 2];
            int dfd = -1;
            wzsh_path_to_win32(cand, wcand, MAX_PATH * 2, &dfd);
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

/* scoop の shim (同じ場所の <名前>.shim) が指す実体のパスを path へ書き戻す。shim でなければ何もしない */
static void follow_scoop_shim(char *path, size_t cap) {
    char file[MAX_PATH * 3], line[MAX_PATH * 3];
    size_t len = strlen(path);
    if (len > 4 && _stricmp(path + len - 4, ".exe") == 0) len -= 4;
    snprintf(file, sizeof(file), "%.*s.shim", (int)len, path);
    int fd = wzsh_open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = wzsh_read(fd, line, sizeof(line) - 1);
    wzsh_close(fd);
    line[n > 0 ? n : 0] = '\0';
    char *start = strstr(line, "path = ");
    if (!start) return;
    start += strlen("path = ");
    if (*start == '"') start++;
    start[strcspn(start, "\"\r\n")] = '\0';
    snprintf(path, cap, "%s", start);
    wzsh_slashes_to_posix(path);
}

/* PATH に bash が無い場合に、Git for Windows 付属の bash を git の場所から割り出す */
static int find_git_bash(const char *path_env, char *out, size_t cap) {
    char git[MAX_PATH * 3];
    if (search_command_in_path("git", path_env, 0, git, sizeof(git)) != 0) return -1;
    follow_scoop_shim(git, sizeof(git));
    char *leaf = strrchr(git, '/');
    if (!leaf) return -1;
    *leaf = '\0';
    snprintf(out, cap, "%s/../bin/bash.exe", git);
    return wzsh_access(out, F_OK);
}

/*
 * シバンに書かれた解釈系の実体を探す。/bin/bash や /usr/bin/python のような Unix の置き場所は
 * Windows に無いため、書かれた場所に無ければ PATH 上の同名コマンドを使う。
 */
static int find_script_interpreter(const char *interp, const char *path_env, char *out, size_t cap) {
    int is_absolute = interp[0] == '/' || (isalpha((unsigned char)interp[0]) && interp[1] == ':');
    if (is_absolute && (interp[0] != '/' || wzsh_access(interp, F_OK) == 0)) {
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

    wchar_t wbase[MAX_PATH * 2];
    int dfd = -1;
    if (wzsh_path_to_win32(pathname, wbase, MAX_PATH * 2, &dfd) != WZSH_PATH_NORMAL) {
        errno = ENOENT;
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
        wzsh_win32_err_to_errno(GetLastError());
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

    errno = ENOEXEC;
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
    HANDLE h = wzsh_fd_get_handle(fd);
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

/*
 * env の -S (1 つの引数を空白で分割する) を展開した引数列を返す。
 * シバンは解釈系の後ろを 1 つの引数として渡すため、"#!/usr/bin/env -S python -u" はこの形で届く。
 * 呼び出し元は直後に exec するため、確保した領域は解放しない。
 */
static char *const *expand_env_split(char *const argv[]) {
    if (!argv[1] || strncmp(argv[1], "-S", 2) != 0) return argv;
    int argc = 0;
    while (argv[argc]) argc++;
    char *text = _strdup(argv[1] + 2);
    char **out = text ? (char **)calloc((size_t)argc + strlen(text) + 1, sizeof(char *)) : NULL;
    if (!out) return argv;
    int n = 0;
    out[n++] = argv[0];
    for (char *word = strtok(text, " \t"); word; word = strtok(NULL, " \t")) out[n++] = word;
    for (int i = 2; i < argc; i++) out[n++] = argv[i];
    return out;
}

/* /usr/bin/env 組み込みエミュレーション: 環境変数調整後に実コマンドへ委譲する */
static int exec_builtin_env(char *const argv_in[], char *const envp[], int from_shebang) {
    char *const *argv = expand_env_split(argv_in);
    int idx = 1;
    int clear_env = 0;
    while (argv[idx] && argv[idx][0] == '-') {
        if (strcmp(argv[idx], "-i") == 0 || strcmp(argv[idx], "-") == 0) {
            clear_env = 1;
            idx++;
        } else if (strcmp(argv[idx], "--") == 0) {
            idx++;
            break;
        } else {
            break;
        }
    }

    /* 新しい envp を構築 */
    int orig_cnt = 0;
    if (!clear_env && envp) {
        while (envp[orig_cnt]) orig_cnt++;
    }
    int extra_cnt = 0;
    for (int j = idx; argv[j] && strchr(argv[j], '='); j++) extra_cnt++;

    char **new_env = (char **)calloc((size_t)(orig_cnt + extra_cnt + 2), sizeof(char *));
    int n = 0;
    for (int i = 0; i < orig_cnt; i++) new_env[n++] = envp[i];
    while (argv[idx] && strchr(argv[idx], '=')) {
        new_env[n++] = argv[idx++];
    }
    new_env[n] = NULL;

    if (!argv[idx]) {
        /* 引数なし env: 環境変数を出力して正常終了 */
        for (int i = 0; i < n; i++) {
            printf("%s\n", new_env[i]);
        }
        free(new_env);
        wzsh_exit(0);
    }

    char target[MAX_PATH * 3];
    const char *path_val = find_in_envp(new_env, "PATH");
    int found = from_shebang ? find_script_interpreter(argv[idx], path_val, target, sizeof(target))
                             : search_command_in_path(argv[idx], path_val, 0, target, sizeof(target));
    if (found != 0) {
        free(new_env);
        errno = ENOENT;
        return -1;
    }
    int rc = wzsh_execve(target, &argv[idx], new_env);
    free(new_env);
    return rc;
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
 * 外部 Win32 プログラム向けに、win-zsh だけが理解できる仮想パス引数 (/tmp/..., /dev/null) を実パスへ変換する。
 * 戻り値は free() で解放する。
 */
static wchar_t *translate_arg(const char *arg, int is_shell, int use_backslash) {
    int is_null = strcmp(arg, "/dev/null") == 0;
    int is_tmp = strcmp(arg, "/tmp") == 0 || strncmp(arg, "/tmp/", 5) == 0;
    if (is_shell) return wzsh_utf8_dup_wide(arg);
    if (!is_null && !is_tmp) {
        wchar_t *plain = wzsh_utf8_dup_wide(arg);
        if (plain) backslash_procsubst_paths(plain);
        return plain;
    }
    wchar_t *out = (wchar_t *)malloc(MAX_PATH * 2 * sizeof(wchar_t));
    if (!out) return NULL;
    int dfd = -1;
    wzsh_path_to_win32(arg, out, MAX_PATH * 2, &dfd);
    if (is_tmp && !use_backslash) {
        for (wchar_t *p = out; *p; p++) if (*p == L'\\') *p = L'/';
    }
    return out;
}

/*
 * argv[0] を決定する。cmd.exe 等はコマンドライン先頭のパスに含まれる '/' もスイッチと解釈するため、
 * 外部プログラムへ渡すときだけ '\\' 区切りへ直す。空なら実行ファイルのパスで代用する。
 */
static wchar_t *make_argv0(const wchar_t *wapp, const char *arg0, int is_shell) {
    if (!arg0 || (!arg0[0] && !is_shell)) return _wcsdup(wapp);
    wchar_t *w = wzsh_utf8_dup_wide(arg0);
    for (wchar_t *p = w; p && *p && !is_shell; p++) {
        if (*p == L'/') *p = L'\\';
    }
    return w;
}

/* PE 実行ファイル用のコマンドラインを組み立てる */
static int build_pe_cmdline(wstr_t *w, const wchar_t *wapp, char *const argv[], int is_shell) {
    wchar_t *arg = make_argv0(wapp, argv[0], is_shell);
    for (int i = 1; arg; i++) {
        wstr_put_arg(w, arg);
        free(arg);
        if (!argv[0] || !argv[i]) return 0;
        wstr_putc(w, L' ');
        arg = translate_arg(argv[i], is_shell, 0);
    }
    errno = ENOMEM;
    return -1;
}

/* バッチファイル用に cmd.exe のコマンドラインを組み立てる */
static int build_batch_cmdline(wstr_t *w, const wchar_t *comspec, const wchar_t *wapp, char *const argv[]) {
    wstr_putc(w, L'"');
    wstr_puts(w, comspec);
    wstr_puts(w, L"\" /e:ON /v:OFF /d /s /c \"\"");
    wstr_puts(w, wapp);
    wstr_putc(w, L'"');
    for (int i = 1; argv[0] && argv[i]; i++) {
        wchar_t *arg = translate_arg(argv[i], 0, 1);
        if (!arg) { errno = ENOMEM; return -1; }
        wstr_putc(w, L' ');
        int rc = wstr_put_batch_arg(w, arg);
        free(arg);
        if (rc != 0) { errno = EINVAL; return -1; }
    }
    wstr_putc(w, L'"');
    return 0;
}

/*
 * Broker へ起動要求を送り、停止状態で起動したプロセスのハンドルと PID を受け取る。
 * out_pipe は開始の合図に使う接続であり、confirm_spawn で閉じる。
 */
static HANDLE request_spawn(wzsh_broker_req_hdr_t *hdr, const wchar_t *cmdline,
                            const wchar_t *env_blk, DWORD *out_pid, HANDLE *out_pipe) {
    HANDLE hPipe = wzsh_broker_connect();
    if (hPipe == INVALID_HANDLE_VALUE) {
        errno = EAGAIN;
        return NULL;
    }
    DWORD n = 0;
    wzsh_broker_resp_t resp = {0};
    BOOL ok = WriteFile(hPipe, hdr, sizeof(*hdr), &n, NULL) &&
              WriteFile(hPipe, cmdline, hdr->cmdline_len * sizeof(wchar_t), &n, NULL) &&
              WriteFile(hPipe, env_blk, hdr->env_wchars * sizeof(wchar_t), &n, NULL) &&
              ReadFile(hPipe, &resp, sizeof(resp), &n, NULL) && n == sizeof(resp);
    if (!ok || resp.win32_err != 0) {
        CloseHandle(hPipe);
        wzsh_win32_err_to_errno(ok ? resp.win32_err : ERROR_GEN_FAILURE);
        return NULL;
    }
    *out_pid = resp.child_pid;
    *out_pipe = hPipe;
    return (HANDLE)(uintptr_t)resp.h_process_in_requester;
}

/* 停止状態の子を走らせるよう Broker に伝える */
static void confirm_spawn(HANDLE hPipe) {
    DWORD n = 0;
    WriteFile(hPipe, "", 1, &n, NULL);
    CloseHandle(hPipe);
}

/*
 * 外部プロセスを走らせ、その終了をもって自身も終了する (Win32 には exec が無いため、
 * クローンされた zsh 自身がラッパとして残り、PID と終了状態を代表する)。
 */
static void __attribute__((noreturn)) run_as_exec_wrapper(HANDLE hChild, DWORD child_pid, int new_group, HANDLE hPipe,
                                                          wzsh_fd_type_t feed_type, HANDLE hFeed) {
    /* 停止状態の子が動き出す前に対応関係を公開する。zsh が起動した場合はこの値で自分のスロットを見つける */
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_my_pid);
    if (slot) {
        slot->win32_exec_pid = child_pid;
        slot->exec_new_group = new_group;
        slot->exec_is_shell = 0;
        slot->caught_sigs = 0;
        slot->suspended_pid = 0;
    }
    uint64_t pending = slot ? slot->pending_sigs & ~slot->ignored_sigs : 0;
    wzsh_shm_unlock();
    /* 起動処理中に届いていたシグナルは、置き換わった後のプログラムへ改めて配送する */
    for (int sig = 1; sig < NSIG; sig++) {
        if (((pending >> sig) & 1ULL) && sig != SIGCHLD) wzsh_kill((pid_t)g_my_pid, sig);
    }

    /* パイプの相手に EOF / SIGPIPE が即座に伝わるよう、ラッパ側の FD をすべて閉じる */
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].type != WZSH_FD_NONE) wzsh_close(fd);
    }

    confirm_spawn(hPipe);
    if (hFeed) wzsh_device_feed_run(feed_type, hFeed, hChild);
    WaitForSingleObject(hChild, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(hChild, &exit_code);
    add_process_times(hChild, &s_children_utime, &s_children_stime);
    CloseHandle(hChild);
    exit_with_code(exit_code);
}

/* 起動要求ヘッダを現在の FD・CWD・シグナル状態から組み立てる */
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
    hdr->h_stdin  = encode_fd_for_broker(0);
    hdr->h_stdout = encode_fd_for_broker(1);
    hdr->h_stderr = encode_fd_for_broker(2);
    wcsncpy(hdr->app_path, app, 1023);
    GetCurrentDirectoryW(1023, hdr->cwd);
    for (int fd = 3; fd < WZSH_MAX_FDS && hdr->extra_handle_count < WZSH_BROKER_MAX_HANDLES; fd++) {
        if (g_fd_meta[fd].type == WZSH_FD_NONE || g_fd_meta[fd].cloexec) continue;
        uint64_t hv = encode_fd_for_broker(fd);
        if (!hv) continue;
        hdr->extra_fds[hdr->extra_handle_count] = fd;
        hdr->extra_handles[hdr->extra_handle_count++] = hv;
    }
}

/* PowerShell スクリプトを起動するためのシバン相当の行を作る。PowerShell 7 が無ければ付属の 5.1 を使う */
static void use_powershell(char *line, size_t cap, const char *path_env) {
    char found[MAX_PATH * 3];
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
        return exec_builtin_env(argv, envp ? envp : environ, depth > 0);
    }

    wchar_t wapp[MAX_PATH * 2];
    int is_batch = 0, is_pe = 0;
    char shebang[256];
    int resolved = resolve_win32_executable_file(pathname, wapp, MAX_PATH * 2, &is_batch, &is_pe, shebang, sizeof(shebang));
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

        char resolved_interp[MAX_PATH * 3];
        if (strcmp(interp, "/usr/bin/env") == 0 || strcmp(interp, "/bin/env") == 0) {
            strcpy(resolved_interp, "/usr/bin/env");
        } else if (find_script_interpreter(interp, find_in_envp(envp, "PATH"), resolved_interp, sizeof(resolved_interp)) != 0) {
            return -1;
        }

        char real_script_posix[MAX_PATH * 4];
        wzsh_win32_to_posix(wapp, real_script_posix, sizeof(real_script_posix));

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

    wchar_t wexec_app[MAX_PATH * 2];
    wstr_t cmdline = {0};
    int built;
    if (is_batch) {
        if (!GetEnvironmentVariableW(L"COMSPEC", wexec_app, MAX_PATH * 2)) {
            wcscpy(wexec_app, L"C:\\Windows\\System32\\cmd.exe");
        }
        built = build_batch_cmdline(&cmdline, wexec_app, wapp, argv);
    } else {
        wcscpy(wexec_app, wapp);
        const wchar_t *leaf = wcsrchr(wapp, L'\\');
        int is_shell = _wcsicmp(wapp, g_self_exe_w) == 0 || (leaf && _wcsicmp(leaf + 1, L"zsh.exe") == 0);
        built = build_pe_cmdline(&cmdline, wapp, argv, is_shell);
    }
    if (built != 0 || cmdline.len >= WZSH_CMDLINE_MAX) {
        /* 途中で切り詰めて別の意味のコマンドを実行しないよう、上限超過は明示的に失敗させる */
        if (built == 0) errno = E2BIG;
        free(cmdline.buf);
        return -1;
    }

    fflush(NULL);
    wzsh_broker_req_hdr_t hdr;
    fill_spawn_request(&hdr, wexec_app);
    wzsh_fd_type_t feed_type = g_fd_meta[0].type;
    HANDLE hFeedRead = NULL;
    HANDLE hFeed = wzsh_is_device_type(feed_type) ? wzsh_device_feed_create(&hFeedRead) : NULL;
    if (hFeed) hdr.h_stdin = (uint64_t)(uintptr_t)hFeedRead;
    uint32_t env_wchars = 0;
    wchar_t *env_blk = wzsh_build_env_block(envp ? envp : environ, &env_wchars);
    hdr.cmdline_len = (uint32_t)cmdline.len;
    hdr.env_wchars = env_wchars;
    DWORD child_pid = 0;
    HANDLE hPipe = NULL;
    HANDLE hChild = request_spawn(&hdr, cmdline.buf, env_blk, &child_pid, &hPipe);
    int saved_errno = errno;
    free(cmdline.buf);
    free(env_blk);
    if (hFeed) CloseHandle(hFeedRead);
    if (!hChild) {
        if (hFeed) CloseHandle(hFeed);
        errno = saved_errno;
        return -1;
    }
    run_as_exec_wrapper(hChild, child_pid, (int)hdr.new_group, hPipe, feed_type, hFeed);
}

int wzsh_execve(const char *pathname, char *const argv[], char *const envp[]) {
    return execve_depth(pathname, argv, envp, 0);
}

/* waitpid マッチ判定ヘルパー */
static int match_wait_target(const wzsh_proc_slot_t *slot, pid_t target_pid) {
    if (!slot->in_use || slot->ppid != g_my_pid) return 0;
    if (target_pid == -1) return 1;
    if (target_pid > 0) return (pid_t)slot->pid == target_pid;
    if (target_pid == 0) return slot->pgid == g_my_pgid;
    return (pid_t)slot->pgid == -target_pid;
}

/* 直近に回収した子の CPU 時間 (wait3 の rusage 用) */
static uint64_t s_last_utime, s_last_stime;

/* 終了したスロットを回収し、CPU 時間を累計へ移す（ロック保持前提） */
static void consume_exited_slot(wzsh_proc_slot_t *slot) {
    s_last_utime = slot->utime_100ns;
    s_last_stime = slot->stime_100ns;
    s_children_utime += s_last_utime;
    s_children_stime += s_last_stime;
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
        for (int i = 0; i < WZSH_MAX_PROCS; i++) {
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
                for (int i = 0; i < WZSH_MAX_DIRECT_CHILDREN; i++) {
                    if (g_children[i].pid == (DWORD)found_pid) {
                        remember_reaped_child((DWORD)found_pid, g_children[i].hProcess);
                        g_children[i].hProcess = NULL;
                        g_children[i].pid = 0;
                    }
                }
            }
            if (status) *status = encoded_status;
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
        for (int i = 0; i < WZSH_MAX_DIRECT_CHILDREN && wcnt < 64; i++) {
            if (g_children[i].pid != 0 && g_children[i].hProcess) {
                waits[wcnt++] = g_children[i].hProcess;
            }
        }
        WaitForMultipleObjects(wcnt, waits, FALSE, 25);
        if (wzsh_peek_console_ctrl_z()) {
            continue;
        }
        if (wzsh_check_signals() > 0) {
            errno = EINTR;
            return -1;
        }
    }
}

pid_t wzsh_wait3(int *status, int options, struct rusage *rusage) {
    s_last_utime = s_last_stime = 0;
    pid_t pid = wzsh_waitpid(-1, status, options);
    if (rusage) {
        ZeroMemory(rusage, sizeof(*rusage));
        ticks_to_timeval(s_last_utime, &rusage->ru_utime);
        ticks_to_timeval(s_last_stime, &rusage->ru_stime);
    }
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
    if (tpid == g_my_pid) {
        g_my_pgid = tpgid;
    }
    if (g_shm) {
        wzsh_shm_lock();
        wzsh_proc_slot_t *slot = wzsh_shm_find_proc(tpid);
        if (slot) slot->pgid = tpgid;
        wzsh_shm_unlock();
        if (!slot) {
            errno = ESRCH;
            return -1;
        }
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
