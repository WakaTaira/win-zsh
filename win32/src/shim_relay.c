/*
 * shim_relay.c - 端末 (セッション) をまたぐシグナルの中継
 *
 * プロセス表はセッションごとに分かれている。別のセッションの表は構造体の配置が異なる版かもしれず、
 * 書き込む途中で送信側が消えると相手のロックも残る。そのため他人の表には直接触れず、相手の Broker へ
 * 「この PID にこの番号を送れ」という版に依らない固定長の伝文を渡し、相手の版の実装に実行させる。
 *
 * 相手が zsh であるかは、全 zsh プロセスが持つシグナル待機イベントの有無で見分ける。
 * どのセッションに属するかは、待ち受けている全 Broker へ順に尋ねる。担当でない Broker は「居ない」と答える。
 */
#include "winzsh_internal.h"
#include <sddl.h>

#define RELAY_PIPE_DIR     L"\\\\.\\pipe\\"
#define RELAY_PIPE_PREFIX  L"winzsh-kill-"
#define RELAY_TIMEOUT_MS   3000
#define RELAY_THREAD_STACK 65536    /* 既定では実行ファイルの指定どおり 8MB を確保してしまう */
#define ASK_RETRIES        6
#define ASK_INTERVAL_MS    50

/* --- 伝文。異なる版の zsh の間でやり取りするため、配置と値を変えてはならない --- */
#define RELAY_MAGIC 0x4C494B57U     /* "WKIL" */

typedef enum {
    RELAY_TO_PROCESS = 1,
    RELAY_TO_GROUP   = 2
} relay_scope_t;

typedef enum {
    RELAY_DELIVERED = 1,
    RELAY_NOT_FOUND = 2,
    RELAY_REJECTED  = 3             /* 知らない要求 */
} relay_result_t;

typedef struct {
    uint32_t magic;
    uint32_t scope;
    uint32_t target;                /* PID または PGID */
    int32_t sig;
} relay_request_t;

typedef struct {
    uint32_t magic;
    uint32_t result;
} relay_reply_t;

/* --- 受け手 (Broker) --- */

/* トークンの情報を取得する。戻り値は free() で解放する */
static void *query_own_token(TOKEN_INFORMATION_CLASS cls) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return NULL;
    DWORD size = 0;
    GetTokenInformation(token, cls, NULL, 0, &size);
    void *info = size ? malloc(size) : NULL;
    if (info && !GetTokenInformation(token, cls, info, size, &size)) {
        free(info);
        info = NULL;
    }
    CloseHandle(token);
    return info;
}

/*
 * 自分より低い整合性レベルからの書き込みを拒むラベルだけを持つ記述子を作る。
 * 昇格した zsh へ、同じ利用者の昇格していないプロセスがシグナルを送れないようにするためである。
 */
static PSECURITY_DESCRIPTOR create_integrity_label(void) {
    TOKEN_MANDATORY_LABEL *label = (TOKEN_MANDATORY_LABEL *)query_own_token(TokenIntegrityLevel);
    LPWSTR sid = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (label && ConvertSidToStringSidW(label->Label.Sid, &sid)) {
        wchar_t sddl[256];
        _snwprintf(sddl, 256, L"S:(ML;;NW;;;%ls)", sid);
        ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL);
        LocalFree(sid);
    }
    free(label);
    return sd;
}

/*
 * 待ち受けパイプの権限を作る。名前付きパイプの既定の権限は全員に読み取りを許すため、
 * プロセスの既定の権限 (本人・管理者・SYSTEM) を明示する。作れなければ待ち受けない。
 */
static int build_relay_security(SECURITY_DESCRIPTOR *sd) {
    PSECURITY_DESCRIPTOR label = create_integrity_label();
    TOKEN_DEFAULT_DACL *dacl = (TOKEN_DEFAULT_DACL *)query_own_token(TokenDefaultDacl);
    PACL sacl = NULL;
    BOOL present = FALSE, defaulted = FALSE;
    if (!label || !dacl || !dacl->DefaultDacl) return -1;
    if (!GetSecurityDescriptorSacl(label, &present, &sacl, &defaulted) || !present) return -1;
    /* 記述子は dacl と sacl の領域を指し続けるため、どちらも Broker が終わるまで解放しない */
    int ok = InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION) &&
             SetSecurityDescriptorDacl(sd, TRUE, dacl->DefaultDacl, FALSE) &&
             SetSecurityDescriptorSacl(sd, TRUE, sacl, FALSE);
    return ok ? 0 : -1;
}

static HANDLE create_relay_instance(const wchar_t *name, SECURITY_DESCRIPTOR *sd, DWORD extra_flags) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), sd, FALSE };
    return CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | extra_flags,
                            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 256, 256, 0, &sa);
}

