/*
 * shim_follow.c - exec ラッパが強制終了されたときに、中身の外部プログラムも終わらせる (Broker の中で動く)
 *
 * exec した zsh は、外部プログラムの終了を待つラッパとして残る。利用者から見える PID はラッパのものであり、
 * タスクマネージャーや taskkill でその PID だけを止めると、中身が残ってしまう。
 * ラッパは必ず中身より後に終わるため、中身より先に終わったなら強制終了されたと判断できる。
 *
 * Job の KILL_ON_JOB_CLOSE は使えない。Job のハンドルを持つのは Broker であり、端末を閉じて Broker が
 * 終わったときに、disown したジョブまで道連れになるためである。
 */
#include "winzsh_internal.h"

#define EXIT_BY_CONSOLE_CLOSE 0xC000013AU   /* STATUS_CONTROL_C_EXIT */

static SRWLOCK s_registering = SRWLOCK_INIT;
static volatile LONG s_active;

typedef struct {
    HANDLE wrapper;
    HANDLE child;
    HANDLE wait;
    DWORD job_key;
    int child_is_shell;
} follow_t;

static void end_child(const follow_t *f) {
    /* 中身が zsh なら、kill -9 と同じくその zsh だけを終わらせ、起動済みのジョブは残す */
    if (!f->child_is_shell && wzsh_broker_call_job_op(WZSH_BROKER_REQ_KILL, f->job_key, SIGKILL) == 0) return;
    TerminateProcess(f->child, 128 + SIGKILL);
}

static VOID CALLBACK on_wrapper_exit(PVOID param, BOOLEAN timed_out) {
    follow_t *f = (follow_t *)param;
    DWORD code = 0;
    (void)timed_out;
    GetExitCodeProcess(f->wrapper, &code);
    /* 端末を閉じたことによる終了では、中身の生死は中身自身の扱いに任せる */
    if (code != EXIT_BY_CONSOLE_CLOSE && WaitForSingleObject(f->child, 0) == WAIT_TIMEOUT) end_child(f);
    CloseHandle(f->wrapper);
    CloseHandle(f->child);
    /* 登録の途中で呼ばれることがある。f->wait が書き込まれるまで待ってから解除する */
    AcquireSRWLockExclusive(&s_registering);
    HANDLE wait = f->wait;
    ReleaseSRWLockExclusive(&s_registering);
    UnregisterWait(wait);
    free(f);
    InterlockedDecrement(&s_active);
}

/* ラッパの終了を見張る。wrapper と child の所有権を受け取る */
void wzsh_follow_wrapper(HANDLE wrapper, HANDLE child, DWORD job_key, int child_is_shell) {
    follow_t *f = (follow_t *)calloc(1, sizeof(*f));
    if (f) {
        *f = (follow_t){ wrapper, child, NULL, job_key, child_is_shell };
        InterlockedIncrement(&s_active);
        AcquireSRWLockExclusive(&s_registering);
        BOOL ok = RegisterWaitForSingleObject(&f->wait, wrapper, on_wrapper_exit, f, INFINITE, WT_EXECUTEONLYONCE);
        ReleaseSRWLockExclusive(&s_registering);
        if (ok) return;
        InterlockedDecrement(&s_active);
        free(f);
    }
    CloseHandle(wrapper);
    CloseHandle(child);
}

/*
 * Broker の終了前に、見張り中のラッパをすべて処理し終えるまで待つ。
 * 最後の zsh がラッパのまま強制終了されると、全 zsh の終了とラッパの終了が同時に伝わるためである。
 */
void wzsh_follow_drain(void) {
    enum { DRAIN_LIMIT_MS = 5000 };
    ULONGLONG deadline = GetTickCount64() + DRAIN_LIMIT_MS;
    while (s_active > 0 && GetTickCount64() < deadline) Sleep(1);
}
