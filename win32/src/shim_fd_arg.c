/*
 * shim_fd_arg.c - 外部プログラムの引数に渡した /dev/fd/N, /dev/stdin, /dev/stdout, /dev/stderr
 *
 * Windows には、既に開いている FD を名前で開き直す仕組みが無い。FD の種類ごとに、相手が開ける名前へ置き換える。
 *   ファイル        実ファイル名。Linux と同じく先頭から開き直され、元の FD の位置は動かない
 *   コンソール      CONIN$ / CONOUT$
 *   NUL             NUL
 *   パイプなど      名前付きパイプ。fork した中継役が、元の FD との間を取り次ぐ
 *   名前の無いファイル  一時ファイルへの写し。ヒアドキュメントは、開いた直後に名前が消されている
 */
#include "winzsh_internal.h"

#define RELAY_MAX 8
#define COPY_MAX 32
#define RELAY_CHUNK 65536
#define RELAY_SPIN 200          /* 読み手の次の要求を、眠らずに待つ回数 */

typedef struct {
    pid_t pid;
    int to_client;              /* 元の FD から読んで相手へ渡す向き */
} relay_t;

static relay_t s_relays[RELAY_MAX];
static int s_relay_count;
static wchar_t *s_copies[COPY_MAX];     /* 終了後に消す一時ファイル */
static int s_copy_count;
static DWORD s_copy_owner;              /* 写しを作ったプロセス。fork した中継役は、記録を受け継いでも消さない */
static const char *s_fifo_args[RELAY_MAX];  /* 代わりに開いて中継する引数 */
static int s_fifo_arg_count;
static const char *s_copy_args[COPY_MAX];   /* 一時ファイルに写してから渡すべき引数 */
static int s_copy_arg_count;

/* 引数全体が FD の名前であればその番号を、そうでなければ -1 を返す */
static int parse_fd_name(const char *arg) {
    static const char *const std_names[] = { "/dev/stdin", "/dev/stdout", "/dev/stderr" };
    for (int i = 0; i < 3; i++) if (strcmp(arg, std_names[i]) == 0) return i;
    if (strncmp(arg, "/dev/fd/", 8) != 0 || !arg[8] || strlen(arg + 8) > 4) return -1;
    if (arg[8 + strspn(arg + 8, "0123456789")] != '\0') return -1;
    int fd = atoi(arg + 8);
    return fd < WZSH_MAX_FDS ? fd : -1;
}

/* 名前を失ったファイル (開いたまま削除されたもの) であるか */
static int is_deleted_file(HANDLE h) {
    FILE_STANDARD_INFO info;
    return GetFileInformationByHandleEx(h, FileStandardInfo, &info, sizeof(info)) &&
           (info.DeletePending || info.NumberOfLinks == 0);
}

/* 開いているファイルの現在の名前を返す。戻り値は free() で解放する */
static wchar_t *name_of_file(HANDLE h, int use_backslash) {
    wchar_t buf[WZSH_PATH_CHARS];
    DWORD n = GetFinalPathNameByHandleW(h, buf, WZSH_PATH_CHARS, FILE_NAME_NORMALIZED);
    if (n == 0 || n >= WZSH_PATH_CHARS) return NULL;
    wchar_t *name = buf;
    if (wcsncmp(buf, L"\\\\?\\UNC\\", 8) == 0) {
        name = buf + 6;
        name[0] = L'\\';
    } else if (wcsncmp(buf, L"\\\\?\\", 4) == 0 && n < MAX_PATH + 4) {
        name = buf + 4;
    }
    for (wchar_t *p = name; *p && !use_backslash && wcsncmp(name, L"\\\\?\\", 4) != 0; p++) {
        if (*p == L'\\') *p = L'/';
    }
    return _wcsdup(name);
}

static int write_all(HANDLE h, const char *buf, size_t len) {
    while (len > 0) {
        DWORD done = 0;
        if (!WriteFile(h, buf, (DWORD)len, &done, NULL) || done == 0) return 0;
        buf += done;
        len -= done;
    }
    return 1;
}

/* --- 一時ファイルへの写し --- */

