/*
 * shim_broker.c - Out-of-Process Win32 Spawn Broker & 外部プログラム単位の Job Object 管理
 *
 * RtlCloneUserProcess で生成された子プロセスに代わり、正規の Win32 プロセスとして
 * CreateProcessW (PROC_THREAD_ATTRIBUTE_HANDLE_LIST) と Job Object 管理を遂行する。
 */
#include "winzsh_socket_rpc.h"

int g_is_broker = 0;

#define WZSH_CONSOLE_IN_SENTINEL  0xFFFFFFFFFFFFFFFEULL
#define WZSH_CONSOLE_OUT_SENTINEL 0xFFFFFFFFFFFFFFFFULL

typedef struct {
    DWORD key;
    HANDLE hJob;
} broker_job_entry_t;

static broker_job_entry_t *s_jobs;
static int s_jobs_cap;
static CRITICAL_SECTION s_jobs_lock;
static HANDLE s_broker_conin = INVALID_HANDLE_VALUE;
static HANDLE s_broker_conout = INVALID_HANDLE_VALUE;
static volatile BOOL s_console_lost = FALSE;

/* セッション内の全 zsh プロセス終了を検知して Broker を自動終了する監視スレッド */
static DWORD WINAPI sentinel_watcher_thread(LPVOID param) {
    HANDLE hSentRead = (HANDLE)(uintptr_t)param;
    char dummy[16];
    DWORD got = 0;
    while (ReadFile(hSentRead, dummy, sizeof(dummy), &got, NULL) && got > 0) {
        /* センチネルパイプが開いている間は待機 */
    }
    CloseHandle(hSentRead);
    wzsh_follow_drain();
    wzsh_notify_drain();
    wzsh_fifo_host_drain();
    ExitProcess(0);
    return 0;
}

/*
 * 端末が閉じた後に起動するプログラムへ渡す標準入出力を用意する。Unix で端末を失ったときと同じく、
 * 入力は直ちに終端となり、出力は失敗する。古いハンドルは起動処理中のスレッドが使っているため閉じない。
 */
static void replace_lost_console(void) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_read, in_write, out_read, out_write;
    if (CreatePipe(&in_read, &in_write, &sa, 0)) {
        CloseHandle(in_write);
        s_broker_conin = in_read;
    }
    if (CreatePipe(&out_read, &out_write, &sa, 0)) {
        CloseHandle(out_read);
        s_broker_conout = out_write;
    }
}

/*
 * 端末が閉じられたことを記録し、以後に起動するプログラムを端末から切り離す。通知が Broker より先に zsh へ届くと、
 * trap から起動したプログラムが端末と一緒に終了させられるため、要求元から知らされたとき
 * (wzsh_broker_req_hdr_t の console_lost) にも呼ぶ。
 *
 * ここでは FreeConsole を呼ばない。登録したハンドラが外れて既定に戻るため、遅れて届いた通知で Broker が
 * 終了させられる。端末から離れるのは、通知を受けたハンドラ (broker_ctrl_handler) に限る。
 */
static void mark_console_lost(void) {
    static SRWLOCK s_marking = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&s_marking);
    if (!s_console_lost) {
        replace_lost_console();
        s_console_lost = TRUE;
    }
    ReleaseSRWLockExclusive(&s_marking);
}

/*
 * Ctrl-C では終了しない。端末が閉じられたときは、ハンドラから戻ると OS に終了させられるため、
 * 端末から離れてスレッドだけを終える。Broker が残らないと、disown したジョブが以後コマンドを起動できず、
 * 別の端末からシグナルを送ることもできなくなる。全 zsh が終われば sentinel_watcher_thread が終了させる。
 */
static BOOL WINAPI broker_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type != CTRL_CLOSE_EVENT) return TRUE;
    mark_console_lost();
    FreeConsole();
    ExitThread(0);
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
 * 起動するプログラム用の Job を作る。資源制限がある場合は、抜け出して制限を逃れることも禁じる。
 * `env` を挟んだ起動 (contained) でも禁じる。MSYS は exec のたびに Job を抜けるため、本体に kill や停止が届かなくなる。
 * Job の寿命は中のプロセスと結び付けておく。Broker が消えて Job が閉じると中のプロセスも終了する。
 */
