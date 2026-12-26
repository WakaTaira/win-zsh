/*
 * shim_trace.c - 互換層の呼び出しの追跡ログ (strace の代わり)
 *
 * 環境変数 WINZSH_TRACE にファイル名があれば、呼び出しを 1 行ずつ追記する。書式は次のとおりである。
 *     2026-12-25T01:23:45.678901Z <PID> <操作> <項目>=<値> ...
 * 追記専用で開いたハンドルへ 1 行を 1 回の書き込みで渡すため、複数のプロセスが同時に書いても行は混ざらない。
 * 引数には秘密が含まれうるため、WINZSH_TRACE_ARGS=1 のときだけ記録する。環境変数と読み書きの中身は記録しない。
 */
#include "winzsh_internal.h"

#define LINE_CAP 8192

int g_trace_enabled;
static int s_trace_args;
static HANDLE s_trace_file = INVALID_HANDLE_VALUE;

/* --- 書式化 --- */

typedef struct {
    char text[LINE_CAP];
    size_t len;
} line_t;

static void append_format(line_t *line, const char *fmt, va_list ap) {
    size_t room = sizeof(line->text) - line->len;
    int n = vsnprintf(line->text + line->len, room, fmt, ap);
    line->len = n < 0 || (size_t)n >= room ? sizeof(line->text) - 1 : line->len + (size_t)n;
}

static void append(line_t *line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    append_format(line, fmt, ap);
    va_end(ap);
}

/* 改行などの制御文字は \xNN と書き、1 件が複数の行に分かれないようにする */
static void append_quoted(line_t *line, const char *s) {
    append(line, "\"");
    for (; *s && line->len < sizeof(line->text) - 8; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) append(line, "\\x%02x", c);
        else if (c == '"' || c == '\\') append(line, "\\%c", c);
        else line->text[line->len++] = (char)c;
    }
    line->text[line->len] = '\0';
    append(line, *s ? "\"..." : "\"");
}

static void begin_line(line_t *line, const char *event) {
    FILETIME ft;
    SYSTEMTIME st;
    struct timeval now;
    wzsh_gettimeofday(&now, NULL);
    uint64_t ticks = ((uint64_t)(uint32_t)now.tv_sec * 1000000ULL + (uint64_t)now.tv_usec) * 10ULL + 116444736000000000ULL;
    ft.dwLowDateTime = (DWORD)ticks;
    ft.dwHighDateTime = (DWORD)(ticks >> 32);
    FileTimeToSystemTime(&ft, &st);
    line->len = 0;
    append(line, "%04d-%02d-%02dT%02d:%02d:%02d.%06ldZ %lu %s", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
           st.wSecond, (long)now.tv_usec, (unsigned long)(g_my_pid ? g_my_pid : GetCurrentProcessId()), event);
}

static void write_line(line_t *line) {
    DWORD n = 0;
    if (line->len > sizeof(line->text) - 5) {
        line->len = sizeof(line->text) - 5;
        memcpy(line->text + line->len, "...", 3);
        line->len += 3;
    }
    line->text[line->len++] = '\n';
    WriteFile(s_trace_file, line->text, (DWORD)line->len, &n, NULL);
}

/* --- 記録 --- */

void wzsh_trace(const char *event, const char *fmt, ...) {
    int saved_errno = errno;
    DWORD saved_error = GetLastError();
    line_t line;
    va_list ap;
    begin_line(&line, event);
    append(&line, " ");
    va_start(ap, fmt);
    append_format(&line, fmt, ap);
    va_end(ap);
    write_line(&line);
    SetLastError(saved_error);
    errno = saved_errno;
}

/* open() のフラグのうち、動作を大きく変えるものを読める形で書く */
static void append_open_mode(line_t *line, int flags) {
    int access = flags & O_ACCMODE;
    append(line, " mode=%s", access == O_RDONLY ? "read" : access == O_WRONLY ? "write" : "read-write");
    if (flags & O_CREAT) append(line, ",create");
    if (flags & O_EXCL) append(line, ",exclusive");
    if (flags & O_TRUNC) append(line, ",truncate");
    if (flags & O_APPEND) append(line, ",append");
}

/* fd が負なら errno を理由として書く */
void wzsh_trace_open(const char *path, int flags, int fd) {
    int saved_errno = errno;
    DWORD saved_error = GetLastError();
    line_t line;
    begin_line(&line, "open");
    append(&line, " path=");
    append_quoted(&line, path ? path : "");
    append_open_mode(&line, flags);
    append(&line, " result=%d", fd);
    if (fd < 0) append(&line, " error=\"%s\"", wzsh_strerror(saved_errno));
    write_line(&line);
    SetLastError(saved_error);
    errno = saved_errno;
}

