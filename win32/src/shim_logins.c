/*
 * shim_logins.c - ログオン中の利用者の一覧 (getutxent)
 *
 * WTS の関数は RtlCloneUserProcess の子で呼ぶと異常終了するため、Broker が調べて結果を送る。
 * 端末名には、切断と再接続で変わるセッション名 (Console、RDP-Tcp#3) ではなく、ログオフまで変わらない番号を使う。
 * 利用者の切り替えやリモート接続の切断が、ログオフとして通知されないようにするためである。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"
#include <utmpx.h>
#include <wtsapi32.h>

#define FILETIME_UNIX_EPOCH 116444736000000000LL

/* 使わない限り DLL を読み込まない */
static struct {
    __typeof__(WTSEnumerateSessionsW) *enumerate;
    __typeof__(WTSQuerySessionInformationW) *query;
    __typeof__(WTSFreeMemory) *release;
} s_wts;

/* --- Broker 側 --- */

static int load_wts(void) {
    HMODULE dll = LoadLibraryExW(L"wtsapi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return 0;
    s_wts.enumerate = (__typeof__(s_wts.enumerate))(void *)GetProcAddress(dll, "WTSEnumerateSessionsW");
    s_wts.query = (__typeof__(s_wts.query))(void *)GetProcAddress(dll, "WTSQuerySessionInformationW");
    s_wts.release = (__typeof__(s_wts.release))(void *)GetProcAddress(dll, "WTSFreeMemory");
    return s_wts.enumerate && s_wts.query && s_wts.release;
}

static void fill_client_name(DWORD session, struct utmpx *entry) {
    LPWSTR name = NULL;
    DWORD size = 0;
    if (!s_wts.query(WTS_CURRENT_SERVER_HANDLE, session, WTSClientName, &name, &size)) return;
    wzsh_wide_to_utf8(name, entry->ut_host, sizeof(entry->ut_host));
    s_wts.release(name);
}

/* セッションに利用者がいれば entry を埋めて 1 を返す */
static int describe_session(DWORD session, struct utmpx *entry) {
    WTSINFOW *info = NULL;
    DWORD size = 0;
    if (!s_wts.query(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfo, (LPWSTR *)&info, &size)) return 0;
    ZeroMemory(entry, sizeof(*entry));
    if (info->UserName[0]) {
        entry->ut_type = USER_PROCESS;
        wzsh_wide_to_utf8(info->UserName, entry->ut_user, sizeof(entry->ut_user));
        snprintf(entry->ut_line, sizeof(entry->ut_line), "session%lu", (unsigned long)session);
        entry->ut_xtime = (time_t)((info->LogonTime.QuadPart - FILETIME_UNIX_EPOCH) / 10000000);
        fill_client_name(session, entry);
    }
    s_wts.release(info);
    return entry->ut_type == USER_PROCESS;
}

/* 一覧を作り、件数を返す。調べられなければ -1 を返す。*out は呼び出し側が解放する */
static int32_t collect_logins(struct utmpx **out) {
    WTS_SESSION_INFOW *sessions = NULL;
    DWORD total = 0;
    if (!load_wts() || !s_wts.enumerate(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &total)) return -1;
    int32_t count = -1;
    *out = (struct utmpx *)calloc((size_t)total + 1, sizeof(**out));
    if (*out) {
        count = 0;
        for (DWORD i = 0; i < total; i++) count += describe_session(sessions[i].SessionId, *out + count);
    }
    s_wts.release(sessions);
    return count;
}

/* 件数と、その数だけの struct utmpx を送る */
void wzsh_logins_broker_serve(HANDLE hPipe) {
    struct utmpx *list = NULL;
    int32_t count = collect_logins(&list);
    DWORD written = 0;
    WriteFile(hPipe, &count, sizeof(count), &written, NULL);
    if (count > 0) WriteFile(hPipe, list, (DWORD)count * sizeof(*list), &written, NULL);
    free(list);
}

/* --- 依頼する側 --- */

static struct utmpx *s_list;
static int32_t s_count, s_next;

static int receive_logins(HANDLE pipe) {
    int32_t count = 0;
    if (!wzsh_read_exact(pipe, &count, sizeof(count)) || count < 0) return -1;
    struct utmpx *list = (struct utmpx *)calloc((size_t)count + 1, sizeof(*list));
    if (!list) return -1;
    if (!wzsh_read_exact(pipe, list, (DWORD)count * sizeof(*list))) {
        free(list);
        return -1;
    }
    free(s_list);
    s_list = list;
    s_count = count;
    return 0;
}

/* 一覧を取り直す。得られなければ前回の一覧を残し、全員がログオフしたように見せない */
void wzsh_setutxent(void) {
    s_next = 0;
    HANDLE pipe = wzsh_broker_connect();
    if (pipe == INVALID_HANDLE_VALUE) return;
    wzsh_broker_req_hdr_t hdr;
    ZeroMemory(&hdr, sizeof(hdr));
    hdr.op = WZSH_BROKER_REQ_LOGINS;
    hdr.requester_pid = g_real_pid;
    DWORD written = 0;
    if (WriteFile(pipe, &hdr, sizeof(hdr), &written, NULL)) receive_logins(pipe);
    CloseHandle(pipe);
}

struct utmpx *wzsh_getutxent(void) {
    return s_next < s_count ? &s_list[s_next++] : NULL;
}

void wzsh_endutxent(void) {
    s_next = 0;
}