static HANDLE create_job(const wzsh_broker_req_hdr_t *hdr) {
    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (!hJob) return NULL;
    DWORD flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!hdr->cpu_limit_100ns && !hdr->memory_limit && !hdr->contained) flags |= JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    if (wzsh_job_set_limits(hJob, flags, hdr->cpu_limit_100ns, hdr->memory_limit) == 0) return hJob;
    CloseHandle(hJob);
    return NULL;
}

/* Job の寿命を中のプロセスから切り離す。設定済みの資源制限は残す */
static void untie_job(HANDLE hJob) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    if (!QueryInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli), NULL)) return;
    jeli.BasicLimitInformation.LimitFlags &= ~(DWORD)JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
}

/* 空になった Job と、key が同じ古い Job を閉じる。閉じた後の空き位置を返し、無ければ -1 を返す */
static int sweep_jobs(DWORD key, BOOL close_empty) {
    int free_idx = -1;
    for (int i = 0; i < s_jobs_cap; i++) {
        if (s_jobs[i].hJob && (s_jobs[i].key == key || (close_empty && is_job_empty(s_jobs[i].hJob)))) {
            CloseHandle(s_jobs[i].hJob);
            s_jobs[i].hJob = NULL;
        }
        if (!s_jobs[i].hJob && free_idx < 0) free_idx = i;
    }
    return free_idx;
}

/* 登録表を倍に広げ、最初の空き位置を返す。広げられなければ -1 を返す */
static int grow_jobs(void) {
    int old = s_jobs_cap, grown = old ? old * 2 : 64;
    void *moved = realloc(s_jobs, (size_t)grown * sizeof(*s_jobs));
    if (!moved) return -1;
    s_jobs = moved;
    ZeroMemory(s_jobs + old, (size_t)(grown - old) * sizeof(*s_jobs));
    s_jobs_cap = grown;
    return old;
}

/*
 * 起動 1 回につき 1 つの Job Object を、key (exec ラッパの PID) で登録する。
 * 同じ key の古い Job は PID 再利用の名残であるため置き換える。
 */
static void register_job(DWORD key, HANDLE hJob) {
    if (!hJob) return;
    EnterCriticalSection(&s_jobs_lock);
    /* 空の Job を探すには Job ごとの問い合わせが要るため、表が埋まったときだけ行う */
    int free_idx = sweep_jobs(key, FALSE);
    if (free_idx < 0) free_idx = sweep_jobs(key, TRUE);
    if (free_idx < 0) free_idx = grow_jobs();
    if (free_idx >= 0) {
        s_jobs[free_idx].key = key;
        s_jobs[free_idx].hJob = hJob;
    } else {
        untie_job(hJob);
        CloseHandle(hJob);
    }
    LeaveCriticalSection(&s_jobs_lock);
}

