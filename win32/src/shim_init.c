/*
 * shim_init.c - Win32/NT ランタイム初期化・共有メモリ管理・環境正規化
 */
#include "winzsh_internal.h"
#include "winzsh_clipboard.h"
#include <winternl.h>

/* winternl.h に宣言の無い ntdll の公開エクスポート */
__declspec(dllimport) NTSTATUS NTAPI NtCreateEvent(PHANDLE event, ACCESS_MASK access, POBJECT_ATTRIBUTES attr,
                                                   int event_type, BOOLEAN initial_state);
__declspec(dllimport) NTSTATUS NTAPI NtOpenEvent(PHANDLE event, ACCESS_MASK access, POBJECT_ATTRIBUTES attr);
#define EVENT_TYPE_SYNCHRONIZATION 1
#define NT_ACCESS_DENIED ((NTSTATUS)0xC0000022L)

PFN_RtlCloneUserProcess g_RtlCloneUserProcess = NULL;
PFN_NtTerminateProcess   g_NtTerminateProcess   = NULL;
PFN_NtSuspendProcess     g_NtSuspendProcess     = NULL;
PFN_NtResumeProcess      g_NtResumeProcess      = NULL;
PFN_NtQueryInformationFile g_NtQueryInformationFile = NULL;
PFN_NtQueryPerformanceCounter g_NtQueryPerformanceCounter = NULL;

wzsh_fd_meta_t g_fd_meta[WZSH_MAX_FDS];
wzsh_shm_t *g_shm = NULL;
HANDLE g_shm_handle = NULL;
HANDLE g_sentinel_write = NULL;
HANDLE g_sentinel_read = NULL;
HANDLE g_my_sig_event = NULL;

DWORD g_my_pid = 0;
DWORD g_real_pid = 0;
DWORD g_main_tid = 0;
wzsh_proc_slot_t *g_my_slot = NULL;
DWORD g_my_ppid = 1;
DWORD g_my_pgid = 0;
int g_is_forked_child = 0;

wchar_t g_self_exe_w[MAX_PATH];
char g_self_exe_posix[MAX_PATH * 3];
/* 付属の functions、scripts、help を置いたフォルダ。見つからなければ、対応付けをしないのと同じになる */
char g_share_zsh_posix[WZSH_PATH_BYTES] = "/usr/local/share/zsh";
wchar_t g_sysconf_dir_w[MAX_PATH];

wzsh_child_handle_t *g_children;
int g_children_used;

/* ntdll.dll からプロセス制御用のネイティブ NT API を解決する */
static int load_ntdll_functions(void) {
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (!hNtdll) return -1;
    g_RtlCloneUserProcess = (PFN_RtlCloneUserProcess)(void *)GetProcAddress(hNtdll, "RtlCloneUserProcess");
    g_NtTerminateProcess   = (PFN_NtTerminateProcess)(void *)GetProcAddress(hNtdll, "NtTerminateProcess");
    g_NtSuspendProcess     = (PFN_NtSuspendProcess)(void *)GetProcAddress(hNtdll, "NtSuspendProcess");
    g_NtResumeProcess      = (PFN_NtResumeProcess)(void *)GetProcAddress(hNtdll, "NtResumeProcess");
    g_NtQueryInformationFile = (PFN_NtQueryInformationFile)(void *)GetProcAddress(hNtdll, "NtQueryInformationFile");
    g_NtQueryPerformanceCounter = (PFN_NtQueryPerformanceCounter)(void *)GetProcAddress(hNtdll, "NtQueryPerformanceCounter");
    if (!g_RtlCloneUserProcess || !g_NtTerminateProcess || !g_NtSuspendProcess ||
        !g_NtResumeProcess || !g_NtQueryInformationFile || !g_NtQueryPerformanceCounter) {
        return -1;
    }
    wzsh_clone_find_stale_locks(hNtdll);
    return 0;
}

/* 指定 PID の Win32 プロセスが生存しているか判定する */
int wzsh_is_win32_pid_alive(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    int alive = (WaitForSingleObject(h, 0) == WAIT_TIMEOUT);
    CloseHandle(h);
    return alive;
}

/*
 * 自分を表す値を返す。共有メモリに、ロックなどの持ち主として書く。上位 32 ビットには生成時刻の一部を入れ、
 * 持ち主が強制終了された後に、同じ PID を得た別のプロセスと見分ける。
 */
LONG64 wzsh_owner_id(void) {
    static volatile LONG64 s_id;
    FILETIME created = {0}, exited, kernel, user;
    if ((DWORD)s_id == g_real_pid) return s_id;     /* fork した子では、写し取った値と食い違う */
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    return s_id = (LONG64)((uint64_t)created.dwLowDateTime << 32 | g_real_pid);
}

