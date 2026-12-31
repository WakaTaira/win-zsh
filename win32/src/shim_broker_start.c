/*
 * shim_broker_start.c - Spawn Broker の起動・接続と、落ちたときの起動し直し (zsh 側)
 *
 * fork した子は CreateProcessW を使えない。Broker が落ちていることに子が気付いた場合は、共有メモリの
 * broker_wanted を立て、セッションに残る正規の Win32 プロセス (代表のシェルと、入れ子で起動した zsh) に任せる。
 * 頼まれた側は、シグナルの検査と同じ箇所で応じる。正規のプロセスが 1 つも残っていなければ起動し直せない。
 */
#include "winzsh_internal.h"

#define CONNECT_LIMIT_MS 10000
#define EXIT_LIMIT_MS    1000     /* 接続が切れた Broker が消えるのを待つ時間の上限 */
#define MAX_STARTERS     16

/* 全 zsh の終了を Broker へ伝えるパイプを作る。両端とも fork で継承させ、外部コマンドへは渡さない */
static int create_sentinel(void) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (!CreatePipe(&g_sentinel_read, &g_sentinel_write, &sa, 0)) return -1;
    g_shm->sentinel_read = (uint64_t)(uintptr_t)g_sentinel_read;
    g_shm->sentinel_write = (uint64_t)(uintptr_t)g_sentinel_write;
    return 0;
}

/* センチネルの読み取り端だけを継承させて、Broker のプロセスを作る */
static BOOL create_broker_process(PROCESS_INFORMATION *pi) {
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList =
        (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attrSize);
    if (!attrList) return FALSE;
    InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
    UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                              &g_sentinel_read, sizeof(HANDLE), NULL, NULL);

    wchar_t cmd[1024];
    _snwprintf(cmd, 1024, L"\"%ls\" --winzsh-broker \"%ls\" %llu \"%ls\"",
               g_self_exe_w, g_shm->broker_pipe, (unsigned long long)(uintptr_t)g_sentinel_read, g_shm->shm_name);

    STARTUPINFOEXW si;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(pi, sizeof(*pi));
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrList;
    /* 標準ハンドルを空と明示しないと OS が複製して渡し、残ったジョブがある間、zsh の出力を読む側に EOF が届かない */
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;

    /* 作業フォルダを掴んだままにすると、zsh の終了直後にそのフォルダを消せないため、別の場所で動かす */
    wchar_t sysdir[MAX_PATH];
    UINT sysdir_len = GetSystemDirectoryW(sysdir, MAX_PATH);
    /*
     * 優先度を指定しないと、BG_NICE などで下げた zsh が起動し直したときに、以後のすべてのプログラムが低い優先度を
     * 受け継ぐ。要求元の優先度が低い場合は、要求ごとに伝わる (wzsh_limits_fill_spawn)。
     */
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | NORMAL_PRIORITY_CLASS;
    /*
     * 閉じられた端末につながるプロセスは、始まる前に失敗する。端末の代わりに、見えないコンソールを持たせる。
     * プログラムを端末から切り離して起動することは、要求ごとに伝わる (wzsh_broker_req_hdr_t の console_lost)。
     */
    if (g_shm->console_closing) flags |= CREATE_NO_WINDOW;
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, flags, NULL,
                             sysdir_len > 0 && sysdir_len < MAX_PATH ? sysdir : NULL,
                             &si.StartupInfo, pi);
    DeleteProcThreadAttributeList(attrList);
    HeapFree(GetProcessHeap(), 0, attrList);
    return ok;
}

/*
 * 待ち受けの名前を決める。落ちた Broker と同じ名前は、その間に誰でも使えるようになっているため、
 * 起動するたびに、推測できない新しい名前にする。
 */
static int renew_pipe_name(void) {
    char token[WZSH_PIPE_TOKEN_CHARS];
    if (wzsh_make_pipe_token(token) != 0) return -1;
    wzsh_shm_lock();
    _snwprintf(g_shm->broker_pipe, 128, L"\\\\.\\pipe\\winzsh-broker-%lu-%hs", (unsigned long)g_shm->root_pid, token);
    wzsh_shm_unlock();
    return 0;
}

/*
 * 自分と、これから起動するプロセスが Ctrl-C を無視するかを切り替える。終了を求める通知の処理中は、OS が同じロックを
 * 握ったまま待っており、呼ぶと戻らないため、何もしない。
 */
static void ignore_interrupts(BOOL on) {
    if (!wzsh_console_is_terminating()) SetConsoleCtrlHandler(NULL, on);
}

/*
 * Broker を起動して共有メモリへ記録する。準備の完了は待たない (起動時間の約 4 割を占めるため)。
 * Broker が自分のハンドラを用意する前に Ctrl-C で終了しないよう、「無視する」設定を継承させる。
 * 自身の設定は呼び出し元が解除する。
 */
