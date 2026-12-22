/*
 * shim_broker.c - Out-of-Process Win32 Spawn Broker & 外部プログラム単位の Job Object 管理
 *
 * RtlCloneUserProcess で生成された子プロセスに代わり、正規の Win32 プロセスとして
 * CreateProcessW (PROC_THREAD_ATTRIBUTE_HANDLE_LIST) と Job Object 管理を遂行する。
 */
#include "winzsh_internal.h"

#define WZSH_MAX_JOBS_MAP 256
#define WZSH_CONSOLE_IN_SENTINEL  0xFFFFFFFFFFFFFFFEULL
#define WZSH_CONSOLE_OUT_SENTINEL 0xFFFFFFFFFFFFFFFFULL

typedef struct {
    DWORD key;
    HANDLE hJob;
} broker_job_entry_t;

static broker_job_entry_t s_jobs[WZSH_MAX_JOBS_MAP];
static CRITICAL_SECTION s_jobs_lock;
static HANDLE s_broker_conin = INVALID_HANDLE_VALUE;
static HANDLE s_broker_conout = INVALID_HANDLE_VALUE;

/* セッション内の全 zsh プロセス終了を検知して Broker を自動終了する監視スレッド */
static DWORD WINAPI sentinel_watcher_thread(LPVOID param) {
    HANDLE hSentRead = (HANDLE)(uintptr_t)param;
    char dummy[16];
    DWORD got = 0;
    while (ReadFile(hSentRead, dummy, sizeof(dummy), &got, NULL) && got > 0) {
        /* センチネルパイプが開いている間は待機 */
    }
    CloseHandle(hSentRead);
    ExitProcess(0);
    return 0;
}

/* Broker 自身が Ctrl-C で強制終了しないよう無視ハンドラを設定する */
static BOOL WINAPI broker_ctrl_handler(DWORD ctrl_type) {
    (void)ctrl_type;
    return TRUE;
}

/* 中にプロセスが残っていない Job であるか判定する */
static BOOL is_job_empty(HANDLE hJob) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info;
    if (!QueryInformationJobObject(hJob, JobObjectBasicAccountingInformation, &info, sizeof(info), NULL)) {
        return TRUE;
    }
    return info.ActiveProcesses == 0;
}

/*
 * Job の寿命と中のプロセスの寿命を結び付けるか、切り離す。
 * 結び付けている間は、Broker が消えて Job が閉じると中のプロセスも終了する。
 */
static void tie_job_lifetime(HANDLE hJob, BOOL tied) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    ZeroMemory(&jeli, sizeof(jeli));
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    if (tied) jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
}

/*
 * 起動 1 回につき 1 つの Job Object を、key (exec ラッパの PID) で登録する。
 * 同じ key の古い Job は PID 再利用の名残であるため置き換える。
 */
static void register_job(DWORD key, HANDLE hJob) {
    if (!hJob) return;
    EnterCriticalSection(&s_jobs_lock);
    int free_idx = -1;
    for (int i = 0; i < WZSH_MAX_JOBS_MAP; i++) {
        if (s_jobs[i].hJob && (s_jobs[i].key == key || is_job_empty(s_jobs[i].hJob))) {
            CloseHandle(s_jobs[i].hJob);
            s_jobs[i].hJob = NULL;
        }
        if (!s_jobs[i].hJob && free_idx < 0) free_idx = i;
    }
    if (free_idx >= 0) {
        s_jobs[free_idx].key = key;
        s_jobs[free_idx].hJob = hJob;
    } else {
        tie_job_lifetime(hJob, FALSE);
        CloseHandle(hJob);
    }
    LeaveCriticalSection(&s_jobs_lock);
}

static void untie_registered_job(DWORD key) {
    EnterCriticalSection(&s_jobs_lock);
    for (int i = 0; i < WZSH_MAX_JOBS_MAP; i++) {
        if (s_jobs[i].hJob && s_jobs[i].key == key) tie_job_lifetime(s_jobs[i].hJob, FALSE);
    }
    LeaveCriticalSection(&s_jobs_lock);
}

