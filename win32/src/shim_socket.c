/*
 * shim_socket.c - ソケット FD の読み書きと待機
 *
 * クローンした子では Winsock が動かないため、ソケットを NT のファイルハンドルとして扱う。
 * 読み書きは ReadFile / WriteFile、読み書き可能かの検査は Winsock の select() が内部で使う
 * AFD ドライバの IOCTL_AFD_POLL で行う。後者は未公開だが、libuv などが長年依存しており安定している。
 *
 * ソケットは重なり I/O を使わない種類にする。重なり I/O 用のものは、位置の指定が無い ReadFile / WriteFile を
 * 拒否するため (ERROR_INVALID_PARAMETER)、C ランタイムや外部プログラムの標準入出力として使えない。
 * その代わり、1 つの接続への I/O は 1 件ずつ順番に処理される。外部プログラムが受信を待っている間は、
 * 同じ接続への送信が進まない。zsh 自身は、ここで述べた検査で待つため、この制約を受けない。
 */
#include "winzsh_socket_rpc.h"
#include <winternl.h>

#ifndef STATUS_CANCELLED
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120L)
#endif

#define IOCTL_AFD_POLL   0x00012024
#define AFD_RECEIVE      0x0001
#define AFD_SEND         0x0004
#define AFD_DISCONNECT   0x0008     /* 相手が送信を終えた */
#define AFD_ABORT        0x0010
#define AFD_ACCEPT       0x0080
#define AFD_CONNECT_FAIL 0x0100

#define AFD_READABLE (AFD_RECEIVE | AFD_DISCONNECT | AFD_ABORT | AFD_ACCEPT | AFD_CONNECT_FAIL)
#define AFD_WRITABLE (AFD_SEND | AFD_ABORT | AFD_CONNECT_FAIL)

#define MAX_SEND 65536              /* 1 回の write() で送る上限。残りは呼び出し元が送り直す */
#define WAIT_SLICE_MS 50            /* alarm() の期限と子の終了を見に行く間隔 */

typedef struct {
    LARGE_INTEGER timeout;
    ULONG count;
    ULONG exclusive;
    HANDLE handle;
    ULONG events;
    NTSTATUS status;
} afd_poll_info_t;

/* このプロセス専用の待機手段。非継承であるため、fork した子では作り直す */
static struct { DWORD owner; HANDLE afd; HANDLE done; } s_poller;

/*
 * 検査の要求を出すための AFD のハンドルを開く。ソケット自身のハンドルに出すと、
 * 外部プログラムが受信を待っている間、検査まで順番待ちになって止まる。
 */
static HANDLE open_afd(void) {
    static wchar_t s_name[] = L"\\Device\\Afd\\winzsh";
    UNICODE_STRING name = { sizeof(s_name) - sizeof(wchar_t), sizeof(s_name), s_name };
    OBJECT_ATTRIBUTES attr;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    InitializeObjectAttributes(&attr, &name, 0, NULL, NULL);
    NTSTATUS st = NtCreateFile(&h, SYNCHRONIZE, &attr, &iosb, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                               0, NULL, 0);
    return st < 0 ? NULL : h;
}

static int ensure_poller(void) {
    if (s_poller.owner != g_real_pid) {
        s_poller.owner = g_real_pid;
        s_poller.afd = open_afd();
        s_poller.done = CreateEventW(NULL, TRUE, FALSE, NULL);
    }
    return s_poller.afd && s_poller.done;
}

/*
 * 出した検査が終わるか、シグナルが届くまで待つ。シグナルのときは検査を取り消す。
 * ハンドラは同じ待機手段を使いうるため、ここでは実行しない。
 */
