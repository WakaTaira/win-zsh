/*
 * shim_init.c - Win32/NT ランタイム初期化・共有メモリ管理・環境正規化
 */
#include "winzsh_internal.h"
#include <winternl.h>

/* winternl.h に宣言の無い ntdll の公開エクスポート */
__declspec(dllimport) NTSTATUS NTAPI NtCreateEvent(PHANDLE event, ACCESS_MASK access, POBJECT_ATTRIBUTES attr,
                                                   int event_type, BOOLEAN initial_state);
__declspec(dllimport) NTSTATUS NTAPI NtOpenEvent(PHANDLE event, ACCESS_MASK access, POBJECT_ATTRIBUTES attr);
#define EVENT_TYPE_SYNCHRONIZATION 1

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
char g_share_functions_posix[MAX_PATH * 3];

wzsh_child_handle_t g_children[WZSH_MAX_DIRECT_CHILDREN];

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
 * 共有メモリのスピンロックを獲得する。
 * ロック保持中に強制終了されたプロセスがあってもセッション全体が停止しないよう、
 * 一定回数待っても取れない場合は保持者の生存を確認し、死亡していれば奪取する。
 */
void wzsh_shm_lock(void) {
    if (!g_shm) return;
    for (unsigned spins = 1; ; spins++) {
        LONG owner = InterlockedCompareExchange(&g_shm->lock, (LONG)g_real_pid, 0);
        if (owner == 0) return;
        if (spins % 4096 == 0 && !wzsh_is_win32_pid_alive((DWORD)owner)) {
            if (InterlockedCompareExchange(&g_shm->lock, (LONG)g_real_pid, owner) == owner) return;
        }
        if (spins % 64 == 0) SwitchToThread();
        else YieldProcessor();
    }
}

/* 共有メモリのスピンロックを解放する */
void wzsh_shm_unlock(void) {
    if (!g_shm) return;
    InterlockedExchange(&g_shm->lock, 0);
}

/* PID に対応する共有メモリプロセステーブルのスロットを検索する（ロック保持前提） */
wzsh_proc_slot_t *wzsh_shm_find_proc(DWORD pid) {
    if (!g_shm || pid == 0) return NULL;
    for (int i = 0; i < WZSH_MAX_PROCS; i++) {
        if (g_shm->procs[i].in_use && g_shm->procs[i].pid == pid) {
            return &g_shm->procs[i];
        }
    }
    return NULL;
}

/* 親が消滅した子スロットを片付ける: 終了済みなら解放し、実行中なら init (PID 1) へ付け替える */
static void disown_children_of(DWORD ppid) {
    for (int i = 0; i < WZSH_MAX_PROCS; i++) {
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
    for (int i = 0; i < WZSH_MAX_PROCS; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!s->in_use || wzsh_is_win32_pid_alive(s->pid)) continue;
        wzsh_proc_slot_t *parent = wzsh_shm_find_proc(s->ppid);
        if (!parent || !wzsh_is_win32_pid_alive(parent->pid)) {
            InterlockedExchange(&s->in_use, 0);
        }
    }
}

/*
 * 新規プロセス用のスロットを確保する（ロック保持前提）。
 * Windows は PID を短時間で再利用するため、同じ PID の古いスロットが残っていれば必ず初期化して使う。
 */
wzsh_proc_slot_t *wzsh_shm_alloc_proc(DWORD pid, DWORD ppid, DWORD pgid) {
    if (!g_shm) return NULL;
    disown_children_of(pid);
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(pid);
    for (int pass = 0; pass < 2 && !slot; pass++) {
        for (int i = 0; i < WZSH_MAX_PROCS; i++) {
            if (!g_shm->procs[i].in_use) {
                slot = &g_shm->procs[i];
                break;
            }
        }
        if (!slot) collect_dead_slots();
    }
    if (!slot) return NULL;
    ZeroMemory(slot, sizeof(*slot));
    slot->pid = pid;
    slot->ppid = ppid;
    slot->pgid = pgid ? pgid : pid;
    slot->state = WZSH_PROC_RUNNING;
    slot->stop_reported = 1;
    slot->cont_reported = 1;
    slot->birth_seq = InterlockedIncrement(&g_shm->fifo_seq);
    InterlockedExchange(&slot->in_use, 1);
    return slot;
}

/* プロセス終了時に自スロットの子を手放す（ロック保持前提） */
void wzsh_shm_disown_children(DWORD ppid) {
    disown_children_of(ppid);
}

/*
 * PID に対応するシグナル待機イベントを開く。create が真なら、無ければ作る。
 * Win32 の CreateEventW / OpenEventW は名前空間のディレクトリハンドルを非継承のまま記憶しており、
 * fork した子では必ず ERROR_INVALID_HANDLE になる。そのため NT API へ絶対パスを直接渡す。
 */