/* Job に属する全プロセスを一時停止または再開する */
static DWORD suspend_or_resume_job(HANDLE hJob, BOOL suspend) {
    static const DWORD cap = 1024;
    DWORD bytes = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + cap * sizeof(ULONG_PTR);
    PJOBOBJECT_BASIC_PROCESS_ID_LIST list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST)calloc(1, bytes);
    if (!list) return ERROR_OUTOFMEMORY;
    if (!QueryInformationJobObject(hJob, JobObjectBasicProcessIdList, list, bytes, NULL) &&
        GetLastError() != ERROR_MORE_DATA) {
        DWORD err = GetLastError();
        free(list);
        return err;
    }
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; i++) {
        HANDLE hProc = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, (DWORD)list->ProcessIdList[i]);
        if (!hProc) continue;
        if (suspend) {
            g_NtSuspendProcess(hProc);
        } else {
            g_NtResumeProcess(hProc);
        }
        CloseHandle(hProc);
    }
    free(list);
    return 0;
}

/* key の Job に属する全プロセスへ一時停止・再開・強制終了を適用する */
static DWORD apply_job_operation(DWORD key, uint32_t op, int sig) {
    DWORD err = ERROR_NOT_FOUND;
    EnterCriticalSection(&s_jobs_lock);
    for (int i = 0; i < WZSH_MAX_JOBS_MAP; i++) {
        if (!s_jobs[i].hJob || s_jobs[i].key != key) continue;
        if (op == WZSH_BROKER_REQ_KILL) {
            err = TerminateJobObject(s_jobs[i].hJob, 128 + (UINT)sig) ? 0 : GetLastError();
        } else {
            err = suspend_or_resume_job(s_jobs[i].hJob, op == WZSH_BROKER_REQ_SUSPEND);
        }
        break;
    }
    LeaveCriticalSection(&s_jobs_lock);
    return err;
}

/* ハンドルリストへ重複なく継承対象ハンドルを追加する */
static void add_unique_handle(HANDLE *list, DWORD *count, DWORD cap, HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE || *count >= cap) return;
    for (DWORD i = 0; i < *count; i++) {
        if (list[i] == h) return;
    }
    list[(*count)++] = h;
}

/* 要求元プロセスのハンドルを Broker 側へ継承可能状態で複製する */
static HANDLE dup_requester_handle(HANDLE hReqProc, uint64_t raw_h, BOOL *out_need_close) {
    *out_need_close = FALSE;
    if (raw_h == 0) return NULL;
    if (raw_h == WZSH_CONSOLE_IN_SENTINEL && s_broker_conin != INVALID_HANDLE_VALUE) {
        return s_broker_conin;
    }
    if (raw_h == WZSH_CONSOLE_OUT_SENTINEL && s_broker_conout != INVALID_HANDLE_VALUE) {
        return s_broker_conout;
    }
    HANDLE hDup = NULL;
    if (DuplicateHandle(hReqProc, (HANDLE)(uintptr_t)raw_h,
                        GetCurrentProcess(), &hDup, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        *out_need_close = TRUE;
        return hDup;
    }
    return NULL;
}

/* パイプから指定バイト数を確実に読み取る */
static BOOL read_exact(HANDLE hPipe, void *dst, DWORD bytes) {
    BYTE *p = (BYTE *)dst;
    DWORD rem = bytes;
    while (rem > 0) {
        DWORD got = 0;
        if (!ReadFile(hPipe, p, rem, &got, NULL) || got == 0) return FALSE;
        p += got;
        rem -= got;
    }
    return TRUE;
}

/*
 * CRT 間で FD 番号を引き継ぐための表 (STARTUPINFO.lpReserved2) を作る。
 * MSVCRT / UCRT で作られたプログラムは起動時にこれを読み、同じ番号の FD を開いた状態で始まる。
 * 形式は「個数 (int)・フラグ (1 byte ずつ)・ハンドル (ポインタ幅ずつ、整列なし)」である。
 * FD 0-2 は無効値のままにして、標準ハンドルから初期化させる。
 */
static BYTE *build_crt_fd_table(const int32_t *fds, const HANDLE *handles, uint32_t n, WORD *out_size) {
    enum { CRT_FOPEN = 0x01, CRT_FPIPE = 0x08, CRT_FDEV = 0x40 };
    int count = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (handles[i] && fds[i] >= count) count = fds[i] + 1;
    }
    size_t size = sizeof(int) + (size_t)count * (1 + sizeof(HANDLE));
    BYTE *table = count > 0 && size <= 0xFFFF ? (BYTE *)calloc(1, size) : NULL;
    if (!table) return NULL;

    BYTE *flags = table + sizeof(int);
    BYTE *slots = flags + count;
    memcpy(table, &count, sizeof(int));
    memset(slots, 0xFF, (size_t)count * sizeof(HANDLE));
    for (uint32_t i = 0; i < n; i++) {
        if (!handles[i]) continue;
        DWORD type = GetFileType(handles[i]);
        flags[fds[i]] = (BYTE)(CRT_FOPEN | (type == FILE_TYPE_PIPE ? CRT_FPIPE : type == FILE_TYPE_CHAR ? CRT_FDEV : 0));
        memcpy(slots + (size_t)fds[i] * sizeof(HANDLE), &handles[i], sizeof(HANDLE));
    }
    *out_size = (WORD)size;
    return table;
}