/* wzsh_owner_id() の値が指すプロセスが、まだ動いているか */
int wzsh_is_owner_alive(LONG64 id) {
    DWORD pid = (DWORD)id, born = (DWORD)((uint64_t)id >> 32);
    return born ? (DWORD)wzsh_process_start_time(pid) == born : wzsh_is_win32_pid_alive(pid);
}

/*
 * 共有メモリのスピンロックを獲得する。
 * ロック保持中に強制終了されたプロセスがあってもセッション全体が停止しないよう、
 * 一定回数待っても取れない場合は保持者の生存を確認し、死亡していれば奪取する。
 */
static void acquire_shm_lock(void) {
    LONG64 me = wzsh_owner_id();
    for (unsigned spins = 1; ; spins++) {
        LONG64 owner = InterlockedCompareExchange64(&g_shm->lock, me, 0);
        if (owner == 0) return;
        if (spins % 4096 == 0 && !wzsh_is_owner_alive(owner)) {
            if (InterlockedCompareExchange64(&g_shm->lock, me, owner) == owner) return;
        }
        if (spins % 64 == 0) SwitchToThread();
        else YieldProcessor();
    }
}

/* 共有メモリのロックを獲得する。優先度の調整は、保持者を後回しにしないよう獲得した後に行う */
void wzsh_shm_lock(void) {
    if (!g_shm) return;
    acquire_shm_lock();
    wzsh_priority_boost(1);
}

/* 共有メモリのスピンロックを解放する */
void wzsh_shm_unlock(void) {
    if (!g_shm) return;
    InterlockedExchange64(&g_shm->lock, 0);
    wzsh_priority_boost(0);
}

/* PID に対応する共有メモリプロセステーブルのスロットを検索する（ロック保持前提） */
wzsh_proc_slot_t *wzsh_shm_find_proc(DWORD pid) {
    if (!g_shm || pid == 0) return NULL;
    for (int i = 0; i < g_shm->procs_used; i++) {
        if (g_shm->procs[i].in_use && g_shm->procs[i].pid == pid) {
            return &g_shm->procs[i];
        }
    }
    return NULL;
}

/* プロセスの生成時刻を返す。既に終了しているか、開けなければ 0 を返す */
uint64_t wzsh_process_start_time(DWORD pid) {
    FILETIME created, exited, kernel, user;
    uint64_t start = 0;
    HANDLE h = wzsh_open_process(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, pid);
    if (!h) return 0;
    if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT && GetProcessTimes(h, &created, &exited, &kernel, &user)) {
        start = ((uint64_t)created.dwHighDateTime << 32) | created.dwLowDateTime;
    }
    CloseHandle(h);
    return start;
}

/* スロットのプロセスが既に居ないか、PID が別のプロセスに再利用されているか */
static int is_slot_process_gone(const wzsh_proc_slot_t *s) {
    if (!s->start_time || wzsh_process_start_time(s->pid) == s->start_time) return 0;
    return !s->exec_is_shell || !wzsh_is_win32_pid_alive(s->win32_exec_pid);
}

/*
 * 強制終了されて回収する親も居ないスロットであれば解放し、1 を返す（ロック保持前提）。
 * 親が生きていれば、終了状態を受け取るまで Unix のゾンビと同じく残す。
 */
int wzsh_shm_drop_stale_slot(wzsh_proc_slot_t *slot) {
    if (slot->pid == g_my_pid || !is_slot_process_gone(slot)) return 0;
    wzsh_proc_slot_t *parent = slot->ppid > 1 ? wzsh_shm_find_proc(slot->ppid) : NULL;
    if (parent && !is_slot_process_gone(parent)) return 0;
    InterlockedExchange(&slot->in_use, 0);
    return 1;
}

/* 親が消滅した子スロットを片付ける: 終了済みなら解放し、実行中なら init (PID 1) へ付け替える */
static void disown_children_of(DWORD ppid) {
    for (int i = 0; i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!s->in_use || s->ppid != ppid) continue;
        if (s->state == WZSH_PROC_EXITED || s->state == WZSH_PROC_SIGNALED) {
            InterlockedExchange(&s->in_use, 0);
        } else {
            s->ppid = 1;
        }
    }
}

/* 実体が既に存在しないスロットを回収する（表が満杯になったときのみ呼ぶ） */
static void collect_dead_slots(void) {
    for (int i = 0; i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!s->in_use || wzsh_is_win32_pid_alive(s->pid)) continue;
        wzsh_proc_slot_t *parent = wzsh_shm_find_proc(s->ppid);
        if (!parent || !wzsh_is_win32_pid_alive(parent->pid)) {
            InterlockedExchange(&s->in_use, 0);
        }
    }
}

/* 末尾の空きスロットを走査の対象から外す（ロック保持前提） */
static void trim_used_range(void) {
    while (g_shm->procs_used > 0 && !g_shm->procs[g_shm->procs_used - 1].in_use) g_shm->procs_used--;
}