static NTSTATUS finish_poll(IO_STATUS_BLOCK *iosb) {
    HANDLE waits[2] = { s_poller.done, g_my_sig_event };
    if (WaitForMultipleObjects(g_my_sig_event ? 2 : 1, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
        CancelIoEx(s_poller.afd, (OVERLAPPED *)iosb);
        WaitForSingleObject(s_poller.done, INFINITE);
    }
    return iosb->Status;
}

/*
 * ソケットの状態を timeout_ms まで待って返す。何も起きなければ 0、ソケットでなければ -1 を返す。
 * シグナルが届いたときも 0 で戻るため、呼び出し元が検査する。
 */
static int afd_poll(HANDLE h, ULONG events, DWORD timeout_ms) {
    if (!ensure_poller()) return -1;
    afd_poll_info_t info = { .count = 1, .handle = h, .events = events };
    info.timeout.QuadPart = -(LONGLONG)timeout_ms * 10000;
    IO_STATUS_BLOCK iosb = { .Status = STATUS_PENDING };
    NTSTATUS st = NtDeviceIoControlFile(s_poller.afd, s_poller.done, NULL, &iosb, &iosb, IOCTL_AFD_POLL,
                                        &info, sizeof(info), &info, sizeof(info));
    if (st == STATUS_PENDING) st = finish_poll(&iosb);
    if (st == STATUS_CANCELLED) return 0;
    if (st < 0) return -1;
    return info.count ? (int)info.events : 0;
}

/* ソケットであるか確かめる。親の zsh から継承した FD はパイプとして登録されているため、ここで種別を直す */
int wzsh_socket_adopt(int fd) {
    if (g_fd_meta[fd].type == WZSH_FD_SOCKET) return 1;
    if (g_fd_meta[fd].type != WZSH_FD_PIPE) return 0;
    HANDLE h = wzsh_fd_get_handle(fd);
    /* 別のハンドルへ問い合わせる。継承したパイプ自身への問い合わせは、他のプロセスがそのパイプで待っている間は戻らない */
    if (afd_poll(h, AFD_READABLE, 0) < 0) return 0;
    g_fd_meta[fd].type = WZSH_FD_SOCKET;
    g_fd_meta[fd].fl_flags = O_RDWR;
    return 1;
}

short wzsh_socket_probe(HANDLE h, short events) {
    ULONG want = AFD_ABORT | ((events & POLLIN) ? AFD_READABLE : 0) | ((events & POLLOUT) ? AFD_WRITABLE : 0);
    int got = afd_poll(h, want, 0);
    if (got < 0) return POLLNVAL;
    short rev = 0;
    if ((events & POLLIN) && (got & AFD_READABLE)) rev |= POLLIN;
    if ((events & POLLOUT) && (got & AFD_WRITABLE)) rev |= POLLOUT;
    if (got & AFD_ABORT) rev |= POLLHUP;
    return rev;
}

/* 状態が events のいずれかになるまで待つ。シグナルを処理したら EINTR、ノンブロッキングなら EAGAIN で戻る */
static int wait_socket(int fd, ULONG events) {
    for (;;) {
        if (wzsh_check_signals() > 0) {
            errno = EINTR;
            return -1;
        }
        int nonblock = g_fd_meta[fd].fl_flags & O_NONBLOCK;
        int got = afd_poll(wzsh_fd_get_handle(fd), events, nonblock ? 0 : WAIT_SLICE_MS);
        if (got > 0) return 0;
        if (got < 0 || nonblock) {
            errno = got < 0 ? ENOTSOCK : EAGAIN;
            return -1;
        }
    }
}

int wzsh_socket_wait_readable(int fd) {
    return wait_socket(fd, AFD_READABLE);
}

/* 読み書きの失敗を errno にする。送信側では切断を、パイプと同じく SIGPIPE と EPIPE で知らせる */
ssize_t wzsh_socket_report_failure(DWORD err, int writing) {
    switch (err) {
    case ERROR_HANDLE_EOF:
        return 0;
    case ERROR_NETNAME_DELETED:         /* 相手による強制切断 (RST) */
    case ERROR_CONNECTION_ABORTED:
    case ERROR_GRACEFUL_DISCONNECT:
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
    case ERROR_PIPE_NOT_CONNECTED:
    case ERROR_VC_DISCONNECTED:
        if (!writing) {
            errno = ECONNRESET;
            return -1;
        }
        wzsh_raise(SIGPIPE);
        errno = EPIPE;
        return -1;
    case ERROR_NOT_CONNECTED:
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_PARAMETER:       /* 接続していないソケット */
        errno = ENOTCONN;
        return -1;
    case ERROR_SEM_TIMEOUT:             /* 応答が無くなった */
        errno = ETIMEDOUT;
        return -1;
    default:
        wzsh_win32_err_to_errno(err);
        return -1;
    }
}

/* 受信する。待つのは検査の側で行い、読めると分かってから受け取る */
ssize_t wzsh_socket_read(int fd, void *buf, size_t count) {
    DWORD got = 0;
    if (wait_socket(fd, AFD_READABLE) != 0) return -1;
    if (ReadFile(wzsh_fd_get_handle(fd), buf, count > INT_MAX ? INT_MAX : (DWORD)count, &got, NULL)) return got;
    return wzsh_socket_report_failure(GetLastError(), 0);
}

/* 送信する。送信バッファが空くまでの待機も、同じく検査の側で行う */
ssize_t wzsh_socket_write(int fd, const void *buf, size_t count) {
    DWORD sent = 0;
    if (wait_socket(fd, AFD_WRITABLE) != 0) return -1;
    if (WriteFile(wzsh_fd_get_handle(fd), buf, count > MAX_SEND ? MAX_SEND : (DWORD)count, &sent, NULL)) return sent;
    return wzsh_socket_report_failure(GetLastError(), 1);
}

/*
 * fgetc() の代わり。stdio のバッファが空であれば、先に受信を待つ。
 * C ランタイムの中で待つと、シグナルも alarm() による時間切れも届かないためである。
 */
int wzsh_socket_fgetc(FILE *fp) {
    int fd = _fileno(fp);
    while (fp->_cnt <= 0 && fd >= 0 && g_fd_meta[fd].type == WZSH_FD_SOCKET) {
        if (wait_socket(fd, AFD_READABLE) == 0) break;
        if (errno != EINTR) return EOF;
    }
    return fgetc(fp);
}