static relay_result_t execute_request(const relay_request_t *req) {
    if (req->target == 0 || req->target > INT_MAX || req->sig < 0 || req->sig >= NSIG) return RELAY_REJECTED;
    int found;
    if (req->scope == RELAY_TO_PROCESS) found = wzsh_signal_session_process(req->target, req->sig);
    else if (req->scope == RELAY_TO_GROUP) found = wzsh_signal_session_group(req->target, req->sig);
    else return RELAY_REJECTED;
    WZSH_TRACE("relay", "target=%s%lu sig=%s found=%d", req->scope == RELAY_TO_GROUP ? "-" : "", (unsigned long)req->target,
               wzsh_trace_signal_name(req->sig), found);
    return found ? RELAY_DELIVERED : RELAY_NOT_FOUND;
}

/* 接続 1 本分の要求を処理するスレッド。送信側が途中で止まっても、他の要求を妨げない */
static DWORD WINAPI serve_relay_client(LPVOID param) {
    HANDLE pipe = (HANDLE)param;
    relay_request_t req;
    DWORD n = 0;
    if (ReadFile(pipe, &req, sizeof(req), &n, NULL) && n == sizeof(req) && req.magic == RELAY_MAGIC) {
        relay_reply_t reply = { RELAY_MAGIC, execute_request(&req) };
        if (WriteFile(pipe, &reply, sizeof(reply), &n, NULL)) FlushFileBuffers(pipe);
    }
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    return 0;
}

static DWORD WINAPI relay_listener(LPVOID param) {
    (void)param;
    static SECURITY_DESCRIPTOR sd;
    wchar_t name[128];
    _snwprintf(name, 128, RELAY_PIPE_DIR RELAY_PIPE_PREFIX L"%lu", GetCurrentProcessId());
    if (build_relay_security(&sd) != 0) return 1;
    /* 同じ名前を先に作った者がいれば、その権限に従うことになるため待ち受けない */
    HANDLE pipe = create_relay_instance(name, &sd, FILE_FLAG_FIRST_PIPE_INSTANCE);
    while (pipe != INVALID_HANDLE_VALUE) {
        BOOL connected = ConnectNamedPipe(pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        HANDLE next = create_relay_instance(name, &sd, 0);
        HANDLE thread = connected ? CreateThread(NULL, RELAY_THREAD_STACK, serve_relay_client, pipe, 0, NULL) : NULL;
        if (thread) CloseHandle(thread);
        else CloseHandle(pipe);
        pipe = next;
    }
    return 1;
}

/* Broker の中で、セッションの共有メモリを開いて待ち受けを始める */
int wzsh_relay_start(const wchar_t *shm_name) {
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name);
    if (!map) return -1;
    wzsh_shm_t *mapped = (wzsh_shm_t *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, WZSH_SHM_BYTES);
    if (!mapped || mapped->magic != WZSH_SHM_MAGIC) return -1;
    g_real_pid = GetCurrentProcessId();     /* 表のロックの保持者として記録される */
    g_shm = mapped;
    HANDLE thread = CreateThread(NULL, RELAY_THREAD_STACK, relay_listener, NULL, 0, NULL);
    if (!thread) return -1;
    CloseHandle(thread);
    return 0;
}

/* --- 送り手 (fork した子の中でも動くよう、パイプとファイルの操作だけで行う) --- */

/* 接続先のパイプを作ったのが自分と同じ利用者 (または同じ権限の管理者) であるか */
int wzsh_is_trusted_server(HANDLE pipe) {
    BYTE sd[512];
    DWORD need = 0;
    PSID owner = NULL;
    BOOL defaulted = FALSE;
    if (!GetKernelObjectSecurity(pipe, OWNER_SECURITY_INFORMATION, sd, sizeof(sd), &need) ||
        !GetSecurityDescriptorOwner(sd, &owner, &defaulted) || !owner) {
        return 0;
    }
    TOKEN_USER *user = (TOKEN_USER *)query_own_token(TokenUser);
    TOKEN_OWNER *own = (TOKEN_OWNER *)query_own_token(TokenOwner);
    int trusted = (user && EqualSid(owner, user->User.Sid)) || (own && EqualSid(owner, own->Owner));
    free(user);
    free(own);
    return trusted;
}

/* 相手の待ち受けへ接続する。混んでいるときは期限まで待つ。失敗時は GetLastError() に理由が残る */
static HANDLE connect_relay(const wchar_t *name, ULONGLONG deadline) {
    for (unsigned idle = 0;; idle++) {
        HANDLE pipe = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) return pipe;
        if (GetTickCount64() >= deadline) return INVALID_HANDLE_VALUE;
        wzsh_wait_poll_tick(idle);
    }
}

/* 応答を期限まで待って読む。相手が応じなければ 0 を返す */
static int read_reply(HANDLE pipe, relay_reply_t *reply, ULONGLONG deadline) {
    DWORD avail = 0, n = 0;
    for (unsigned idle = 0; PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL); idle++) {
        if (avail >= sizeof(*reply)) {
            return ReadFile(pipe, reply, sizeof(*reply), &n, NULL) && n == sizeof(*reply) &&
                   reply->magic == RELAY_MAGIC;
        }
        if (GetTickCount64() >= deadline) return 0;
        wzsh_wait_poll_tick(idle);
    }
    return 0;
}

