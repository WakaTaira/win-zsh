/*
 * poc_fork2.c - Forked 子プロセス内での Win32 API 網羅検証 + Out-of-Process Spawn Broker 実証
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef LONG NTSTATUS;
#define STATUS_SUCCESS        ((NTSTATUS)0x00000000L)
#define STATUS_PROCESS_CLONED ((NTSTATUS)0x00000129L)
#define RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES 0x00000002

typedef struct _CLIENT_ID {
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
} CLIENT_ID;

typedef struct _SECTION_IMAGE_INFORMATION {
    PVOID TransferAddress;
    ULONG ZeroBits;
    SIZE_T MaximumStackSize;
    SIZE_T CommittedStackSize;
    ULONG SubSystemType;
    ULONG SubSystemVersion;
    ULONG GpValue;
    USHORT ImageCharacteristics;
    USHORT DllCharacteristics;
    USHORT Machine;
    BOOLEAN ImageContainsCode;
    UCHAR ImageFlags;
    ULONG LoaderFlags;
    ULONG ImageFileSize;
    ULONG CheckSum;
} SECTION_IMAGE_INFORMATION;

typedef struct _RTL_USER_PROCESS_INFORMATION {
    ULONG Length;
    HANDLE ProcessHandle;
    HANDLE ThreadHandle;
    CLIENT_ID ClientId;
    SECTION_IMAGE_INFORMATION ImageInformation;
} RTL_USER_PROCESS_INFORMATION, *PRTL_USER_PROCESS_INFORMATION;

typedef NTSTATUS (NTAPI *PFN_RtlCloneUserProcess)(
    ULONG, PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR, HANDLE, PRTL_USER_PROCESS_INFORMATION);
typedef NTSTATUS (NTAPI *PFN_NtTerminateProcess)(HANDLE, NTSTATUS);

static PFN_RtlCloneUserProcess pRtlCloneUserProcess;
static PFN_NtTerminateProcess pNtTerminateProcess;

typedef struct BrokerReq {
    DWORD requester_pid;
    uint64_t h_stdin;
    uint64_t h_stdout;
    uint64_t h_stderr;
    wchar_t cwd[MAX_PATH];
    wchar_t cmdline[1024];
} BrokerReq;

typedef struct BrokerResp {
    DWORD err;
    DWORD child_pid;
    uint64_t h_process_in_requester;
} BrokerResp;

/* Spawn Broker モード: 正規の Win32 プロセスとして CreateProcessW を代行する */
static int run_broker(const wchar_t *pipe_name) {
    for (;;) {
        HANDLE hPipe = CreateNamedPipeW(
            pipe_name,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            sizeof(BrokerResp), sizeof(BrokerReq), 0, NULL
        );
        if (hPipe == INVALID_HANDLE_VALUE) return 1;

        BOOL connected = ConnectNamedPipe(hPipe, NULL) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (!connected) {
            CloseHandle(hPipe);
            continue;
        }

        BrokerReq req;
        DWORD got = 0;
        if (!ReadFile(hPipe, &req, sizeof(req), &got, NULL) || got != sizeof(req)) {
            CloseHandle(hPipe);
            continue;
        }
        /* 終了要求 */
        if (req.requester_pid == 0) {
            CloseHandle(hPipe);
            break;
        }

        BrokerResp resp = {0};
        HANDLE hReqProc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, req.requester_pid);
        if (!hReqProc) {
            resp.err = GetLastError();
        } else {
            HANDLE hIn = NULL, hOut = NULL, hErr = NULL;
            HANDLE hList[3];
            DWORD hCount = 0;

            if (req.h_stdin && DuplicateHandle(hReqProc, (HANDLE)(uintptr_t)req.h_stdin,
                    GetCurrentProcess(), &hIn, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
                hList[hCount++] = hIn;
            }
            if (req.h_stdout && DuplicateHandle(hReqProc, (HANDLE)(uintptr_t)req.h_stdout,
                    GetCurrentProcess(), &hOut, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
                /* 重複ハンドル登録を避ける */
                BOOL dup = FALSE;
                for (DWORD i = 0; i < hCount; i++) if (hList[i] == hOut) dup = TRUE;
                if (!dup) hList[hCount++] = hOut;
            }
            if (req.h_stderr && DuplicateHandle(hReqProc, (HANDLE)(uintptr_t)req.h_stderr,
                    GetCurrentProcess(), &hErr, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
                BOOL dup = FALSE;
                for (DWORD i = 0; i < hCount; i++) if (hList[i] == hErr) dup = TRUE;
                if (!dup) hList[hCount++] = hErr;
            }

            SIZE_T attrSize = 0;
            InitializeProcThreadAttributeList(NULL, 1, 0, &attrSize);
            LPPROC_THREAD_ATTRIBUTE_LIST attrList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
            InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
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
            si.StartupInfo.hStdInput = hIn;
            si.StartupInfo.hStdOutput = hOut;
            si.StartupInfo.hStdError = hErr;
            si.lpAttributeList = attrList;

            BOOL ok = CreateProcessW(
                NULL, req.cmdline, NULL, NULL,
                hCount > 0 ? TRUE : FALSE,
                EXTENDED_STARTUPINFO_PRESENT,
                NULL,
                req.cwd[0] ? req.cwd : NULL,
                &si.StartupInfo, &pi
            );
            if (!ok) {
                resp.err = GetLastError();
            } else {
                resp.child_pid = pi.dwProcessId;
                HANDLE hDupBack = NULL;
                DuplicateHandle(GetCurrentProcess(), pi.hProcess,
                                hReqProc, &hDupBack, 0, FALSE, DUPLICATE_SAME_ACCESS);
                resp.h_process_in_requester = (uint64_t)(uintptr_t)hDupBack;
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }

            DeleteProcThreadAttributeList(attrList);
            HeapFree(GetProcessHeap(), 0, attrList);
            if (hIn) CloseHandle(hIn);
            if (hOut) CloseHandle(hOut);
            if (hErr) CloseHandle(hErr);
            CloseHandle(hReqProc);
        }

        DWORD written = 0;
        WriteFile(hPipe, &resp, sizeof(resp), &written, NULL);
        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }
    return 0;
}

static int broker_spawn(const wchar_t *pipe_name, const wchar_t *cmdline,
                        HANDLE hIn, HANDLE hOut, HANDLE hErr,
                        DWORD *out_pid, HANDLE *out_hproc) {
    BrokerReq req;
    ZeroMemory(&req, sizeof(req));
    req.requester_pid = GetCurrentProcessId();
    req.h_stdin = (uint64_t)(uintptr_t)hIn;
    req.h_stdout = (uint64_t)(uintptr_t)hOut;
    req.h_stderr = (uint64_t)(uintptr_t)hErr;
    GetCurrentDirectoryW(MAX_PATH, req.cwd);
    wcsncpy(req.cmdline, cmdline, 1023);

    BrokerResp resp;
    ZeroMemory(&resp, sizeof(resp));
    DWORD got = 0;
    if (!CallNamedPipeW(pipe_name, &req, sizeof(req), &resp, sizeof(resp), &got, 5000)) {
        return -(int)GetLastError();
    }
    if (resp.err != 0) return -(int)resp.err;
    if (out_pid) *out_pid = resp.child_pid;
    if (out_hproc) *out_hproc = (HANDLE)(uintptr_t)resp.h_process_in_requester;
    return 0;
}

static int nt_fork(HANDLE *out_h) {
    RTL_USER_PROCESS_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    info.Length = sizeof(info);
    fflush(NULL);
    NTSTATUS st = pRtlCloneUserProcess(RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES, NULL, NULL, NULL, &info);
    if (st == STATUS_PROCESS_CLONED) {
        if (out_h) *out_h = NULL;
        return 0;
    }
    if (st == STATUS_SUCCESS) {
        CloseHandle(info.ThreadHandle);
        if (out_h) *out_h = info.ProcessHandle;
        else CloseHandle(info.ProcessHandle);
        return (int)(uintptr_t)info.ClientId.UniqueProcess;
    }
    return -1;
}

static void child_exit(int code) {
    fflush(NULL);
    pNtTerminateProcess(GetCurrentProcess(), (NTSTATUS)code);
    ExitProcess((UINT)code);
}

int wmain(int argc, wchar_t **argv) {
    if (argc >= 3 && wcscmp(argv[1], L"--broker") == 0) {
        return run_broker(argv[2]);
    }

    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    pRtlCloneUserProcess = (PFN_RtlCloneUserProcess)(void *)GetProcAddress(hNtdll, "RtlCloneUserProcess");
    pNtTerminateProcess = (PFN_NtTerminateProcess)(void *)GetProcAddress(hNtdll, "NtTerminateProcess");

    wchar_t broker_pipe[128];
    _snwprintf(broker_pipe, 128, L"\\\\.\\pipe\\winzsh-broker-poc-%lu", GetCurrentProcessId());

    /* Broker プロセスを起動 */
    wchar_t self_exe[MAX_PATH];
    GetModuleFileNameW(NULL, self_exe, MAX_PATH);
    wchar_t broker_cmd[1024];
    _snwprintf(broker_cmd, 1024, L"\"%ls\" --broker \"%ls\"", self_exe, broker_pipe);

    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION broker_pi = {0};
    if (!CreateProcessW(NULL, broker_cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &broker_pi)) {
        fprintf(stderr, "Failed to start broker: %lu\n", GetLastError());
        return 1;
    }
    WaitNamedPipeW(broker_pipe, 3000);

    DWORD root_pid = GetCurrentProcessId();
    printf("[PoC2] Root PID = %lu\n", (unsigned long)root_pid);

    /* Test A: Forked 子から直接 stdout (Console/StdOut) への WriteFile & ファイル操作 & GetCurrentProcessId */
    HANDLE hChildA = NULL;
    int pidA = nt_fork(&hChildA);
    if (pidA == 0) {
        DWORD my_pid = GetCurrentProcessId();
        /* ディレクトリ列挙テスト */
        WIN32_FIND_DATAW fd;
        HANDLE hFind = FindFirstFileW(L"*", &fd);
        int file_cnt = 0;
        if (hFind != INVALID_HANDLE_VALUE) {
            do { file_cnt++; } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        char msg[256];
        int len = snprintf(msg, sizeof(msg),
            "[Test A: inside forked child] GetCurrentProcessId=%lu (diff_from_root=%d) dir_entries=%d\n",
            (unsigned long)my_pid, (my_pid != root_pid), file_cnt);
        DWORD w = 0;
        BOOL ok = WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), msg, (DWORD)len, &w, NULL);
        child_exit(ok ? 0 : 99);
    }
    WaitForSingleObject(hChildA, 5000);
    DWORD codeA = 0;
    GetExitCodeProcess(hChildA, &codeA);
    CloseHandle(hChildA);
    printf("[Test A result] expected child_pid=%d exit=%lu\n", pidA, (unsigned long)codeA);

    /* Test B: 3段パイプライン (forked builtin -> forked external python -> forked external findstr) */
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE p1_r, p1_w, p2_r, p2_w, out_r, out_w;
    CreatePipe(&p1_r, &p1_w, &sa, 0);
    CreatePipe(&p2_r, &p2_w, &sa, 0);
    CreatePipe(&out_r, &out_w, &sa, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);

    /* Stage 1: シェル関数/builtin (fork のみ、外部プロセスなし) */
    HANDLE hStg1 = NULL;
    if (nt_fork(&hStg1) == 0) {
        CloseHandle(p1_r); CloseHandle(p2_r); CloseHandle(p2_w); CloseHandle(out_w);
        const char *lines = "apple\nwinzsh_magic_line\nbanana\n";
        DWORD w = 0;
        WriteFile(p1_w, lines, (DWORD)strlen(lines), &w, NULL);
        CloseHandle(p1_w);
        child_exit(0);
    }
    CloseHandle(p1_w);

    /* Stage 2: forked 子プロセスから Broker 経由で python.exe を exec (大文字変換) */
    HANDLE hStg2 = NULL;
    if (nt_fork(&hStg2) == 0) {
        CloseHandle(p2_r); CloseHandle(out_w);
        DWORD ext_pid = 0;
        HANDLE hExt = NULL;
        int rc = broker_spawn(broker_pipe,
            L"python.exe -c \"import sys; sys.stdout.write(sys.stdin.read().upper())\"",
            p1_r, p2_w, GetStdHandle(STD_ERROR_HANDLE), &ext_pid, &hExt);
        CloseHandle(p1_r);
        CloseHandle(p2_w);
        if (rc != 0) child_exit(127);
        WaitForSingleObject(hExt, 5000);
        DWORD ec = 0;
        GetExitCodeProcess(hExt, &ec);
        CloseHandle(hExt);
        child_exit((int)ec);
    }
    CloseHandle(p1_r);
    CloseHandle(p2_w);

    /* Stage 3: さらに孫 fork した中から Broker 経由で findstr.exe を exec */
    HANDLE hStg3 = NULL;
    if (nt_fork(&hStg3) == 0) {
        HANDLE hGrand = NULL;
        int gpid = nt_fork(&hGrand);
        if (gpid == 0) {
            DWORD ext_pid = 0;
            HANDLE hExt = NULL;
            int rc = broker_spawn(broker_pipe,
                L"findstr.exe MAGIC",
                p2_r, out_w, GetStdHandle(STD_ERROR_HANDLE), &ext_pid, &hExt);
            CloseHandle(p2_r);
            CloseHandle(out_w);
            if (rc != 0) child_exit(126);
            WaitForSingleObject(hExt, 5000);
            DWORD ec = 0;
            GetExitCodeProcess(hExt, &ec);
            CloseHandle(hExt);
            child_exit((int)ec);
        }
        CloseHandle(p2_r);
        CloseHandle(out_w);
        WaitForSingleObject(hGrand, 5000);
        DWORD gec = 0;
        GetExitCodeProcess(hGrand, &gec);
        CloseHandle(hGrand);
        child_exit((int)gec);
    }
    CloseHandle(p2_r);
    CloseHandle(out_w);

    char final_buf[256] = {0};
    DWORD got = 0, total = 0;
    while (ReadFile(out_r, final_buf + total, sizeof(final_buf) - 1 - total, &got, NULL) && got > 0) {
        total += got;
    }
    CloseHandle(out_r);

    WaitForSingleObject(hStg1, 5000); CloseHandle(hStg1);
    WaitForSingleObject(hStg2, 5000); CloseHandle(hStg2);
    DWORD ec3 = 0;
    WaitForSingleObject(hStg3, 5000); GetExitCodeProcess(hStg3, &ec3); CloseHandle(hStg3);

    for (int i = (int)strlen(final_buf) - 1; i >= 0 && (final_buf[i] == '\r' || final_buf[i] == '\n'); i--) final_buf[i] = 0;
    printf("[Test B: 3-stage mixed builtin+python+grandchild-findstr pipeline] exit=%lu output='%s'\n",
           (unsigned long)ec3, final_buf);

    /* Test C: スラッシュ区切りの Named Pipe パス //./pipe/... を python.exe が開けるか */
    char slash_pipe[128];
    snprintf(slash_pipe, sizeof(slash_pipe), "//./pipe/winzsh-slash-%lu", (unsigned long)root_pid);
    char bslash_pipe[128];
    snprintf(bslash_pipe, sizeof(bslash_pipe), "\\\\.\\pipe\\winzsh-slash-%lu", (unsigned long)root_pid);
    HANDLE hNP = CreateNamedPipeA(bslash_pipe, PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, &sa);
    HANDLE hNPChild = NULL;
    if (nt_fork(&hNPChild) == 0) {
        ConnectNamedPipe(hNP, NULL);
        const char *s = "forward-slash-fifo-works-in-python!\n";
        DWORD w = 0;
        WriteFile(hNP, s, (DWORD)strlen(s), &w, NULL);
        FlushFileBuffers(hNP);
        CloseHandle(hNP);
        child_exit(0);
    }
    CloseHandle(hNP);

    HANDLE py_r, py_w;
    CreatePipe(&py_r, &py_w, &sa, 0);
    SetHandleInformation(py_r, HANDLE_FLAG_INHERIT, 0);
    wchar_t py_cmd[512];
    _snwprintf(py_cmd, 512, L"python.exe -c \"import sys; print(open('%hs').read().strip())\"", slash_pipe);
    DWORD py_pid = 0;
    HANDLE hPy = NULL;
    broker_spawn(broker_pipe, py_cmd, GetStdHandle(STD_INPUT_HANDLE), py_w, GetStdHandle(STD_ERROR_HANDLE), &py_pid, &hPy);
    CloseHandle(py_w);
    char py_out[256] = {0};
    total = 0;
    while (ReadFile(py_r, py_out + total, sizeof(py_out) - 1 - total, &got, NULL) && got > 0) total += got;
    CloseHandle(py_r);
    WaitForSingleObject(hPy, 5000); CloseHandle(hPy);
    WaitForSingleObject(hNPChild, 5000); CloseHandle(hNPChild);
    for (int i = (int)strlen(py_out) - 1; i >= 0 && (py_out[i] == '\r' || py_out[i] == '\n'); i--) py_out[i] = 0;
    printf("[Test C: Python reading //./pipe/... process substitution] output='%s'\n", py_out);

    /* Broker を停止 */
    BrokerReq quit = {0};
    BrokerResp qresp = {0};
    CallNamedPipeW(broker_pipe, &quit, sizeof(quit), &qresp, sizeof(qresp), &got, 1000);
    WaitForSingleObject(broker_pi.hProcess, 2000);
    CloseHandle(broker_pi.hThread);
    CloseHandle(broker_pi.hProcess);
    return 0;
}
