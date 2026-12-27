/*
 * shim_session.c - setsid で始める、端末から切り離したセッション
 *
 * Windows には、動いているプロセスを端末から独立させる手段が無い。コンソールを使っていたプロセスは、端末が閉じられると
 * OS に終了させられる。そこで、見えない新しいコンソールを持つ zsh を起動し、目的のプログラムはその中で動かす。
 * 新しい zsh は自分の Broker とプロセス表を持ち、起動した側の zsh とは何も共有しない。
 *
 * 起動の引数: zsh.exe --winzsh-session <引き継ぐ状態> <プログラム、または -> <argv[0]> [引数...]
 */
#include "winzsh_internal.h"
#include "winzsh_tools.h"

enum { OPTION_ARGS = 3 };               /* 先頭に加わる引数の数 (オプション、状態、プログラム) */
#define RUN_SELF "-"

/* 引き継ぐ状態は、16 進数を ':' で区切って並べる: 無視するシグナル、起動した側が待つか、資源制限 */
enum { STATE_FIXED = 2, STATE_VALUES = STATE_FIXED + 2 * RLIM_NLIMITS, STATE_TEXT = STATE_VALUES * 17 + 1 };

/* --- 起動する側 --- */

int wzsh_is_own_program_path(const char *path) {
    wchar_t wide[WZSH_PATH_CHARS + 4];
    int dfd = -1;
    wzsh_path_to_win32(path, wide, WZSH_PATH_CHARS, &dfd);
    /* PATH から見つけた名前には、拡張子が付かないことがある */
    size_t len = wcslen(wide);
    if (len < 4 || _wcsicmp(wide + len - 4, L".exe") != 0) wcscpy(wide + len, L".exe");
    return wzsh_is_own_program(wide);
}

/* コマンドへ引き継ぐ、無視しているシグナル。待つ側は、取り次ぐために後から捕捉する。その前の設定を控えておく */
static uint64_t s_ignored_before_waiting;

static void format_state(char out[STATE_TEXT], int owned) {
    uint64_t values[STATE_VALUES] = { s_ignored_before_waiting };
    if (!owned && g_my_slot) values[0] = g_my_slot->ignored_sigs;
    values[1] = owned != 0;
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        struct rlimit limit;
        wzsh_getrlimit(i, &limit);
        values[STATE_FIXED + 2 * i] = limit.rlim_cur;
        values[STATE_FIXED + 2 * i + 1] = limit.rlim_max;
    }
    for (int i = 0; i < STATE_VALUES; i++) {
        out += snprintf(out, 18, i ? ":%llx" : "%llx", (unsigned long long)values[i]);
    }
}

int wzsh_session_start(const char *program, char *const argv[], int owned, wzsh_session_t *out) {
    char state[STATE_TEXT];
    int argc = 0;
    while (argv[argc]) argc++;
    /* 中身は合成したデータで、送り続ける役が要る。その役は起動した側に残せない */
    if (wzsh_is_device_type(g_fd_meta[0].type)) {
        errno = ENODEV;
        return -1;
    }
    char **full = (char **)calloc((size_t)argc + OPTION_ARGS + 2, sizeof(char *));
    if (!full) {
        errno = ENOMEM;
        return -1;
    }
    format_state(state, owned);
    full[0] = g_self_exe_posix;
    full[1] = (char *)WZSH_SESSION_OPTION;
    full[2] = state;
    full[3] = (char *)(program ? program : RUN_SELF);
    memcpy(full + 1 + OPTION_ARGS, argv, (size_t)argc * sizeof(char *));
    DWORD pid = 0;
    HANDLE process = wzsh_spawn_session(full, &pid);
    int saved = errno;
    free(full);
    errno = saved;
    if (!process) return -1;
    *out = (wzsh_session_t){ (int)pid, process };
    return 0;
}

int wzsh_session_poll(const wzsh_session_t *session, int *code) {
    DWORD exit_code = 0;
    if (WaitForSingleObject(session->process, 0) == WAIT_TIMEOUT) return 0;
    GetExitCodeProcess(session->process, &exit_code);
    *code = wzsh_exit_code_to_byte(exit_code);
    return 1;
}

int wzsh_session_signal(const wzsh_session_t *session, int sig) {
    /* 起動の途中の zsh は、まだシグナルを受け取れない。送ると、無視するはずのものでも強制終了になる */
    if (wzsh_probe_zsh_process((DWORD)session->pid) == WZSH_PROBE_NOT_ZSH) {
        errno = EAGAIN;
        return -1;
    }
    return wzsh_kill(session->pid, sig);
}

void wzsh_session_release_fds(void) {
    /* コマンドに置き換わったのと同じく、flock のロックは終わるまで持ち続ける */
    wzsh_lock_keep_for_exec();
    wzsh_close_fds_while_waiting(1);
}

void wzsh_session_mark_waiting(void) {
    if (!g_my_slot) return;
    s_ignored_before_waiting = g_my_slot->ignored_sigs;
    g_my_slot->awaits_session = 1;
}

/* --- 起動された側 --- */

/*
 * 見えないコンソールの、作成時のタイトル。後から変えられず、コンソールが無くなるまで残る。Broker は、起動した側の
 * プロセスのハンドルを継承させ、その値を後ろに付ける。PID では、相手が先に消えると終了コードを読めないためである。
 */
