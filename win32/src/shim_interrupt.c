/*
 * shim_interrupt.c - 端末の Ctrl-C を、フォアグラウンドのプロセスグループへもれなく届ける
 *
 * conhost が Ctrl-C を伝えるのは、その瞬間にコンソールへ接続しているプロセスだけである。外部プログラムは
 * 起動してから接続するまでに数ミリ秒かかり、終了の途中でも受け取れない。短いプログラムを繰り返すループでは、
 * そのどちらかに当たることが多い。Linux のカーネルにはこの隙間が無いため、ここで埋める。
 */
#include "winzsh_internal.h"

#define SIGINT_BIT (1ULL << SIGINT)

#define FILETIME_PER_MS 10000ULL
/*
 * 起動からこの時間内に Ctrl-C を受け、続くこの時間内に終わったプログラムは、受け取る前に自分で終わったとみなす。
 * 終了処理に入ったプログラムには Ctrl-C が効かないが、プロセスの終了時刻は、その処理の最後に決まるためである。
 */
#define EXITING_MAX_AGE_MS 50
#define EXITING_LIMIT_MS 1
/*
 * conhost が Ctrl-C を配るより、この時間以上前に生まれたプログラムは、端末へつながっていて受け取ったとみなす。
 * つながるのは、起動から通常 3 ミリ秒以内である。
 */
#define LATE_ATTACH_MS 10
/* Ctrl-C を受けた cmd.exe が、続くこの時間内に終わったら、Ctrl-C で終わったとみなす */
#define CMD_EXIT_LIMIT_MS 200

/* 起動の途中かどうかを調べる外部プログラム */
typedef struct {
    DWORD exec_pid;
    DWORD wrapper_pid;
    uint64_t job;                   /* ラッパでのハンドル値 */
    uint64_t interrupted_at;        /* 最後に受け持った Ctrl-C の時刻 */
} program_t;

/* Ctrl-C を配った後、共有メモリのロックを離してから行う操作 */
typedef struct {
    DWORD notify[WZSH_MAX_PROCS + 1]; /* 起こす zsh (ZLE の分を 1 つ足す) */
    program_t programs[WZSH_MAX_PROCS];
    DWORD breaks[WZSH_MAX_PROCS];   /* CTRL_BREAK を送るコンソールのグループ */
    int notify_count, break_count;
    int ignored;                    /* Ctrl-C を無視するプログラムがいた */
    uint64_t pressed_at;
} interrupt_plan_t;

__declspec(dllimport) NTSTATUS NTAPI NtQueryInformationProcess(HANDLE, int, PVOID, ULONG, PULONG);

/* PEB と RTL_USER_PROCESS_PARAMETERS の配置。ヘッダでは非公開 */
enum {
    PEB_LDR = 0x18, PEB_PARAMETERS = 0x20, PEB_FLAGS = 0x50, PEB32_LDR = 0x0C, PEB32_FLAGS = 0x28,
    PEB_FLAG_INITIALIZING = 2, PARAMS_CONSOLE = 0x10, PARAMS_CONSOLE_FLAGS = 0x18, CONSOLE_IGNORES_CTRL_C = 1
};

int wzsh_read_remote(HANDLE process, uint64_t address, void *out, SIZE_T size) {
    return ReadProcessMemory(process, (LPCVOID)(uintptr_t)address, out, size, NULL);
}

/*
 * main() の前 (DLL の読み込みと初期化の途中) であるか。conhost の Ctrl-C を取りこぼすのは、この間だけである。
 * まだ何も始めていないため、終わらせても失われるものは無い。調べられなければ 0 を返す。
 */
int wzsh_is_initializing(HANDLE process, uint64_t peb) {
    enum { WOW64_INFORMATION = 26 };
    ULONG_PTR peb32 = 0;
    BOOL is_32bit = FALSE;
    uint64_t ldr = 0;
    uint32_t flags = 0;
    if (!IsWow64Process(process, &is_32bit)) return 0;
    if (is_32bit) {
        if (NtQueryInformationProcess(process, WOW64_INFORMATION, &peb32, sizeof(peb32), NULL) < 0 || !peb32) return 0;
        if (!wzsh_read_remote(process, peb32 + PEB32_LDR, &ldr, 4) || !wzsh_read_remote(process, peb32 + PEB32_FLAGS, &flags, 4)) return 0;
    } else if (!wzsh_read_remote(process, peb + PEB_LDR, &ldr, 8) || !wzsh_read_remote(process, peb + PEB_FLAGS, &flags, 4)) {
        return 0;
    }
    return !ldr || (flags & PEB_FLAG_INITIALIZING);
}