static int launch_broker(void) {
    PROCESS_INFORMATION pi;
    ignore_interrupts(TRUE);
    if (!g_sentinel_read || renew_pipe_name() != 0 || !create_broker_process(&pi)) return -1;
    g_shm->broker_pid = pi.dwProcessId;
    g_shm->broker_start_time = wzsh_process_start_time(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

/* 新しいセッションの Broker を起動する。「Ctrl-C を無視する」設定は wzsh_signal_init_process() が解除する */
int wzsh_broker_create(void) {
    return create_sentinel() == 0 && launch_broker() == 0 ? 0 : -1;
}

/* --- 起動し直し --- */

static int is_broker_alive(void) {
    uint64_t start = g_shm->broker_start_time;
    return start != 0 && wzsh_process_start_time(g_shm->broker_pid) == start;
}

static uint64_t s_connected_broker;     /* 最後に接続した Broker の生成時刻 */

/*
 * 依頼の途中で接続が切れた後に、頼み直す前に呼び、その Broker が消えるのを待つ。落ちかけの Broker は、消えるまでの
 * 僅かな間も接続を受け付ける。待たずに頼み直すと、同じ Broker に続けて断られ、やり直しの回数を使い切る。
 */
void wzsh_broker_wait_lost(void) {
    ULONGLONG deadline = GetTickCount64() + EXIT_LIMIT_MS;
    WZSH_TRACE("broker-lost", "pid=%lu", (unsigned long)g_shm->broker_pid);
    for (unsigned idle = 0; g_shm->broker_start_time == s_connected_broker && is_broker_alive(); idle++) {
        if (GetTickCount64() > deadline) return;
        wzsh_wait_poll_tick(idle);
    }
}

/* 自分が Broker を起動できる正規のプロセスであるか */
static int can_start_broker(void) {
    return g_my_slot && g_my_slot->starter_pid == g_real_pid;
}

/* 起動し直す役を 1 プロセスに絞る。前の担当が途中で消えていれば引き継ぐ */
static int claim_restart(void) {
    LONG64 owner = InterlockedCompareExchange64(&g_shm->broker_starter, wzsh_owner_id(), 0);
    if (owner == 0) return 1;
    return !wzsh_is_owner_alive(owner) &&
           InterlockedCompareExchange64(&g_shm->broker_starter, wzsh_owner_id(), owner) == owner;
}

/* Broker が落ちていれば起動し直す。他のプロセスが起動している最中なら任せる。起動に失敗したときだけ -1 を返す */
static int restart_broker(void) {
    if (!claim_restart()) return 0;
    int rc = 0;
    if (!is_broker_alive()) {
        rc = launch_broker();
        ignore_interrupts(FALSE);
    }
    InterlockedExchange(&g_shm->broker_wanted, 0);
    InterlockedExchange64(&g_shm->broker_starter, 0);
    return rc;
}

/* 起動し直しの求めに応じる。broker_wanted が立っているときに、主スレッドから呼ぶ */
void wzsh_broker_answer_request(void) {
    int saved = errno;
    if (can_start_broker()) restart_broker();
    errno = saved;
}

/* 頼める正規のプロセスを pids へ並べ、その数を返す。停止中のものは応じられないため除く */
static int list_starters(DWORD pids[MAX_STARTERS]) {
    int count = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used && count < MAX_STARTERS; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (!s->in_use || s->state != WZSH_PROC_RUNNING || !s->starter_pid) continue;
        if (wzsh_is_win32_pid_alive(s->starter_pid)) pids[count++] = s->pid;
    }
    wzsh_shm_unlock();
    return count;
}

/* 正規のプロセスに起動し直しを頼む。頼む相手がいなければ -1 を返す */
static int ask_for_restart(void) {
    DWORD pids[MAX_STARTERS];
    int count = list_starters(pids);
    if (count == 0) return -1;
    InterlockedExchange(&g_shm->broker_wanted, 1);
    for (int i = 0; i < count; i++) {
        wzsh_notify_pid_event(pids[i]);
        wzsh_interrupt_pipe_write(pids[i]);
    }
    return 0;
}

/* 他のプロセスが、Broker を起動し直している最中か */
static int is_other_restarting(void) {
    LONG64 owner = g_shm->broker_starter;
    return owner != 0 && owner != wzsh_owner_id() && wzsh_is_owner_alive(owner);
}

/* 落ちた Broker の代わりを用意する。見込みがなければ -1 を返す。tries は、この呼び出し元が試みた回数である */
static int replace_dead_broker(int *tries) {
    DWORD pids[MAX_STARTERS];
    if (is_other_restarting()) return 0;
    if (!can_start_broker() && g_shm->broker_wanted) return list_starters(pids) > 0 ? 0 : -1;
    if (++*tries > WZSH_BROKER_TRIES) return -1;
    return can_start_broker() ? restart_broker() : ask_for_restart();
}

/*
 * 今の Broker へ 1 度だけ接続を試みる。別の利用者が待ち受けていれば、何も送らずに切り、Broker が居ないものとして扱う。
 * 自分の Broker は必ず接続を許すため、拒まれた場合も同じである。相手には、こちらの権限を借りることも許さない。
 * 失敗時は GetLastError() に理由が残る。
 */
static HANDLE connect_once(wchar_t name[128]) {
    wzsh_shm_lock();
    wcsncpy(name, g_shm->broker_pipe, 128);
    wzsh_shm_unlock();
    HANDLE hPipe = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (hPipe != INVALID_HANDLE_VALUE) {
        if (wzsh_is_trusted_server(hPipe)) return hPipe;
        CloseHandle(hPipe);
        SetLastError(ERROR_ACCESS_DENIED);
    }
    if (GetLastError() == ERROR_ACCESS_DENIED) SetLastError(ERROR_FILE_NOT_FOUND);
    return INVALID_HANDLE_VALUE;
}

/*
 * Broker の名前付きパイプへ接続する。起動直後と混雑時は待って再試行し、落ちていれば起動し直す。
 * 頼まれた正規のプロセスは、長い計算の間は応じられない。そのため、起動し直しを待つ間は期限を設けず、
 * 頼める相手が居なくなるか、シグナルを受けて終了するまで待つ。
 */
HANDLE wzsh_broker_connect(void) {
    if (!g_shm || !g_shm->broker_pipe[0]) return INVALID_HANDLE_VALUE;
    ULONGLONG deadline = GetTickCount64() + CONNECT_LIMIT_MS;
    int tries = 0;
    wchar_t name[128];
    for (unsigned idle = 0;; idle++) {
        HANDLE hPipe = connect_once(name);
        if (hPipe != INVALID_HANDLE_VALUE) {
            s_connected_broker = g_shm->broker_start_time;
            return hPipe;
        }
        DWORD err = GetLastError();
        if ((err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND) || GetTickCount64() > deadline) {
            WZSH_TRACE("broker-connect", "error=%lu", (unsigned long)err);
            return INVALID_HANDLE_VALUE;
        }
        if (err == ERROR_FILE_NOT_FOUND && !is_broker_alive()) {
            if (replace_dead_broker(&tries) != 0) {
                WZSH_TRACE("broker-connect", "no one can restart the broker, tries=%d", tries);
                return INVALID_HANDLE_VALUE;
            }
            wzsh_check_signals();
            deadline = GetTickCount64() + CONNECT_LIMIT_MS;
        }
        if (err == ERROR_FILE_NOT_FOUND || !WaitNamedPipeW(name, 50)) wzsh_wait_poll_tick(idle);
    }
}

/*
 * exec で置き換わった外部プログラムの終了を待つ。自分が正規のプロセスであれば、待つ間も起動し直しの求めに応じる。
 * 中身が zsh の場合は、その zsh が役目とイベントを引き継ぐため、終了だけを待つ。
 */
void wzsh_broker_wait_child(HANDLE child) {
    wchar_t image[MAX_PATH * 2] = L"";
    DWORD len = MAX_PATH * 2;
    HANDLE waits[2] = { child, g_my_sig_event };
    if (!can_start_broker() || !g_my_sig_event || !QueryFullProcessImageNameW(child, 0, image, &len) ||
        wzsh_is_shell_path(image)) {
        WaitForSingleObject(child, INFINITE);
        return;
    }
    while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        if (g_shm->broker_wanted) wzsh_broker_answer_request();
    }
}

static DWORD WINAPI watch_broker(LPVOID param) {
    enum { RETRY_MS = 100 };
    (void)param;
    for (;;) {
        HANDLE broker = OpenProcess(SYNCHRONIZE, FALSE, g_shm->broker_pid);
        if (broker && is_broker_alive()) WaitForSingleObject(broker, INFINITE);
        if (broker) CloseHandle(broker);
        if (!is_broker_alive()) ask_for_restart();
        Sleep(RETRY_MS);
    }
    return 0;
}

/*
 * setsid で始めたセッションの代表が呼ぶ。外からのシグナルは Broker が受け取るため、外部コマンドを起動しない間も、
 * 落ちた Broker を起動し直す。起動するのは主スレッドで、このスレッドは求めるだけである。
 */
void wzsh_broker_keep_alive(void) {
    HANDLE thread = CreateThread(NULL, 65536, watch_broker, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (thread) CloseHandle(thread);
}
