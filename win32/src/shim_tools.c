/*
 * shim_tools.c - 組み込みの小道具 (zsh/win/tools) のためのプロセス一覧とグループへの配送
 *
 * クローンした子でも動くよう、プロセスの列挙はシステムコールだけで行う。
 */
#include "winzsh_internal.h"
#include "winzsh_tools.h"

typedef struct {
    USHORT length, maximum;     /* バイト数 */
    PWSTR buffer;
} nt_string_t;

/* SYSTEM_PROCESS_INFORMATION の先頭部分 */
typedef struct {
    ULONG next_offset;
    ULONG thread_count;
    LARGE_INTEGER reserved[3];
    LARGE_INTEGER create_time;
    LARGE_INTEGER user_time;
    LARGE_INTEGER kernel_time;
    nt_string_t image_name;
    LONG base_priority;
    HANDLE pid;
    HANDLE parent_pid;
} nt_process_t;

__declspec(dllimport) NTSTATUS NTAPI NtQuerySystemInformation(int, PVOID, ULONG, PULONG);
__declspec(dllimport) NTSTATUS NTAPI NtQueryInformationProcess(HANDLE, int, PVOID, ULONG, PULONG);

enum { SYSTEM_PROCESS_INFORMATION_CLASS = 5, PROCESS_COMMAND_LINE_CLASS = 60 };
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)

/* 全プロセスの一覧を取得する。呼び出し側が free() する */
static void *snapshot_processes(void) {
    ULONG size = 1u << 20;
    for (int attempt = 0; attempt < 8; attempt++) {
        ULONG needed = 0;
        void *buf = malloc(size);
        if (!buf) break;
        NTSTATUS st = NtQuerySystemInformation(SYSTEM_PROCESS_INFORMATION_CLASS, buf, size, &needed);
        if (st >= 0) return buf;
        free(buf);
        if (st != STATUS_INFO_LENGTH_MISMATCH) break;
        size = (needed > size ? needed : size) + (1u << 18);
    }
    errno = ENOMEM;
    return NULL;
}

static char *nt_string_dup(const nt_string_t *s) {
    size_t len = s->length / sizeof(wchar_t);
    wchar_t *wide = (wchar_t *)calloc(len + 1, sizeof(wchar_t));
    if (!wide) return NULL;
    if (len) memcpy(wide, s->buffer, s->length);
    char *utf8 = wzsh_wide_dup_utf8(wide);
    free(wide);
    return utf8;
}

/* 引用符を外した引数を空白で連結する。args にはプログラム名より後ろの位置を返す */
static char *join_arguments(const wchar_t *raw, size_t *args) {
    size_t used = 0;
    wchar_t *joined = (wchar_t *)malloc((wcslen(raw) + 2) * sizeof(wchar_t));
    if (!joined) return NULL;
    size_t program_len = 0;
    for (const wchar_t *p = raw; *p; ) {
        if (used) joined[used++] = L' ';
        p = wzsh_parse_one_arg(p, joined + used);
        used += wcslen(joined + used);
        if (!program_len) program_len = used;
        while (*p == L' ' || *p == L'\t') p++;
    }
    joined[used] = L'\0';
    char *utf8 = wzsh_wide_dup_utf8(joined);
    joined[program_len] = L'\0';
    char *program = wzsh_wide_dup_utf8(joined);
    *args = program ? strlen(program) : 0;
    free(program);
    free(joined);
    return utf8;
}

static void read_command_line(HANDLE process, wzsh_process_t *out) {
    ULONG needed = 0;
    NtQueryInformationProcess(process, PROCESS_COMMAND_LINE_CLASS, NULL, 0, &needed);
    if (needed == 0 || needed > (1u << 20)) return;
    nt_string_t *s = (nt_string_t *)calloc(1, needed + sizeof(wchar_t));
    if (!s) return;
    if (NtQueryInformationProcess(process, PROCESS_COMMAND_LINE_CLASS, s, needed, &needed) >= 0 && s->length) {
        size_t args = 0;
        s->buffer[s->length / sizeof(wchar_t)] = L'\0';
        out->cmdline = join_arguments(s->buffer, &args);
        out->args = out->cmdline ? out->cmdline + args : NULL;
    }
    free(s);
}

/* プロセスの利用者の SID を buf へ読み取る */
static PSID read_owner_sid(HANDLE process, void *buf, DWORD cap) {
    HANDLE token = NULL;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return NULL;
    BOOL ok = GetTokenInformation(token, TokenUser, buf, cap, &cap);
    CloseHandle(token);
    return ok ? ((TOKEN_USER *)buf)->User.Sid : NULL;
}

static int owned_by_me(HANDLE process) {
    DWORD64 mine[32], theirs[32];
    PSID a = read_owner_sid(GetCurrentProcess(), mine, sizeof(mine));
    PSID b = read_owner_sid(process, theirs, sizeof(theirs));
    return a && b && EqualSid(a, b);
}