/* 名前の消えたファイルを先頭から読む。共有している位置を動かさないよう、読むたびに元へ戻す */
static ssize_t read_at(HANDLE h, uint64_t offset, void *buf, DWORD count) {
    LARGE_INTEGER zero = {0}, saved;
    OVERLAPPED at;
    ZeroMemory(&at, sizeof(at));
    at.Offset = (DWORD)offset;
    at.OffsetHigh = (DWORD)(offset >> 32);
    DWORD got = 0;
    if (!SetFilePointerEx(h, zero, &saved, FILE_CURRENT)) return -1;
    BOOL ok = ReadFile(h, buf, count, &got, &at);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    SetFilePointerEx(h, saved, NULL, FILE_BEGIN);
    if (ok) return (ssize_t)got;
    if (err == ERROR_HANDLE_EOF) return 0;
    wzsh_win32_err_to_errno(err);
    return -1;
}

/* FD の内容を末尾まで out へ写す */
static int copy_contents(int fd, HANDLE out) {
    static char buf[RELAY_CHUNK];
    uint64_t offset = 0;
    for (;;) {
        ssize_t n = g_fd_meta[fd].type == WZSH_FD_FILE ? read_at(wzsh_fd_get_handle(fd), offset, buf, RELAY_CHUNK)
                                                       : wzsh_read(fd, buf, RELAY_CHUNK);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return 0;
        if (n == 0) return 1;
        if (!write_all(out, buf, (size_t)n)) { errno = ENOSPC; return 0; }
        offset += (uint64_t)n;
    }
}

/*
 * FD の内容を写した一時ファイルを作り、その名前を返す。失敗すれば errno を設定して NULL を返す。
 * 写している間も、利用者から見れば起動先のプログラムが動いている。届いたシグナルをシェルが捕捉しないようにする。
 */
static wchar_t *make_copy(int fd, int use_backslash) {
    wzsh_signal_reset_caught();
    if (s_copy_count >= COPY_MAX) { errno = EMFILE; return NULL; }
    wchar_t path[MAX_PATH];
    if (!GetTempFileNameW(g_temp_dir_w, L"zfd", 0, path)) { errno = EIO; return NULL; }
    s_copies[s_copy_count++] = _wcsdup(path);
    s_copy_owner = g_real_pid;
    /* 写している途中でも消せるよう、削除を許して開く */
    HANDLE out = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (out == INVALID_HANDLE_VALUE) { wzsh_win32_err_to_errno(GetLastError()); return NULL; }
    int ok = copy_contents(fd, out);
    CloseHandle(out);
    for (wchar_t *p = path; *p && !use_backslash; p++) if (*p == L'\\') *p = L'/';
    return ok ? _wcsdup(path) : NULL;
}

/* 写しを消す。写している途中でシグナルを受けて終わるときにも、終了の処理から呼ばれる */
void wzsh_remove_arg_copies(void) {
    while (s_copy_count > 0 && s_copy_owner == g_real_pid) {
        wchar_t *path = s_copies[--s_copy_count];
        if (path) DeleteFileW(path);
        free(path);
    }
}

/* --- パイプのままでは正しく読めない引数 --- */

static void note_copy_arg(const char *arg) {
    if (arg && s_copy_arg_count < COPY_MAX) s_copy_args[s_copy_arg_count++] = arg;
}

static int must_copy(const char *arg) {
    for (int i = 0; i < s_copy_arg_count; i++) if (s_copy_args[i] == arg) return 1;
    return 0;
}

/*
 * 台本をパイプから読めない処理系。Python・bash・sh・dash は、Windows の名前付きパイプでも巻き戻しに
 * 成功したと誤認し、先頭を読み捨てて何も実行せずに成功する。node はパイプ名の解決に失敗する。
 * そこで、台本の位置にある引数だけは、末尾まで一時ファイルに写してから渡す。bash の --rcfile も同じである。
 */
static const struct {
    const wchar_t *name;
    int by_prefix;              /* python3.12.exe のように、後ろに版が付く */
    const char *no_script;      /* 台本を取らない起動にするオプション */
    const char *takes_value;    /* 次の引数を値として取るオプション */
} s_interpreters[] = {
    { L"python", 1, "cm", "WX" },
    { L"py.exe", 0, "cm", "WX" },
    { L"bash.exe", 0, "cs", "oO" },
    { L"sh.exe", 0, "cs", "oO" },
    { L"dash.exe", 0, "cs", "o" },
    { L"node.exe", 0, "ep", "rC" },
};

