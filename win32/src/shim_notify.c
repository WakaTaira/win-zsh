/*
 * shim_notify.c - 外部プログラムへ INT・HUP・TERM を、後始末のできる形で届ける (Broker の中で動く)
 *
 * コンソールの制御イベントは、同じコンソールの全員か、プロセスグループの単位でしか送れない。そこで、OS がイベントを
 * 配るときに相手の中で走らせる関数 (kernelbase.dll の CtrlRoutine) を、相手のスレッドとして直接走らせる。
 * Git for Windows の kill と同じ方法である。相手が登録したハンドラが動き、ハンドラが無ければその場で終了する。
 *
 * システムの DLL の番地は、起動中の全プロセスで共通である。番地が異なる相手 (32 ビットなど) と、権限の足りない相手には
 * 使えないため、従来どおり強制終了する。fork した zsh はスレッドを作る準備を欠くため、Broker が代わりに行う。
 *
 * MSYS / Cygwin 製は、別のプロセスグループで起動されると制御イベントを自分のシグナルに変えない。そこで、実行時 DLL と
 * 同じ場所にある kill.exe に送らせる。こちらは TERM も trap へ届く。ただし、<(...) のような名前付きパイプの読み取りで
 * 止まっている間はシグナルを処理しないため、読み取りを中断させる。
 */
#include "winzsh_internal.h"
#include <psapi.h>

__declspec(dllimport) NTSTATUS NTAPI NtQueryInformationThread(HANDLE thread, int cls, PVOID info, ULONG size, PULONG needed);
__declspec(dllimport) NTSTATUS NTAPI NtGetNextThread(HANDLE process, HANDLE thread, ACCESS_MASK access, ULONG attributes, ULONG flags, PHANDLE next);

/* TERM や HUP のハンドラが戻った後、自分で終わるのを待つ時間。終了処理の途中で終了コードを上書きしないためでもある */
#define EXIT_GRACE_MS 1000
/* Ctrl-C を受け付ける状態にしておく時間の上限。ハンドラの呼び出しは、通常 1 ミリ秒以内に始まる */
#define UNBLOCK_LIMIT_MS 100
/* 1 つの Job で相手にするプロセスの数の上限 */
#define MAX_MEMBERS 1024
#define PEB_IMAGE_BASE 0x10
/* MSYS の kill.exe を待つ時間の上限。通常は 50 ミリ秒以内に終わる */
#define MSYS_KILL_LIMIT_MS 3000
/* 親から順に届けるために、kill.exe を 1 つずつ待つ時間の合計の上限。過ぎたら、残りへは同時に届ける */
#define MSYS_ORDER_LIMIT_MS 500

typedef struct {
    HANDLE process;
    uint64_t born;                  /* 作られた時刻 */
    HANDLE thread;                  /* 相手の中で CtrlRoutine を走らせるスレッド */
    HANDLE msys_kill;               /* 相手へシグナルを送っている MSYS の kill.exe */
    uint64_t blocked_flags;         /* 「Ctrl-C を無視する」印を外したときの、印の番地 (0 = 外していない) */
    int is_msys;
    HANDLE main_thread;             /* MSYS 製の主スレッド */
    ULONG switches;                 /* シグナルを送る前の、主スレッドが動いた回数 */
} target_t;

typedef struct {
    target_t *items;
    DWORD count;
    HANDLE job;                     /* 全員が属する Job (1 つだけを相手にするときは NULL) */
} targets_t;

static SRWLOCK s_unblocking = SRWLOCK_INIT;
static volatile LONG s_watchers;     /* 動いている end_survivors の数 */

/* シグナルに対応する制御イベントを返す。対応するものが無ければ -1 を返す */
static int event_of_signal(int sig) {
    switch (sig) {
    case SIGINT: return CTRL_C_EVENT;
    case SIGHUP: return CTRL_CLOSE_EVENT;
    case SIGTERM: return CTRL_SHUTDOWN_EVENT;
    default: return -1;
    }
}

int wzsh_signal_is_notifiable(int sig) {
    return event_of_signal(sig) >= 0;
}

static LPTHREAD_START_ROUTINE ctrl_routine(void) {
    HMODULE base = GetModuleHandleW(L"kernelbase.dll");
    return base ? (LPTHREAD_START_ROUTINE)(void *)GetProcAddress(base, "CtrlRoutine") : NULL;
}

