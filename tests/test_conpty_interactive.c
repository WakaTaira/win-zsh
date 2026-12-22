/*
 * test_conpty_interactive.c - Windows ConPTY 上での対話 zsh (ZLE / 履歴 / Tab補完 / リサイズ / Ctrl-Z ジョブ制御) 統合検証
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    HANDLE hOutRead;
    CRITICAL_SECTION lock;
    char buf[262144];
    size_t len;
    volatile LONG stop;
} pty_capture_t;

static DWORD WINAPI reader_thread(LPVOID param) {
    pty_capture_t *cap = (pty_capture_t *)param;
    char chunk[4096];
    DWORD got = 0;
    while (!cap->stop && ReadFile(cap->hOutRead, chunk, sizeof(chunk), &got, NULL) && got > 0) {
        EnterCriticalSection(&cap->lock);
        if (cap->len + got < sizeof(cap->buf) - 1) {
            memcpy(cap->buf + cap->len, chunk, got);
            cap->len += got;
            cap->buf[cap->len] = '\0';
        }
        LeaveCriticalSection(&cap->lock);
    }
    return 0;
}

static int wait_for_substr(pty_capture_t *cap, size_t start_offset, const char *needle, DWORD timeout_ms) {
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < timeout_ms) {
        int found = 0;
        EnterCriticalSection(&cap->lock);
        if (cap->len >= start_offset && strstr(cap->buf + start_offset, needle) != NULL) {
            found = 1;
        }
        LeaveCriticalSection(&cap->lock);
        if (found) return 1;
        Sleep(20);
    }
    return 0;
}

static size_t current_len(pty_capture_t *cap) {
    EnterCriticalSection(&cap->lock);
    size_t l = cap->len;
    LeaveCriticalSection(&cap->lock);
    return l;
}

static void send_keys(HANDLE hInWrite, const char *s) {
    DWORD w = 0;
    WriteFile(hInWrite, s, (DWORD)strlen(s), &w, NULL);
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: test_conpty_interactive.exe <path-to-zsh.exe>\n");
        return 1;
    }

    HANDLE ptyInR, ptyInW, ptyOutR, ptyOutW;
    CreatePipe(&ptyInR, &ptyInW, NULL, 65536);
    CreatePipe(&ptyOutR, &ptyOutW, NULL, 65536);

    COORD sz = { 120, 40 };
    HPCON hPC = NULL;
    if (FAILED(CreatePseudoConsole(sz, ptyInR, ptyOutW, 0, &hPC))) {
        fprintf(stderr, "CreatePseudoConsole failed\n");
        return 1;
    }
    CloseHandle(ptyInR);
    CloseHandle(ptyOutW);

    pty_capture_t *cap = (pty_capture_t *)calloc(1, sizeof(pty_capture_t));
    cap->hOutRead = ptyOutR;
    InitializeCriticalSection(&cap->lock);
    HANDLE hReader = CreateThread(NULL, 0, reader_thread, cap, 0, NULL);

    /* テスト用 ZDOTDIR を作成し PROMPT / RPROMPT / compinit を有効化 */
    wchar_t zdot_w[MAX_PATH];
    GetTempPathW(MAX_PATH, zdot_w);
    wcscat(zdot_w, L"winzsh_conpty_zdot");
    CreateDirectoryW(zdot_w, NULL);

    wchar_t zshrc_w[MAX_PATH];
    _snwprintf(zshrc_w, MAX_PATH, L"%ls\\.zshrc", zdot_w);
    FILE *fp = _wfopen(zshrc_w, L"wb");
    if (fp) {
        const char *rc_txt =
            "PROMPT='WZSH_PROMPT> '\n"
            "RPROMPT='[RPROMPT_OK]'\n"
            "autoload -Uz compinit && compinit -u\n"
            "bindkey -e\n";
        fwrite(rc_txt, 1, strlen(rc_txt), fp);
        fclose(fp);
    }

    SetEnvironmentVariableW(L"ZDOTDIR", zdot_w);
    SetEnvironmentVariableW(L"WINZSH_SHM_NAME", NULL);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attrSize);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attrSize);
    InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
    UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hPC, sizeof(HPCON), NULL, NULL);

    wchar_t cmd[1024];
    _snwprintf(cmd, 1024, L"\"%ls\" -i", argv[1]);

    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.lpAttributeList = attrList;

    if (!CreateProcessW(argv[1], cmd, NULL, NULL, FALSE,
                        EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi)) {
        fprintf(stderr, "CreateProcessW failed: %lu\n", GetLastError());
        return 1;
    }

    int failures = 0;

    /* 1. 初回プロンプト & RPROMPT 表示確認 (初回 compinit スキャン完了まで最大 20 秒許容) */
    int ok_prompt = wait_for_substr(cap, 0, "WZSH_PROMPT>", 20000);
    int ok_rprompt = wait_for_substr(cap, 0, "RPROMPT_OK", 5000);
    printf("[ConPTY 1] Initial PROMPT=%s RPROMPT=%s\n",
           ok_prompt ? "PASS" : "FAIL", ok_rprompt ? "PASS" : "FAIL");
    if (!ok_prompt || !ok_rprompt) failures++;

    /* 2. ZLE 行編集 (左矢印移動 + 文字挿入) */
    size_t off = current_len(cap);
    send_keys(ptyInW, "print ZLE_WORLD");
    Sleep(100);
    /* 左矢印5回 (\x1b[D) で WORLD の直前へ移動し HELLO_ を挿入 */
    send_keys(ptyInW, "\x1b[D\x1b[D\x1b[D\x1b[D\x1b[DHELLO_\r");
    int ok_zle = wait_for_substr(cap, off, "ZLE_HELLO_WORLD", 5000);
    printf("[ConPTY 2] ZLE arrow-left + mid-line insert: %s\n", ok_zle ? "PASS" : "FAIL");
    if (!ok_zle) failures++;
    wait_for_substr(cap, off, "WZSH_PROMPT>", 3000);

    /* 3. ZLE 履歴呼び出し (上矢印 \x1b[A) */
    off = current_len(cap);
    send_keys(ptyInW, "\x1b[A\r");
    int ok_hist = wait_for_substr(cap, off, "ZLE_HELLO_WORLD", 5000);
    printf("[ConPTY 3] ZLE Up-Arrow history recall: %s\n", ok_hist ? "PASS" : "FAIL");
    if (!ok_hist) failures++;
    wait_for_substr(cap, off, "WZSH_PROMPT>", 3000);

    /* 4. Tab 補完 (DESIG\t -> DESIGN.md) */
    off = current_len(cap);
    send_keys(ptyInW, "print FILE_IS_DESIG\t");
    /* コマンド位置に続く第 2 引数でのファイル名補完 ("print DESIG\t") を検証する */
    send_keys(ptyInW, "\x15"); /* Ctrl-U で一旦クリア */
    Sleep(80);
    off = current_len(cap);
    send_keys(ptyInW, "print DESIG\t\r");
    int ok_comp = wait_for_substr(cap, off, "DESIGN.md", 5000);
    printf("[ConPTY 4] Tab completion (DESIG<TAB> -> DESIGN.md): %s\n", ok_comp ? "PASS" : "FAIL");
    if (!ok_comp) failures++;
    wait_for_substr(cap, off, "WZSH_PROMPT>", 3000);

    /* 5. ConPTY ウィンドウリサイズ (120x40 -> 100x30) + SIGWINCH 反映確認 */
    COORD newsz = { 100, 30 };
    ResizePseudoConsole(hPC, newsz);
    Sleep(150);
    off = current_len(cap);
    send_keys(ptyInW, "print \"SIZE=${COLUMNS}x${LINES}\"\r");
    int ok_resize = wait_for_substr(cap, off, "SIZE=100x30", 5000);
    printf("[ConPTY 5] Live ConPTY resize (SIGWINCH -> 100x30): %s\n", ok_resize ? "PASS" : "FAIL");
    if (!ok_resize) failures++;
    wait_for_substr(cap, off, "WZSH_PROMPT>", 3000);

    /* 6. ライブ Ctrl-Z (\x1a) ジョブ一時停止 -> jobs -> fg 再開 */
    off = current_len(cap);
    send_keys(ptyInW, "python -c \"import time; print('PY_START', flush=True); time.sleep(1.5); print('PY_RESUMED_OK', flush=True)\"\r");
    int ok_pystart = wait_for_substr(cap, off, "PY_START", 5000);
    Sleep(150);
    size_t off_susp = current_len(cap);
    send_keys(ptyInW, "\x1a"); /* Ctrl-Z を送出 */
    int ok_susp = wait_for_substr(cap, off_susp, "suspended", 5000);
    wait_for_substr(cap, off_susp, "WZSH_PROMPT>", 3000);

    size_t off_jobs = current_len(cap);
    send_keys(ptyInW, "jobs\r");
    int ok_jobs = wait_for_substr(cap, off_jobs, "suspended", 5000);
    wait_for_substr(cap, off_jobs, "WZSH_PROMPT>", 3000);

    size_t off_fg = current_len(cap);
    send_keys(ptyInW, "fg\r");
    int ok_fg = wait_for_substr(cap, off_fg, "PY_RESUMED_OK", 5000);
    printf("[ConPTY 6] Live Ctrl-Z suspend (%s) -> jobs (%s) -> fg resume (%s)\n",
           (ok_pystart && ok_susp) ? "PASS" : "FAIL",
           ok_jobs ? "PASS" : "FAIL",
           ok_fg ? "PASS" : "FAIL");
    if (!ok_pystart || !ok_susp || !ok_jobs || !ok_fg) failures++;

    /* 7. ライブ Ctrl-C (\x03): バックグラウンドジョブを保護しつつフォアグラウンドジョブだけを SIGINT 中断 */
    off = current_len(cap);
    send_keys(ptyInW, "(python -c \"import time; time.sleep(2.2)\" && print BG_SURVIVED_CTRLC) &\r");
    wait_for_substr(cap, off, "WZSH_PROMPT>", 3000);

    size_t off_cc = current_len(cap);
    send_keys(ptyInW, "python -c \"import time; print('FG_WAIT_CC', flush=True); time.sleep(15)\"\r");
    int ok_fg_cc_start = wait_for_substr(cap, off_cc, "FG_WAIT_CC", 5000);
    Sleep(150);
    size_t off_after_cc = current_len(cap);
    send_keys(ptyInW, "\x03"); /* Ctrl-C を送出 */
    int ok_cc_prompt = wait_for_substr(cap, off_after_cc, "WZSH_PROMPT>", 5000);
    send_keys(ptyInW, "print \"CC_STATUS=$?\"\r");
    int ok_cc_status = wait_for_substr(cap, off_after_cc, "CC_STATUS=130", 5000);
    int ok_bg_alive = wait_for_substr(cap, off, "BG_SURVIVED_CTRLC", 4000);
    printf("[ConPTY 7] Live Ctrl-C fg interrupt (prompt=%s status130=%s bg_protected=%s)\n",
           (ok_fg_cc_start && ok_cc_prompt) ? "PASS" : "FAIL",
           ok_cc_status ? "PASS" : "FAIL",
           ok_bg_alive ? "PASS" : "FAIL");
    if (!ok_fg_cc_start || !ok_cc_prompt || !ok_cc_status || !ok_bg_alive) failures++;

    /* シェル終了 */
    send_keys(ptyInW, "exit\r");
    WaitForSingleObject(pi.hProcess, 3000);

    InterlockedExchange(&cap->stop, 1);
    ClosePseudoConsole(hPC);
    CloseHandle(ptyInW);
    WaitForSingleObject(hReader, 1000);
    CloseHandle(hReader);
    CloseHandle(ptyOutR);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    printf("=== ConPTY Interactive Suite: %s (%d failures) ===\n",
           failures == 0 ? "ALL PASSED" : "FAILED", failures);
    return failures ? 1 : 0;
}
