/*
 * shim_pipe_open.c - パイプの作成と、名前付きパイプの権限・相手の確認
 *
 * Windows のパイプの名前は、PC 全体で 1 つの名前空間にあり、ほかの利用者からも見える。Linux の pipe() と同じく、
 * つなぐ相手が自分たちだけのパイプには名前を付けない。名前が要るもの (プロセス置換、Broker など) には、
 * ここで作る権限を付け、つないだ側も相手の持ち主を確かめる。
 */
#include "winzsh_internal.h"
#include <winternl.h>

__declspec(dllimport) NTSTATUS NTAPI NtCreateNamedPipeFile(PHANDLE file, ULONG access, POBJECT_ATTRIBUTES attr,
    PIO_STATUS_BLOCK io, ULONG share, ULONG disposition, ULONG options, ULONG type, ULONG read_mode, ULONG completion_mode,
    ULONG max_instances, ULONG inbound_quota, ULONG outbound_quota, PLARGE_INTEGER timeout);

#define PIPE_ACCESS_COMMON (SYNCHRONIZE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES)

/* --- 名前の無いパイプ --- */

/*
 * 名前の無いパイプを作るときの起点を開く。kernelbase.dll の CreatePipe はこれを非継承のまま記憶するため、
 * fork した子では使えない。毎回開き直せば、どの階層の子でも使える。
 */
static NTSTATUS open_pipe_root(HANDLE *root) {
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    IO_STATUS_BLOCK io;
    RtlInitUnicodeString(&name, L"\\Device\\NamedPipe\\");
    InitializeObjectAttributes(&attr, &name, 0, NULL, NULL);
    return NtOpenFile(root, GENERIC_READ | SYNCHRONIZE, &attr, &io, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      FILE_SYNCHRONOUS_IO_NONALERT);
}

static NTSTATUS create_read_end(HANDLE root, int flags, HANDLE *out_read) {
    UNICODE_STRING unnamed = {0};
    OBJECT_ATTRIBUTES attr;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER timeout = { .QuadPart = -500000 };    /* 使われないが、省くと失敗する */
    /* 監視する書き手は、読み手が閉じたことを知るために、自分の側からも読む */
    ULONG share = flags & WZSH_PIPE_ASYNC_WRITER ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_WRITE;
    InitializeObjectAttributes(&attr, &unnamed, flags & WZSH_PIPE_INHERIT ? OBJ_INHERIT : 0, root, NULL);
    return NtCreateNamedPipeFile(out_read, GENERIC_READ | PIPE_ACCESS_COMMON, &attr, &io, share, FILE_CREATE,
                                 FILE_SYNCHRONOUS_IO_NONALERT, 0, 0, 0, 1, WZSH_PIPE_UNIT, WZSH_PIPE_UNIT, &timeout);
}

static NTSTATUS open_write_end(HANDLE read_end, int flags, HANDLE *out_write) {
    UNICODE_STRING unnamed = {0};
    OBJECT_ATTRIBUTES attr;
    IO_STATUS_BLOCK io;
    int async = flags & WZSH_PIPE_ASYNC_WRITER;
    InitializeObjectAttributes(&attr, &unnamed, flags & WZSH_PIPE_INHERIT ? OBJ_INHERIT : 0, read_end, NULL);
    return NtOpenFile(out_write, GENERIC_WRITE | PIPE_ACCESS_COMMON | (async ? GENERIC_READ : 0), &attr, &io,
                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                      FILE_NON_DIRECTORY_FILE | (async ? 0 : FILE_SYNCHRONOUS_IO_NONALERT));
}

/* 名前の無いパイプを作り、読み取り側と書き込み側の組を返す。flags は WZSH_PIPE_* の組み合わせ */
int wzsh_create_pipe_pair(int flags, HANDLE *out_read, HANDLE *out_write) {
    HANDLE root = NULL;
    *out_read = *out_write = NULL;
    NTSTATUS st = open_pipe_root(&root);
    if (st >= 0) {
        st = create_read_end(root, flags, out_read);
        NtClose(root);
    }
    if (st >= 0) st = open_write_end(*out_read, flags, out_write);
    if (st >= 0) return 0;
    if (*out_read) NtClose(*out_read);
    *out_read = NULL;
    SetLastError(RtlNtStatusToDosError(st));
    wzsh_win32_err_to_errno(GetLastError());
    return -1;
}