/* 相手の PEB の番地を返す。調べられなければ 0 を返す */
uint64_t wzsh_peb_address(HANDLE process) {
    struct { ULONG_PTR exit_status, peb, affinity, priority, pid, parent; } info;
    return NtQueryInformationProcess(process, 0, &info, sizeof(info), NULL) >= 0 ? info.peb : 0;
}

/* 「Ctrl-C を無視する」印 (CONSOLE_IGNORES_CTRL_C) のある番地を返す。調べられなければ 0 を返す */
uint64_t wzsh_console_flags_address(HANDLE process, uint64_t peb) {
    uint64_t params = 0;
    return wzsh_read_remote(process, peb + PEB_PARAMETERS, &params, 8) && params ? params + PARAMS_CONSOLE_FLAGS : 0;
}

/* 同じ端末の Ctrl-C を受け取る設定で起動されたか。別のコンソールや、別のグループで起動された子は受け取らない */
static int accepts_interrupt(HANDLE process, uint64_t peb) {
    uint64_t params = 0;
    int64_t console = 0;
    uint32_t flags = 0;
    return wzsh_read_remote(process, peb + PEB_PARAMETERS, &params, 8) &&
           wzsh_read_remote(process, params + PARAMS_CONSOLE, &console, 8) &&
           wzsh_read_remote(process, params + PARAMS_CONSOLE_FLAGS, &flags, 4) &&
           console >= 0 && !(flags & CONSOLE_IGNORES_CTRL_C);
}

/* conhost がこの Ctrl-C を配った時刻 (FILETIME)。このスレッドは、配るときに作られる。混んでいると、動き出すのは遅れる */
uint64_t wzsh_interrupt_delivery_time(void) {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) GetSystemTimePreciseAsFileTime(&created);
    return (uint64_t)created.dwHighDateTime << 32 | created.dwLowDateTime;
}

/* Ctrl-C が配られたときに、まだ端末へつながっていなかったおそれがあるか */
static int may_have_attached_late(HANDLE process) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    uint64_t born = (uint64_t)created.dwHighDateTime << 32 | created.dwLowDateTime;
    return wzsh_interrupt_delivery_time() < born + LATE_ATTACH_MS * FILETIME_PER_MS;
}

/*
 * job に属する pid が起動の途中であれば、既定の Ctrl-C と同じ終了コードで終わらせる。
 * resend が真なら、受け取れないまま動き出したおそれのあるものへ改めて届ける。既に何かを始めているため、終わらせはしない。
 */
static void end_if_initializing(HANDLE job, DWORD pid, int is_main, int resend) {
    uint64_t peb;
    BOOL member = FALSE;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ | PROCESS_TERMINATE, FALSE, pid);
    if (!h) return;
    /* PID が再利用されていないことを、Job に属することで確かめる */
    if (IsProcessInJob(h, job, &member) && member && (peb = wzsh_peb_address(h)) != 0) {
        int accepts = accepts_interrupt(h, peb);
        if ((is_main || accepts) && wzsh_is_initializing(h, peb)) {
            TerminateProcess(h, EXIT_BY_CONSOLE_EVENT);
        } else if (resend && accepts && may_have_attached_late(h)) {
            wzsh_notify_process(pid, SIGINT);
        }
    }
    CloseHandle(h);
}

/* プログラムと、それが起動した子の全員が属する Job を開く。開けなければ NULL を返す */
static HANDLE open_program_job(DWORD wrapper_pid, uint64_t job_in_wrapper) {
    HANDLE job = NULL;
    HANDLE wrapper = OpenProcess(PROCESS_DUP_HANDLE, FALSE, wrapper_pid);
    if (!wrapper) return NULL;
    DuplicateHandle(wrapper, (HANDLE)(uintptr_t)job_in_wrapper, GetCurrentProcess(), &job, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CloseHandle(wrapper);
    return job;
}

/* プログラムと、それが起動した子のうち、起動の途中のものを終わらせる */
static void end_initializing_programs(const program_t *p, uint64_t resend) {
    enum { MAX_MEMBERS = 256 };
    HANDLE job = open_program_job(p->wrapper_pid, p->job);
    DWORD bytes = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + MAX_MEMBERS * sizeof(ULONG_PTR);
    JOBOBJECT_BASIC_PROCESS_ID_LIST *list = (JOBOBJECT_BASIC_PROCESS_ID_LIST *)calloc(1, bytes);
    if (job && list && (QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, bytes, NULL) ||
                        GetLastError() == ERROR_MORE_DATA)) {
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; i++) {
            DWORD pid = (DWORD)list->ProcessIdList[i];
            end_if_initializing(job, pid, pid == p->exec_pid, resend && p->interrupted_at == resend);
        }
    }
    free(list);
    if (job) CloseHandle(job);
}