/* 使用範囲の次のスロットを返す。必要なら領域をコミットする。上限に達していれば NULL（ロック保持前提） */
static wzsh_proc_slot_t *append_slot(void) {
    LONG next = g_shm->procs_used;
    if (next >= g_shm->procs_committed) {
        LONG grown = next + WZSH_PROCS_CHUNK;
        if (grown > WZSH_MAX_PROCS ||
            !VirtualAlloc(&g_shm->procs[next], WZSH_PROCS_CHUNK * sizeof(wzsh_proc_slot_t), MEM_COMMIT, PAGE_READWRITE)) {
            return NULL;
        }
        g_shm->procs_committed = grown;
    }
    return &g_shm->procs[next];
}

/* 空きスロットを返す。無ければ NULL（ロック保持前提） */
static wzsh_proc_slot_t *find_free_slot(void) {
    trim_used_range();
    for (int i = 0; i < g_shm->procs_used; i++) {
        if (!g_shm->procs[i].in_use) return &g_shm->procs[i];
    }
    return append_slot();
}

/*
 * 新規プロセス用のスロットを確保する（ロック保持前提）。
 * Windows は PID を短時間で再利用するため、同じ PID の古いスロットが残っていれば必ず初期化して使う。
 */
wzsh_proc_slot_t *wzsh_shm_alloc_proc(DWORD pid, DWORD ppid, DWORD pgid) {
    if (!g_shm) return NULL;
    disown_children_of(pid);
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(pid);
    if (!slot) slot = find_free_slot();
    if (!slot) {
        collect_dead_slots();
        slot = find_free_slot();
    }
    if (!slot) return NULL;
    ZeroMemory(slot, sizeof(*slot));
    slot->pid = pid;
    slot->ppid = ppid;
    slot->pgid = pgid ? pgid : pid;
    slot->state = WZSH_PROC_RUNNING;
    slot->stop_reported = 1;
    slot->cont_reported = 1;
    slot->start_time = wzsh_process_start_time(pid);
    slot->birth_seq = InterlockedIncrement(&g_shm->fifo_seq);
    InterlockedExchange(&slot->in_use, 1);
    LONG index = (LONG)(slot - g_shm->procs);
    if (index >= g_shm->procs_used) InterlockedExchange(&g_shm->procs_used, index + 1);
    return slot;
}

/* プロセス終了時に自スロットの子を手放す（ロック保持前提） */
void wzsh_shm_disown_children(DWORD ppid) {
    disown_children_of(ppid);
}

/*
 * PID ごとに名前を付けたイベントを開く。create が真なら、無ければ作る。
 * Win32 の CreateEventW / OpenEventW は名前空間のディレクトリハンドルを非継承のまま記憶しており、
 * fork した子では必ず ERROR_INVALID_HANDLE になる。そのため NT API へ絶対パスを直接渡す。
 */
static NTSTATUS open_event_in(DWORD session, const wchar_t *kind, DWORD pid, int create, HANDLE *event) {
    wchar_t path[96];
    if (session) {
        _snwprintf(path, 96, L"\\Sessions\\%lu\\BaseNamedObjects\\winzsh-%ls-%lu", session, kind, pid);
    } else {
        _snwprintf(path, 96, L"\\BaseNamedObjects\\winzsh-%ls-%lu", kind, pid);
    }
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, path);
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | (create ? OBJ_OPENIF : 0), NULL, NULL);
    return create ? NtCreateEvent(event, EVENT_ALL_ACCESS, &attr, EVENT_TYPE_SYNCHRONIZATION, FALSE)
                  : NtOpenEvent(event, EVENT_MODIFY_STATE, &attr);
}

static HANDLE open_event(const wchar_t *kind, DWORD pid, int create) {
    DWORD session = 0;
    HANDLE event = NULL;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return open_event_in(session, kind, pid, create, &event) >= 0 ? event : NULL;
}

/* PID に対応するシグナル待機イベントを開く */
HANDLE wzsh_open_signal_event(DWORD pid, int create) {
    return open_event(L"sig", pid, create);
}

/*
 * ジョブ制御をするシェルであることを、別のセッションの zsh へ知らせる印。プロセス表は、版によって配置が異なりうるため
 * 使わない。名前付きのイベントが在るかどうかだけで表し、プロセスが終わると自動で消える。
 */
#define JOB_SHELL_MARK L"jobs"

void wzsh_mark_job_shell(int on) {
    static HANDLE mark;
    if (on && !mark) mark = open_event(JOB_SHELL_MARK, g_real_pid, 1);
    if (on || !mark) return;
    CloseHandle(mark);
    mark = NULL;
}

int wzsh_is_job_shell(DWORD real_pid) {
    HANDLE mark = open_event(JOB_SHELL_MARK, real_pid, 0);
    if (mark) CloseHandle(mark);
    return mark != NULL;
}

