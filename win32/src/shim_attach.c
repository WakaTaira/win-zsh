/*
 * shim_attach.c - fork した子を、親と同じコンソールへ接続し直す
 *
 * コンソールへの Ctrl-C やクローズの通知は、conhost が接続中のプロセスへ新しい順に送る。Windows 11 24H2 より前の
 * conhost は、1 つでも送れないと残りへの通知をやめる。fork した子は Win32 サブシステムに登録されておらず、必ず
 * 送れないため、子が 1 つでも居ると、親である zsh に通知が届かない。
 * ただし conhost は、接続の時点でプロセスを開けなかった相手については、送れなくても先へ進む。
 * そこで、接続する間だけ、自分を誰からも開けないようにする。
 */
#include "winzsh_internal.h"
#include <sddl.h>

#ifndef FIRST_BUILD_NOTIFYING_ALL             /* 新しい Windows で古い版向けの経路を検査するときだけ、外から指定する */
#define FIRST_BUILD_NOTIFYING_ALL 26100     /* Windows 11 24H2 */
#endif
#define ATTACH_LIMIT_MS 50                  /* 接続に掛かる時間の上限の目安 */
#define SECURITY_BYTES 1024
#define MAX_PEERS 256

__declspec(dllimport) LONG NTAPI RtlGetVersion(OSVERSIONINFOW *info);

/* 誰からも開けない設定。conhost が、通知を送れない相手の所でやめてしまう版でだけ用意する */
static PSECURITY_DESCRIPTOR g_closed;

/*
 * 起動時に、fork より前に呼ぶ。RtlGetVersion() は fork した子に写されない共有領域を読むため、
 * 子の中で呼ぶとアクセス違反で落ちる。
 * 設定には、所有者にも暗黙の権利を与えない DACL を使う。
 */
void wzsh_attach_init(void) {
    OSVERSIONINFOW info = { .dwOSVersionInfoSize = sizeof(info) };
    if (RtlGetVersion(&info) != 0 || info.dwBuildNumber >= FIRST_BUILD_NOTIFYING_ALL) return;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(D;;GA;;;OW)(D;;GA;;;WD)", SDDL_REVISION_1, &g_closed, NULL);
}

static BOOL deny_everyone(void) {
    return SetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION, g_closed);
}

/* 候補のうち、最初につながったプロセスのコンソールへ接続する */
static BOOL attach_to_first(const DWORD *candidates, DWORD count) {
    for (DWORD i = 0; i < count; i++) {
        if (candidates[i] != GetCurrentProcessId() && AttachConsole(candidates[i])) return TRUE;
    }
    return FALSE;
}

static void attach_hidden(const DWORD *candidates, DWORD count) {
    BYTE original[SECURITY_BYTES];
    DWORD need;
    int hidden = g_closed &&
        GetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION, original, sizeof(original), &need) &&
        deny_everyone();
    attach_to_first(candidates, count);
    if (hidden) SetKernelObjectSecurity(GetCurrentProcess(), DACL_SECURITY_INFORMATION, original);
}

/*
 * つなぎ直す間はハンドラが呼ばれず、Ctrl-C が届くと既定の動作で終了させられる。その間だけ無視する。
 * シグナルは代表のシェルが共有メモリを通じて配るため、失われない。
 */
static void leave_console(void) {
    wzsh_fd_release_console();
    SetConsoleCtrlHandler(NULL, TRUE);
    FreeConsole();
}

static void enter_console(const DWORD *candidates, DWORD count) {
    attach_hidden(candidates, count);
    wzsh_fd_rebind_console_after_fork();
    SetConsoleCtrlHandler(NULL, FALSE);
}

/*
 * fork した子を、親と同じコンソールへ接続し直す。写し取られたコンソールの接続は親のものであり、使えないためである。
 */
void wzsh_attach_console_of(DWORD parent_real_pid) {
    DWORD candidates[] = { parent_real_pid, g_shm->console_owner_pid };
    leave_console();
    enter_console(candidates, 2);
}

typedef BOOL (WINAPI *write_input_t)(HANDLE, const INPUT_RECORD *, DWORD, DWORD *);

/*
 * まだ読まれていない入力より前へ書き込む。WriteConsoleInputVDMW は、conhost の中で 1 度に先頭へ差し込む。
 * 読み取ってから並べ直して書く方法では、その間に届いたキーが前に残り、順序が入れ替わる。
 */
static BOOL prepend_to_current_console(const INPUT_RECORD *records, DWORD count) {
    DWORD written = 0;
    write_input_t prepend = (write_input_t)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "WriteConsoleInputVDMW");
    if (!prepend) prepend = WriteConsoleInputW;
    HANDLE input = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
    if (input == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = prepend(input, records, count, &written);
    DWORD error = GetLastError();
    CloseHandle(input);
    SetLastError(error);
    return ok;
}

/*
 * 入力をコンソールの先頭へ書き戻す。conhost は、接続の時点で開けなかったプロセスには入力の書き込みを許さない。
 * 断られた場合は、書く間だけ、開ける状態で接続し直す。
 */
void wzsh_prepend_console_input(const INPUT_RECORD *records, DWORD count) {
    DWORD peers[MAX_PEERS];
    if (prepend_to_current_console(records, count) || GetLastError() != ERROR_ACCESS_DENIED) return;
    if (!g_closed || !g_is_forked_child) return;
    DWORD found = GetConsoleProcessList(peers, MAX_PEERS);
    if (found < 2 || found > MAX_PEERS) {       /* 自分だけなら読む相手がいない。多すぎると一覧は返らない */
        peers[0] = g_shm->console_owner_pid;
        found = found < 2 ? 0 : 1;
    }
    if (!found) return;
    leave_console();
    if (attach_to_first(peers, found)) {
        prepend_to_current_console(records, count);
        FreeConsole();
    }
    enter_console(peers, found);
}

/* fork された直後かもしれないプロセスを開く。コンソールへ接続している間は開けないため、済むまで待つ */
HANDLE wzsh_open_process(DWORD access, DWORD pid) {
    ULONGLONG deadline = 0;
    for (;;) {
        HANDLE process = OpenProcess(access, FALSE, pid);
        if (process || GetLastError() != ERROR_ACCESS_DENIED || !g_closed) return process;
        ULONGLONG now = GetTickCount64();
        if (!deadline) deadline = now + ATTACH_LIMIT_MS;
        if (now >= deadline) {
            SetLastError(ERROR_ACCESS_DENIED);
            return NULL;
        }
        SwitchToThread();
    }
}