/*
 * グループにいる外部プログラムのうち、起動の途中のものを終わらせる。生きている者がいなければ 0 を返す。
 * resend が 0 でなければ、その時刻の Ctrl-C を受け持つのに受け取れなかったものへ、改めて届ける。
 */
static int end_initializing_in_group(DWORD pgid, program_t *programs, uint64_t resend) {
    int alive = 0, count = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!wzsh_slot_is_alive(s) || s->pgid != pgid) continue;
        alive = 1;
        if ((s->ignored_sigs & SIGINT_BIT) || wzsh_slot_is_shell(s)) continue;
        programs[count++] = (program_t){ s->win32_exec_pid, s->wrapper_pid, s->exec_job, s->interrupted_at };
    }
    wzsh_shm_unlock();
    for (int i = 0; i < count; i++) end_initializing_programs(&programs[i], resend);
    return alive;
}

/* 端末の前面にいるグループ */
static DWORD foreground_group(void) {
    return g_shm->fg_pgid ? g_shm->fg_pgid : g_my_pgid;
}

/* 前面のジョブを起動したシェルのグループ。前面を移すシェルがまだいなければ、代表の zsh のグループを返す */
DWORD wzsh_shell_group(void) {
    return g_shm->shell_pgid ? g_shm->shell_pgid : g_shm->root_pid;
}

/*
 * conhost は、端末につながったプロセスへ Ctrl-C を順に配る。zsh の番が来るまでにかかる時間の上限とみなす値。
 * これより前に終わったジョブは、今回ではなく、前の Ctrl-C で終わったものである。
 */
#define DELIVERY_SPREAD_MS 30

/*
 * 最後に押された Ctrl-C が、外部プログラムへ配り済みであるか（ロック保持前提）。前の Ctrl-C を受けても動き続けた
 * プログラムには、そのときの時刻が残っている。最後に押された時刻より古ければ、今回はまだ配っていない。
 */