/* 単一の SPAWN 要求を処理して外部 Win32 プロセスを起動する */
static void handle_spawn_request(const wzsh_broker_req_hdr_t *hdr,
                                 wchar_t *cmdline, wchar_t *env_block,
                                 wzsh_broker_resp_t *resp,
                                 HANDLE *out_process) {
    HANDLE hReqProc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, hdr->requester_pid);
    if (!hReqProc) {
        resp->win32_err = GetLastError();
        return;
    }

    HANDLE hList[WZSH_BROKER_MAX_HANDLES + 4];
    HANDLE toClose[WZSH_BROKER_MAX_HANDLES + 4];
    DWORD hCount = 0, closeCount = 0;
    BOOL cIn = FALSE, cOut = FALSE, cErr = FALSE;

    HANDLE hIn  = dup_requester_handle(hReqProc, hdr->h_stdin,  &cIn);
    HANDLE hOut = dup_requester_handle(hReqProc, hdr->h_stdout, &cOut);
    HANDLE hErr = dup_requester_handle(hReqProc, hdr->h_stderr, &cErr);
    if (cIn)  toClose[closeCount++] = hIn;
    if (cOut) toClose[closeCount++] = hOut;
    if (cErr) toClose[closeCount++] = hErr;

    add_unique_handle(hList, &hCount, WZSH_BROKER_MAX_HANDLES + 4, hIn);
    add_unique_handle(hList, &hCount, WZSH_BROKER_MAX_HANDLES + 4, hOut);
    add_unique_handle(hList, &hCount, WZSH_BROKER_MAX_HANDLES + 4, hErr);

    uint32_t extra_n = hdr->extra_handle_count;
    if (extra_n > WZSH_BROKER_MAX_HANDLES) extra_n = WZSH_BROKER_MAX_HANDLES;
    HANDLE extra[WZSH_BROKER_MAX_HANDLES];
    for (uint32_t i = 0; i < extra_n; i++) {
        BOOL need_c = FALSE;
        HANDLE hEx = dup_requester_handle(hReqProc, hdr->extra_handles[i], &need_c);
        extra[i] = hEx;
        if (need_c) toClose[closeCount++] = hEx;
        add_unique_handle(hList, &hCount, WZSH_BROKER_MAX_HANDLES + 4, hEx);
    }

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 2, 0, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList =
        (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    InitializeProcThreadAttributeList(attrList, 2, 0, &attrSize);
    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (hJob) {
        tie_job_lifetime(hJob, TRUE);
        UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &hJob, sizeof(hJob), NULL, NULL);
    }
    if (hCount > 0) {
        UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  hList, hCount * sizeof(HANDLE), NULL, NULL);
    }

    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput  = hIn;
    si.StartupInfo.hStdOutput = hOut;
    si.StartupInfo.hStdError  = hErr;
    si.lpAttributeList = attrList;
    BYTE *fd_table = build_crt_fd_table(hdr->extra_fds, extra, extra_n, &si.StartupInfo.cbReserved2);
    si.StartupInfo.lpReserved2 = fd_table;

    /* 要求元が共有メモリへ対応関係を書き終えてから走らせるため、停止状態で起動する (start_when_confirmed) */
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
    /* バックグラウンドジョブは独立コンソールプロセスグループに分離し、端末の Ctrl-C から保護する */
    if (hdr->new_group) {
        flags |= CREATE_NEW_PROCESS_GROUP;
    }
    BOOL ok = CreateProcessW(
        hdr->app_path[0] ? hdr->app_path : NULL,
        cmdline,
        NULL, NULL,
        hCount > 0 ? TRUE : FALSE,
        flags,
        (env_block && hdr->env_wchars > 0) ? env_block : NULL,
        hdr->cwd[0] ? hdr->cwd : NULL,
        &si.StartupInfo, &pi
    );

    if (!ok) {
        resp->win32_err = GetLastError();
        if (hJob) CloseHandle(hJob);
    } else {
        register_job(hdr->job_key, hJob);
        resp->child_pid = pi.dwProcessId;
        HANDLE hBack = NULL;
        if (!DuplicateHandle(GetCurrentProcess(), pi.hProcess,
                             hReqProc, &hBack, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            /* 要求元が既に消えている: 停止したままの孤児を残さない */
            resp->win32_err = GetLastError();
            TerminateProcess(pi.hProcess, 1);
        } else {
            *out_process = pi.hProcess;
        }
        resp->h_process_in_requester = (uint64_t)(uintptr_t)hBack;
        CloseHandle(pi.hThread);
        if (!*out_process) CloseHandle(pi.hProcess);
    }

    free(fd_table);
    DeleteProcThreadAttributeList(attrList);
    HeapFree(GetProcessHeap(), 0, attrList);
    for (DWORD i = 0; i < closeCount; i++) {
        CloseHandle(toClose[i]);
    }
    CloseHandle(hReqProc);
}