static int find_interpreter(const wchar_t *wapp) {
    const wchar_t *leaf = wcsrchr(wapp, L'\\');
    leaf = leaf ? leaf + 1 : wapp;
    for (size_t i = 0; i < sizeof(s_interpreters) / sizeof(s_interpreters[0]); i++) {
        const wchar_t *name = s_interpreters[i].name;
        if (s_interpreters[i].by_prefix ? _wcsnicmp(leaf, name, wcslen(name)) == 0 : _wcsicmp(leaf, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* 短いオプションの並び (-xe など) を読み、次の引数を値として取れば 1、台本を取らない起動になるなら -1 を返す */
static int scan_short_options(int k, const char *letters) {
    for (const char *p = letters; *p; p++) {
        if (strchr(s_interpreters[k].takes_value, *p)) return p[1] == '\0';
        if (strchr(s_interpreters[k].no_script, *p)) return -1;
    }
    return 0;
}

/* 起動先が上の処理系であれば、台本の位置にある引数と、設定ファイルの引数を記録する */
static void note_script_args(const wchar_t *wapp, char *const argv[]) {
    int k = find_interpreter(wapp);
    for (int i = 1; k >= 0 && argv[0] && argv[i]; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { note_copy_arg(argv[i + 1]); return; }
        if ((a[0] != '-' && a[0] != '+') || a[1] == '\0') { note_copy_arg(a); return; }
        if (a[1] == '-') {
            if (strcmp(a, "--rcfile") == 0 || strcmp(a, "--init-file") == 0) note_copy_arg(argv[++i]);
        } else {
            int next = scan_short_options(k, a + 1);
            if (next < 0) return;
            i += next;
        }
        if (!argv[i]) return;
    }
}

/*
 * git diff --no-index は、パイプの大きさ (0) だけを見て空のファイルとみなし、中身が違っても「差なし」で終わる。
 * サブコマンドの前には -C などが付くため、2 つの語の両方があるかどうかで判断する。
 */
static void note_git_diff_args(const wchar_t *wapp, char *const argv[]) {
    const wchar_t *leaf = wcsrchr(wapp, L'\\');
    int diff = 0, no_index = 0;
    if (_wcsicmp(leaf ? leaf + 1 : wapp, L"git.exe") != 0 || !argv[0]) return;
    for (int i = 1; argv[i]; i++) {
        diff |= strcmp(argv[i], "diff") == 0;
        no_index |= strcmp(argv[i], "--no-index") == 0;
    }
    for (int i = 1; diff && no_index && argv[i]; i++) if (argv[i][0] != '-') note_copy_arg(argv[i]);
}

/* 名前で渡された、プロセス置換のパイプか mkfifo の FIFO を開き、一時ファイルへ写す */
static wchar_t *copy_named_pipe(const char *path, int use_backslash) {
    int fd;
    wzsh_signal_reset_caught();
    while ((fd = wzsh_open(path, O_RDONLY | O_CLOEXEC)) < 0) if (errno != EINTR) return NULL;
    wchar_t *copy = make_copy(fd, use_backslash);
    int err = errno;
    wzsh_close(fd);
    errno = err;
    return copy;
}

/* --- 中継役 --- */

/*
 * 元の FD から相手へ流す。相手が求めた分だけを読み、余分を抱え込まない。
 * 抱え込むと、相手の終了後に同じ FD を読むコマンドへ残りが届かなくなる。
 */
static void relay_to_client(int fd, HANDLE client) {
    static char buf[RELAY_CHUNK];
    for (unsigned idle = 0;; ) {
        long wanted = wzsh_fifo_wanted_bytes(client);
        if (wanted < 0) return;
        if (wanted == 0) {
            if (idle++ < RELAY_SPIN) SwitchToThread();
            else wzsh_wait_poll_tick(idle - RELAY_SPIN);
            wzsh_check_signals();
            continue;
        }
        idle = 0;
        ssize_t n = wzsh_read(fd, buf, wanted < RELAY_CHUNK ? (size_t)wanted : RELAY_CHUNK);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || !write_all(client, buf, (size_t)n)) return;
    }
}

/* 相手が書いた内容を元の FD へ流す */
static void relay_from_client(int fd, HANDLE client) {
    static char buf[RELAY_CHUNK];
    DWORD got = 0;
    while (ReadFile(client, buf, RELAY_CHUNK, &got, NULL)) {
        for (DWORD done = 0; done < got; ) {
            ssize_t n = wzsh_write(fd, buf + done, got - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            done += (DWORD)n;
        }
    }
}

/* fifo が NULL でなければ、相手が読み始めてからその FIFO を開き、fd の代わりに使う */
static void __attribute__((noreturn)) run_relay(const char *path, int fd, int to_client, const char *fifo) {
    static const int defaults[] = { SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE, SIGTSTP, SIGCHLD };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) wzsh_signal(defaults[i], SIG_DFL);
    for (int i = 0; i < WZSH_MAX_FDS; i++) {
        if (i != fd && g_fd_meta[i].type != WZSH_FD_NONE) wzsh_close(i);
    }
    int server = wzsh_fifo_open_server(path, to_client ? O_WRONLY : O_RDONLY, 1);
    if (server < 0) wzsh_exit(1);
    HANDLE client = wzsh_fd_get_handle(server);
    while (fifo && (fd = wzsh_open(fifo, O_RDONLY | O_CLOEXEC)) < 0) {
        if (errno != EINTR) wzsh_exit(1);
    }
    if (to_client) relay_to_client(fd, client);
    else relay_from_client(fd, client);
    wzsh_exit(0);
}

/* FD の向きを決める。両方向に開かれている場合は、標準入力だけを読む側とみなす */
static int is_readable_side(int fd) {
    int acc = g_fd_meta[fd].fl_flags & O_ACCMODE;
    if (acc == O_RDWR || fd <= 2) return fd == 0 || (fd > 2 && acc == O_RDWR);
    return acc == O_RDONLY;
}

/*
 * 引数で受け取ったファイルを先頭から読むだけのプログラム。mkfifo で作った FIFO を引数に渡したとき、代わりに開いて
 * 中継する対象になる。rm や mv は FIFO そのものを扱うため、読むことが確かなプログラムに限る。
 * 検索語や出力先が FIFO と同じ名前のこともあるため、読むファイルの位置にある引数だけを対象にする。
 */
typedef struct {
    const wchar_t *names;       /* 空白で区切った名前。前後にも空白を置く */
    const char *takes_value;    /* 次の引数を値として取る短いオプション */
    const char *reads_value;    /* そのうち、値が読むファイルであるもの */
    const char *gives_script;   /* 検索語や台本を与えるオプション。空でなければ、無いときは最初の引数がそれに当たる */
    int max_files;              /* 読むファイルの数の上限。後ろに出力先が続くもの (0 = 無い) */
    int needs_copy;             /* 末尾から読むため、パイプを読めない。FIFO 以外のパイプも含めて、写しを渡す */
} reader_t;

static const reader_t s_readers[] = {
    { L" grep egrep fgrep ", "efmABCdD", "f", "ef", 0, 0 },
    { L" rg ", "efmABCgtTjMrE", "f", "ef", 0, 0 },
    { L" sed ", "efl", "f", "ef", 0, 0 },
    { L" awk gawk ", "vFfeil", "f", "fe", 0, 0 },
    { L" jq ", "fL", "f", "f", 0, 0 },
    { L" sort ", "koStT", "", "", 0, 0 },
    { L" head tail ", "ncs", "", "", 0, 0 },
    { L" cut ", "dfcb", "", "", 0, 0 },
    { L" uniq ", "fsw", "", "", 1, 0 },
    { L" xxd ", "clsogn", "", "", 1, 0 },
    { L" tac ", "s", "", "", 0, 1 },
    { L" cat wc nl paste join comm cmp diff less more od hexdump base64 md5sum sha1sum sha256sum bat ", "", "", "", 0, 0 },
};

static const reader_t *find_reader(const wchar_t *wapp) {
    wchar_t key[32];
    const wchar_t *leaf = wcsrchr(wapp, L'\\');
    leaf = leaf ? leaf + 1 : wapp;
    const wchar_t *dot = wcsrchr(leaf, L'.');
    size_t len = dot ? (size_t)(dot - leaf) : wcslen(leaf);
    if (len + 3 > sizeof(key) / sizeof(key[0])) return NULL;
    _snwprintf(key, sizeof(key) / sizeof(key[0]), L" %.*ls ", (int)len, leaf);
    _wcslwr(key);
    for (size_t i = 0; i < sizeof(s_readers) / sizeof(s_readers[0]); i++) {
        if (wcsstr(s_readers[i].names, key)) return &s_readers[i];
    }
    return NULL;
}

/* 引数が、mkfifo で作った FIFO の目印であるか */
static int names_fifo(const char *arg) {
    wchar_t wpath[WZSH_PATH_CHARS];
    int dev_fd = -1;
    return arg[0] && wzsh_path_to_win32(arg, wpath, WZSH_PATH_CHARS, &dev_fd) == WZSH_PATH_NORMAL && wzsh_is_fifo_file(wpath);
}

/* 読むファイルの位置にある引数を、写しか中継の対象として覚える */
static void note_file_arg(const reader_t *r, const char *arg) {
    if (r->needs_copy) note_copy_arg(arg);
    else if (s_fifo_arg_count < RELAY_MAX && names_fifo(arg)) s_fifo_args[s_fifo_arg_count++] = arg;
}

/* 短いオプションの並びを読む。次の引数を値として取るなら、そのオプションの文字を返す。無ければ 0 を返す */
static char scan_reader_options(const reader_t *r, const char *letters, int *has_script) {
    for (const char *p = letters; *p; p++) {
        if (strchr(r->gives_script, *p)) *has_script = 1;
        if (strchr(r->takes_value, *p)) return p[1] ? 0 : *p;
    }
    return 0;
}

/* 長いオプションを読み、値として読み飛ばす引数の数を返す */
static int scan_long_option(const reader_t *r, const char *arg, int *has_script) {
    static const char *const scripts[] = { "--regexp", "--expression", "--file", "--from-file" };
    if (strncmp(arg, "--arg", 5) == 0 || strcmp(arg, "--slurpfile") == 0 || strcmp(arg, "--rawfile") == 0) return 2;
    for (size_t i = 0; *r->gives_script && i < sizeof(scripts) / sizeof(scripts[0]); i++) {
        size_t len = strlen(scripts[i]);
        if (strncmp(arg, scripts[i], len) != 0 || (arg[len] && arg[len] != '=')) continue;
        *has_script = 1;
        return arg[len] == '\0';
    }
    return 0;
}

/* 検索語や台本を与えるオプションがあるか */
static int has_script_option(const reader_t *r, char *const argv[]) {
    int found = 0;
    for (int i = 1; argv[i] && strcmp(argv[i], "--") != 0; i++) {
        if (argv[i][0] != '-') continue;
        if (argv[i][1] == '-') scan_long_option(r, argv[i], &found);
        else scan_reader_options(r, argv[i] + 1, &found);
    }
    return found;
}

/* 起動先が読むだけのプログラムであれば、読むファイルの位置にある引数を覚える */
static void note_reader_args(const wchar_t *wapp, char *const argv[]) {
    const reader_t *r = find_reader(wapp);
    int only_files = 0, files = 0, unused = 0;
    if (!r || !argv[0]) return;
    int awaits_script = *r->gives_script && !has_script_option(r, argv);
    for (int i = 1; argv[i]; i++) {
        const char *a = argv[i];
        if (only_files || a[0] != '-' || !a[1]) {
            if (awaits_script) awaits_script = 0;
            else if (!r->max_files || files++ < r->max_files) note_file_arg(r, a);
        } else if (strcmp(a, "--") == 0) {
            only_files = 1;
        } else {
            char option = a[1] == '-' ? 0 : scan_reader_options(r, a + 1, &unused);
            int skip = a[1] == '-' ? scan_long_option(r, a, &unused) : option != 0;
            while (skip-- > 0 && argv[i + 1]) i++;
            if (option && argv[i] != a && strchr(r->reads_value, option)) note_file_arg(r, argv[i]);
        }
    }
}

/* 起動先に応じて、写しや中継を必要とする引数を記録する。引数は、後で同じポインタで渡される */
void wzsh_note_fd_args(const wchar_t *wapp, char *const argv[]) {
    s_copy_arg_count = s_fifo_arg_count = 0;
    note_script_args(wapp, argv);
    note_git_diff_args(wapp, argv);
    note_reader_args(wapp, argv);
}

static int is_noted_fifo(const char *arg) {
    for (int i = 0; i < s_fifo_arg_count; i++) if (s_fifo_args[i] == arg) return 1;
    return 0;
}

/* 中継役を起動し、相手が開く名前を返す。起動できなければ errno を設定して NULL を返す。fifo は run_relay と同じ */
static wchar_t *start_relay(int fd, const char *fifo) {
    if (s_relay_count >= RELAY_MAX) { errno = EMFILE; return NULL; }
    char path[128];
    snprintf(path, sizeof(path), "%s", wzsh_alloc_namedpipe_path());
    if (wzsh_mkfifo(path, 0600) != 0) return NULL;
    int to_client = fifo || is_readable_side(fd);
    pid_t pid = wzsh_fork();
    if (pid < 0) return NULL;
    if (pid == 0) run_relay(path, fd, to_client, fifo);
    s_relays[s_relay_count].pid = pid;
    s_relays[s_relay_count++].to_client = to_client;
    wchar_t *name = wzsh_utf8_dup_wide(path);
    for (wchar_t *p = name; p && *p; p++) if (*p == L'/') *p = L'\\';
    return name;
}

/*
 * MSYS 製は自前の /dev/fd を持つ。ただし、親が MSYS でないときに受け取れるのは FD 0 ～ 2 だけであり、
 * そこから開けるのも、名前のあるファイル・コンソール・NUL だけである。パイプは開けない (実測)。
 */
static int msys_can_open(int fd, wzsh_exe_kind_t kind) {
    if (kind == WZSH_EXE_NATIVE || fd > 2) return 0;
    wzsh_fd_type_t type = g_fd_meta[fd].type;
    if (type == WZSH_FD_FILE) return !is_deleted_file(wzsh_fd_get_handle(fd));
    return type == WZSH_FD_CONSOLE_IN || type == WZSH_FD_CONSOLE_OUT || type == WZSH_FD_DEVNULL;
}

/*
 * 引数が開いている FD の名前 (または、写しや中継が必要なパイプの名前) なら、相手が開ける名前を *out に置く (free() で解放する)。
 * 置き換えが不要なら *out は NULL のまま 0 を返す。用意できなければ errno を設定して -1 を返す。
 */
int wzsh_translate_fd_arg(const char *arg, wzsh_exe_kind_t kind, int use_backslash, wchar_t **out) {
    *out = NULL;
    int copied = must_copy(arg);
    if (copied && (strncmp(arg, WZSH_PROCSUBST_PREFIX, strlen(WZSH_PROCSUBST_PREFIX)) == 0 || names_fifo(arg))) {
        *out = copy_named_pipe(arg, use_backslash);
        return *out ? 0 : -1;
    }
    if (is_noted_fifo(arg)) {
        *out = start_relay(-1, arg);
        return *out ? 0 : -1;
    }
    int fd = parse_fd_name(arg);
    if (fd < 0 || g_fd_meta[fd].type == WZSH_FD_NONE || g_fd_meta[fd].cloexec) return 0;
    if (msys_can_open(fd, kind)) return 0;
    int deleted = g_fd_meta[fd].type == WZSH_FD_FILE && is_deleted_file(wzsh_fd_get_handle(fd));
    /* 写しへ書かせると内容が失われる。置き換えず、相手に「開けない」と報告させる */
    if (deleted && (g_fd_meta[fd].fl_flags & O_ACCMODE) != O_RDONLY) return 0;
    /*
     * MSYS 製は CONOUT$ や NUL を普通のファイル名とみなし、同じ名前のファイルを作ってしまう。
     * \\.\CONOUT$ なら書き込めるが、stat() できず、cp や sort が失敗する。
     */
    int native = kind == WZSH_EXE_NATIVE;
    errno = 0;
    switch (g_fd_meta[fd].type) {
    case WZSH_FD_CONSOLE_IN:  *out = _wcsdup(native ? L"CONIN$" : L"/dev/conin"); break;
    case WZSH_FD_CONSOLE_OUT: *out = _wcsdup(native ? L"CONOUT$" : L"/dev/conout"); break;
    case WZSH_FD_DEVNULL:     *out = _wcsdup(native ? L"NUL" : L"/dev/null"); break;
    case WZSH_FD_FILE:
        *out = deleted ? make_copy(fd, use_backslash) : name_of_file(wzsh_fd_get_handle(fd), use_backslash);
        break;
    default:
        *out = copied ? make_copy(fd, use_backslash) : start_relay(fd, NULL);
    }
    if (!*out && !errno) errno = EIO;
    return *out ? 0 : -1;
}

/*
 * 外部プログラムの終了後に、一時ファイルと中継役を片付ける。
 * 相手へ渡す側は止めてよいが、相手から受け取る側は、書かれた内容を流し終えるまで待つ。
 */
void wzsh_finish_fd_args(void) {
    wzsh_remove_arg_copies();
    if (!s_relay_count) return;
    wzsh_release_created_fifos();
    for (int i = 0; i < s_relay_count; i++) {
        int status;
        if (s_relays[i].to_client) wzsh_kill(s_relays[i].pid, SIGKILL);
        while (wzsh_waitpid(s_relays[i].pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    s_relay_count = 0;
}
