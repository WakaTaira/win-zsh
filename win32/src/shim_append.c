/*
 * shim_append.c - 追記で開いたファイルを、MSYS / Cygwin 製のプログラムへ渡す
 *
 * 追記の FD は、書き込みのたびに OS が末尾へ足すよう、FILE_WRITE_DATA の無い「追記専用」のハンドルにしている。
 * ところが MSYS / Cygwin 製は、FILE_WRITE_DATA の無いハンドルを書き込めないものとみなし、Bad file descriptor で失敗する。
 * そこで、同じ「開いたファイル」を指す書き込み可能なハンドルを FD ごとに控えておき、相手が MSYS 製か zsh のときに渡す。
 * 書き込む位置は「開いたファイル」に属するため、同じ FD を受け継いだプロセスが同時に書いても上書きし合わない。
 * 起動のたびに開き直すと位置が別々になり、並列の出力が消える (実測: 6 並列で 12000 行のうち 2000 行だけが残った)。
 */
#include "winzsh_internal.h"

/*
 * 控えのハンドルの権限。GENERIC_WRITE から FILE_WRITE_EA を除いた形であり、これを受け取った zsh は、
 * この組み合わせによって追記の FD であることを見分ける (wzsh_append_adopt)。
 */
#define APPEND_ONLY (FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | STANDARD_RIGHTS_WRITE | SYNCHRONIZE)
#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

typedef struct {
    ULONG attributes;
    ACCESS_MASK access;
    ULONG reserved[12];
} handle_info_t;

__declspec(dllimport) NTSTATUS NTAPI NtQueryObject(HANDLE h, int cls, PVOID info, ULONG size, PULONG needed);

static ACCESS_MASK granted_access(HANDLE h) {
    handle_info_t info;
    return NtQueryObject(h, 0, &info, sizeof(info), NULL) == STATUS_SUCCESS ? info.access : 0;
}

/* 書き込みの権限を持つハンドルか。調べられなければ、書けるものとみなす */
int wzsh_is_writable_handle(HANDLE h) {
    ACCESS_MASK access = granted_access(h);
    return !access || (access & (FILE_WRITE_DATA | FILE_APPEND_DATA));
}

/* 継承できる複製を作る。access が 0 なら元と同じ権限にする */
static HANDLE duplicate(HANDLE h, DWORD access) {
    HANDLE self = GetCurrentProcess(), copy = NULL;
    DWORD options = access ? 0 : DUPLICATE_SAME_ACCESS;
    return DuplicateHandle(self, h, self, &copy, access, TRUE, options) ? copy : NULL;
}

/*
 * 追記でファイルを開き、追記専用のハンドルを返す。書き込み可能なハンドルは *writable に置く。
 * 追記だけを許すアクセス権のファイルでは、*writable を NULL にして追記専用で開く。
 * 成功したときの GetLastError は、CreateFileW と同じく、既にあったファイルかどうかを表す。
 */
HANDLE wzsh_open_for_append(const wchar_t *path, int readable, DWORD disposition, DWORD attributes, HANDLE *writable) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    DWORD access = APPEND_ONLY | (readable ? GENERIC_READ : 0);
    *writable = NULL;
    HANDLE full = CreateFileW(path, access | FILE_WRITE_DATA, SHARE_ALL, &sa, disposition, attributes, NULL);
    if (full != INVALID_HANDLE_VALUE) {
        DWORD existed = GetLastError();
        HANDLE limited = duplicate(full, access);
        if (limited) {
            *writable = full;
            SetLastError(existed);
            return limited;
        }
        CloseHandle(full);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    if (GetLastError() != ERROR_ACCESS_DENIED) return INVALID_HANDLE_VALUE;
    return CreateFileW(path, access, SHARE_ALL, &sa, disposition, attributes, NULL);
}

/* 控えを手放す。dup した FD は同じ控えを指すため、最後の 1 つのときだけ閉じる */
void wzsh_append_release(int fd) {
    HANDLE h = g_fd_meta[fd].append_writable;
    if (!h) return;
    g_fd_meta[fd].append_writable = NULL;
    for (int i = 0; i < WZSH_MAX_FDS; i++) {
        if (g_fd_meta[i].append_writable == h) return;
    }
    CloseHandle(h);
}

/* 2 つのハンドルが、同じファイルを指すか */
static int same_file(HANDLE a, HANDLE b) {
    FILE_ID_INFO x, y;
    return GetFileInformationByHandleEx(a, FileIdInfo, &x, sizeof(x)) &&
           GetFileInformationByHandleEx(b, FileIdInfo, &y, sizeof(y)) && memcmp(&x, &y, sizeof(x)) == 0;
}

