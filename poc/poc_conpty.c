/*
 * poc_conpty.c - ConPTY (\Device\ConDrv) 上での RtlCloneUserProcess ハンドル継承と Console API 検証
 */

#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef LONG NTSTATUS;
#define STATUS_SUCCESS        ((NTSTATUS)0x00000000L)
#define STATUS_PROCESS_CLONED ((NTSTATUS)0x00000129L)
#define RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES 0x00000002

typedef struct _CLIENT_ID { HANDLE UniqueProcess; HANDLE UniqueThread; } CLIENT_ID;
typedef struct _SECTION_IMAGE_INFORMATION {
    PVOID TransferAddress; ULONG ZeroBits; SIZE_T MaximumStackSize; SIZE_T CommittedStackSize;
    ULONG SubSystemType; ULONG SubSystemVersion; ULONG GpValue; USHORT ImageCharacteristics;
    USHORT DllCharacteristics; USHORT Machine; BOOLEAN ImageContainsCode; UCHAR ImageFlags;
    ULONG LoaderFlags; ULONG ImageFileSize; ULONG CheckSum;
} SECTION_IMAGE_INFORMATION;
typedef struct _RTL_USER_PROCESS_INFORMATION {
    ULONG Length; HANDLE ProcessHandle; HANDLE ThreadHandle; CLIENT_ID ClientId;
    SECTION_IMAGE_INFORMATION ImageInformation;
} RTL_USER_PROCESS_INFORMATION, *PRTL_USER_PROCESS_INFORMATION;

typedef NTSTATUS (NTAPI *PFN_RtlCloneUserProcess)(
    ULONG, PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR, HANDLE, PRTL_USER_PROCESS_INFORMATION);
typedef NTSTATUS (NTAPI *PFN_NtTerminateProcess)(HANDLE, NTSTATUS);

/* ConPTY 内部で動くゲストプロセス */
static int run_guest(void) {
    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    PFN_RtlCloneUserProcess pClone = (PFN_RtlCloneUserProcess)(void *)GetProcAddress(hNtdll, "RtlCloneUserProcess");
    PFN_NtTerminateProcess pTerm = (PFN_NtTerminateProcess)(void *)GetProcAddress(hNtdll, "NtTerminateProcess");

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE hIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    HANDLE hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    DWORD modeIn = 0, modeOut = 0;
    BOOL okIn = GetConsoleMode(hIn, &modeIn);
    BOOL okOut = GetConsoleMode(hOut, &modeOut);
    CONSOLE_SCREEN_BUFFER_INFO csbi = {0};
    BOOL okCsbi = GetConsoleScreenBufferInfo(hOut, &csbi);

    /* ConDrv ハンドルに継承フラグを付与できるか確認 */
    BOOL okInhIn = SetHandleInformation(hIn, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    BOOL okInhOut = SetHandleInformation(hOut, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    char msg[256];
    int n = snprintf(msg, sizeof(msg),
        "[Parent in ConPTY] okIn=%d okOut=%d csbi=%d(%dx%d) inh=%d/%d\r\n",
        okIn, okOut, okCsbi,
        csbi.srWindow.Right - csbi.srWindow.Left + 1,
        csbi.srWindow.Bottom - csbi.srWindow.Top + 1,
        okInhIn, okInhOut);
    DWORD w = 0;
    WriteFile(hOut, msg, (DWORD)n, &w, NULL);

    HANDLE relayR = NULL, relayW = NULL;
    CreatePipe(&relayR, &relayW, &sa, 0);
    SetHandleInformation(relayR, HANDLE_FLAG_INHERIT, 0);

    DWORD parent_pid = GetCurrentProcessId();
    RTL_USER_PROCESS_INFORMATION info = { sizeof(info) };
    NTSTATUS st = pClone(RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES, NULL, NULL, NULL, &info);
    if (st == STATUS_PROCESS_CLONED) {
        /* 検証1: AttachConsole が動くか？ (クラッシュ防止のためまず Relay Pipe で通知) */
        const char *m1 = "[Forked Child via Console Relay Pipe] Hello ConPTY 120x40!\r\n";
        DWORD cw = 0;
        BOOL wok = WriteFile(relayW, m1, (DWORD)strlen(m1), &cw, NULL);
        CloseHandle(relayW);

        /* 検証2: FreeConsole + AttachConsole */
        FreeConsole();
        BOOL att = AttachConsole(parent_pid);
        if (att) {
            HANDLE cOut2 = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (cOut2 != INVALID_HANDLE_VALUE) {
                const char *m2 = "[Forked Child Direct CONOUT$ after AttachConsole] IT WORKS DIRECTLY TOO!\r\n";
                WriteFile(cOut2, m2, (DWORD)strlen(m2), &cw, NULL);
                CloseHandle(cOut2);
            }
        }
        pTerm(GetCurrentProcess(), wok ? (att ? 0 : 10) : 88);
        ExitProcess(88);
    }
    CloseHandle(relayW);
    char rbuf[256];
    DWORD rgot = 0;
    while (ReadFile(relayR, rbuf, sizeof(rbuf), &rgot, NULL) && rgot > 0) {
        WriteFile(hOut, rbuf, rgot, &w, NULL);
    }
    CloseHandle(relayR);
    WaitForSingleObject(info.ProcessHandle, 3000);
    DWORD ec = 999;
    GetExitCodeProcess(info.ProcessHandle, &ec);
    CloseHandle(info.ThreadHandle);
    CloseHandle(info.ProcessHandle);

    n = snprintf(msg, sizeof(msg), "[Parent after child] child_exit=%lu\r\n", (unsigned long)ec);
    WriteFile(hOut, msg, (DWORD)n, &w, NULL);
    return 0;
}

int wmain(int argc, wchar_t **argv) {
    if (argc >= 2 && wcscmp(argv[1], L"--guest") == 0) {
        return run_guest();
    }

    HANDLE ptyInR, ptyInW, ptyOutR, ptyOutW;
    CreatePipe(&ptyInR, &ptyInW, NULL, 0);
    CreatePipe(&ptyOutR, &ptyOutW, NULL, 0);

    COORD sz = { 120, 40 };
    HPCON hPC = NULL;
    HRESULT hr = CreatePseudoConsole(sz, ptyInR, ptyOutW, 0, &hPC);
    if (FAILED(hr)) {
        printf("CreatePseudoConsole failed: 0x%08lX\n", (unsigned long)hr);
        return 1;
    }
    CloseHandle(ptyInR);
    CloseHandle(ptyOutW);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attrSize);
    InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
    UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hPC, sizeof(HPCON), NULL, NULL);

    wchar_t self[MAX_PATH], cmd[MAX_PATH + 32];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    _snwprintf(cmd, MAX_PATH + 32, L"\"%ls\" --guest", self);

    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrList;
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi)) {
        printf("CreateProcessW under ConPTY failed: %lu\n", GetLastError());
        return 1;
    }

    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ClosePseudoConsole(hPC);
    CloseHandle(ptyInW);

    char out[2048] = {0};
    DWORD got = 0, total = 0;
    while (ReadFile(ptyOutR, out + total, sizeof(out) - 1 - total, &got, NULL) && got > 0) {
        total += got;
    }
    CloseHandle(ptyOutR);
    printf("=== ConPTY Captured Output ===\n%s\n==============================\n", out);
    return 0;
}
