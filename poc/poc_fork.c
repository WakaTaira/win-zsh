/*
 * poc_fork.c - Windows NT RtlCloneUserProcess およびプロセス制御の実証コード
 *
 * 検証項目:
 * 1. RtlCloneUserProcess による Copy-on-Write fork (スタック・ヒープ・グローバル変数)
 * 2. パイプ越しの親子通信 ($(...) コマンド置換相当)
 * 3. 多段 fork (子プロセスから孫プロセスへの fork)
 * 4. fork した子プロセス内での CreateProcessW 直接呼び出しの可否検証
 * 5. NtSuspendProcess / NtResumeProcess による SIGTSTP / SIGCONT 相当の検証
 * 6. Windows Named Pipe (\\.\pipe\...) によるプロセス置換 <(...) 相当の検証
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef LONG NTSTATUS;

#define STATUS_SUCCESS              ((NTSTATUS)0x00000000L)
#define STATUS_PROCESS_CLONED       ((NTSTATUS)0x00000129L)

#define RTL_CLONE_PROCESS_FLAGS_CREATE_SUSPENDED 0x00000001
#define RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES  0x00000002
#define RTL_CLONE_PROCESS_FLAGS_NO_SYNCHRONIZE   0x00000004

typedef struct _CLIENT_ID {
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
} CLIENT_ID, *PCLIENT_ID;

typedef struct _SECTION_IMAGE_INFORMATION {
    PVOID TransferAddress;
    ULONG ZeroBits;
    SIZE_T MaximumStackSize;
    SIZE_T CommittedStackSize;
    ULONG SubSystemType;
    union {
        struct {
            USHORT SubSystemMinorVersion;
            USHORT SubSystemMajorVersion;
        };
        ULONG SubSystemVersion;
    };
    ULONG GpValue;
    USHORT ImageCharacteristics;
    USHORT DllCharacteristics;
    USHORT Machine;
    BOOLEAN ImageContainsCode;
    UCHAR ImageFlags;
    ULONG LoaderFlags;
    ULONG ImageFileSize;
    ULONG CheckSum;
} SECTION_IMAGE_INFORMATION, *PSECTION_IMAGE_INFORMATION;

typedef struct _RTL_USER_PROCESS_INFORMATION {
    ULONG Length;
    HANDLE ProcessHandle;
    HANDLE ThreadHandle;
    CLIENT_ID ClientId;
    SECTION_IMAGE_INFORMATION ImageInformation;
} RTL_USER_PROCESS_INFORMATION, *PRTL_USER_PROCESS_INFORMATION;

typedef NTSTATUS (NTAPI *PFN_RtlCloneUserProcess)(
    ULONG ProcessFlags,
    PSECURITY_DESCRIPTOR ProcessSecurityDescriptor,
    PSECURITY_DESCRIPTOR ThreadSecurityDescriptor,
    HANDLE DebugPort,
    PRTL_USER_PROCESS_INFORMATION ProcessInformation
);

typedef NTSTATUS (NTAPI *PFN_NtTerminateProcess)(
    HANDLE ProcessHandle,
    NTSTATUS ExitStatus
);

typedef NTSTATUS (NTAPI *PFN_NtSuspendProcess)(HANDLE ProcessHandle);
typedef NTSTATUS (NTAPI *PFN_NtResumeProcess)(HANDLE ProcessHandle);

static PFN_RtlCloneUserProcess pRtlCloneUserProcess;
static PFN_NtTerminateProcess pNtTerminateProcess;
static PFN_NtSuspendProcess pNtSuspendProcess;
static PFN_NtResumeProcess pNtResumeProcess;

static int g_counter = 42;

static int load_ntdll_apis(void) {
    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    if (!hNtdll) return -1;
    pRtlCloneUserProcess = (PFN_RtlCloneUserProcess)(void *)GetProcAddress(hNtdll, "RtlCloneUserProcess");
    pNtTerminateProcess = (PFN_NtTerminateProcess)(void *)GetProcAddress(hNtdll, "NtTerminateProcess");
    pNtSuspendProcess = (PFN_NtSuspendProcess)(void *)GetProcAddress(hNtdll, "NtSuspendProcess");
    pNtResumeProcess = (PFN_NtResumeProcess)(void *)GetProcAddress(hNtdll, "NtResumeProcess");
    if (!pRtlCloneUserProcess || !pNtTerminateProcess || !pNtSuspendProcess || !pNtResumeProcess) {
        return -1;
    }
    return 0;
}

/* fork エミュレーション: 親には子 PID と HANDLE を返し、子には 0 を返す */
static int nt_fork(HANDLE *out_proc_handle) {
    RTL_USER_PROCESS_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    info.Length = sizeof(info);

    fflush(NULL);
    NTSTATUS st = pRtlCloneUserProcess(
        RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES,
        NULL, NULL, NULL, &info
    );

    if (st == STATUS_PROCESS_CLONED) {
        /* 子プロセス側 */
        if (out_proc_handle) *out_proc_handle = NULL;
        return 0;
    } else if (st == STATUS_SUCCESS) {
        /* 親プロセス側 */
        DWORD child_pid = (DWORD)(uintptr_t)info.ClientId.UniqueProcess;
        CloseHandle(info.ThreadHandle);
        if (out_proc_handle) {
            *out_proc_handle = info.ProcessHandle;
        } else {
            CloseHandle(info.ProcessHandle);
        }
        return (int)child_pid;
    } else {
        fprintf(stderr, "RtlCloneUserProcess failed: 0x%08lX\n", (unsigned long)st);
        return -1;
    }
}