static int has_last_interrupt(const wzsh_proc_slot_t *slot) {
    enum { CLOCK_ERROR_MS = 50 };
    FILETIME ft;
    if (!slot->interrupted_at) return 0;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t now = (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    uint64_t since_delivery = now > slot->interrupted_at ? (now - slot->interrupted_at) / FILETIME_PER_MS : 0;
    return since_delivery <= GetTickCount64() - (ULONGLONG)g_shm->last_interrupt + CLOCK_ERROR_MS;
}

/* 終わった外部プログラムの記録。ラッパだけが持つ。まだ終わっていなければ、時刻は 0 である */
static wzsh_program_end_t s_program_end;

/*
 * 終わった外部プログラムを、終了コードによらず、interrupted_at に配られた Ctrl-C で終わったものとするか。
 * 1 つは、既に終了処理に入っていて受け取れなかった場合である。もう 1 つは cmd.exe である。cmd.exe は Ctrl-C を
 * 受けてもエラーにせずに終わることが多く、利用者が処理を書く手段も無い。これら以外が返した値は、そのまま伝える。
 */
static int ended_by_interrupt(const wzsh_program_end_t *end, uint64_t interrupted_at) {
    if (!end->ended_at) return 0;
    if (end->ended_at <= interrupted_at) return 1;
    uint64_t lasted = end->ended_at - interrupted_at;
    if (end->is_lone_cmd && lasted < CMD_EXIT_LIMIT_MS * FILETIME_PER_MS) return 1;
    return interrupted_at - end->started_at < EXITING_MAX_AGE_MS * FILETIME_PER_MS && lasted < EXITING_LIMIT_MS * FILETIME_PER_MS;
}

/*
 * 端末の Ctrl-C は、zsh が配るのを待たずに、プログラムへも直接届く。配る前に終わった前面の外部プログラムを
 * 記録する（ロック保持前提）。混んでいると、配り始めるのは数十ミリ秒遅れる。その間に終わったことを知らないと、
 * 同じ Ctrl-C をシェルや次のジョブへ配り、続きのコマンドを取り消したり、trap を 2 回動かしたりする
 * (zsh は、ジョブが SIGINT で終わると自分の trap も実行する)。
 * 前面にいないジョブ (止めてから bg で再開したものなど) の終了は、前面へ配るのを妨げないよう記録しない。
 */
void wzsh_interrupt_note_early_exit(const wzsh_proc_slot_t *slot) {
    if (wzsh_slot_is_shell(slot) || slot->notified_sig == SIGINT || has_last_interrupt(slot)) return;
    if (slot->pgid != foreground_group()) return;
    g_shm->early_exit_pgid = slot->pgid;
    wzsh_program_end_t end = s_program_end;
    end.by_interrupt = slot->term_sig == SIGINT;
    if (end.by_interrupt) {
        FILETIME now;
        GetSystemTimePreciseAsFileTime(&now);
        end.ended_at = (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
    }
    g_shm->early_exit = end;
}

/*
 * 今の Ctrl-C を受けて、zsh が配る前に終わったジョブのグループを返す。無ければ 0 を返す（ロック保持前提）。
 * 自分で処理して終わったプログラムは、配られた時刻より後に終わっている。それより前に終わっていたか、受け取れずに
 * 終わったものは当たらない。その Ctrl-C はシェルが受け取る。短いプログラムを繰り返すループを止められるようにするためである。
 */
static DWORD early_exit_group(void) {
    const wzsh_program_end_t *end = &g_shm->early_exit;
    uint64_t delivered_at = wzsh_interrupt_delivery_time();
    int took = end->by_interrupt ? end->ended_at + DELIVERY_SPREAD_MS * FILETIME_PER_MS >= delivered_at
                                 : end->ended_at && !ended_by_interrupt(end, delivered_at);
    return took ? g_shm->early_exit_pgid : 0;
}

/* グループに、生きている者か、終わったことを親がまだ知らない先頭がいるか（ロック保持前提） */
static int has_members(DWORD pgid) {
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (s->in_use && s->pgid == pgid && (wzsh_slot_is_alive(s) || s->pid == pgid)) return 1;
    }
    return 0;
}

/* 今の Ctrl-C を、シェルが既にジョブの終了として受け取り、先へ進んでいるか（ロック保持前提） */
static int is_interrupt_spent(void) {
    DWORD early = early_exit_group();
    return early && (foreground_group() != early || !has_members(early));
}

/* 起動の途中のものは数ミリ秒で動き出すため、Ctrl-C を受けたら他の処理より先に呼ぶ */
static void end_initializing_in_foreground(program_t *programs) {
    wzsh_shm_lock();
    DWORD fg = is_interrupt_spent() ? 0 : foreground_group();
    wzsh_shm_unlock();
    if (fg && !end_initializing_in_group(fg, programs, 0)) end_initializing_in_group(wzsh_shell_group(), programs, 0);
}

/* 前面のグループにいる外部プログラムか、それが起動した子であるか */
static int is_run_by_foreground(HANDLE process) {
    BOOL member = FALSE;
    for (int i = 0; i < g_shm->procs_used && !member; i++) {
        wzsh_shm_lock();
        wzsh_proc_slot_t s = g_shm->procs[i];
        wzsh_shm_unlock();
        if (!wzsh_slot_is_alive(&s) || s.pgid != g_shm->fg_pgid || wzsh_slot_is_shell(&s)) continue;
        HANDLE job = open_program_job(s.wrapper_pid, s.exec_job);
        if (!job) continue;
        if (!IsProcessInJob(process, job, &member)) member = FALSE;
        CloseHandle(job);
    }
    return member;
}

/*
 * 前面の外部プログラムが、ジョブ制御をする別の zsh を同じ端末で動かしているか。間に別のプログラムを挟むと、内側の
 * zsh はプロセス表を共有しない。Unix なら前面は内側のジョブへ移っており、端末のキーは内側だけに届く。
 */
int wzsh_foreground_runs_job_shell(void) {
    enum { MAX_CONSOLE_PROCESSES = 1024 };
    DWORD pids[MAX_CONSOLE_PROCESSES];
    DWORD count = GetConsoleProcessList(pids, MAX_CONSOLE_PROCESSES);
    if (count > MAX_CONSOLE_PROCESSES) return 0;    /* 多すぎると、一覧は返らない */
    for (DWORD i = 0; i < count; i++) {
        if (pids[i] == g_real_pid || !wzsh_is_job_shell(pids[i])) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
        int found = process && is_run_by_foreground(process);
        if (process) CloseHandle(process);
        if (found) return 1;
    }
    return 0;
}

/* 外部プログラムへの操作を決める（ロック保持前提） */
static void plan_program(wzsh_proc_slot_t *s, interrupt_plan_t *plan) {
    s->interrupted_at = plan->pressed_at;
    s->notified_sig = 0;
    if (s->exec_new_group) {
        plan->breaks[plan->break_count++] = s->win32_exec_pid;
    } else if (s->exec_ignores_interrupt) {
        plan->ignored = 1;
    }
}

/* グループの全員への配送を決める。生きている者がいなければ 0 を返す（ロック保持前提） */
static int plan_group(DWORD pgid, interrupt_plan_t *plan) {
    int alive = 0;
    for (int i = 0; i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!wzsh_slot_is_alive(s) || s->pgid != pgid) continue;
        alive = 1;
        if (s->ignored_sigs & SIGINT_BIT) continue;
        if (wzsh_slot_is_shell(s)) {
            s->pending_sigs |= SIGINT_BIT;
            plan->notify[plan->notify_count++] = s->pid;
        } else {
            plan_program(s, plan);
        }
    }
    if (alive) InterlockedExchange((volatile LONG *)&g_shm->interrupted_pgid, (LONG)pgid);
    return alive;
}