/*
 * 別のセッションのものも含め、PID が zsh のプロセスであるかをシグナル待機イベントの有無で調べる。
 * SSH 経由の zsh のように Windows のログオンセッションが異なる相手も、その名前空間から探す。
 */
wzsh_zsh_probe_t wzsh_probe_zsh_process(DWORD pid) {
    DWORD session = 0;
    HANDLE event = NULL;
    if (!ProcessIdToSessionId(pid, &session)) return WZSH_PROBE_NOT_ZSH;
    NTSTATUS st = open_event_in(session, L"sig", pid, 0, &event);
    if (st == NT_ACCESS_DENIED) return WZSH_PROBE_DENIED;
    if (st < 0) return WZSH_PROBE_NOT_ZSH;
    CloseHandle(event);
    return WZSH_PROBE_ZSH;
}

/* 対象 PID のシグナル待機イベントを起床させる */
void wzsh_notify_pid_event(DWORD target_pid) {
    if (target_pid == 0) return;
    if (target_pid == g_my_pid && g_my_sig_event) {
        SetEvent(g_my_sig_event);
        return;
    }
    HANDLE hEv = wzsh_open_signal_event(target_pid, 0);
    if (hEv) {
        SetEvent(hEv);
        CloseHandle(hEv);
    }
}

/* 全利用者共通の起動ファイルを置く場所を、zsh.exe の場所 (<設置先>/bin) から決める */
static void init_sysconf_dir(void) {
    wchar_t rel[MAX_PATH + 16];
    _snwprintf(rel, MAX_PATH + 15, L"%ls\\..\\..\\etc", g_self_exe_w);
    rel[MAX_PATH + 15] = L'\0';
    DWORD n = GetFullPathNameW(rel, MAX_PATH, g_sysconf_dir_w, NULL);
    if (n == 0 || n >= MAX_PATH) g_sysconf_dir_w[0] = L'\0';
}

/* zsh.exe のフォルダから見た rel に付属関数があれば、付属のファイルの場所に決めて 1 を返す */
static int use_share_dir(const wchar_t *rel) {
    /* zsh.exe のパスは 260 文字未満でも、組み立てたパスはそれを超えることがある */
    wchar_t joined[WZSH_PATH_CHARS], full[WZSH_PATH_CHARS];
    const wchar_t *leaf = wcsrchr(g_self_exe_w, L'\\');
    int dir_len = leaf ? (int)(leaf - g_self_exe_w) : 0;
    _snwprintf(joined, WZSH_PATH_CHARS, L"%.*ls\\%ls\\functions", dir_len, g_self_exe_w, rel);
    DWORD len = GetFullPathNameW(joined, WZSH_PATH_CHARS, full, NULL);
    if (len == 0 || len >= WZSH_PATH_CHARS) return 0;
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return 0;
    *wcsrchr(full, L'\\') = L'\0';
    wzsh_win32_to_posix(full, g_share_zsh_posix, sizeof(g_share_zsh_posix));
    return 1;
}

/* 実行ファイル自身のパスと、付属のファイルの場所を決める */
static void init_self_paths(void) {
    if (GetModuleFileNameW(NULL, g_self_exe_w, MAX_PATH) >= MAX_PATH) {
        /* 途中で切れた場所からは、付属の関数や設定を見つけられない */
        fprintf(stderr, "win-zsh: zsh.exe must be installed in a path shorter than 260 characters\n");
        ExitProcess(1);
    }
    wzsh_remember_own_image();
    init_sysconf_dir();
    wzsh_temp_dir_init();
    wzsh_account_init();
    wzsh_win32_to_posix(g_self_exe_w, g_self_exe_posix, sizeof(g_self_exe_posix));

    /* zsh.exe のフォルダを基準に、配布物、開発ツリーの順に探す。開発ツリーの本家も functions と scripts を持つ */
    static const wchar_t *const places[] = { L"share\\zsh", L"..\\share\\zsh", L"..\\upstream\\zsh" };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        if (use_share_dir(places[i])) return;
    }
}

/* コンソールウィンドウが接続されているか判定する */
static DWORD detect_console_owner_pid(void) {
    HANDLE hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hOut != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        BOOL is_con = GetConsoleMode(hOut, &mode);
        CloseHandle(hOut);
        if (is_con) return GetCurrentProcessId();
    }
    return 0;
}

/* ラッパが持つハンドルを、継承可能な形で複製する。失敗時は NULL を返す */
static HANDLE dup_from_wrapper(HANDLE wrapper, uint64_t value) {
    HANDLE dup = NULL;
    DuplicateHandle(wrapper, (HANDLE)(uintptr_t)value, GetCurrentProcess(), &dup, 0, TRUE, DUPLICATE_SAME_ACCESS);
    return dup;
}