/* 相手の同じ番地に、同じ関数が読み込まれているか。機械語の種類が異なる相手や、DLL を読み込む前の相手では偽になる */
static int has_same_routine(HANDLE process, LPTHREAD_START_ROUTINE routine) {
    BYTE theirs[32];
    BOOL is_32bit = TRUE;
    return routine && IsWow64Process(process, &is_32bit) && !is_32bit &&
           wzsh_read_remote(process, (uint64_t)(uintptr_t)routine, theirs, sizeof(theirs)) &&
           memcmp(theirs, (const void *)(uintptr_t)routine, sizeof(theirs)) == 0;
}

/* 実行ファイルの名前が name であるか */
static int is_image(HANDLE process, const wchar_t *name) {
    wchar_t path[WZSH_PATH_CHARS];
    DWORD len = WZSH_PATH_CHARS;
    if (!QueryFullProcessImageNameW(process, 0, path, &len)) return 0;
    const wchar_t *leaf = wcsrchr(path, L'\\');
    return _wcsicmp(leaf ? leaf + 1 : path, name) == 0;
}

/* 相手が読み込んだ MSYS / Cygwin の実行時 DLL と同じ場所にある kill.exe を探す。MSYS 製でなければ 0 を返す */
static int find_msys_kill(HANDLE process, wchar_t *path, DWORD cap) {
    enum { MAX_MODULES = 256 };
    HMODULE modules[MAX_MODULES];
    DWORD bytes = 0;
    if (!EnumProcessModules(process, modules, sizeof(modules), &bytes)) return 0;
    DWORD count = bytes / sizeof(*modules) < MAX_MODULES ? bytes / sizeof(*modules) : MAX_MODULES;
    for (DWORD i = 0; i < count; i++) {
        DWORD len = GetModuleFileNameExW(process, modules[i], path, cap);
        wchar_t *leaf = len && len < cap ? wcsrchr(path, L'\\') : NULL;
        if (!leaf || (_wcsicmp(leaf + 1, L"msys-2.0.dll") != 0 && _wcsicmp(leaf + 1, L"cygwin1.dll") != 0)) continue;
        if ((size_t)(leaf + 1 - path) + sizeof("kill.exe") > cap) return 0;
        wcscpy(leaf + 1, L"kill.exe");
        return 1;
    }
    return 0;
}