/* 配る相手を決め、そのグループを返す。配る必要が無ければ 0 を返す（ロック保持前提） */
static DWORD plan_interrupt(interrupt_plan_t *plan) {
    DWORD early = early_exit_group();
    int spent = is_interrupt_spent();
    g_shm->early_exit_pgid = 0;
    if (spent) return 0;
    /* 前面を取る側は「書いてから回数を見る」ため、こちらは「数えてから前面を見る」(wzsh_interrupt_after_foreground) */
    InterlockedIncrement(&g_shm->interrupts);
    DWORD fg = foreground_group();
    if (plan_group(fg, plan)) return fg;
    if (early) {
        /* 続けて fork されるパイプラインの残りの段へ伝える */
        InterlockedExchange((volatile LONG *)&g_shm->interrupted_pgid, (LONG)early);
        return 0;
    }
    fg = wzsh_shell_group();
    plan_group(fg, plan);
    return fg;
}

/* ZLE のウィジェットが動いていれば、その zsh へも配る（ロック保持前提） */
static void plan_busy_zle(interrupt_plan_t *plan) {
    wzsh_proc_slot_t *zle = g_shm->zle_interrupt_lent ? wzsh_shm_find_proc(g_shm->zle_pid) : NULL;
    if (!zle || !wzsh_slot_is_alive(zle)) return;
    zle->pending_sigs |= SIGINT_BIT;
    plan->notify[plan->notify_count++] = zle->pid;
}

/*
 * 端末の Ctrl-C をフォアグラウンドのプロセスグループへ配り、未読の入力を捨てる。
 * ジョブが終わってからシェルが端末を取り戻すまでの間は、受け取る者がいないため、シェルのグループへ配る。
 * ZLE のウィジェットが Ctrl-C を無視するプログラムを待っている場合は、終わった時点で続きをやめるよう ZLE にも配る。
 * pressed_at は、Ctrl-C が配られた時刻 (FILETIME) である。
 */
void wzsh_forward_console_interrupt(uint64_t pressed_at) {
    interrupt_plan_t *plan = (interrupt_plan_t *)calloc(1, sizeof(*plan));
    if (!plan) return;
    plan->pressed_at = pressed_at;
    end_initializing_in_foreground(plan->programs);
    wzsh_console_discard_input();

    wzsh_shm_lock();
    DWORD group = plan_interrupt(plan);
    if (plan->ignored) plan_busy_zle(plan);
    wzsh_shm_unlock();

    for (int i = 0; i < plan->notify_count; i++) {
        wzsh_notify_pid_event(plan->notify[i]);
        wzsh_interrupt_pipe_write(plan->notify[i]);
    }
    /* 上の処理の間に、同じグループで起動されたものを拾う。1 度の Ctrl-C を 2 度届けないよう、送り直すのはここだけにする */
    if (group) end_initializing_in_group(group, plan->programs, pressed_at);
    for (int i = 0; i < plan->break_count; i++) GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, plan->breaks[i]);
    free(plan);
}