HANDLE wzsh_open_signal_event(DWORD pid, int create) {
    wchar_t path[96];
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (session) {
        _snwprintf(path, 96, L"\\Sessions\\%lu\\BaseNamedObjects\\winzsh-sig-%lu", session, pid);
    } else {
        _snwprintf(path, 96, L"\\BaseNamedObjects\\winzsh-sig-%lu", pid);
    }
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, path);
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | (create ? OBJ_OPENIF : 0), NULL, NULL);
    HANDLE event = NULL;
    NTSTATUS st = create ? NtCreateEvent(&event, EVENT_ALL_ACCESS, &attr, EVENT_TYPE_SYNCHRONIZATION, FALSE)
                         : NtOpenEvent(&event, EVENT_MODIFY_STATE, &attr);
    return st >= 0 ? event : NULL;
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

/* 実行ファイル自身のパスと付属 Functions ディレクトリ位置を解決する */
static void init_self_paths(void) {
    GetModuleFileNameW(NULL, g_self_exe_w, MAX_PATH);
    wzsh_win32_to_posix(g_self_exe_w, g_self_exe_posix, sizeof(g_self_exe_posix));

    /* <exe_dir>/share/zsh/functions または開発ツリーの upstream/zsh/Functions を探索 */
    wchar_t dir_w[MAX_PATH];
    wcsncpy(dir_w, g_self_exe_w, MAX_PATH - 1);
    dir_w[MAX_PATH - 1] = L'\0';
    wchar_t *slash = wcsrchr(dir_w, L'\\');
    if (slash) *slash = L'\0';

    wchar_t cand1[MAX_PATH];
    _snwprintf(cand1, MAX_PATH, L"%ls\\share\\zsh\\functions", dir_w);
    if (GetFileAttributesW(cand1) != INVALID_FILE_ATTRIBUTES) {
        wzsh_win32_to_posix(cand1, g_share_functions_posix, sizeof(g_share_functions_posix));
        return;
    }
    _snwprintf(cand1, MAX_PATH, L"%ls\\..\\share\\zsh\\functions", dir_w);
    if (GetFileAttributesW(cand1) != INVALID_FILE_ATTRIBUTES) {
        wchar_t full_w[MAX_PATH];
        if (GetFullPathNameW(cand1, MAX_PATH, full_w, NULL)) {
            wzsh_win32_to_posix(full_w, g_share_functions_posix, sizeof(g_share_functions_posix));
            return;
        }
    }
    _snwprintf(cand1, MAX_PATH, L"%ls\\..\\upstream\\zsh\\Functions", dir_w);
    if (GetFileAttributesW(cand1) != INVALID_FILE_ATTRIBUTES) {
        wchar_t full_w[MAX_PATH];
        if (GetFullPathNameW(cand1, MAX_PATH, full_w, NULL)) {
            wzsh_win32_to_posix(full_w, g_share_functions_posix, sizeof(g_share_functions_posix));
            return;
        }
    }
    strcpy(g_share_functions_posix, "/usr/local/share/zsh/functions");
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

/* Out-of-Process Win32 Spawn Broker を起動する */
static int start_spawn_broker(const wchar_t *pipe_name) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE hSentRead = NULL, hSentWrite = NULL;
    if (!CreatePipe(&hSentRead, &hSentWrite, &sa, 0)) {
        return -1;
    }
    /* hSentWrite は fork で継承させ、外部コマンドにはリスト外として漏らさない */
    g_sentinel_write = hSentWrite;

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList =
        (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
    UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                              &hSentRead, sizeof(HANDLE), NULL, NULL);

    wchar_t cmd[1024];
    _snwprintf(cmd, 1024, L"\"%ls\" --winzsh-broker \"%ls\" %llu",
               g_self_exe_w, pipe_name, (unsigned long long)(uintptr_t)hSentRead);

    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrList;

    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                             EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                             &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrList);
    HeapFree(GetProcessHeap(), 0, attrList);
    CloseHandle(hSentRead);

    if (!ok) return -1;
    g_shm->broker_pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    /* Broker パイプの準備完了を待機 */
    for (int i = 0; i < 100; i++) {
        if (WaitNamedPipeW(pipe_name, 20) || GetLastError() != ERROR_FILE_NOT_FOUND) {
            break;
        }
        Sleep(10);
    }
    return 0;
}

