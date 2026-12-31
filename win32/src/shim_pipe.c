/*
 * shim_pipe.c - シグナルで中断できるパイプへの書き込み
 *
 * 同期パイプへの WriteFile は、読み手が読むまで戻らず、本体が 1 スレッドであるため自分では止められない。
 * そこで書き込みの完了情報 (IO_STATUS_BLOCK) のアドレスを共有メモリへ公開し、シグナルの送り手が
 * NtCancelSynchronousIoFile で取り消す。アドレスを指定するため、対象の別の入出力を巻き込むことはない。
 *
 * NPFS は、バッファに入りきらない書き込みを、残り全体が割り当て量に収まった時点で完了させる。
 * 1 回の書き込みを割り当て量以下に区切れば、取り消した書き込みは 1 バイトも読まれていない。
 * 例外は、読み手が中身を取り出している最中に取り消した場合で、読まれたのに取り消しと報告されることがある (実測)。
 * 書き直すと二重になるため、送り手は書き込みがしばらく進まないことを確かめてから取り消す。
 * 読み手が動いていれば書き込みはすぐに終わり、書き手は次に書く前に自分でシグナルに気付く。
 */
#include "winzsh_internal.h"

#define STATUS_PENDING_IO       ((NTSTATUS)0x00000103L)
#define STATUS_CANCELLED_IO     ((NTSTATUS)0xC0000120L)
#define PIPE_LOCAL_INFORMATION  24      /* FilePipeLocalInformation */
#define STALL_MS                20      /* 書き込みがこれだけ進まなければ、読み手がいないとみなして取り消す */
#define ROTATE_MS               30      /* 取り消せないまま過ぎたら、同じパイプの他の書き手を疑う */
#define GIVE_UP_MS              300

__declspec(dllimport) NTSTATUS NTAPI NtWriteFile(HANDLE file, HANDLE event, PVOID apc, PVOID apc_context,
    PVOID io_status, const void *buf, ULONG len, PLARGE_INTEGER offset, PULONG key);
__declspec(dllimport) NTSTATUS NTAPI NtCancelSynchronousIoFile(HANDLE thread, PVOID target, PVOID io_status);
__declspec(dllimport) ULONG NTAPI RtlNtStatusToDosError(NTSTATUS status);

typedef struct {
    union { NTSTATUS status; PVOID pointer; } u;
    ULONG_PTR information;
} io_status_t;

typedef struct {
    ULONG type, configuration, max_instances, current_instances;
    ULONG inbound_quota, read_data_available, outbound_quota, write_quota_available;
    ULONG state, end;
} pipe_quota_info_t;

/* シグナルの送り手に取り消しの対象として示すため、静的な領域に置く */
static io_status_t s_write_status;

/* --- 書き手 --- */

/* 配送できるシグナルが来ていないことを確かめてから書く。来ていれば取り消されたものとして扱う */
static NTSTATUS write_published(HANDLE h, const void *buf, ULONG len) {
    s_write_status.u.status = STATUS_PENDING_IO;
    s_write_status.information = 0;
    if (g_my_slot) {
        InterlockedIncrement(&g_my_slot->write_seq);
        g_my_slot->write_tid = GetCurrentThreadId();
        InterlockedExchange64((volatile LONG64 *)&g_my_slot->write_status, (LONG64)(uintptr_t)&s_write_status);
    }
    NTSTATUS st = STATUS_CANCELLED_IO;
    if (!wzsh_has_ready_signal()) {
        st = NtWriteFile(h, NULL, NULL, NULL, &s_write_status, buf, len, NULL, NULL);
        if (st == STATUS_PENDING_IO) {
            /* 起動元が非同期用に開いたハンドルでは、完了を自分で待つ (WriteFile と同じ動作) */
            WaitForSingleObject(h, INFINITE);
            st = s_write_status.u.status;
        }
    }
    if (g_my_slot) InterlockedExchange64((volatile LONG64 *)&g_my_slot->write_status, 0);
    return st;
}

static int query_quota(HANDLE h, pipe_quota_info_t *info) {
    ULONG_PTR io_status[2];
    return g_NtQueryInformationFile(h, io_status, info, sizeof(*info), PIPE_LOCAL_INFORMATION) >= 0;
}

/* 相手側がすべて閉じているか。PeekNamedPipe は、残ったデータを読み切るまで成功するため、これでしか分からない */
int wzsh_pipe_is_closing(HANDLE h) {
    enum { PIPE_STATE_CLOSING = 4 };
    pipe_quota_info_t info;
    return query_quota(h, &info) && info.state == PIPE_STATE_CLOSING;
}