/* 外部プログラムの終了を記録する。終了を公開する前に呼ぶ */
void wzsh_interrupt_note_program_end(HANDLE child, HANDLE job, const wchar_t *path) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage;
    FILETIME created, exited, kernel, user;
    const wchar_t *leaf = wcsrchr(path, L'\\');
    if (GetProcessTimes(child, &created, &exited, &kernel, &user)) {
        s_program_end.started_at = (uint64_t)created.dwHighDateTime << 32 | created.dwLowDateTime;
        s_program_end.ended_at = (uint64_t)exited.dwHighDateTime << 32 | exited.dwLowDateTime;
    }
    s_program_end.is_lone_cmd = _wcsicmp(leaf ? leaf + 1 : path, L"cmd.exe") == 0 && job &&
        QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &usage, sizeof(usage), NULL) &&
        usage.TotalProcesses == 1;
}

/* 終了するプロセスが、受け取った SIGINT で終わったと報告すべきか（ロック保持前提）。配送される前に終わった zsh も当たる */
int wzsh_exits_by_interrupt(const wzsh_proc_slot_t *slot) {
    if (slot->interrupted_at) return ended_by_interrupt(&s_program_end, slot->interrupted_at);
    return (slot->pending_sigs & SIGINT_BIT) && !((slot->ignored_sigs | slot->caught_sigs) & SIGINT_BIT);
}

long wzsh_count_interrupts(void) {
    return g_shm ? g_shm->interrupts : 0;
}

int wzsh_interrupted_by_terminal(long *seen) {
    if (!g_shm || g_shm->interrupts == *seen || g_shm->interrupted_pgid != g_my_pgid) return 0;
    *seen = g_shm->interrupts;
    return 1;
}

/* fork を始めた時点の Ctrl-C の回数。子にも写し取られる */
static LONG s_interrupts_at_fork;
/* fork した時点の、親のグループ */
static DWORD s_group_at_fork;
/* 自分を終わらせる SIGINT が、親のグループにも届いたものであるか */
static int s_parent_interrupted;

/* fork の直前に呼ぶ。届いていてもまだ処理していない Ctrl-C は、fork の最中に届いたものとして扱う */
void wzsh_interrupt_before_fork(void) {
    if (!g_shm) return;
    s_group_at_fork = g_my_pgid;
    wzsh_shm_lock();
    int unhandled = g_my_slot && (g_my_slot->pending_sigs & SIGINT_BIT) && g_shm->interrupted_pgid == g_my_slot->pgid;
    s_interrupts_at_fork = g_shm->interrupts - unhandled;
    wzsh_shm_unlock();
}

/*
 * fork の最中に親のグループへ届いた Ctrl-C を、まだプロセス表に無かった子にも伝える（ロック保持前提）。
 * 子が生まれた後に届いたのと同じ結果になる。
 */
void wzsh_interrupt_share_with_child(wzsh_proc_slot_t *child) {
    if (g_shm->interrupts == s_interrupts_at_fork || g_shm->interrupted_pgid != child->pgid) return;
    if (!(child->ignored_sigs & SIGINT_BIT)) child->pending_sigs |= SIGINT_BIT;
}

/* fork を始めてから今までに Ctrl-C が押されたか。1 度だけ真を返す */
static int interrupted_since_fork(void) {
    if (!g_is_forked_child || !g_my_slot || g_shm->interrupts == s_interrupts_at_fork) return 0;
    s_interrupts_at_fork = g_shm->interrupts;
    return !(g_my_slot->ignored_sigs & SIGINT_BIT);
}

/* 組み立ての途中のパイプラインが Ctrl-C を受けてから、残りの段が加わり終えるまでの目安 */
#define JOIN_AFTER_INTERRUPT_MS 50

/*
 * 自分と同じパイプラインの前の段が、fork される前に Ctrl-C を受けていたか。
 * 親は、前の段が Ctrl-C で終わったことをまだ知らずに次の段を fork する。そのまま進むと、残りの段だけが動き続ける。
 */