/* 実プロセスの番号に対応する、zsh から見える番号を返す (ロック保持前提) */
static wzsh_proc_slot_t *slot_of_real_pid(DWORD pid) {
    for (int i = 0; g_shm && pid && i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (s->in_use && s->win32_exec_pid == pid) return s;
    }
    return NULL;
}

/* 一覧から番号 pid のプロセスを探す。無ければ NULL を返す */
static const nt_process_t *find_in_snapshot(const char *snapshot, HANDLE pid) {
    for (const char *p = snapshot;;) {
        const nt_process_t *raw = (const nt_process_t *)(const void *)p;
        if (raw->pid == pid) return raw;
        if (!raw->next_offset) return NULL;
        p += raw->next_offset;
    }
}

/*
 * raw の親の実 PID を返す。親が終わっていれば 0 を返す。
 * Windows では、親が終わっても子が持つ親の番号は変わらず、その番号は無関係なプロセスに割り当てられうる。
 * 子より後に作られたプロセスは、親ではない。System だけは、先に作られた子より新しい時刻を持つため、時刻を比べない。
 */
static DWORD living_parent_pid(const char *snapshot, const nt_process_t *raw) {
    enum { SYSTEM_PID = 4 };
    DWORD ppid = (DWORD)(uintptr_t)raw->parent_pid;
    const nt_process_t *parent = find_in_snapshot(snapshot, raw->parent_pid);
    if (!parent) return 0;
    return ppid == SYSTEM_PID || parent->create_time.QuadPart <= raw->create_time.QuadPart ? ppid : 0;
}

/*
 * zsh から見える番号と親子関係を埋める。ppid は、親の実 PID (親が終わっていれば 0) である。
 * 一覧に出すべきでないプロセスなら 0 を返す。
 * 外部プログラムを待つだけの exec ラッパは、その外部プログラム自身として 1 行にまとめる。
 */
static int resolve_identity(const nt_process_t *raw, DWORD ppid, wzsh_process_t *out) {
    DWORD pid = (DWORD)(uintptr_t)raw->pid;
    if (pid == 0) return 0;
    int visible = 1;
    wzsh_shm_lock();
    wzsh_proc_slot_t *exec_slot = slot_of_real_pid(pid);
    wzsh_proc_slot_t *own_slot = exec_slot ? NULL : wzsh_shm_find_proc(pid);
    wzsh_proc_slot_t *parent = slot_of_real_pid(ppid);
    if (exec_slot) {
        pid = exec_slot->pid;
        ppid = exec_slot->ppid;
    } else if (own_slot) {
        if (own_slot->win32_exec_pid) visible = 0;
        if (pid != g_shm->root_pid) ppid = own_slot->ppid;
    } else if (parent) {
        ppid = parent->pid;
    }
    wzsh_shm_unlock();
    out->pid = (int)pid;
    out->ppid = (int)ppid;
    return visible;
}

static int is_broker(const wzsh_process_t *p) {
    return p->args && strncmp(p->args, " --winzsh-broker ", 17) == 0;
}

/* 実プロセス 1 つを一覧の 1 行へ変換する。一覧に出さないものは 0 を返す */
static int describe_process(const nt_process_t *raw, DWORD ppid, int what, wzsh_process_t *out) {
    ZeroMemory(out, sizeof(*out));
    if (!resolve_identity(raw, ppid, out)) return 0;
    out->started = (uint64_t)raw->create_time.QuadPart;
    out->name = nt_string_dup(&raw->image_name);
    if (!out->name) return 0;

    /* 起動役の zsh.exe を利用者のプロセスとして見せると、pkill がセッションを壊す */
    int maybe_broker = _stricmp(out->name, "zsh.exe") == 0;
    if (!what && !maybe_broker) return 1;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)(uintptr_t)raw->pid);
    if (!h) return 1;
    if ((what & WZSH_PS_CMDLINE) || maybe_broker) read_command_line(h, out);
    if (what & WZSH_PS_OWNER) out->mine = owned_by_me(h);
    CloseHandle(h);
    return !is_broker(out);
}

static void release_process(wzsh_process_t *p) {
    free(p->name);
    free(p->cmdline);
}

void wzsh_free_processes(wzsh_process_t *list, int count) {
    for (int i = 0; i < count; i++) release_process(&list[i]);
    free(list);
}

static int compare_pid(const void *a, const void *b) {
    int x = ((const wzsh_process_t *)a)->pid, y = ((const wzsh_process_t *)b)->pid;
    return (x > y) - (x < y);
}