/* 1 回に書ける上限を返す。パイプの割り当て量は途中で変わらないため、FD ごとに 1 度だけ調べる */
static ULONG write_unit(int fd, HANDLE h) {
    if (g_fd_meta[fd].pipe_unit) return g_fd_meta[fd].pipe_unit;
    pipe_quota_info_t info;
    ULONG quota = 0;
    if (query_quota(h, &info)) quota = info.end ? info.outbound_quota : info.inbound_quota;
    return g_fd_meta[fd].pipe_unit = quota ? quota : WZSH_PIPE_UNIT;
}

/*
 * パイプへ割り当て量以下の 1 回分を書き、書けたバイト数を返す。失敗時は -1 を返す。
 * シグナルで中断した場合は 1 バイトも書かずに 0 を返す。
 * 届いたシグナルの配送と、EPIPE のときの SIGPIPE の送出は、呼び出し元が行う。
 */
ssize_t wzsh_pipe_write_once(int fd, HANDLE h, const void *buf, size_t count) {
    ULONG unit = write_unit(fd, h);
    NTSTATUS st = write_published(h, buf, count < unit ? (ULONG)count : unit);
    if (st == STATUS_CANCELLED_IO) return 0;
    if (st >= 0) return (ssize_t)s_write_status.information;
    DWORD err = RtlNtStatusToDosError(st);
    SetLastError(err);
    wzsh_win32_err_to_errno(err);
    if (err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA || err == ERROR_PIPE_NOT_CONNECTED) errno = EPIPE;
    return -1;
}

/*
 * パイプへの write()。全量を書くまで待つ。
 * ハンドラを実行した場合は、POSIX と同じく書けた分を返し、何も書けていなければ EINTR とする。
 */
ssize_t wzsh_pipe_write(int fd, HANDLE h, const void *buf, size_t count) {
    size_t done = 0;
    /* 既に届いていたシグナルは、write() を呼ぶ前に届いたものとして扱う */
    wzsh_poll_signals_hook();
    while (done < count) {
        ssize_t n = wzsh_pipe_write_once(fd, h, (const char *)buf + done, count - done);
        if (n < 0) return done ? (ssize_t)done : -1;
        done += (size_t)n;
        if (n == 0 && wzsh_check_signals() > 0) {
            if (done) return (ssize_t)done;
            errno = EINTR;
            return -1;
        }
    }
    return (ssize_t)done;
}

/* --- シグナルの送り手 --- */

/* slot の書き込みを 1 回だけ取り消す。待ちに入った書き込みを取り消せたら 1 を返す */
static int cancel_write(const wzsh_proc_slot_t *slot) {
    PVOID target = (PVOID)(uintptr_t)slot->write_status;
    DWORD tid = slot->write_tid;
    if (!target || !tid) return 0;
    HANDLE thread = OpenThread(THREAD_TERMINATE, FALSE, tid);
    if (!thread) return 0;
    io_status_t result;
    NTSTATUS st = NtCancelSynchronousIoFile(thread, target, &result);
    CloseHandle(thread);
    return st >= 0;
}

/* 使用中の範囲にある全スロットの書き込み回数を控え、その数を返す。範囲外のスロットは領域が確保されていない */
static int snapshot_write_seqs(LONG seqs[WZSH_MAX_PROCS]) {
    int count = g_shm->procs_used;
    for (int i = 0; i < count; i++) seqs[i] = g_shm->procs[i].write_seq;
    return count;
}

/*
 * 同じパイプへ複数の zsh が書いていると、2 番目以降はファイルオブジェクトのロックを待っており、取り消せない。
 * 先に書いている側を一度取り消して順番を回す。取り消された側は、シグナルが無ければ書き直す。
 * seqs を控えてから書き込みが進んだものは、読み手が動いているため対象にしない。
 */
static void rotate_stalled_writers(const wzsh_proc_slot_t *target, const LONG *seqs, int count) {
    for (int i = 0; i < count; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        if (s != target && s->in_use && s->write_seq == seqs[i]) cancel_write(s);
    }
}

/* 保留にしたシグナルへ気付かせるため、pid がパイプへの書き込みで待っていれば中断させる */
void wzsh_interrupt_pipe_write(DWORD pid) {
    if (!g_shm) return;
    wzsh_shm_lock();
    const wzsh_proc_slot_t *slot = wzsh_shm_find_proc(pid);
    wzsh_shm_unlock();
    if (!slot || !slot->write_status) return;
    LONG seq = slot->write_seq, seqs[WZSH_MAX_PROCS];
    int count = snapshot_write_seqs(seqs);
    ULONGLONG start = GetTickCount64(), waited = 0;
    while (slot->write_status && slot->write_seq == seq && waited < GIVE_UP_MS) {
        if (waited >= STALL_MS && cancel_write(slot)) return;
        if (waited >= ROTATE_MS) rotate_stalled_writers(slot, seqs, count);
        Sleep(1);
        waited = GetTickCount64() - start;
    }
}