static int earlier_stage_interrupted(void) {
    if (!g_is_forked_child || !g_my_slot || g_shm->interrupted_pgid == g_my_pid) return 0;
    wzsh_shm_lock();
    const wzsh_proc_slot_t *s = wzsh_shm_find_proc(g_shm->interrupted_pgid);
    /* 親が回収するまでスロットが残る。回収した後の fork は、親が Ctrl-C を知ったうえで続けたものである */
    int unreported = s && s->ppid == g_my_ppid && s->term_sig == SIGINT;
    int ignored = (g_my_slot->ignored_sigs & SIGINT_BIT) != 0;
    wzsh_shm_unlock();
    int recent = GetTickCount64() - (ULONGLONG)g_shm->last_interrupt < JOIN_AFTER_INTERRUPT_MS;
    return !ignored && (unreported || (recent && g_shm->interrupted_pgid == g_my_pgid));
}

/* fork した子が別のグループへ加わった直後に呼ぶ。加わる前にそのグループが受けた Ctrl-C を引き継ぐ */
void wzsh_interrupt_after_join(void) {
    int in_fork = g_shm->interrupted_pgid == g_my_pgid && interrupted_since_fork();
    if (in_fork || earlier_stage_interrupted()) wzsh_post_signal_to_self(SIGINT);
}

/* fork してから、自分のグループを前面にしたことがあるか */
static int s_took_foreground;

/*
 * 自分のグループを端末の前面にした直後に呼ぶ。
 * fork した子が最初に行うのは、ジョブとして前面を取るときである。親のグループから離れてここへ来るまでの
 * Ctrl-C は、親にだけ届いている。そのまま進むと、止めたはずのプログラムが走り出す。
 */
void wzsh_interrupt_after_foreground(void) {
    if (g_is_forked_child && !s_took_foreground) {
        s_took_foreground = 1;
        if (interrupted_since_fork()) {
            s_parent_interrupted = g_shm->interrupted_pgid == s_group_at_fork;
            wzsh_post_signal_to_self(SIGINT);
        }
        return;
    }
    InterlockedExchange((volatile LONG *)&g_shm->shell_pgid, (LONG)g_my_pgid);
    if (!g_is_forked_child) wzsh_mark_job_shell(1);
}

/* fork した子が、まだ親から引き継いだハンドラのままであるか */
static int s_handler_inherited;
/* 引き継いだハンドラが SIGINT を受けたか */
static int s_taken_by_inherited;

void wzsh_interrupt_init_forked_child(void) {
    s_took_foreground = 0;
    s_parent_interrupted = 0;
    s_handler_inherited = 1;
    s_taken_by_inherited = 0;
}

/* zsh が処理を後回しにしている間の fork では、写し取られた待ち行列に SIGINT があるときにも呼ばれる (exec.c の zfork) */
void wzsh_interrupt_note_handler_run(void) {
    if (!s_handler_inherited) return;
    s_taken_by_inherited = 1;
    if (g_my_pgid == s_group_at_fork) s_parent_interrupted = 1;
}

/*
 * SIGINT の動作が変わるたびに呼ぶ。zsh は fork した子の SIGINT を既定の動作へ戻すが、それより前に届いた分は
 * 親と同じハンドラが受け、印を付けるだけでコマンドの実行へ進む。既定の動作になった時点で改めて届ける。
 * 既定へ戻す前に、同じハンドラを登録し直すことがある (exec.c の entersubsh)。それは引き継いだままとみなす。
 */
void wzsh_interrupt_note_action(wzsh_sighandler_t handler) {
    int is_default = handler == SIG_DFL;
    if (s_handler_inherited && !is_default && handler != SIG_IGN) return;
    int resend = s_handler_inherited && s_taken_by_inherited && is_default;
    s_handler_inherited = 0;
    if (!is_default) s_parent_interrupted = 0;
    if (resend) wzsh_post_signal_to_self(SIGINT);
}

/*
 * SIGINT の既定の動作で終わるとき、シグナルによる終了と報告するか。
 * zsh は、ジョブが SIGINT で終わると自分も受けたものとして trap を実行する。fork の最中の Ctrl-C は
 * 親にも届いているため、そのまま報告すると、1 回の Ctrl-C で trap が 2 回動く。
 */
int wzsh_interrupt_reports_signal(void) {
    return !s_parent_interrupted;
}