/* exec ラッパが保持するセンチネルを複製し、自身と子孫が生きている間 Broker を存続させる */
static void inherit_sentinel_from_wrapper(DWORD wrapper_pid) {
    HANDLE hWrap = OpenProcess(PROCESS_DUP_HANDLE, FALSE, wrapper_pid);
    if (!hWrap) return;
    g_sentinel_write = dup_from_wrapper(hWrap, g_shm->sentinel_write);
    g_sentinel_read = dup_from_wrapper(hWrap, g_shm->sentinel_read);
    CloseHandle(hWrap);
}

/*
 * 別の zsh の execve() から起動された場合に、ラッパのスロット (PID・PPID・PGID・シグナル状態) を引き継ぐ。
 * これにより $$ と親の $! が一致し、kill / wait / ジョブ制御が POSIX の exec と同じ見え方になる。
 */
static int adopt_exec_slot(void) {
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = NULL;
    for (int i = 0; i < g_shm->procs_used; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (s->in_use && s->win32_exec_pid == g_real_pid && s->state == WZSH_PROC_RUNNING) {
            slot = s;
            break;
        }
    }
    if (slot) {
        slot->exec_is_shell = 1;
        slot->caught_sigs = 0;
        slot->starter_pid = 0;
        g_my_slot = slot;
        g_my_pid = slot->pid;
        g_my_ppid = slot->ppid;
        g_my_pgid = slot->pgid;
    }
    wzsh_shm_unlock();
    if (!slot) return 0;
    inherit_sentinel_from_wrapper(slot->pid);
    wzsh_limits_adopt(slot);
    int contained = (slot->flags & WZSH_FLAG_CONTAINS) != 0;
    if (contained) wzsh_contain_programs();
    /*
     * 抜け出せない上限の中で起動した Broker は、以後のすべてのプログラムにその上限を課してしまう。
     * timeout の中で起動すれば、時間切れの道連れになる
     */
    if (!contained && !wzsh_limits_are_inescapable()) slot->starter_pid = g_real_pid;
    return 1;
}

/*
 * 環境変数で伝えられた親セッションへ接続する。
 * 自身を起動した exec ラッパが見つからない場合 (cmd.exe や別ウィンドウの端末を経由した起動) は、
 * コンソールも親子関係も異なるため接続せず、独立したセッションを作らせる。
 */
static int join_parent_session(void) {
    wchar_t name[128] = {0};
    if (GetEnvironmentVariableW(L"WINZSH_SHM_NAME", name, 128) == 0) return 0;
    HANDLE hMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, TRUE, name);
    if (!hMap) return 0;
    wzsh_shm_t *mapped = (wzsh_shm_t *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, WZSH_SHM_BYTES);
    if (mapped && mapped->magic == WZSH_SHM_MAGIC) {
        g_shm_handle = hMap;
        g_shm = mapped;
        if (adopt_exec_slot()) return 1;
        g_shm = NULL;
        g_shm_handle = NULL;
    }
    if (mapped) UnmapViewOfFile(mapped);
    CloseHandle(hMap);
    return 0;
}

/*
 * 新しい共有メモリを作る。同じ PID を使っていたセッションのジョブがまだ動いていると、
 * その共有メモリが同じ名前で残っている。上書きしないよう、別の名前になるまで番号を付ける。
 */
static HANDLE create_unique_shm(wchar_t *name, size_t cap) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    for (int serial = 0; serial < 100; serial++) {
        if (serial == 0) _snwprintf(name, cap, L"Local\\winzsh-shm-%lu", (unsigned long)g_my_pid);
        else _snwprintf(name, cap, L"Local\\winzsh-shm-%lu-%d", (unsigned long)g_my_pid, serial);
        SetLastError(0);
        HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE | SEC_RESERVE,
                                         0, (DWORD)WZSH_SHM_BYTES, name);
        if (hMap && GetLastError() != ERROR_ALREADY_EXISTS) return hMap;
        if (hMap) CloseHandle(hMap);
    }
    return NULL;
}

/* 自身をルートとする新しいセッションを作成し、Broker を起動する。start は setsid で始めた場合の内容 (無ければ NULL) */
static int create_session(const wzsh_session_start_t *start) {
    wchar_t shm_name[128];
    HANDLE hMap = create_unique_shm(shm_name, 128);
    if (!hMap) return -1;
    wzsh_shm_t *mapped = (wzsh_shm_t *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, WZSH_SHM_BYTES);
    if (mapped && !VirtualAlloc(mapped, sizeof(*mapped), MEM_COMMIT, PAGE_READWRITE)) {
        UnmapViewOfFile(mapped);
        mapped = NULL;
    }
    if (!mapped) {
        CloseHandle(hMap);
        return -1;
    }

    ZeroMemory(mapped, sizeof(*mapped));
    mapped->root_pid = g_my_pid;
    mapped->console_owner_pid = detect_console_owner_pid();
    mapped->fg_pgid = g_my_pid;
    wcsncpy(mapped->shm_name, shm_name, 127);
    mapped->no_ctty = start || wzsh_session_has_hidden_console();
    if (start) mapped->owner_handle = start->owner;
    mapped->magic = WZSH_SHM_MAGIC;

    g_shm_handle = hMap;
    g_shm = mapped;
    g_my_slot = wzsh_shm_alloc_proc(g_my_pid, 1, g_my_pid);

    if (g_my_slot) g_my_slot->starter_pid = g_real_pid;
    if (wzsh_broker_create() != 0) return -1;
    if (start) wzsh_broker_keep_alive();
    return 0;
}