/* SPAWN 要求の可変長部分を読み取り、起動を行う */
static void receive_spawn_request(HANDLE hPipe, const wzsh_broker_req_hdr_t *hdr, wzsh_broker_resp_t *resp,
                                  HANDLE *out_process) {
    wchar_t *cmdline = (wchar_t *)calloc((size_t)hdr->cmdline_len + 2, sizeof(wchar_t));
    wchar_t *env_blk = (wchar_t *)calloc((size_t)hdr->env_wchars + 2, sizeof(wchar_t));
    if (cmdline && env_blk &&
        read_exact(hPipe, cmdline, hdr->cmdline_len * sizeof(wchar_t)) &&
        read_exact(hPipe, env_blk, hdr->env_wchars * sizeof(wchar_t))) {
        handle_spawn_request(hdr, cmdline, env_blk, resp, out_process);
    } else {
        resp->win32_err = ERROR_INVALID_PARAMETER;
    }
    free(cmdline);
    free(env_blk);
}

/*
 * 要求元から開始の合図を受け取り、停止状態のプロセスを走らせる。
 * 合図の前に要求元が消えた場合は、起こす者のいないプロセスを残さず終了させる。
 */
static void start_when_confirmed(HANDLE hPipe, HANDLE hProcess, DWORD key) {
    char go;
    if (read_exact(hPipe, &go, sizeof(go))) {
        g_NtResumeProcess(hProcess);
        untie_registered_job(key);
    } else {
        TerminateProcess(hProcess, 1);
    }
    CloseHandle(hProcess);
}

/*
 * 接続 1 本分の要求を処理するスレッド。
 * 要求元が Ctrl-Z で要求の途中に停止しても他の要求を妨げないよう、接続ごとに独立させる。
 */
static DWORD WINAPI serve_client_thread(LPVOID param) {
    HANDLE hPipe = (HANDLE)param;
    wzsh_broker_req_hdr_t hdr;
    if (read_exact(hPipe, &hdr, sizeof(hdr))) {
        wzsh_broker_resp_t resp;
        ZeroMemory(&resp, sizeof(resp));
        HANDLE hProcess = NULL;
        if (hdr.op == WZSH_BROKER_REQ_SPAWN) {
            receive_spawn_request(hPipe, &hdr, &resp, &hProcess);
        } else {
            resp.win32_err = apply_job_operation(hdr.job_key, hdr.op, hdr.sig);
        }
        DWORD written = 0;
        WriteFile(hPipe, &resp, sizeof(resp), &written, NULL);
        FlushFileBuffers(hPipe);
        if (hProcess) start_when_confirmed(hPipe, hProcess, hdr.job_key);
        DisconnectNamedPipe(hPipe);
    }
    CloseHandle(hPipe);
    return 0;
}