static void child_exit(int code) {
    fflush(NULL);
    pNtTerminateProcess(GetCurrentProcess(), (NTSTATUS)code);
    ExitProcess((UINT)code);
}

int main(void) {
    if (load_ntdll_apis() != 0) {
        fprintf(stderr, "Failed to load ntdll APIs\n");
        return 1;
    }

    printf("[PoC] Root PID = %lu\n", GetCurrentProcessId());

    /* --- Test 1 & 2: CoW メモリ分離 + パイプ通信 + 多段 fork --- */
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE hRead = NULL, hWrite = NULL;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        fprintf(stderr, "CreatePipe failed\n");
        return 1;
    }
    /* 親の読み取りハンドルは子に継承させない */
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    char *heap_str = strdup("initial-heap-value");
    HANDLE hChild1 = NULL;
    int pid1 = nt_fork(&hChild1);
    if (pid1 < 0) return 1;

    if (pid1 == 0) {
        /* 子プロセス: CoW 変数を書き換え、さらに孫プロセスを fork する */
        g_counter = 999;
        strcpy(heap_str, "mutated-in-child");

        HANDLE hGrandChild = NULL;
        int pid2 = nt_fork(&hGrandChild);
        if (pid2 == 0) {
            const char *msg2 = "[grandchild ok]";
            DWORD written = 0;
            WriteFile(hWrite, msg2, (DWORD)strlen(msg2), &written, NULL);
            CloseHandle(hWrite);
            child_exit(7);
        }
        WaitForSingleObject(hGrandChild, 5000);
        DWORD gc_code = 0;
        GetExitCodeProcess(hGrandChild, &gc_code);
        CloseHandle(hGrandChild);

        char buf[128];
        int n = snprintf(buf, sizeof(buf), "[child g=%d heap=%s gc_exit=%lu]",
                         g_counter, heap_str, (unsigned long)gc_code);
        DWORD written = 0;
        WriteFile(hWrite, buf, (DWORD)n, &written, NULL);
        CloseHandle(hWrite);
        child_exit(42);
    }

    /* 親プロセス */
    CloseHandle(hWrite);
    char pipe_out[256] = {0};
    DWORD total = 0, got = 0;
    while (ReadFile(hRead, pipe_out + total, sizeof(pipe_out) - 1 - total, &got, NULL) && got > 0) {
        total += got;
    }
    CloseHandle(hRead);
    WaitForSingleObject(hChild1, 5000);
    DWORD exit1 = 0;
    GetExitCodeProcess(hChild1, &exit1);
    CloseHandle(hChild1);

    printf("[Test 1/2/3] child_pid=%d exit=%lu parent_g=%d parent_heap=%s pipe='%s'\n",
           pid1, (unsigned long)exit1, g_counter, heap_str, pipe_out);

    /* --- Test 4: fork した子プロセス内からの CreateProcessW 呼び出し --- */
    HANDLE hRead2 = NULL, hWrite2 = NULL;
    CreatePipe(&hRead2, &hWrite2, &sa, 0);
    SetHandleInformation(hRead2, HANDLE_FLAG_INHERIT, 0);

    HANDLE hChild2 = NULL;
    int pid_cp = nt_fork(&hChild2);
    if (pid_cp == 0) {
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si));
        ZeroMemory(&pi, sizeof(pi));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = hWrite2;
        si.hStdError = hWrite2;

        wchar_t cmdline[] = L"cmd.exe /c echo external-from-forked-child";
        BOOL ok = CreateProcessW(
            NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi
        );
        if (!ok) {
            DWORD err = GetLastError();
            char ebuf[128];
            int en = snprintf(ebuf, sizeof(ebuf), "CreateProcessW FAILED err=%lu", (unsigned long)err);
            DWORD w = 0;
            WriteFile(hWrite2, ebuf, (DWORD)en, &w, NULL);
            CloseHandle(hWrite2);
            child_exit(111);
        }
        CloseHandle(hWrite2);
        WaitForSingleObject(pi.hProcess, 5000);
        DWORD ext_code = 0;
        GetExitCodeProcess(pi.hProcess, &ext_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        child_exit((int)ext_code);
    }

    CloseHandle(hWrite2);
    char cp_out[256] = {0};
    total = 0;
    while (ReadFile(hRead2, cp_out + total, sizeof(cp_out) - 1 - total, &got, NULL) && got > 0) {
        total += got;
    }
    CloseHandle(hRead2);
    WaitForSingleObject(hChild2, 5000);
    DWORD exit2 = 0;
    GetExitCodeProcess(hChild2, &exit2);
    CloseHandle(hChild2);
    /* 改行除去 */
    for (int i = (int)strlen(cp_out) - 1; i >= 0 && (cp_out[i] == '\r' || cp_out[i] == '\n'); i--) cp_out[i] = 0;
    printf("[Test 4] CreateProcessW inside forked child: exit=%lu output='%s'\n",
           (unsigned long)exit2, cp_out);

    /* --- Test 5: NtSuspendProcess / NtResumeProcess --- */
    HANDLE hChild3 = NULL;
    int pid_susp = nt_fork(&hChild3);
    if (pid_susp == 0) {
        Sleep(300);
        child_exit(55);
    }
    Sleep(50);
    NTSTATUS st_susp = pNtSuspendProcess(hChild3);
    DWORD wait_while_suspended = WaitForSingleObject(hChild3, 400);
    NTSTATUS st_res = pNtResumeProcess(hChild3);
    DWORD wait_after_resume = WaitForSingleObject(hChild3, 2000);
    DWORD exit3 = 0;
    GetExitCodeProcess(hChild3, &exit3);
    CloseHandle(hChild3);
    printf("[Test 5] Suspend/Resume: susp=0x%lX wait_suspended=%lu(expect %lu=TIMEOUT) res=0x%lX wait_resumed=%lu exit=%lu\n",
           (unsigned long)st_susp, (unsigned long)wait_while_suspended, (unsigned long)WAIT_TIMEOUT,
           (unsigned long)st_res, (unsigned long)wait_after_resume, (unsigned long)exit3);

    /* --- Test 6: Named Pipe (\\.\pipe\...) プロセス置換 <(...) 検証 --- */
    char pipe_name[128];
    snprintf(pipe_name, sizeof(pipe_name), "\\\\.\\pipe\\winzsh-poc-%lu", GetCurrentProcessId());
    HANDLE hNamed = CreateNamedPipeA(
        pipe_name,
        PIPE_ACCESS_OUTBOUND,
        PIPE_TYPE_BYTE | PIPE_WAIT,
        1, 65536, 65536, 0, &sa
    );
    if (hNamed == INVALID_HANDLE_VALUE) {
        printf("[Test 6] CreateNamedPipeA failed: %lu\n", GetLastError());
    } else {
        HANDLE hChild4 = NULL;
        int pid_np = nt_fork(&hChild4);
        if (pid_np == 0) {
            ConnectNamedPipe(hNamed, NULL);
            const char *payload = "named-pipe-process-subst-ok\n";
            DWORD w = 0;
            WriteFile(hNamed, payload, (DWORD)strlen(payload), &w, NULL);
            FlushFileBuffers(hNamed);
            CloseHandle(hNamed);
            child_exit(0);
        }
        /* 親は自分の hNamed を閉じる（子の継承ハンドルだけがパイプサーバを維持する！） */
        CloseHandle(hNamed);

        /* 外部コマンド (python) にパスとして \\.\pipe\... を渡して読めるか検証 */
        FILE *fp = fopen(pipe_name, "rb");
        char np_buf[128] = {0};
        if (fp) {
            fgets(np_buf, sizeof(np_buf), fp);
            fclose(fp);
        }
        WaitForSingleObject(hChild4, 5000);
        CloseHandle(hChild4);
        for (int i = (int)strlen(np_buf) - 1; i >= 0 && (np_buf[i] == '\r' || np_buf[i] == '\n'); i--) np_buf[i] = 0;
        printf("[Test 6] Named pipe '%s' read via C fopen: '%s'\n", pipe_name, np_buf);
    }

    return 0;
}