/*
 * Windows の PATH の 1 要素 [p, end) を out へ写し、書いた後の位置を返す。
 * cmd.exe と同じく、フォルダ名を囲む引用符を外す。ファイル名に " は使えないため、途中にあるものも除いてよい。
 */
static char *copy_path_element(const char *p, const char *end, char *out) {
    while (p < end && (*p == ' ' || *p == '"')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '"')) end--;
    for (; p < end; p++) {
        if (*p != '"') *out++ = *p == '\\' ? '/' : *p;
    }
    return out;
}

/*
 * Windows のセミコロン区切り PATH を zsh 用のコロン区切り＋スラッシュ正規化へ変換する。
 * 空の要素は除く。zsh では現在のフォルダを意味し、末尾に ; があるだけで、そこに置かれたプログラムが動いてしまう。
 */
static void normalize_path_env(void) {
    const char *raw_path = getenv("PATH");
    if (!raw_path || !*raw_path) return;

    char *out = (char *)malloc(strlen(raw_path) + 2);
    if (!out) return;

    char *tail = out;
    const char *p = raw_path;
    while (*p) {
        const char *end = p + strcspn(p, ";");
        char *start = tail > out ? tail + 1 : tail;     /* 2 つ目からは、: を挟む */
        char *next = copy_path_element(p, end, start);
        if (next > start) {
            if (start > tail) *tail = ':';
            tail = next;
        }
        p = *end ? end + 1 : end;
    }
    *tail = '\0';
    wzsh_setenv("PATH", out, 1);
    free(out);
}

/*
 * Git Bash などから "/c/Users/x" の形で渡された HOME を "C:/Users/x" へ直す。cd した後の $PWD の形と揃え、~ と対応させる。
 * そのドライブが無いと、変換の結果は今いるドライブの下のパスになる。別の場所を指すため、元の値を残す。
 */
static const char *home_with_drive(const char *home) {
    int is_mount = home[0] == '/' && isalpha((unsigned char)home[1]) && (home[2] == '/' || home[2] == '\0');
    if (!is_mount) return home;
    const char *converted = wzsh_normalize_cd_path(home);
    int same_drive = converted[0] == toupper((unsigned char)home[1]) && converted[1] == ':';
    return same_drive ? converted : home;
}

/*
 * 起動元が "C:\x" や "/c/x" の形で渡した PWD を、cd した後と同じ "C:/x" へ揃える。
 * zsh は、今の場所を指していればこの文字列をそのまま $PWD に使い、'/' だけを区切りとして ".." を処理する。
 * "C:\x\y" のままでは全体が 1 つの要素とみなされ、cd .. がドライブの直下へ移ってしまう。
 */
static void normalize_initial_pwd(void) {
    const char *pwd = getenv("PWD");
    if (!pwd) return;
    int has_drive = isalpha((unsigned char)pwd[0]) && pwd[1] == ':';
    if (has_drive || pwd[0] == '/' || pwd[0] == '\\') wzsh_setenv("PWD", wzsh_normalize_cd_path(pwd), 1);
}