/* 登録済みの FD のうち、同じファイルへ追記し、access の権限も満たすものの控えを探す */
static HANDLE find_shared_writable(int fd, HANDLE h, ACCESS_MASK access) {
    for (int i = 0; i < fd; i++) {
        HANDLE writable = g_fd_meta[i].append_writable;
        if (writable && !(access & ~granted_access(writable)) && same_file(writable, h)) return writable;
    }
    return NULL;
}

/*
 * 親から受け継いだ FD が追記のものなら、控えを用意し、FD 自身に使う追記専用のハンドルを返す。
 * 追記でない場合と、控えを用意できない場合は NULL を返す。
 *   zsh から受け継いだもの: 書き込み可能なハンドルが届くため、控えに回す。
 *   ほかの親から受け継いだ追記専用のもの: 権限は後から足せないため、開き直して控えにする。
 */
HANDLE wzsh_append_adopt(int fd) {
    HANDLE h = wzsh_fd_get_handle(fd);
    ACCESS_MASK access = granted_access(h);
    if (!(access & FILE_APPEND_DATA)) return NULL;
    int append_only = !(access & FILE_WRITE_DATA);
    if (!append_only && (access & FILE_WRITE_EA)) return NULL;

    access &= ~(ACCESS_MASK)(FILE_WRITE_DATA | FILE_WRITE_EA);
    HANDLE shared = find_shared_writable(fd, h, access), writable = shared;
    if (!writable) writable = append_only ? ReOpenFile(h, access | FILE_WRITE_DATA, SHARE_ALL, 0) : duplicate(h, 0);
    if (!writable || writable == INVALID_HANDLE_VALUE) return NULL;
    /* 控えと書き込む位置をそろえるため、FD 自身も控えの複製にする */
    HANDLE limited = duplicate(writable, access);
    if (!limited) {
        if (!shared) CloseHandle(writable);
        return NULL;
    }
    SetHandleInformation(writable, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    g_fd_meta[fd].append_writable = writable;
    g_fd_meta[fd].fl_flags |= O_APPEND;
    return limited;
}

/*
 * 書き込む位置を末尾まで進める。同じ位置を使って書いているプロセスがあると、大きさを調べてから位置を変えるまでの間に
 * 書かれた分だけ位置が戻り、書いた行を上書きさせてしまう。大きさを先に調べ、位置がそれより手前にあるときだけ動かす。
 * 書いている最中の位置は常に末尾にあるため、動かす対象にならない。
 * 位置が末尾を超えていれば、ファイルが切り詰められたか、間に書かれたかである。大きさを調べ直して見分け、
 * 切り詰められていれば末尾へ戻す。戻さないと、間が NUL で埋まる。
 */
static int advance_to_end(HANDLE h) {
    LARGE_INTEGER size, pos;
    if (!GetFileSizeEx(h, &size) || !wzsh_query_file_position(h, &pos)) return 0;
    if (pos.QuadPart > size.QuadPart) {
        if (!GetFileSizeEx(h, &size)) return 0;
        if (pos.QuadPart <= size.QuadPart) return 1;
    }
    return pos.QuadPart == size.QuadPart || SetFilePointerEx(h, size, NULL, FILE_BEGIN);
}

static void give(HANDLE writable, int at_end, uint64_t *slot) {
    if (writable && (!at_end || advance_to_end(writable))) *slot = (uint64_t)(uintptr_t)writable;
}

/* `>>o 2>>o` のように別々に開いた同じファイルでは、位置が 1 つになるよう標準出力の控えを両方に使う */
static HANDLE stderr_writable(void) {
    HANDLE out = g_fd_meta[1].append_writable, err = g_fd_meta[2].append_writable;
    return out && err && same_file(out, err) ? out : err;
}

/* 起動要求の標準出力と標準エラー出力を、MSYS / Cygwin 製が書き込めるハンドルにする */
void wzsh_append_give_to_msys(wzsh_broker_req_hdr_t *hdr) {
    give(g_fd_meta[1].append_writable, 1, &hdr->h_stdout);
    give(stderr_writable(), 1, &hdr->h_stderr);
}

/*
 * 起動要求の追記の FD を、子の zsh が控えとして受け継げるハンドルにする。FD 0 からは書かないため対象外とする。
 * 名前が zsh.exe でも、古い版や MSYS 製は控えの仕組みを知らない。先頭を上書きさせないよう、位置を末尾に合わせておく。
 */
void wzsh_append_give_to_shell(wzsh_broker_req_hdr_t *hdr, int is_self) {
    give(g_fd_meta[1].append_writable, !is_self, &hdr->h_stdout);
    give(stderr_writable(), !is_self, &hdr->h_stderr);
    for (uint32_t i = 0; i < hdr->extra_handle_count; i++) {
        give(g_fd_meta[hdr->extra_fds[i]].append_writable, !is_self, &hdr->extra_handles[i]);
    }
}