static HANDLE create_broker_pipe_instance(const wchar_t *pipe_name) {
    return CreateNamedPipeW(pipe_name, PIPE_ACCESS_DUPLEX,
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, NULL);
}

/* Spawn Broker メインループ */
int wzsh_run_broker_main(const wchar_t *pipe_name, uint64_t sentinel_read_val) {
    /* 「Ctrl-C を無視する」設定は起動したコマンドへ継承されるため、親から受け継いでいても解除する */
    SetConsoleCtrlHandler(NULL, FALSE);
    SetConsoleCtrlHandler(broker_ctrl_handler, TRUE);
    InitializeCriticalSection(&s_jobs_lock);

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    s_broker_conin = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    s_broker_conout = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);

    if (sentinel_read_val != 0) {
        HANDLE hThread = CreateThread(NULL, 0, sentinel_watcher_thread,
                                      (LPVOID)(uintptr_t)sentinel_read_val, 0, NULL);
        if (hThread) CloseHandle(hThread);
    }

    HANDLE hPipe = create_broker_pipe_instance(pipe_name);
    while (hPipe != INVALID_HANDLE_VALUE) {
        BOOL connected = ConnectNamedPipe(hPipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        /* 待ち受けインスタンスが 0 個になる瞬間を作らないよう、次を用意してから現在の要求を渡す */
        HANDLE hNext = create_broker_pipe_instance(pipe_name);
        HANDLE hThread = connected ? CreateThread(NULL, 0, serve_client_thread, hPipe, 0, NULL) : NULL;
        if (hThread) {
            CloseHandle(hThread);
        } else {
            CloseHandle(hPipe);
        }
        hPipe = hNext;
    }
    return 1;
}

/* Broker の名前付きパイプへ接続する。起動直後と混雑時は待って再試行する */
HANDLE wzsh_broker_connect(void) {
    if (!g_shm || !g_shm->broker_pipe[0]) return INVALID_HANDLE_VALUE;
    ULONGLONG deadline = GetTickCount64() + 10000;
    for (;;) {
        HANDLE hPipe = CreateFileW(g_shm->broker_pipe, GENERIC_READ | GENERIC_WRITE,
                                   0, NULL, OPEN_EXISTING, 0, NULL);
        if (hPipe != INVALID_HANDLE_VALUE) return hPipe;
        DWORD err = GetLastError();
        if ((err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND) || GetTickCount64() > deadline) {
            return INVALID_HANDLE_VALUE;
        }
        if (err == ERROR_FILE_NOT_FOUND && !wzsh_is_win32_pid_alive(g_shm->broker_pid)) return INVALID_HANDLE_VALUE;
        if (err == ERROR_FILE_NOT_FOUND || !WaitNamedPipeW(g_shm->broker_pipe, 50)) Sleep(1);
    }
}

/* Broker へ Job 単位の制御操作 (KILL/SUSPEND/RESUME) を要求する */
int wzsh_broker_call_job_op(uint32_t op, DWORD job_key, int sig) {
    HANDLE hPipe = wzsh_broker_connect();
    if (hPipe == INVALID_HANDLE_VALUE) return -1;

    wzsh_broker_req_hdr_t hdr;
    ZeroMemory(&hdr, sizeof(hdr));
    hdr.op = op;
    hdr.requester_pid = g_real_pid;
    hdr.job_key = job_key;
    hdr.sig = sig;

    DWORD w = 0, r = 0;
    wzsh_broker_resp_t resp = {0};
    BOOL ok = WriteFile(hPipe, &hdr, sizeof(hdr), &w, NULL) &&
              ReadFile(hPipe, &resp, sizeof(resp), &r, NULL) && r == sizeof(resp);
    CloseHandle(hPipe);
    return (ok && resp.win32_err == 0) ? 0 : -1;
}