/* 実行できるファイルかどうかを調べるために、先頭を読んだファイルを書く */
void wzsh_trace_read_head(const wchar_t *wpath) {
    char path[WZSH_PATH_BYTES] = "";    /* 呼び出し元の上限 WZSH_PATH_CHARS 文字が、UTF-8 で収まる大きさ */
    line_t line;
    wzsh_wide_to_utf8(wpath, path, sizeof(path));
    begin_line(&line, "read-head");
    append(&line, " path=");
    append_quoted(&line, path);
    write_line(&line);
}

void wzsh_trace_exec(const char *path, char *const argv[]) {
    line_t line;
    int argc = 0;
    while (argv && argv[argc]) argc++;
    begin_line(&line, "exec");
    append(&line, " path=");
    append_quoted(&line, path ? path : "");
    append(&line, " argc=%d", argc);
    for (int i = 0; s_trace_args && i < argc; i++) {
        append(&line, i ? "," : " argv=");
        append_quoted(&line, argv[i]);
    }
    write_line(&line);
}

/* シグナルの名前。無ければ番号の文字列を返す */
const char *wzsh_trace_signal_name(int sig) {
    static const struct { int sig; const char *name; } names[] = {
        { SIGHUP, "HUP" }, { SIGINT, "INT" }, { SIGQUIT, "QUIT" }, { SIGABRT, "ABRT" }, { SIGFPE, "FPE" },
        { SIGKILL, "KILL" }, { SIGUSR1, "USR1" }, { SIGSEGV, "SEGV" }, { SIGUSR2, "USR2" }, { SIGPIPE, "PIPE" },
        { SIGALRM, "ALRM" }, { SIGTERM, "TERM" }, { SIGCHLD, "CHLD" }, { SIGCONT, "CONT" }, { SIGSTOP, "STOP" },
        { SIGTSTP, "TSTP" }, { SIGTTIN, "TTIN" }, { SIGTTOU, "TTOU" }, { SIGXCPU, "XCPU" }, { SIGWINCH, "WINCH" },
    };
    static char number[16];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (names[i].sig == sig) return names[i].name;
    }
    snprintf(number, sizeof(number), "%d", sig);
    return number;
}

void wzsh_trace_wait(pid_t pid, int status) {
    if (WIFEXITED(status)) wzsh_trace("wait", "pid=%d exit=%d", (int)pid, WEXITSTATUS(status));
    else if (WIFSIGNALED(status)) wzsh_trace("wait", "pid=%d signal=%s", (int)pid, wzsh_trace_signal_name(WTERMSIG(status)));
    else if (WIFSTOPPED(status)) wzsh_trace("wait", "pid=%d stopped=%s", (int)pid, wzsh_trace_signal_name(WSTOPSIG(status)));
    else wzsh_trace("wait", "pid=%d continued", (int)pid);
}

/* --- 初期化 --- */

/*
 * 作業フォルダの異なる Broker と子孫の zsh も同じファイルへ書くよう、環境変数を絶対パスに直す。
 * utf8 は、変換前の値を受け取り、変換後の値を返す。
 */
static int resolve_trace_path(char *utf8, int utf8_cap, wchar_t full[WZSH_PATH_CHARS]) {
    wchar_t wide[WZSH_PATH_CHARS];
    if (wzsh_path_to_win32(utf8, wide, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL) return -1;
    DWORD n = GetFullPathNameW(wide, WZSH_PATH_CHARS, full, NULL);
    if (n == 0 || n >= WZSH_PATH_CHARS) return -1;
    wzsh_win32_to_posix(full, utf8, utf8_cap);
    return 0;
}

/* 起動時に 1 度だけ呼ぶ。ハンドルは fork した子へ継承させ、外部プログラムへは渡さない */
void wzsh_trace_init(void) {
    wchar_t value[WZSH_PATH_CHARS], full[WZSH_PATH_CHARS], args[4];
    char path[WZSH_PATH_BYTES];
    DWORD n = GetEnvironmentVariableW(L"WINZSH_TRACE", value, WZSH_PATH_CHARS);
    if (n == 0) return;
    if (n < WZSH_PATH_CHARS) {
        wzsh_wide_to_utf8(value, path, sizeof(path));
        if (resolve_trace_path(path, sizeof(path), full) == 0) {
            SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
            s_trace_file = CreateFileW(full, FILE_APPEND_DATA | SYNCHRONIZE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, OPEN_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, NULL);
        }
    }
    if (s_trace_file == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "win-zsh: cannot open the file named by WINZSH_TRACE\n");
        return;
    }
    SetEnvironmentVariableW(L"WINZSH_TRACE", full);
    if (wzsh_environ) wzsh_setenv("WINZSH_TRACE", path, 1);
    s_trace_args = GetEnvironmentVariableW(L"WINZSH_TRACE_ARGS", args, 4) == 1 && args[0] == L'1';
    g_trace_enabled = 1;
}