static void untie_registered_job(DWORD key) {
    EnterCriticalSection(&s_jobs_lock);
    for (int i = 0; i < s_jobs_cap; i++) {
        if (s_jobs[i].hJob && s_jobs[i].key == key) untie_job(s_jobs[i].hJob);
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

/* key の Job を複製して返す。無ければ NULL を返す */
static HANDLE duplicate_job(DWORD key) {
    HANDLE job = NULL;
    EnterCriticalSection(&s_jobs_lock);
    for (int i = 0; i < s_jobs_cap && !job; i++) {
        if (!s_jobs[i].hJob || s_jobs[i].key != key) continue;
        DuplicateHandle(GetCurrentProcess(), s_jobs[i].hJob, GetCurrentProcess(), &job, 0, FALSE, DUPLICATE_SAME_ACCESS);
    }
    LeaveCriticalSection(&s_jobs_lock);
    return job;
}

/* key の Job の全員へ制御イベントを届ける。相手のハンドラを待つことがあるため、登録表のロックは握らない */
static DWORD notify_registered_job(DWORD key, int sig, int msys_only) {
    HANDLE job = duplicate_job(key);
    if (!job) return ERROR_NOT_FOUND;
    DWORD err = wzsh_notify_job(job, sig, msys_only);
    CloseHandle(job);
    return err;
}

/* key の Job に属する全プロセスへ一時停止・再開・強制終了を適用する */
static DWORD apply_job_operation(DWORD key, uint32_t op, int sig) {
    if (op == WZSH_BROKER_REQ_NOTIFY) return notify_registered_job(key, sig, 0);
    if (op == WZSH_BROKER_REQ_RELAY_INT) return notify_registered_job(key, SIGINT, 1);
    if (op == WZSH_BROKER_REQ_NOTIFY_PID) return wzsh_notify_process(key, sig);
    DWORD err = ERROR_NOT_FOUND;
    EnterCriticalSection(&s_jobs_lock);
    for (int i = 0; i < s_jobs_cap; i++) {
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
BOOL wzsh_read_exact(HANDLE hPipe, void *dst, DWORD bytes) {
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

/*
 * 直前の失敗の Win32 エラーを返す。自分か要求元が強制終了されている最中の失敗は ERROR_PROCESS_ABORTED にする。
 * スレッドは、プロセスが終了し始めてから止まるまでの間も動く。その間の CreateProcessW は「アクセス拒否」で
 * 失敗するため、そのまま返すと、要求元には起動できないプログラムに見える。
 */
static DWORD last_spawn_error(void) {
    typedef LONG (NTAPI *get_status_t)(void);
    const LONG process_is_terminating = (LONG)0xC000010A;
    DWORD err = GetLastError();
    if (err != ERROR_ACCESS_DENIED) return err;
    get_status_t get_status =
        (get_status_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetLastNtStatus");
    return get_status && get_status() == process_is_terminating ? ERROR_PROCESS_ABORTED : err;
}

static BOOL create_process(const wzsh_broker_req_hdr_t *hdr, wchar_t *cmdline, wchar_t *env_block, BOOL inherit,
                           DWORD flags, STARTUPINFOW *si, PROCESS_INFORMATION *pi) {
    const wchar_t *app = hdr->app_path[0] ? hdr->app_path : NULL;
    const wchar_t *cwd = hdr->cwd[0] ? hdr->cwd : NULL;
    void *env = env_block && hdr->env_wchars > 0 ? env_block : NULL;
    if (hdr->new_session) {
        flags |= CREATE_NO_WINDOW;
        /* --headless や端末の Job から抜ける。許されていない Job の中では、その Job と寿命を共にする */
        if (CreateProcessW(app, cmdline, NULL, NULL, inherit, flags | CREATE_BREAKAWAY_FROM_JOB, env, cwd, si, pi)) {
            return TRUE;
        }
        if (GetLastError() != ERROR_ACCESS_DENIED) return FALSE;
    }
    return CreateProcessW(app, cmdline, NULL, NULL, inherit, flags, env, cwd, si, pi);
}

/* 単一の SPAWN 要求を処理して外部 Win32 プロセスを起動する */
static void handle_spawn_request(const wzsh_broker_req_hdr_t *hdr,
                                 wchar_t *cmdline, wchar_t *env_block,
                                 wzsh_broker_resp_t *resp,
                                 HANDLE *out_process) {
    HANDLE hReqProc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, hdr->requester_pid);
    if (!hReqProc) {
        resp->win32_err = last_spawn_error();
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

    wchar_t title[WZSH_SESSION_TITLE_CHARS] = L"";
    if (hdr->new_session) {
        HANDLE hOwner = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, hdr->requester_pid);
        if (hOwner) toClose[closeCount++] = hOwner;
        add_unique_handle(hList, &hCount, WZSH_BROKER_MAX_HANDLES + 4, hOwner);
        _snwprintf(title, WZSH_SESSION_TITLE_CHARS - 1, WZSH_SESSION_TITLE L"%llx", (unsigned long long)(uintptr_t)hOwner);
    }

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 2, 0, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList =
        (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    InitializeProcThreadAttributeList(attrList, 2, 0, &attrSize);
    HANDLE hJob = create_job(hdr);
    if (hJob) {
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
    if (title[0]) si.StartupInfo.lpTitle = title;
    si.StartupInfo.hStdInput  = hIn;
    si.StartupInfo.hStdOutput = hOut;
    si.StartupInfo.hStdError  = hErr;
    si.lpAttributeList = attrList;
    BYTE *fd_table = build_crt_fd_table(hdr->extra_fds, extra, extra_n, &si.StartupInfo.cbReserved2);
    si.StartupInfo.lpReserved2 = fd_table;

    /* 要求元が共有メモリへ対応関係を書き終えてから走らせるため、停止状態で起動する (hand_over_process) */
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
    /* バックグラウンドジョブは独立コンソールプロセスグループに分離し、端末の Ctrl-C から保護する */
    if (hdr->new_group) {
        flags |= CREATE_NEW_PROCESS_GROUP;
    }
    flags |= hdr->priority_class;
    /* 端末を失った後は、起動するコマンドごとにウィンドウが開かないようにする */
    if (s_console_lost) flags |= CREATE_NO_WINDOW;
    /* 指定された制限を課せない場合は、制限の無いまま走らせずに失敗させる */
    BOOL unlimited = !hdr->cpu_limit_100ns && !hdr->memory_limit;
    BOOL ok = (hJob || unlimited) && create_process(hdr, cmdline, env_block, hCount > 0, flags, &si.StartupInfo, &pi);

    if (!ok) {
        resp->win32_err = last_spawn_error();
        if (hJob) CloseHandle(hJob);
    } else {
        register_job(hdr->job_key, hJob);
        resp->child_pid = pi.dwProcessId;
        HANDLE hBack = NULL;
        if (!DuplicateHandle(GetCurrentProcess(), pi.hProcess,
                             hReqProc, &hBack, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            /* 要求元が既に消えている: 停止したままの孤児を残さない */
            resp->win32_err = last_spawn_error();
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
        wzsh_read_exact(hPipe, cmdline, hdr->cmdline_len * sizeof(wchar_t)) &&
        wzsh_read_exact(hPipe, env_blk, hdr->env_wchars * sizeof(wchar_t))) {
        handle_spawn_request(hdr, cmdline, env_blk, resp, out_process);
    } else {
        resp->win32_err = ERROR_INVALID_PARAMETER;
    }
    free(cmdline);
    free(env_blk);
}

/* 起動するプログラムが zsh であるか。execve() が引数の変換を決めるときと同じく、ファイル名で判断する */
int wzsh_is_shell_path(const wchar_t *path) {
    const wchar_t *leaf = wcsrchr(path, L'\\');
    return _wcsicmp(leaf ? leaf + 1 : path, L"zsh.exe") == 0;
}

/* 登録済みの Job を要求元へ複製する。Broker が落ちて起動し直されたときに、要求元から取り戻すためである */
static HANDLE share_registered_job(DWORD key, DWORD requester_pid) {
    HANDLE shared = NULL;
    HANDLE hReq = OpenProcess(PROCESS_DUP_HANDLE, FALSE, requester_pid);
    if (!hReq) return NULL;
    EnterCriticalSection(&s_jobs_lock);
    for (int i = 0; i < s_jobs_cap && !shared; i++) {
        if (!s_jobs[i].hJob || s_jobs[i].key != key) continue;
        DuplicateHandle(GetCurrentProcess(), s_jobs[i].hJob, hReq, &shared, 0, FALSE, DUPLICATE_SAME_ACCESS);
    }
    LeaveCriticalSection(&s_jobs_lock);
    CloseHandle(hReq);
    return shared;
}

/* 要求元がプロセスを走らせるのを見届ける。走らせる前に要求元が消えたら 0 を返す */
static BOOL wait_until_resumed(HANDLE hPipe, const wzsh_broker_req_hdr_t *hdr) {
    char go;
    DWORD n = 0;
    if (!wzsh_read_exact(hPipe, &go, sizeof(go))) return FALSE;
    untie_registered_job(hdr->job_key);
    wzsh_broker_ready_t ready = { (uint64_t)(uintptr_t)share_registered_job(hdr->job_key, hdr->requester_pid) };
    return WriteFile(hPipe, &ready, sizeof(ready), &n, NULL) && wzsh_read_exact(hPipe, &go, sizeof(go));
}

/* 停止状態のプロセスを要求元に走らせてもらう。その前に要求元が消えた場合は、起こす者のいないプロセスを残さず終了させる */
static void hand_over_process(HANDLE hPipe, HANDLE hProcess, HANDLE hWrapper, const wzsh_broker_req_hdr_t *hdr) {
    BOOL resumed = hWrapper && wait_until_resumed(hPipe, hdr);
    /* 補助プロセスは、起動した zsh より長く動いてよい。標準入力の EOF で自ら終わる */
    if (resumed && !(hdr->job_key & WZSH_HELPER_JOB_KEY)) {
        wzsh_follow_wrapper(hWrapper, hProcess, hdr->job_key, wzsh_is_shell_path(hdr->app_path));
        return;
    }
    if (!resumed) TerminateProcess(hProcess, 1);
    CloseHandle(hProcess);
    if (hWrapper) CloseHandle(hWrapper);
}

/*
 * 接続 1 本分の要求を処理するスレッド。
 * 要求元が Ctrl-Z で要求の途中に停止しても他の要求を妨げないよう、接続ごとに独立させる。
 */
static DWORD WINAPI serve_client_thread(LPVOID param) {
    HANDLE hPipe = (HANDLE)param;
    wzsh_broker_req_hdr_t hdr;
    BOOL received = wzsh_read_exact(hPipe, &hdr, sizeof(hdr));
    if (received && hdr.op == WZSH_BROKER_REQ_SOCKET) {
        wzsh_socket_broker_serve(hPipe, hdr.requester_pid);
        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
    } else if (received && hdr.op == WZSH_BROKER_REQ_LOGINS) {
        wzsh_logins_broker_serve(hPipe);
        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
    } else if (received) {
        wzsh_broker_resp_t resp;
        ZeroMemory(&resp, sizeof(resp));
        HANDLE hProcess = NULL;
        if (hdr.op == WZSH_BROKER_REQ_SPAWN) {
            if (hdr.console_lost) mark_console_lost();
            receive_spawn_request(hPipe, &hdr, &resp, &hProcess);
        } else {
            resp.win32_err = hdr.op == WZSH_BROKER_REQ_FIFO_HOST    ? wzsh_fifo_host_start(hdr.app_path)
                             : hdr.op == WZSH_BROKER_REQ_FIFO_GUARD ? wzsh_fifo_guard_start(hdr.job_key)
                                                                    : apply_job_operation(hdr.job_key, hdr.op, hdr.sig);
        }
        /* 要求元は応答を待っているため、ここで開けば PID が別のプロセスを指すことはない */
        HANDLE hWrapper = hProcess ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                                 hdr.requester_pid) : NULL;
        DWORD written = 0;
        /* 終了中の失敗には応えない。要求元は、応答の前に接続が切れると、起動し直された Broker へ依頼し直す */
        if (resp.win32_err != ERROR_PROCESS_ABORTED) {
            WriteFile(hPipe, &resp, sizeof(resp), &written, NULL);
            FlushFileBuffers(hPipe);
        }
        if (hProcess) hand_over_process(hPipe, hProcess, hWrapper, &hdr);
        DisconnectNamedPipe(hPipe);
    }
    CloseHandle(hPipe);
    return 0;
}

static HANDLE create_broker_pipe_instance(const wchar_t *pipe_name, DWORD extra_flags) {
    return wzsh_create_named_pipe(pipe_name, PIPE_ACCESS_DUPLEX | extra_flags, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE,
                                  PIPE_UNLIMITED_INSTANCES, 65536, FALSE);
}

/* スロットが指すラッパと中身を開き、先代の Broker が担っていた制御と見張りを引き継ぐ */
static void take_over_program(const wzsh_proc_slot_t *slot) {
    HANDLE hJob = NULL;
    BOOL contained = FALSE;
    HANDLE hWrapper = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE, FALSE,
                                  slot->wrapper_pid);
    HANDLE hChild = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE,
                                slot->win32_exec_pid);
    if (hWrapper) {
        DuplicateHandle(hWrapper, (HANDLE)(uintptr_t)slot->exec_job, GetCurrentProcess(), &hJob, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
    }
    /* どちらの PID も再利用されていないことを、中身がその Job に属することで確かめる */
    if (hChild && hJob && IsProcessInJob(hChild, hJob, &contained) && contained) {
        wchar_t image[MAX_PATH * 2] = L"";
        DWORD len = MAX_PATH * 2;
        QueryFullProcessImageNameW(hChild, 0, image, &len);
        register_job(slot->pid, hJob);
        wzsh_follow_wrapper(hWrapper, hChild, slot->pid, wzsh_is_shell_path(image));
        return;
    }
    if (hJob) CloseHandle(hJob);
    if (hChild) CloseHandle(hChild);
    if (hWrapper) CloseHandle(hWrapper);
}

/* 起動し直された Broker が、動作中の外部プログラムを引き継ぐ。最初の起動では対象が無い */
static void take_over_programs(void) {
    if (!g_shm) return;
    for (LONG i = 0; i < g_shm->procs_used; i++) {
        wzsh_shm_lock();
        wzsh_proc_slot_t slot = i < g_shm->procs_used ? g_shm->procs[i] : (wzsh_proc_slot_t){0};
        wzsh_shm_unlock();
        int running = slot.state == WZSH_PROC_RUNNING || slot.state == WZSH_PROC_STOPPED;
        if (slot.in_use && running && slot.win32_exec_pid && slot.exec_job) take_over_program(&slot);
    }
}

/* Spawn Broker メインループ */
int wzsh_run_broker_main(const wchar_t *pipe_name, uint64_t sentinel_read_val) {
    g_is_broker = 1;
    /*
     * 「Ctrl-C を無視する」設定は起動したコマンドへ継承されるため、親から受け継いでいても解除する。
     * 解除した瞬間の Ctrl-C で終了しないよう、自分のハンドラを先に登録する。
     */
    SetConsoleCtrlHandler(broker_ctrl_handler, TRUE);
    SetConsoleCtrlHandler(NULL, FALSE);
    /* ログオフやシャットダウンの trap から外部プログラムを使えるよう、既定 (0x280) の zsh より後に終わらせる */
    SetProcessShutdownParameters(0x100, 0);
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

    take_over_programs();
    wzsh_fifo_guard_all();
    wzsh_hangup_watch_console();
    wzsh_session_broker_init();

    /* 既に別の Broker が待ち受けていれば、二重に動かないよう失敗させる */
    HANDLE hPipe = create_broker_pipe_instance(pipe_name, FILE_FLAG_FIRST_PIPE_INSTANCE);
    while (hPipe != INVALID_HANDLE_VALUE) {
        BOOL connected = ConnectNamedPipe(hPipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        /* 待ち受けインスタンスが 0 個になる瞬間を作らないよう、次を用意してから現在の要求を渡す */
        HANDLE hNext = create_broker_pipe_instance(pipe_name, 0);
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

/* 続きのやり取りが無い要求を Broker へ送る */
static int call_simple(wzsh_broker_req_hdr_t *hdr) {
    DWORD w = 0, r = 0;
    wzsh_broker_resp_t resp = {0};
    HANDLE hPipe = wzsh_broker_connect();
    if (hPipe == INVALID_HANDLE_VALUE) return -1;
    hdr->requester_pid = g_real_pid;
    BOOL ok = WriteFile(hPipe, hdr, sizeof(*hdr), &w, NULL) &&
              ReadFile(hPipe, &resp, sizeof(resp), &r, NULL) && r == sizeof(resp);
    CloseHandle(hPipe);
    return (ok && resp.win32_err == 0) ? 0 : -1;
}

/* Broker へ Job 単位の制御操作 (KILL/SUSPEND/RESUME/NOTIFY) を要求する */
int wzsh_broker_call_job_op(uint32_t op, DWORD job_key, int sig) {
    wzsh_broker_req_hdr_t hdr;
    ZeroMemory(&hdr, sizeof(hdr));
    hdr.op = op;
    hdr.job_key = job_key;
    hdr.sig = sig;
    return call_simple(&hdr);
}

/* 自分の Broker に、name で待ち受ける FIFO の世話を引き受けさせる */
int wzsh_broker_call_fifo_host(const wchar_t *name) {
    wzsh_broker_req_hdr_t hdr;
    ZeroMemory(&hdr, sizeof(hdr));
    hdr.op = WZSH_BROKER_REQ_FIFO_HOST;
    wcsncpy(hdr.app_path, name, WZSH_PATH_CHARS - 1);
    return call_simple(&hdr);
}

/* 自分の Broker に、fifo_holds の index 番に記した FIFO の、世話役が消えないかを見張らせる */
int wzsh_broker_call_fifo_guard(DWORD index) {
    wzsh_broker_req_hdr_t hdr;
    ZeroMemory(&hdr, sizeof(hdr));
    hdr.op = WZSH_BROKER_REQ_FIFO_GUARD;
    hdr.job_key = index;
    return call_simple(&hdr);
}