/* 尋ね終えた結果。複数の Broker の答えをまとめるため、値の大きいものほど優先する */
typedef enum {
    ASK_NOBODY = 0,     /* 誰も担当していない */
    ASK_NO_ANSWER,      /* 応答しない Broker があった */
    ASK_DENIED,         /* 権限の異なる Broker があった */
    ASK_DELIVERED
} ask_result_t;

static ask_result_t ask_broker(const wchar_t *leaf, const relay_request_t *req) {
    wchar_t name[MAX_PATH + 16];
    _snwprintf(name, MAX_PATH + 16, RELAY_PIPE_DIR L"%ls", leaf);
    ULONGLONG deadline = GetTickCount64() + RELAY_TIMEOUT_MS;
    HANDLE pipe = connect_relay(name, deadline);
    if (pipe == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return err == ERROR_ACCESS_DENIED ? ASK_DENIED : err == ERROR_FILE_NOT_FOUND ? ASK_NOBODY : ASK_NO_ANSWER;
    }
    ask_result_t result = ASK_NO_ANSWER;
    relay_reply_t reply;
    DWORD n = 0;
    if (!wzsh_is_trusted_server(pipe)) {
        result = ASK_DENIED;
    } else if (WriteFile(pipe, req, sizeof(*req), &n, NULL) && read_reply(pipe, &reply, deadline)) {
        result = reply.result == RELAY_DELIVERED ? ASK_DELIVERED
               : reply.result == RELAY_NOT_FOUND ? ASK_NOBODY : ASK_NO_ANSWER;
    }
    CloseHandle(pipe);
    return result;
}

/* 待ち受けている Broker へ、担当者が見つかるまで順に尋ねる */
static ask_result_t ask_all_brokers(relay_scope_t scope, DWORD target, int sig) {
    relay_request_t req = { RELAY_MAGIC, scope, target, sig };
    WIN32_FIND_DATAW found;
    ask_result_t best = ASK_NOBODY;
    HANDLE dir = FindFirstFileW(RELAY_PIPE_DIR L"*", &found);
    if (dir == INVALID_HANDLE_VALUE) return ASK_NO_ANSWER;
    do {
        if (wcsncmp(found.cFileName, RELAY_PIPE_PREFIX, wcslen(RELAY_PIPE_PREFIX)) != 0) continue;
        ask_result_t answer = ask_broker(found.cFileName, &req);
        if (answer > best) best = answer;
    } while (best != ASK_DELIVERED && FindNextFileW(dir, &found));
    FindClose(dir);
    return best;
}

/*
 * 担当の Broker を探してプロセスへ送る。見つからなければ、間を置いて尋ね直す。
 * パイプの一覧は、取得の途中で待ち受けが入れ替わると漏れることがある。また、終了処理に入ったプロセスは
 * 表から消えた後も僅かに生き続ける。答えの無い Broker があったときは、二重に送らないよう尋ね直さない。
 */
static ask_result_t find_and_signal(DWORD pid, int sig) {
    ask_result_t answer = ask_all_brokers(RELAY_TO_PROCESS, pid, sig);
    for (int retry = 0; retry < ASK_RETRIES && answer == ASK_NOBODY; retry++) {
        Sleep(ASK_INTERVAL_MS);
        if (!wzsh_is_win32_pid_alive(pid)) break;
        answer = ask_all_brokers(RELAY_TO_PROCESS, pid, sig);
    }
    return answer;
}

/*
 * 自分のセッションに居ないプロセスへ、相手の Broker を通じてシグナルを送る。
 * 相手が zsh でなければ WZSH_RELAY_NOT_ZSH を返す。それ以外は kill() と同じ戻り値と errno になる。
 */
int wzsh_relay_kill(DWORD pid, int sig) {
    wzsh_zsh_probe_t probe = wzsh_probe_zsh_process(pid);
    if (probe == WZSH_PROBE_DENIED) {
        errno = EPERM;
        return -1;
    }
    if (probe == WZSH_PROBE_NOT_ZSH) return WZSH_RELAY_NOT_ZSH;
    ask_result_t answer = find_and_signal(pid, sig);
    if (answer == ASK_DELIVERED) return 0;
    if (!wzsh_is_win32_pid_alive(pid)) {
        errno = ESRCH;
        return -1;
    }
    /*
     * 中継に対応しない古い版の zsh か、Broker を失ったセッションである。
     * 存在確認と強制終了だけは相手の協力なしに行える。それ以外は、trap を飛ばして
     * 終了させる別の結果になるため失敗とする。
     */
    if (sig == 0 || sig == SIGKILL) return WZSH_RELAY_NOT_ZSH;
    errno = answer == ASK_DENIED ? EPERM : ENOSYS;
    return -1;
}

/* 自分のセッションに居ないプロセスグループへ送る。戻り値は kill() と同じ */
int wzsh_relay_killpg(DWORD pgid, int sig) {
    if (ask_all_brokers(RELAY_TO_GROUP, pgid, sig) == ASK_DELIVERED) return 0;
    errno = ESRCH;
    if (wzsh_probe_zsh_process(pgid) == WZSH_PROBE_DENIED) errno = EPERM;
    return -1;
}