/* --- 名前付きパイプの権限 --- */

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
 * 自分より低い整合性レベルからの書き込みを拒むラベルを作る。
 * 昇格した zsh へ、同じ利用者の昇格していないプロセスが要求を送れないようにするためである。
 */
static PACL create_integrity_label(void) {
    static union { ACL acl; BYTE bytes[sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) + SECURITY_MAX_SID_SIZE]; } s_label;
    TOKEN_MANDATORY_LABEL *label = (TOKEN_MANDATORY_LABEL *)query_own_token(TokenIntegrityLevel);
    BOOL ok = label && InitializeAcl(&s_label.acl, sizeof(s_label), ACL_REVISION) &&
              AddMandatoryAce(&s_label.acl, ACL_REVISION, 0, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, label->Label.Sid);
    free(label);
    return ok ? &s_label.acl : NULL;
}

/* 記述子は dacl の領域を指し続けるため、成功したときは解放しない */
static int build_pipe_security(SECURITY_DESCRIPTOR *sd) {
    PACL label = create_integrity_label();
    TOKEN_DEFAULT_DACL *dacl = (TOKEN_DEFAULT_DACL *)query_own_token(TokenDefaultDacl);
    int ok = label && dacl && dacl->DefaultDacl && InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION) &&
             SetSecurityDescriptorDacl(sd, TRUE, dacl->DefaultDacl, FALSE) &&
             SetSecurityDescriptorSacl(sd, TRUE, label, FALSE);
    if (!ok) free(dacl);
    return ok;
}

/*
 * 名前付きパイプに付ける権限を返す。既定の権限は全員に読み取りを許すため、プロセスの既定の権限 (本人・管理者・SYSTEM)
 * を明示する。用意できなければ NULL を返す。その場合は、既定の権限で作らずに失敗とすること。
 * 1 度だけ作り、fork した子にも引き継ぐ。Broker では複数のスレッドから呼ばれる。
 */
SECURITY_DESCRIPTOR *wzsh_pipe_security(void) {
    static SRWLOCK s_building = SRWLOCK_INIT;
    static SECURITY_DESCRIPTOR s_sd;
    static int s_ready;
    AcquireSRWLockExclusive(&s_building);
    if (!s_ready) s_ready = build_pipe_security(&s_sd);
    int ready = s_ready;
    ReleaseSRWLockExclusive(&s_building);
    if (!ready) SetLastError(ERROR_ACCESS_DENIED);
    return ready ? &s_sd : NULL;
}

/* 同じ PC の自分たちだけがつなげる名前付きパイプの、インスタンスを 1 つ作る。失敗時は INVALID_HANDLE_VALUE を返す */
HANDLE wzsh_create_named_pipe(const wchar_t *name, DWORD open_mode, DWORD pipe_mode, DWORD instances, DWORD quota, int inherit) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), wzsh_pipe_security(), inherit };
    if (!sa.lpSecurityDescriptor) return INVALID_HANDLE_VALUE;
    return CreateNamedPipeW(name, open_mode, pipe_mode | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, instances, quota, quota,
                            0, &sa);
}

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

/*
 * 名前付きパイプの名前の末尾に付ける、推測できない文字列を作る。パイプの名前は誰でも先に使えるため、
 * 番号や時刻だけの名前では、待ち受けを始められないことがある。
 */
int wzsh_make_pipe_token(char out[WZSH_PIPE_TOKEN_CHARS]) {
    uint64_t random[2];
    if (wzsh_getrandom(random, sizeof(random), 0) != (ssize_t)sizeof(random)) return -1;
    snprintf(out, WZSH_PIPE_TOKEN_CHARS, "%016llx%016llx", (unsigned long long)random[0], (unsigned long long)random[1]);
    return 0;
}