/* 実行中のプロセスを番号順に返す。失敗すると -1 */
int wzsh_list_processes(int what, wzsh_process_t **out) {
    char *snapshot = (char *)snapshot_processes();
    if (!snapshot) return -1;
    int count = 1, used = 0;
    for (char *p = snapshot; ((nt_process_t *)(void *)p)->next_offset; count++) {
        p += ((nt_process_t *)(void *)p)->next_offset;
    }
    wzsh_process_t *list = (wzsh_process_t *)calloc((size_t)count, sizeof(*list));
    if (!list) {
        free(snapshot);
        errno = ENOMEM;
        return -1;
    }
    char *p = snapshot;
    for (int i = 0; i < count; i++) {
        const nt_process_t *raw = (const nt_process_t *)(void *)p;
        if (describe_process(raw, living_parent_pid(snapshot, raw), what, &list[used])) used++;
        else release_process(&list[used]);
        p += raw->next_offset;
    }
    free(snapshot);
    qsort(list, (size_t)used, sizeof(*list), compare_pid);
    *out = list;
    return used;
}

/* s が自分の子孫か（ロック保持前提） */
static int is_my_descendant(const wzsh_proc_slot_t *s) {
    for (int depth = 0; s && depth < WZSH_MAX_PROCS; depth++) {
        if (s->ppid == g_my_pid) return 1;
        s = s->ppid > 1 ? wzsh_shm_find_proc(s->ppid) : NULL;
    }
    return 0;
}

/* s が、自分の子孫のうち、別のセッションのコマンドを待つ setsid か（ロック保持前提） */
static int is_my_waiting_setsid(const wzsh_proc_slot_t *s) {
    return s->awaits_session && is_my_descendant(s);
}

void wzsh_signal_group_others(int sig, int child) {
    DWORD targets[WZSH_MAX_PROCS];
    int count = 0;
    if (!g_shm) return;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!s->in_use || s->pid == g_my_pid || s->pid == (DWORD)child) continue;
        if (s->pgid != g_my_pgid && !(child && is_my_waiting_setsid(s))) continue;
        if (s->state == WZSH_PROC_RUNNING || s->state == WZSH_PROC_STOPPED) targets[count++] = s->pid;
    }
    wzsh_shm_unlock();
    for (int i = 0; i < count; i++) wzsh_kill((pid_t)targets[i], sig);
}

int wzsh_parent_is_alive(void) {
    if (!g_shm) return 1;
    wzsh_shm_lock();
    const wzsh_proc_slot_t *parent = wzsh_shm_find_proc(g_my_ppid);
    int alive = parent && wzsh_slot_is_alive(parent) && wzsh_is_win32_pid_alive(parent->pid);
    wzsh_shm_unlock();
    return alive;
}

/* 自分のグループへ配られた端末の Ctrl-C が、s には届かないか（ロック保持前提） */
static int misses_terminal_interrupt(const wzsh_proc_slot_t *s) {
    if (s->pgid != g_my_pgid) return s->awaits_session;
    return !wzsh_slot_is_shell(s) && s->exec_ignores_interrupt;
}

void wzsh_relay_terminal_interrupt(int child, int whole) {
    DWORD targets[WZSH_MAX_PROCS];
    char is_program[WZSH_MAX_PROCS];
    int count = 0;
    if (!g_shm) return;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!wzsh_slot_is_alive(s) || !misses_terminal_interrupt(s)) continue;
        if (s->pid != (DWORD)child && !(whole && is_my_descendant(s))) continue;
        is_program[count] = s->pgid == g_my_pgid;
        targets[count++] = s->pid;
    }
    wzsh_shm_unlock();
    for (int i = 0; i < count; i++) {
        if (is_program[i]) wzsh_relay_interrupt_to_program(targets[i]);
        else wzsh_signal_session_process(targets[i], SIGINT);
    }
}

/* 自分と同じグループにいる pid の子孫を、親が先になる順で found へ並べ、その数を返す（ロック保持前提） */
static int list_descendants(DWORD pid, DWORD found[WZSH_MAX_PROCS]) {
    int count = 0;
    DWORD parent = pid;
    for (int next = 0; ; parent = found[next++]) {
        for (int i = 0; i < g_shm->procs_used && count < WZSH_MAX_PROCS; i++) {
            const wzsh_proc_slot_t *s = &g_shm->procs[i];
            int included = s->pgid == g_my_pgid || s->awaits_session;
            if (s->ppid == parent && s->pid != parent && included && wzsh_slot_is_alive(s)) found[count++] = s->pid;
        }
        if (next == count) return count;
    }
}

void wzsh_signal_with_descendants(int pid, int sig) {
    DWORD targets[WZSH_MAX_PROCS];
    if (!g_shm) return;
    /* 先に pid を終わらせると子孫をたどれなくなるため、すべて調べてから送る */
    wzsh_shm_lock();
    int count = list_descendants((DWORD)pid, targets);
    wzsh_shm_unlock();
    wzsh_kill(pid, sig);
    /* 調べた後に終わった相手の PID が、無関係なプログラムに使われていても届かないよう、プロセス表にある相手だけへ送る */
    for (int i = 0; i < count; i++) wzsh_signal_session_process(targets[i], sig);
}

int wzsh_tty_is_console(int fd) {
    return wzsh_isatty(fd) && !wzsh_pty_from_fd(fd);
}