/* HOME / USER / TERM 等の必須シェル環境変数を整える */
static void normalize_initial_env(int is_nested) {
    const char *home = getenv("HOME");
    char buf[MAX_PATH * 3];
    if (!home || !*home) {
        /* zsh から起動された zsh では、利用者が意図して unset した HOME を復活させない */
        home = is_nested ? NULL : getenv("USERPROFILE");
        if (home) {
            snprintf(buf, sizeof(buf), "%s", home);
            wzsh_slashes_to_posix(buf);
            wzsh_setenv("HOME", buf, 1);
        }
    } else {
        strncpy(buf, home, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        wzsh_slashes_to_posix(buf);
        wzsh_setenv("HOME", home_with_drive(buf), 1);
    }
    normalize_initial_pwd();

    if (!getenv("USER")) {
        const char *uname = getenv("USERNAME");
        if (uname && *uname) {
            wzsh_setenv("USER", uname, 1);
            if (!getenv("LOGNAME")) wzsh_setenv("LOGNAME", uname, 1);
        }
    }

    /* 素の Windows には TERM が無い。明示的に設定された値 (空や dumb を含む) は尊重する */
    if (!getenv("TERM")) wzsh_setenv("TERM", "xterm-256color", 1);

    normalize_path_env();
}

/* 1 引数分を CommandLineToArgvW と同じ規約で切り出し、dst へ書き込む。次の位置を返す */
const wchar_t *wzsh_parse_one_arg(const wchar_t *p, wchar_t *dst) {
    int in_quote = 0;
    for (;;) {
        size_t bs = 0;
        while (*p == L'\\') { bs++; p++; }
        if (*p == L'"') {
            for (size_t i = 0; i < bs / 2; i++) *dst++ = L'\\';
            if (bs % 2) {
                *dst++ = L'"';
            } else if (in_quote && p[1] == L'"') {
                *dst++ = L'"';
                p++;
            } else {
                in_quote = !in_quote;
            }
            p++;
            continue;
        }
        for (size_t i = 0; i < bs; i++) *dst++ = L'\\';
        if (*p == L'\0' || (!in_quote && (*p == L' ' || *p == L'\t'))) break;
        *dst++ = *p++;
    }
    *dst = L'\0';
    return p;
}

/*
 * MSVCRT の argv は ANSI コードページ (日本語環境では CP932) で復号され文字が失われるため、
 * UTF-16 の原本から UTF-8 の argv を作り直す。
 */
static void rebuild_utf8_args(int *argc, char ***argv) {
    const wchar_t *cmd = GetCommandLineW();
    size_t len = wcslen(cmd);
    wchar_t *tmp = (wchar_t *)malloc((len + 1) * sizeof(wchar_t));
    char **out = (char **)calloc(len / 2 + 3, sizeof(char *));
    int n = 0;
    if (tmp && out) {
        const wchar_t *p = cmd;
        while (*p) {
            p = wzsh_parse_one_arg(p, tmp);
            out[n++] = wzsh_wide_dup_utf8(tmp);
            while (*p == L' ' || *p == L'\t') p++;
        }
        *argc = n;
        *argv = out;
    }
    free(tmp);
}

/* argv[0] のスラッシュ正規化と .exe 除去を行い ZSH_NAME=zsh / sh 判定を正常化する */
static void normalize_argv0(int *argc, char ***argv) {
    if (!argc || !argv || *argc <= 0 || !(*argv)[0]) return;
    char *orig = (*argv)[0];
    char *norm = _strdup(orig);
    if (!norm) return;
    wzsh_slashes_to_posix(norm);
    size_t len = strlen(norm);
    if (len > 4 && _stricmp(norm + len - 4, ".exe") == 0) {
        norm[len - 4] = '\0';
    }
    (*argv)[0] = norm;
}

/* ドライブレター直後のコロン (例: "C:/...") であるか判定する */
int wzsh_is_drive_colon(const char *start, const char *colon_pos) {
    if (!start || !colon_pos) return 0;
    if (colon_pos == start + 1 && isalpha((unsigned char)start[0])) {
        char next = colon_pos[1];
        if (next == '/' || next == '\\' || next == '\0' || next == ':' || next == ';') {
            return 1;
        }
    }
    return 0;
}

static LONG WINAPI wzsh_crash_diag_filter(EXCEPTION_POINTERS *ep) {
    if (getenv("WINZSH_DIAG_CRASH")) {
        HMODULE hMod = NULL;
        wchar_t mod_name[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)ep->ExceptionRecord->ExceptionAddress, &hMod) && hMod) {
            GetModuleFileNameW(hMod, mod_name, MAX_PATH);
        }
        fprintf(stderr, "[WINZSH_CRASH] pid=%lu forked=%d code=0x%08lX addr=%p mod=%ls+0x%llx info0=%llu info1=0x%llx\n",
                (unsigned long)GetCurrentProcessId(), g_is_forked_child,
                (unsigned long)ep->ExceptionRecord->ExceptionCode,
                ep->ExceptionRecord->ExceptionAddress,
                mod_name,
                (unsigned long long)((uintptr_t)ep->ExceptionRecord->ExceptionAddress - (uintptr_t)hMod),
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[0],
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
        fflush(stderr);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

/*
 * MSVCRT は、開いていない FD の検査などで不正な引数を受け取ると、既定では OutputDebugString を呼ぶ。
 * kernelbase.dll はそこで使う DBWinMutex のハンドルを非継承のまま記憶しており、fork した子では
 * 同じ値の別のハンドルを無期限に待って止まることがある。戻り値だけで扱うよう、何もしない処理に替える。
 */
static void ignore_invalid_parameter(const wchar_t *expr, const wchar_t *func, const wchar_t *file,
                                     unsigned line, uintptr_t reserved) {
    (void)expr; (void)func; (void)file; (void)line; (void)reserved;
}

/*
 * x64 版を ARM64 の Windows でエミュレーションして動かしているか判定する。
 * この環境では fork した子が必ず異常終了し、$(...) の結果が空のまま続きのコマンドへ渡ってしまう。
 */
static int is_emulated_on_arm64(void) {
#ifdef _M_ARM64
    return 0;
#else
    USHORT process_machine, native_machine;
    if (!IsWow64Process2(GetCurrentProcess(), &process_machine, &native_machine)) return 0;
    return native_machine == IMAGE_FILE_MACHINE_ARM64;
#endif
}

/* main() の先頭で呼び出される初期化ルーチン。Broker モード時はその場で終了する */
int wzsh_runtime_init(int *argc, char ***argv) {
    SetUnhandledExceptionFilter(wzsh_crash_diag_filter);
    _set_invalid_parameter_handler(ignore_invalid_parameter);
    if (is_emulated_on_arm64()) {
        fprintf(stderr, "win-zsh: Windows on ARM64 is not supported: fork() does not work under x64 emulation. "
                        "Use zsh in WSL instead.\n");
        ExitProcess(1);
    }
    if (load_ntdll_functions() != 0) {
        fprintf(stderr, "win-zsh: failed to resolve required ntdll APIs\n");
        ExitProcess(1);
    }
    wzsh_attach_init();
    if (argc && argv && *argc >= 4 && strcmp((*argv)[1], "--winzsh-broker") == 0) {
        wchar_t pipe_w[128] = {0};
        wzsh_utf8_to_wide((*argv)[2], pipe_w, 128);
        uint64_t sent_val = _strtoui64((*argv)[3], NULL, 10);
        /* コンソールの無いセッションでも、起動するコマンドごとにウィンドウが開かないようにする */
        wzsh_console_attach(1);
        wzsh_trace_init();
        if (*argc >= 5) {
            wchar_t shm_w[128] = {0};
            wzsh_utf8_to_wide((*argv)[4], shm_w, 128);
            wzsh_relay_start(shm_w);
        }
        int rc = wzsh_run_broker_main(pipe_w, sent_val);
        ExitProcess((UINT)rc);
    }
    wzsh_adopt_handoff_cwd();
    if (argc && argv && *argc == 4 && strcmp((*argv)[1], WZSH_CLIP_OPTION) == 0) {
        ExitProcess((UINT)wzsh_clipboard_helper_main((*argv)[2], (*argv)[3]));
    }

    if (wzsh_stack_commit_all() != 0) {
        fprintf(stderr, "win-zsh: failed to commit the main stack\n");
        ExitProcess(1);
    }
    wzsh_priority_init();
    rebuild_utf8_args(argc, argv);
    wzsh_session_start_t start;
    int starts_session = wzsh_session_take_option(argc, *argv, &start);
    wzsh_console_init(argc, *argv, starts_session && start.program);
    wzsh_env_init();
    wzsh_time_init();
    wzsh_stat_init();
    wzsh_cwd_init();

    _setmaxstdio(WZSH_MAX_FDS);
    _fmode = _O_BINARY;
    /*
     * 注意: MSVCRT の setlocale(LC_ALL, ".UTF8") は KERNELBASE の ViewUnmap 属性 NLS セクションを
     * マップし、RtlCloneUserProcess 後の子プロセスでの setlocale 呼び出し時に 0xC0000005 を起こすため呼ばない。
     * UTF-8 ロケール・マルチバイト処理はすべてフォーク安全な wzsh_setlocale / wzsh_mbrtowc で処理する。
     */
    wzsh_setlocale(LC_ALL, "");

    g_real_pid = GetCurrentProcessId();
    g_main_tid = GetCurrentThreadId();
    g_my_pid = g_real_pid;
    g_my_pgid = g_my_pid;
    init_self_paths();
    wzsh_trace_init();
    wzsh_fd_init_stdio();

    int is_nested = !starts_session && join_parent_session();
    if (!is_nested && create_session(starts_session ? &start : NULL) != 0) {
        fprintf(stderr, "win-zsh: failed to initialize session shared memory / broker\n");
        ExitProcess(1);
    }
    if (starts_session) wzsh_session_adopt(&start);
    if (g_shm->no_ctty) g_ctty = WZSH_CTTY_NONE;
    if (is_nested) wzsh_pty_adopt();
    /* セッション名は execve() 時に環境ブロックへ直接書き込むため、シェルの環境変数としては見せない */
    wzsh_unsetenv("WINZSH_SHM_NAME");

    wzsh_signal_init_process();
    wzsh_term_init(!is_nested);
    /* 別のプログラムに置き換わる場合は、受け取った環境変数をそのまま渡す。シバンの解決に使う PATH だけは直す */
    if (starts_session && start.program) normalize_path_env();
    else normalize_initial_env(is_nested || starts_session);
    normalize_argv0(argc, argv);
    WZSH_TRACE("start", "ppid=%lu pgid=%lu win32_pid=%lu nested=%d", (unsigned long)g_my_ppid, (unsigned long)g_my_pgid,
               (unsigned long)g_real_pid, is_nested);
    if (starts_session && start.program) wzsh_session_run_program(&start, *argv);
    return 0;
}