/* exec ラッパが保持するセンチネルを複製し、自身と子孫が生きている間 Broker を存続させる */
static void inherit_sentinel_from_wrapper(DWORD wrapper_pid) {
    HANDLE hWrap = OpenProcess(PROCESS_DUP_HANDLE, FALSE, wrapper_pid);
    if (!hWrap) return;
    HANDLE hDup = NULL;
    if (DuplicateHandle(hWrap, (HANDLE)(uintptr_t)g_shm->sentinel_write, GetCurrentProcess(),
                        &hDup, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        g_sentinel_write = hDup;
    }
    CloseHandle(hWrap);
}

/*
 * 別の zsh の execve() から起動された場合に、ラッパのスロット (PID・PPID・PGID・シグナル状態) を引き継ぐ。
 * これにより $$ と親の $! が一致し、kill / wait / ジョブ制御が POSIX の exec と同じ見え方になる。
 */
static int adopt_exec_slot(void) {
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = NULL;
    for (int i = 0; i < WZSH_MAX_PROCS; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (s->in_use && s->win32_exec_pid == g_real_pid && s->state == WZSH_PROC_RUNNING) {
            slot = s;
            break;
        }
    }
    if (slot) {
        slot->exec_is_shell = 1;
        slot->caught_sigs = 0;
        g_my_slot = slot;
        g_my_pid = slot->pid;
        g_my_ppid = slot->ppid;
        g_my_pgid = slot->pgid;
    }
    wzsh_shm_unlock();
    if (!slot) return 0;
    inherit_sentinel_from_wrapper(slot->pid);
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
    wzsh_shm_t *mapped = (wzsh_shm_t *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(wzsh_shm_t));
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

/* 自身をルートとする新しいセッションを作成し、Broker を起動する */
static int create_session(void) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    wchar_t shm_name[128];
    _snwprintf(shm_name, 128, L"Local\\winzsh-shm-%lu", (unsigned long)g_my_pid);
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE,
                                     0, sizeof(wzsh_shm_t), shm_name);
    if (!hMap) return -1;
    wzsh_shm_t *mapped = (wzsh_shm_t *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(wzsh_shm_t));
    if (!mapped) {
        CloseHandle(hMap);
        return -1;
    }

    ZeroMemory(mapped, sizeof(*mapped));
    mapped->root_pid = g_my_pid;
    mapped->console_owner_pid = detect_console_owner_pid();
    mapped->fg_pgid = g_my_pid;
    wcsncpy(mapped->shm_name, shm_name, 127);
    _snwprintf(mapped->broker_pipe, 128, L"\\\\.\\pipe\\winzsh-broker-%lu-%llu",
               (unsigned long)g_my_pid, (unsigned long long)GetTickCount64());
    mapped->magic = WZSH_SHM_MAGIC;

    g_shm_handle = hMap;
    g_shm = mapped;
    g_my_slot = wzsh_shm_alloc_proc(g_my_pid, 1, g_my_pid);

    if (start_spawn_broker(mapped->broker_pipe) != 0) return -1;
    mapped->sentinel_write = (uint64_t)(uintptr_t)g_sentinel_write;
    return 0;
}

/* Windows のセミコロン区切り PATH を zsh 用のコロン区切り＋スラッシュ正規化へ変換する */
static void normalize_path_env(void) {
    const char *raw_path = getenv("PATH");
    if (!raw_path || !*raw_path) return;

    size_t len = strlen(raw_path);
    char *out = (char *)malloc(len * 2 + 64);
    if (!out) return;

    size_t o = 0;
    const char *p = raw_path;
    while (*p) {
        if (*p == ';') {
            if (o > 0 && out[o - 1] != ':') out[o++] = ':';
            p++;
            continue;
        }
        char c = (*p == '\\') ? '/' : *p;
        out[o++] = c;
        p++;
    }
    out[o] = '\0';
    wzsh_setenv("PATH", out, 1);
    free(out);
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
        wzsh_setenv("HOME", buf, 1);
    }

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
static const wchar_t *parse_one_arg(const wchar_t *p, wchar_t *dst) {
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
            p = parse_one_arg(p, tmp);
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

/* main() の先頭で呼び出される初期化ルーチン。Broker モード時はその場で終了する */
int wzsh_runtime_init(int *argc, char ***argv) {
    SetUnhandledExceptionFilter(wzsh_crash_diag_filter);
    if (load_ntdll_functions() != 0) {
        fprintf(stderr, "win-zsh: failed to resolve required ntdll APIs\n");
        ExitProcess(1);
    }
    if (argc && argv && *argc >= 4 && strcmp((*argv)[1], "--winzsh-broker") == 0) {
        wchar_t pipe_w[128] = {0};
        wzsh_utf8_to_wide((*argv)[2], pipe_w, 128);
        uint64_t sent_val = _strtoui64((*argv)[3], NULL, 10);
        /* コンソールの無いセッションでも、起動するコマンドごとにウィンドウが開かないようにする */
        wzsh_console_attach(1);
        int rc = wzsh_run_broker_main(pipe_w, sent_val);
        ExitProcess((UINT)rc);
    }

    /*
     * RtlCloneUserProcess の子ではスタックの自動伸長が働かないため、スタック 8MB は
     * リンカ指定 (--stack reserve,commit) で全域をコミット済みにしてある。
     */
    rebuild_utf8_args(argc, argv);
    wzsh_console_init(argc, *argv);
    wzsh_env_init();
    wzsh_time_init();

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
    wzsh_fd_init_stdio();

    int is_nested = join_parent_session();
    if (!is_nested && create_session() != 0) {
        fprintf(stderr, "win-zsh: failed to initialize session shared memory / broker\n");
        ExitProcess(1);
    }
    if (is_nested) wzsh_pty_adopt_stdio();
    /* セッション名は execve() 時に環境ブロックへ直接書き込むため、シェルの環境変数としては見せない */
    wzsh_unsetenv("WINZSH_SHM_NAME");

    wzsh_signal_init_process();
    wzsh_term_init();
    normalize_initial_env(is_nested);
    normalize_argv0(argc, argv);
    return 0;
}