static int read_session_title(wchar_t out[WZSH_SESSION_TITLE_CHARS]) {
    DWORD len = GetConsoleOriginalTitleW(out, WZSH_SESSION_TITLE_CHARS);
    size_t prefix = wcslen(WZSH_SESSION_TITLE);
    return len >= prefix && len < WZSH_SESSION_TITLE_CHARS && wcsncmp(out, WZSH_SESSION_TITLE, prefix) == 0;
}

static uint64_t read_owner_handle(void) {
    wchar_t title[WZSH_SESSION_TITLE_CHARS] = L"";
    return read_session_title(title) ? _wcstoui64(title + wcslen(WZSH_SESSION_TITLE), NULL, 16) : 0;
}

static void parse_state(const char *text, wzsh_session_start_t *out) {
    uint64_t values[STATE_VALUES] = {0};
    char *end = (char *)text;
    for (int i = 0; i < STATE_VALUES; i++) {
        values[i] = _strtoui64(end, &end, 16);
        if (*end == ':') end++;
    }
    out->ignored_sigs = values[0];
    out->owner = values[1] ? read_owner_handle() : 0;
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        out->rlimits[i].rlim_cur = values[STATE_FIXED + 2 * i];
        out->rlimits[i].rlim_max = values[STATE_FIXED + 2 * i + 1];
    }
}

/* 先頭の引数が WZSH_SESSION_OPTION なら内容を読み取って取り除き、argv を <argv[0]> から始める */
int wzsh_session_take_option(int *argc, char **argv, wzsh_session_start_t *out) {
    if (*argc < 2 + OPTION_ARGS || strcmp(argv[1], WZSH_SESSION_OPTION) != 0) return 0;
    parse_state(argv[2], out);
    out->program = strcmp(argv[3], RUN_SELF) == 0 ? NULL : argv[3];
    *argc -= 1 + OPTION_ARGS;
    for (int i = 0; i <= *argc; i++) argv[i] = argv[i + 1 + OPTION_ARGS];
    return 1;
}

/*
 * 起動した側が無視していたシグナルと、資源制限を引き継ぐ。セッションを作った後、シグナルの初期化より前に呼ぶこと。
 * 緩められるソフト上限が Broker にも及ぶと、以後のプログラムすべてに課されたままになるため、Broker の起動より後にする。
 */
void wzsh_session_adopt(const wzsh_session_start_t *start) {
    if (!g_my_slot) return;
    g_my_slot->ignored_sigs = start->ignored_sigs;
    memcpy(g_my_slot->rlimits, start->rlimits, sizeof(start->rlimits));
    wzsh_limits_adopt(g_my_slot);
}

/* プログラムへ置き換わる。戻らない */
void wzsh_session_run_program(const wzsh_session_start_t *start, char **argv) {
    wzsh_execve(start->program, argv, environ);
    int err = errno;
    fprintf(stderr, "setsid: failed to execute %s: %s\n", start->program, wzsh_strerror(err));
    wzsh_exit(err == ENOENT ? 127 : 126);
}

/* --- 新しいセッションの Broker --- */

/*
 * 待っている setsid が、kill -9 ではなく、周りの道連れで終わったか。端末が閉じられた場合と、--headless の zsh などの
 * Job が閉じられた場合 (終了コードは 0 になる) である。setsid が自分から終わるのは、代表が終わった後に限られる。
 */
static int ended_with_surroundings(HANDLE owner) {
    DWORD code = 0;
    GetExitCodeProcess(owner, &code);
    return code == 0 || code == EXIT_BY_CONSOLE_EVENT;
}

/* 待っている setsid が強制終了されたら、kill -9 がコマンドに届いたものとして、代表を終わらせる */
static DWORD WINAPI watch_owner(LPVOID param) {
    enum { ROOT, OWNER };
    HANDLE *both = (HANDLE *)param;
    if (WaitForMultipleObjects(2, both, FALSE, INFINITE) == WAIT_OBJECT_0 + OWNER) {
        if (!ended_with_surroundings(both[OWNER])) TerminateProcess(both[ROOT], 128 + SIGKILL);
    }
    CloseHandle(both[ROOT]);
    CloseHandle(both[OWNER]);
    return 0;
}

static void start_watching_owner(void) {
    static HANDLE both[2];
    wzsh_shm_lock();
    wzsh_proc_slot_t *slot = wzsh_shm_find_proc(g_shm->root_pid);
    uint64_t root_start = slot ? slot->start_time : 0;
    wzsh_shm_unlock();
    /* 起動し直された Broker では、代表が既に終わり、PID が再利用されていることがある */
    if (!root_start || wzsh_process_start_time(g_shm->root_pid) != root_start) return;
    both[0] = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_DUP_HANDLE, FALSE, g_shm->root_pid);
    if (!both[0]) return;
    if (!DuplicateHandle(both[0], (HANDLE)(uintptr_t)g_shm->owner_handle, GetCurrentProcess(), &both[1], 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        CloseHandle(both[0]);
        return;
    }
    HANDLE thread = CreateThread(NULL, 0, watch_owner, both, 0, NULL);
    if (thread) CloseHandle(thread);
}

/* Broker の開始時に呼ぶ */
void wzsh_session_broker_init(void) {
    if (g_shm && g_shm->owner_handle) start_watching_owner();
}

/*
 * 今のコンソールが、setsid で始めたセッションの見えないコンソールか。間に別のプログラムを挟んで起動された zsh は、
 * 共有メモリを受け継がずに別のセッションを作る。そこでも、誰も入力できないコンソールを /dev/tty として開かないように
 * するためである。
 */
int wzsh_session_has_hidden_console(void) {
    wchar_t title[WZSH_SESSION_TITLE_CHARS] = L"";
    return read_session_title(title);
}