/* MSYS の kill.exe に、相手へシグナルを送らせる。起動できなければ NULL を返す */
static HANDLE start_msys_kill(const wchar_t *path, HANDLE process, int sig) {
    wchar_t cmdline[WZSH_PATH_CHARS + 64];
    const wchar_t *name = sig == SIGINT ? L"INT" : sig == SIGHUP ? L"HUP" : L"TERM";
    STARTUPINFOW si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi;
    _snwprintf(cmdline, sizeof(cmdline) / sizeof(*cmdline), L"\"%ls\" -W -s %ls %lu", path, name, (unsigned long)GetProcessId(process));
    cmdline[sizeof(cmdline) / sizeof(*cmdline) - 1] = L'\0';
    if (!CreateProcessW(path, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return NULL;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

/* スレッドが CPU に割り当てられた回数を返す。何かを待って止まっているのでなければ、または調べられなければ 0 を返す */
static ULONG count_switches_if_waiting(HANDLE thread) {
    enum { SYSTEM_THREAD_INFORMATION_CLASS = 40, STATE_WAITING = 5 };
    struct {
        LARGE_INTEGER times[3];
        ULONG wait_time;
        PVOID start;
        HANDLE id[2];
        LONG priority, base_priority;
        ULONG switches, state, reason;
    } info;
    if (!thread || NtQueryInformationThread(thread, SYSTEM_THREAD_INFORMATION_CLASS, &info, sizeof(info), NULL) != STATUS_SUCCESS) return 0;
    return info.state == STATE_WAITING ? info.switches : 0;
}

/* 最初に作られたスレッドを開く */
static HANDLE open_main_thread(HANDLE process) {
    HANDLE thread = NULL;
    return NtGetNextThread(process, NULL, THREAD_QUERY_INFORMATION | THREAD_TERMINATE, 0, 0, &thread) == STATUS_SUCCESS ? thread : NULL;
}

/*
 * シグナルを送っても主スレッドが 1 度も動かなければ、MSYS が割り込めない読み書きで止まっている。中断させると、
 * 戻ったところでシグナルが処理される。動いた相手には trap の途中の読み書きがあるため、手を出さない。
 * 混んでいて CPU を待っているだけの相手にも手を出さない。読み書きの待ちに入る寸前のスレッドに対して呼ぶと、
 * CancelSynchronousIo が戻らなくなることがある (実測)。
 */
static void unblock_msys(const target_t *t) {
    enum { REACTION_MS = 20 };
    if (!t->switches || WaitForSingleObject(t->process, REACTION_MS) == WAIT_OBJECT_0) return;
    if (count_switches_if_waiting(t->main_thread) == t->switches) CancelSynchronousIo(t->main_thread);
}

/* kill.exe の終了を待つ。送れれば 1 を返す */
static int wait_msys_kill(target_t *t, ULONGLONG deadline) {
    DWORD code = 1;
    ULONGLONG now = GetTickCount64();
    if (WaitForSingleObject(t->msys_kill, now < deadline ? (DWORD)(deadline - now) : 0) == WAIT_OBJECT_0) {
        GetExitCodeProcess(t->msys_kill, &code);
    } else {
        TerminateProcess(t->msys_kill, 1);
    }
    CloseHandle(t->msys_kill);
    t->msys_kill = NULL;
    return code == 0;
}

/* シグナルが届いたことを見届ける。fork された直後の相手はまだ受け取れないため、少し待って送り直す。届かなければ終わらせる */
static void finish_msys_kill(target_t *t, int sig, ULONGLONG deadline) {
    enum { RETRIES = 3, RETRY_MS = 30 };
    wchar_t path[WZSH_PATH_CHARS];
    int sent = wait_msys_kill(t, deadline);
    for (int i = 0; !sent && i < RETRIES && WaitForSingleObject(t->process, RETRY_MS) == WAIT_TIMEOUT; i++) {
        if (!find_msys_kill(t->process, path, WZSH_PATH_CHARS)) break;
        t->msys_kill = start_msys_kill(path, t->process, sig);
        sent = t->msys_kill && wait_msys_kill(t, deadline);
    }
    if (sent) unblock_msys(t);
    else TerminateProcess(t->process, EXIT_BY_CONSOLE_EVENT);
}

/* グループを分けて起動した相手は Ctrl-C を無視する。届ける間だけ受け付けるようにする */
static void unblock_interrupt(target_t *t, uint64_t peb) {
    uint64_t address = wzsh_console_flags_address(t->process, peb);
    uint32_t flags = 0;
    if (!address || !wzsh_read_remote(t->process, address, &flags, sizeof(flags)) || !(flags & 1)) return;
    flags &= ~1U;
    if (WriteProcessMemory(t->process, (LPVOID)(uintptr_t)address, &flags, sizeof(flags), NULL)) t->blocked_flags = address;
}

/* 印を戻す。戻さないと、端末の Ctrl-C がバックグラウンドのジョブにも届いてしまう */
static void block_interrupt(const target_t *t) {
    uint32_t flags = 0;
    if (!t->blocked_flags || !wzsh_read_remote(t->process, t->blocked_flags, &flags, sizeof(flags))) return;
    flags |= 1;
    WriteProcessMemory(t->process, (LPVOID)(uintptr_t)t->blocked_flags, &flags, sizeof(flags), NULL);
}

/*
 * 相手が main() の前であるか。ほかのプログラムが起動した子 (is_child) であれば、動き出すのを少し待つ。MSYS は、
 * fork の途中の子が終わると警告を出してやり直すため、すぐに終わらせると、親の後始末の出力に混ざってしまう。
 */
static int has_not_started(HANDLE process, uint64_t peb, int is_child) {
    enum { START_LIMIT_MS = 100 };
    ULONGLONG deadline = GetTickCount64() + START_LIMIT_MS;
    while (wzsh_is_initializing(process, peb)) {
        if (!is_child || GetTickCount64() >= deadline) return 1;
        Sleep(1);
    }
    return 0;
}

/*
 * 相手 1 つへ通知を始める。通知を渡せない相手は、その場で終わらせる。
 * main() の前の相手には失うものが無い。cmd.exe は後始末を書く手段を持たず、バッチファイルでは Ctrl-C を受けると
 * 「終了しますか」と端末に尋ねて待ち続けるため、INT では直接終わらせる。
 */
static void start_notifying(target_t *t, int sig, int is_child) {
    wchar_t msys_kill[WZSH_PATH_CHARS];
    LPTHREAD_START_ROUTINE routine = ctrl_routine();
    uint64_t peb = wzsh_peb_address(t->process);
    int direct = !peb || has_not_started(t->process, peb, is_child) || (sig == SIGINT && is_image(t->process, L"cmd.exe"));
    if (!direct && find_msys_kill(t->process, msys_kill, WZSH_PATH_CHARS)) {
        t->is_msys = 1;
        t->main_thread = open_main_thread(t->process);
        t->switches = count_switches_if_waiting(t->main_thread);
        t->msys_kill = start_msys_kill(msys_kill, t->process, sig);
    } else if (!direct && has_same_routine(t->process, routine)) {
        if (sig == SIGINT) unblock_interrupt(t, peb);
        t->thread = CreateRemoteThread(t->process, NULL, 0, routine, (LPVOID)(uintptr_t)event_of_signal(sig), 0, NULL);
    }
    if (!t->thread && !t->msys_kill) TerminateProcess(t->process, EXIT_BY_CONSOLE_EVENT);
}

/* 通知に要る権限で開く。足りなければ、終了だけができる権限で開く */
static HANDLE open_target(DWORD pid) {
    DWORD least = PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;
    DWORD full = least | PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE;
    HANDLE process = OpenProcess(full, FALSE, pid);
    return process ? process : OpenProcess(least, FALSE, pid);
}

static void free_targets(targets_t *t) {
    for (DWORD i = 0; i < t->count; i++) {
        if (t->items[i].thread) CloseHandle(t->items[i].thread);
        if (t->items[i].main_thread) CloseHandle(t->items[i].main_thread);
        CloseHandle(t->items[i].process);
    }
    if (t->job) CloseHandle(t->job);
    free(t->items);
    free(t);
}

/* Job にいるプロセスの一覧を返す (free() で解放する)。失敗すれば NULL を返す */
static JOBOBJECT_BASIC_PROCESS_ID_LIST *list_members(HANDLE job) {
    DWORD bytes = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + MAX_MEMBERS * sizeof(ULONG_PTR);
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = (JOBOBJECT_BASIC_PROCESS_ID_LIST *)calloc(1, bytes);
    if (!list || QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, bytes, NULL) ||
        GetLastError() == ERROR_MORE_DATA) {
        return list;
    }
    DWORD err = GetLastError();
    free(list);
    SetLastError(err);
    return NULL;
}

static int is_target(const targets_t *t, DWORD pid) {
    for (DWORD i = 0; i < t->count; i++) if (GetProcessId(t->items[i].process) == pid) return 1;
    return 0;
}

/* 同じ zsh.exe で動いている相手の、変数の値を読む。base は相手の zsh.exe が読み込まれた番地 */
static int read_remote_flag(HANDLE process, uint64_t base, const int *own) {
    int value = 0;
    uint64_t offset = (uint64_t)((const char *)own - (const char *)GetModuleHandleW(NULL));
    return wzsh_read_remote(process, base + offset, &value, sizeof(value)) && value;
}

/*
 * 別のセッションの zsh を支える者 (fork した子と Broker) であるか。通知の対象にも、強制終了の対象にもしない。
 * fork した子には登録したハンドラが無く、通知すると trap を飛ばして終わる。代表の zsh が、受け取った通知をシグナルとして
 * 配る。Broker は、サブシェルの trap から外部コマンドを起動するのに要り、セッションの全員が終われば自分で終わる。
 */
static int is_shell_helper(HANDLE process) {
    /* 起動時の名前はジャンクションを含むことがあるため、自分の名前も相手と同じ方法で調べる */
    wchar_t own[WZSH_PATH_CHARS], theirs[WZSH_PATH_CHARS];
    DWORD own_len = WZSH_PATH_CHARS, len = WZSH_PATH_CHARS;
    uint64_t base = 0, peb = wzsh_peb_address(process);
    return peb && QueryFullProcessImageNameW(GetCurrentProcess(), 0, own, &own_len) &&
           QueryFullProcessImageNameW(process, 0, theirs, &len) && _wcsicmp(own, theirs) == 0 &&
           wzsh_read_remote(process, peb + PEB_IMAGE_BASE, &base, sizeof(base)) &&
           (read_remote_flag(process, base, &g_is_forked_child) || read_remote_flag(process, base, &g_is_broker));
}

/* 相手にしてよい Job の一員であるか。画面を受け持つ conhost は、使う者がいなくなれば自分で終わるため除く */
static int is_eligible(HANDLE process, HANDLE job) {
    BOOL member = FALSE;
    /* PID が再利用されていないことを、Job に属することで確かめる */
    return IsProcessInJob(process, job, &member) && member && !is_image(process, L"conhost.exe") && !is_shell_helper(process);
}

/* 通知の後に Job へ加わった者を終わらせ、その数を返す */
static int end_newcomers(const targets_t *t) {
    int ended = 0;
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = list_members(t->job);
    for (DWORD i = 0; list && i < list->NumberOfProcessIdsInList; i++) {
        DWORD pid = (DWORD)list->ProcessIdList[i];
        HANDLE process = is_target(t, pid) ? NULL : open_target(pid);
        if (!process) continue;
        if (is_eligible(process, t->job)) ended += TerminateProcess(process, EXIT_BY_CONSOLE_EVENT) != 0;
        CloseHandle(process);
    }
    free(list);
    return ended;
}

/*
 * 全員のハンドラが戻るのを待ち、それでも終わらない相手を終わらせる。閉じる・シャットダウンの通知の後に、OS が行うのと
 * 同じ扱いである。後始末が続く間はハンドラが戻らないため、時間は限らない。全員を待つのは、通知を無視して子の終了を
 * 待つだけの起動役 (scoop の shim など) を、子の後始末の途中で終わらせないためである。
 * 終わらせた相手がいれば、待つ間に起動された子も残さない。MSYS 製は TERM の後も trap の続きを動かすため、対象にしない。
 */
static DWORD WINAPI end_survivors(LPVOID param) {
    targets_t *t = (targets_t *)param;
    int forced = 0, has_msys = 0;
    for (DWORD i = 0; i < t->count; i++) {
        if (t->items[i].thread) WaitForSingleObject(t->items[i].thread, INFINITE);
    }
    ULONGLONG deadline = GetTickCount64() + EXIT_GRACE_MS;
    for (DWORD i = 0; i < t->count; i++) {
        ULONGLONG now = GetTickCount64();
        has_msys |= t->items[i].is_msys;
        if (!t->items[i].thread) continue;
        if (WaitForSingleObject(t->items[i].process, now < deadline ? (DWORD)(deadline - now) : 0) == WAIT_TIMEOUT) {
            TerminateProcess(t->items[i].process, EXIT_BY_CONSOLE_EVENT);
            forced = 1;
        }
    }
    /* 終わらせる間にも子が増えることがあるため、いなくなるまで調べる */
    for (int i = 0; forced && t->job && !has_msys && i < 20 && end_newcomers(t); i++) Sleep(1);
    free_targets(t);
    InterlockedDecrement(&s_watchers);
    return 0;
}

/* Broker の終了前に、通知した相手の見届けが済むまで待つ。途中でやめると、終わらない相手が残ってしまう */
void wzsh_notify_drain(void) {
    while (s_watchers > 0) Sleep(5);
}

/* 「Ctrl-C を無視する」印を元に戻す。ハンドラが長く続くときは、終わるのを待たない */
static void block_interrupts(const targets_t *t) {
    ULONGLONG deadline = GetTickCount64() + UNBLOCK_LIMIT_MS;
    for (DWORD i = 0; i < t->count; i++) {
        ULONGLONG now = GetTickCount64();
        if (!t->items[i].blocked_flags) continue;
        if (t->items[i].thread) WaitForSingleObject(t->items[i].thread, now < deadline ? (DWORD)(deadline - now) : 0);
        block_interrupt(&t->items[i]);
    }
}

/*
 * 全員へ通知を始める。kill.exe は起動に時間がかかるため、次の相手へ進む前に、送り終えるのを待つ。待たないと、すぐに届く
 * ネイティブ製の子が先に終わり、親の bash が、自分に届くまでの間に台本の続きを動かしてしまう。
 */
static void start_in_order(targets_t *t, int sig) {
    ULONGLONG deadline = GetTickCount64() + MSYS_ORDER_LIMIT_MS;
    for (DWORD i = 0; i < t->count; i++) {
        start_notifying(&t->items[i], sig, i > 0);
        ULONGLONG now = GetTickCount64();
        if (t->items[i].msys_kill && i + 1 < t->count && now < deadline) {
            WaitForSingleObject(t->items[i].msys_kill, (DWORD)(deadline - now));
        }
    }
}

/* 全員へ届ける。t の所有権を受け取る */
static void notify_targets(targets_t *t, int sig) {
    if (sig == SIGINT) AcquireSRWLockExclusive(&s_unblocking);
    start_in_order(t, sig);
    if (sig == SIGINT) {
        block_interrupts(t);
        ReleaseSRWLockExclusive(&s_unblocking);
    }
    ULONGLONG deadline = GetTickCount64() + MSYS_KILL_LIMIT_MS;
    for (DWORD i = 0; i < t->count; i++) {
        if (t->items[i].msys_kill) finish_msys_kill(&t->items[i], sig, deadline);
    }
    HANDLE watcher = NULL;
    if (sig != SIGINT) {
        InterlockedIncrement(&s_watchers);
        watcher = CreateThread(NULL, 0, end_survivors, t, 0, NULL);
        if (!watcher) InterlockedDecrement(&s_watchers);
    }
    if (watcher) CloseHandle(watcher);
    else free_targets(t);
}

/* 相手を cap 個まで入れられる一覧を作る */
static targets_t *new_targets(DWORD cap) {
    targets_t *t = (targets_t *)calloc(1, sizeof(*t));
    if (t) t->items = (target_t *)calloc(cap, sizeof(*t->items));
    if (t && t->items) return t;
    free(t);
    return NULL;
}

/* 表に無いプログラム 1 つへ届ける。呼び出し元が相手のハンドルを開いている間に呼ぶ (PID の再利用を防ぐため) */
DWORD wzsh_notify_process(DWORD pid, int sig) {
    targets_t *t = new_targets(1);
    if (!t) return ERROR_OUTOFMEMORY;
    t->items[0].process = open_target(pid);
    if (!t->items[0].process) {
        DWORD err = GetLastError();
        free_targets(t);
        return err;
    }
    t->count = 1;
    notify_targets(t, sig);
    return 0;
}

/*
 * 作られた順に並べる。子のほうへ先に届くと、親のシェルは子が終わったのを見て、自分に届くまでの間に台本の続きを動かして
 * しまう。Job の一覧の順は、入れ子の Job があると、作られた順にならない。
 */
static void insert_by_age(targets_t *t, HANDLE process) {
    FILETIME created = {0}, unused;
    GetProcessTimes(process, &created, &unused, &unused, &unused);
    target_t item = { .process = process, .born = ((uint64_t)created.dwHighDateTime << 32) | created.dwLowDateTime };
    DWORD at = t->count++;
    for (; at > 0 && t->items[at - 1].born > item.born; at--) t->items[at] = t->items[at - 1];
    t->items[at] = item;
}

/* 端末の Ctrl-C を、自分で受け取れる相手であるか。MSYS 製は、標準入力が端末でなければ無視する */
static int takes_terminal_interrupt(HANDLE process) {
    wchar_t path[WZSH_PATH_CHARS];
    uint64_t peb = wzsh_peb_address(process);
    return peb && !wzsh_is_initializing(process, peb) && !find_msys_kill(process, path, WZSH_PATH_CHARS);
}

static void add_member(targets_t *t, HANDLE job, DWORD pid, int msys_only) {
    HANDLE process = open_target(pid);
    if (!process) return;
    if (is_eligible(process, job) && !(msys_only && takes_terminal_interrupt(process))) insert_by_age(t, process);
    else CloseHandle(process);
}

/* Job の全員へ届ける。msys_only が真なら、端末の Ctrl-C の取り次ぎとして、自分で受け取れる相手を除く (二重に届くため) */
DWORD wzsh_notify_job(HANDLE job, int sig, int msys_only) {
    HANDLE self = GetCurrentProcess();
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = list_members(job);
    if (!list) return GetLastError();
    targets_t *t = new_targets(MAX_MEMBERS);
    if (!t) {
        free(list);
        return ERROR_OUTOFMEMORY;
    }
    DuplicateHandle(self, job, self, &t->job, 0, FALSE, DUPLICATE_SAME_ACCESS);
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; i++) add_member(t, job, (DWORD)list->ProcessIdList[i], msys_only);
    free(list);
    notify_targets(t, sig);
    return 0;
}
