/*
 * shim_watch.c - フォルダの変更監視 (zsh/win/watch の実体)
 *
 * 監視はクローンした専用の子プロセスが行い、結果を名前付きパイプへ書く。zsh が受け取る FD は普通のパイプで
 * あるため、select / poll / read とサブシェルへの継承が、そのまま働く。
 * zsh 本体の中で ReadDirectoryChangesW を待つ方式は採らない。受信中のバッファは fork の写し取りの対象になり、
 * fork のたびに変更の記録を失うためである。
 * パイプの読み手がすべて閉じる (終了を含む) と、子プロセスも終了する。
 */
#include "winzsh_internal.h"
#include "winzsh_watch.h"

#define NOTIFY_BYTES     65536  /* ネットワーク上のフォルダで許される上限 */
#define BATCH_MAX        4096   /* これを超えてたまった変更は、個別に伝えず overflow とする */
#define SETTLE_LIMIT     10     /* 変更が続く間も、待ち時間のこの倍数で必ず伝える */
#define READY_TIMEOUT_MS 10000

typedef struct {
    HANDLE dir;
    OVERLAPPED ov;
    BYTE *notify;
    const char *shown;
    wchar_t full[WZSH_PATH_CHARS];
    char *renamed_from;             /* 対になる新しい名前を待っている、改名前の名前 */
} watched_dir_t;

typedef struct {
    const char *kind;
    char *path;
    char *old_path;
    wchar_t *file;                  /* 書き込みの続きを調べるファイル。調べないものは NULL */
    uint32_t hash;
} watch_event_t;

typedef struct {
    const wzsh_watch_spec_t *spec;
    watched_dir_t dirs[WZSH_WATCH_MAX_DIRS];
    int live;
    HANDLE pipe;
    OVERLAPPED write_ov, hangup_ov;
    char *out;                      /* 書き込み中の内容。NULL なら書き込みは無い */
    watch_event_t batch[BATCH_MAX];
    int count;
    ULONGLONG first_tick, last_tick;
} watcher_t;

static const char KIND_CREATE[] = "create";
static const char KIND_DELETE[] = "delete";
static const char KIND_MODIFY[] = "modify";
static const char KIND_RENAME[] = "rename";
static const char KIND_OVERFLOW[] = "overflow";
static const char KIND_GONE[] = "gone";

/* --- たまった変更の一覧 --- */

static uint32_t hash_text(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

/* 「フォルダ/相対パス」を作る。戻り値は free() で解放する */
static char *join_path(const char *dir, const char *relative) {
    size_t n = strlen(dir);
    char *out = (char *)malloc(n + strlen(relative) + 2);
    if (!out) wzsh_exit(1);
    int slash = n > 0 && dir[n - 1] == '/';
    sprintf(out, "%s%s%s", dir, slash || !*relative ? "" : "/", relative);
    return out;
}

static void free_event(watch_event_t *e) {
    free(e->path);
    free(e->old_path);
    free(e->file);
}

static void clear_batch(watcher_t *w) {
    for (int i = 0; i < w->count; i++) free_event(&w->batch[i]);
    w->count = 0;
}

/* path がフォルダ dir の下にあるか */
static int is_below(const char *dir, const char *path) {
    size_t n = strlen(dir);
    return n && strncmp(path, dir, n) == 0 && path[n] == '/';
}

/*
 * 記録 e を境に、path の指すものが別のファイルに変わったか。改名で空いた名前と、改名や削除で
 * 中身ごと入れ替わったフォルダの下にあるものが当たる。
 */
static int was_replaced(const watch_event_t *e, const char *path) {
    if (e->old_path && (strcmp(e->old_path, path) == 0 || is_below(e->old_path, path))) return 1;
    return (e->kind == KIND_DELETE || e->kind == KIND_RENAME) && is_below(e->path, path);
}

/* 同じパスの直前の記録から分かる変更であれば 1 を返す */
static int is_redundant(const watcher_t *w, const char *kind, const char *path, uint32_t hash) {
    for (int i = w->count - 1; i >= 0; i--) {
        const watch_event_t *e = &w->batch[i];
        if (was_replaced(e, path)) return 0;
        if (e->hash != hash || strcmp(e->path, path) != 0) continue;
        if (kind == KIND_MODIFY) return e->kind != KIND_DELETE;
        return e->kind == kind && kind != KIND_RENAME;
    }
    return 0;
}

/* 記録を加える。path と old_path の所有権は一覧へ移る。file は写しを作る */
static void push_event(watcher_t *w, const char *kind, char *path, char *old_path, const wchar_t *file) {
    uint32_t hash = hash_text(path);
    w->last_tick = GetTickCount64();
    if (w->count == 0) w->first_tick = w->last_tick;
    if (is_redundant(w, kind, path, hash)) {
        free(path);
        free(old_path);
        return;
    }
    watch_event_t *e = &w->batch[w->count++];
    e->kind = kind;
    e->path = path;
    e->old_path = old_path;
    e->file = file ? _wcsdup(file) : NULL;
    e->hash = hash;
}

/* 個別の変更を伝えられなくなったことを、フォルダ単位で記録する。監視の終わったフォルダの記録は残す */
static void push_overflow(watcher_t *w) {
    int kept = 0;
    for (int i = 0; i < w->count; i++) {
        if (w->batch[i].kind == KIND_GONE) {
            w->batch[kept++] = w->batch[i];
        } else {
            free_event(&w->batch[i]);
        }
    }
    w->count = kept;
    for (int i = 0; i < w->spec->count; i++) {
        if (w->dirs[i].dir) push_event(w, KIND_OVERFLOW, join_path(w->dirs[i].shown, ""), NULL, NULL);
    }
}

/* 絞り込みを通った変更だけを記録する。改名は、前後どちらかの名前が通ればよい */
static void add_event(watcher_t *w, const watched_dir_t *d, unsigned bit, const char *kind,
                      const char *name, const char *old_name, const wchar_t *file) {
    int (*accept)(const char *) = w->spec->accept;
    if (!(w->spec->kinds & bit)) return;
    if (accept && !accept(name) && !(old_name && accept(old_name))) return;
    /* フォルダごとの gone と overflow を置く余地を残す */
    if (w->count >= BATCH_MAX - 2 * WZSH_WATCH_MAX_DIRS) {
        push_overflow(w);
        return;
    }
    push_event(w, kind, join_path(d->shown, name), old_name ? join_path(d->shown, old_name) : NULL, file);
}

/* --- 変更通知の受信 --- */

/* 監視プロセスは作業フォルダを手放しているため、絶対パスにする。戻り値は free() で解放する */
static wchar_t *full_path(const watched_dir_t *d, const wchar_t *name) {
    size_t n = wcslen(d->full) + wcslen(name) + 2;
    wchar_t *path = (wchar_t *)malloc(n * sizeof(wchar_t));
    if (!path) wzsh_exit(1);
    _snwprintf(path, n, L"%ls\\%ls", d->full, name);
    return path;
}

/* 中の項目が増減しただけのフォルダは、変更として数えない */
static int is_directory(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* 新しい名前の現れなかった改名は、監視範囲の外へ出たものとして削除に数える */
static void settle_rename(watcher_t *w, watched_dir_t *d) {
    if (!d->renamed_from) return;
    add_event(w, d, WZSH_WATCH_DELETE, KIND_DELETE, d->renamed_from, NULL, NULL);
    free(d->renamed_from);
    d->renamed_from = NULL;
}

static void add_renamed(watcher_t *w, watched_dir_t *d, const char *name, const wchar_t *file) {
    if (d->renamed_from) {
        add_event(w, d, WZSH_WATCH_RENAME, KIND_RENAME, name, d->renamed_from, file);
    } else {
        add_event(w, d, WZSH_WATCH_CREATE, KIND_CREATE, name, NULL, file);
    }
    free(d->renamed_from);
    d->renamed_from = NULL;
}

/* 通知 1 件を記録へ変える */
static void take_notification(watcher_t *w, watched_dir_t *d, const FILE_NOTIFY_INFORMATION *info) {
    size_t len = info->FileNameLength / sizeof(wchar_t);
    wchar_t *wide = (wchar_t *)calloc(len + 1, sizeof(wchar_t));
    if (!wide) wzsh_exit(1);
    memcpy(wide, info->FileName, len * sizeof(wchar_t));
    wchar_t *file = full_path(d, wide);
    int is_dir = info->Action == FILE_ACTION_MODIFIED && is_directory(file);
    wzsh_restore_names(wide);
    char *name = wzsh_wide_dup_utf8(wide);
    if (!name) wzsh_exit(1);
    wzsh_slashes_to_posix(name);

    if (info->Action != FILE_ACTION_RENAMED_NEW_NAME) settle_rename(w, d);
    switch (info->Action) {
    case FILE_ACTION_ADDED:
        add_event(w, d, WZSH_WATCH_CREATE, KIND_CREATE, name, NULL, file);
        break;
    case FILE_ACTION_REMOVED:
        add_event(w, d, WZSH_WATCH_DELETE, KIND_DELETE, name, NULL, NULL);
        break;
    case FILE_ACTION_MODIFIED:
        if (!is_dir) add_event(w, d, WZSH_WATCH_MODIFY, KIND_MODIFY, name, NULL, file);
        break;
    case FILE_ACTION_RENAMED_OLD_NAME:
        d->renamed_from = name;
        name = NULL;
        break;
    case FILE_ACTION_RENAMED_NEW_NAME:
        add_renamed(w, d, name, file);
        break;
    default:
        break;
    }
    free(name);
    free(file);
    free(wide);
}

/* 監視を続けられなくなったフォルダを外し、その旨を記録する */
static void retire_dir(watcher_t *w, watched_dir_t *d) {
    settle_rename(w, d);
    push_event(w, KIND_GONE, join_path(d->shown, ""), NULL, NULL);
    CloseHandle(d->dir);
    d->dir = NULL;
    w->live--;
}

/* 次の通知を待ち始める */
static BOOL arm_dir(const watcher_t *w, watched_dir_t *d) {
    DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
    if (w->spec->kinds & WZSH_WATCH_MODIFY) filter |= FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
    ResetEvent(d->ov.hEvent);
    return ReadDirectoryChangesW(d->dir, d->notify, NOTIFY_BYTES, w->spec->recursive, filter, NULL, &d->ov, NULL);
}

/* 届いた通知を取り込み、次を待ち始める */
static void collect_dir(watcher_t *w, watched_dir_t *d) {
    DWORD bytes = 0;
    if (!GetOverlappedResult(d->dir, &d->ov, &bytes, FALSE)) {
        DWORD err = GetLastError();
        if (err == ERROR_IO_INCOMPLETE) return;
        if (err != ERROR_NOTIFY_ENUM_DIR) {
            retire_dir(w, d);
            return;
        }
        bytes = 0;
    }
    if (bytes == 0) push_overflow(w);
    for (BYTE *p = d->notify; bytes > 0;) {
        const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)p;
        take_notification(w, d, info);
        if (info->NextEntryOffset == 0) break;
        p += info->NextEntryOffset;
    }
    if (!arm_dir(w, d)) retire_dir(w, d);
}

/* --- 結果の送出 --- */

static char *put_field(char *p, const char *s) {
    size_t n = s ? strlen(s) + 1 : 1;
    memcpy(p, s ? s : "", n);
    return p + n;
}

/* たまった変更を 1 つの書き込みとしてパイプへ流し始める */
static void send_batch(watcher_t *w) {
    size_t size = sizeof(WZSH_WATCH_BATCH_END) + 2;
    for (int i = 0; i < w->count; i++) {
        const watch_event_t *e = &w->batch[i];
        size += strlen(e->kind) + strlen(e->path) + (e->old_path ? strlen(e->old_path) : 0) + 3;
    }
    char *p = w->out = (char *)malloc(size);
    if (!p) wzsh_exit(1);
    for (int i = 0; i < w->count; i++) {
        p = put_field(p, w->batch[i].kind);
        p = put_field(p, w->batch[i].path);
        p = put_field(p, w->batch[i].old_path);
    }
    p = put_field(p, WZSH_WATCH_BATCH_END);
    p = put_field(p, NULL);
    put_field(p, NULL);
    clear_batch(w);
    ResetEvent(w->write_ov.hEvent);
    if (!WriteFile(w->pipe, w->out, (DWORD)size, NULL, &w->write_ov) && GetLastError() != ERROR_IO_PENDING) wzsh_exit(0);
}

static void finish_write(watcher_t *w) {
    DWORD done = 0;
    if (!w->out) return;
    if (GetOverlappedResult(w->pipe, &w->write_ov, &done, FALSE)) {
        free(w->out);
        w->out = NULL;
    } else if (GetLastError() != ERROR_IO_INCOMPLETE) {
        wzsh_exit(0);
    }
}

/* まとめ待ちの残り時間。伝えるものが無いか、前回の書き込みが終わっていなければ無期限とする */
static DWORD time_until_send(const watcher_t *w) {
    if (w->count == 0 || w->out) return INFINITE;
    if (w->live == 0) return 0;
    ULONGLONG settle = (ULONGLONG)w->spec->settle_ms, now = GetTickCount64();
    ULONGLONG quiet = w->last_tick + settle, limit = w->first_tick + settle * SETTLE_LIMIT;
    ULONGLONG due = quiet < limit ? quiet : limit;
    return due > now ? (DWORD)(due - now) : 0;
}

/*
 * ファイルが最後に書かれてからの時間 (ミリ秒) を返す。調べられないものとフォルダは、ずっと静かなものとして扱う。
 * ネットワーク上では相手の時計が進んでいることがあるため、差の大きさだけを見る。
 */
static ULONGLONG quiet_time(const wchar_t *file) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    FILETIME now;
    if (!GetFileAttributesExW(file, GetFileExInfoStandard, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return MAXULONGLONG;
    }
    GetSystemTimePreciseAsFileTime(&now);
    LONGLONG written = (LONGLONG)info.ftLastWriteTime.dwHighDateTime << 32 | info.ftLastWriteTime.dwLowDateTime;
    LONGLONG age = ((LONGLONG)now.dwHighDateTime << 32 | now.dwLowDateTime) - written;
    return (ULONGLONG)(age < 0 ? -age : age) / 10000;
}

/*
 * 伝えようとしたファイルへの書き込みがまだ続いていれば、最後の書き込みから数えて待ち直す。
 * NTFS は、開いたままのファイルへの書き込みを、閉じられるまで通知しないことがある。通知の間隔だけを見ると、
 * 時間をかけて書かれるファイルを、書きかけのまま伝えてしまう。
 * 後から記録したものほど書き込みが続いている見込みが高いため、後ろから調べ、1 つ見つければ止める。
 */
static int postpone_for_writer(watcher_t *w) {
    ULONGLONG settle = (ULONGLONG)w->spec->settle_ms, now = GetTickCount64();
    if (w->live == 0 || now >= w->first_tick + settle * SETTLE_LIMIT) return 0;
    for (int i = w->count - 1; i >= 0; i--) {
        ULONGLONG quiet = w->batch[i].file ? quiet_time(w->batch[i].file) : settle;
        if (quiet >= settle) continue;
        w->last_tick = now - quiet;
        return 1;
    }
    return 0;
}

/* --- 監視プロセス --- */

/* 読み手の消滅を知るための、決して満たされない読み取りを出す */
static void watch_hangup(watcher_t *w) {
    static char dummy;
    if (!ReadFile(w->pipe, &dummy, 1, NULL, &w->hangup_ov) && GetLastError() != ERROR_IO_PENDING) wzsh_exit(0);
}

static void __attribute__((noreturn)) run_watcher(watcher_t *w) {
    watch_hangup(w);
    while (w->live > 0 || w->count > 0 || w->out) {
        HANDLE waits[WZSH_WATCH_MAX_DIRS + 2] = { w->hangup_ov.hEvent };
        DWORD n = 1;
        if (w->out) waits[n++] = w->write_ov.hEvent;
        for (int i = 0; i < w->spec->count; i++) {
            if (w->dirs[i].dir) waits[n++] = w->dirs[i].ov.hEvent;
        }
        if (WaitForMultipleObjects(n, waits, FALSE, time_until_send(w)) == WAIT_OBJECT_0) wzsh_exit(0);
        finish_write(w);
        for (int i = 0; i < w->spec->count; i++) {
            if (w->dirs[i].dir) collect_dir(w, &w->dirs[i]);
        }
        if (time_until_send(w) == 0 && !postpone_for_writer(w)) send_batch(w);
    }
    CloseHandle(w->pipe);
    wzsh_exit(0);
}

/*
 * 親から写し取った FD・コンソール・作業フォルダを手放す。
 * 残すと、パイプの相手に EOF が届かず、フォルダの改名も妨げる。
 */
static void detach_from_shell(void) {
    wzsh_setpgid(0, 0);
    if (wzsh_fd_has_console()) {
        wzsh_fd_release_console();
        FreeConsole();
    }
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].type != WZSH_FD_NONE) wzsh_close(fd);
    }
    /* GetSystemWindowsDirectoryW は、クローンした子に無い csrss の共有領域を読むため使えない */
    wchar_t root[4] = { g_self_exe_w[0], L':', L'\\', L'\0' };
    if (g_self_exe_w[1] == L':') SetCurrentDirectoryW(root);
}

/* 子プロセスの本体。最初の待機を始めてから準備完了を伝え、直後の変更を取りこぼさない */
static void __attribute__((noreturn)) watcher_main(watcher_t *w, HANDLE ready) {
    detach_from_shell();
    w->write_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    w->hangup_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!w->write_ov.hEvent || !w->hangup_ov.hEvent) wzsh_exit(1);
    for (int i = 0; i < w->spec->count; i++) {
        watched_dir_t *d = &w->dirs[i];
        d->ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        d->notify = (BYTE *)malloc(NOTIFY_BYTES);
        if (!d->ov.hEvent || !d->notify) wzsh_exit(1);
        if (!arm_dir(w, d)) wzsh_exit(1);
    }
    SetEvent(ready);
    CloseHandle(ready);
    run_watcher(w);
}

/* --- 監視の開始 (zsh 側) --- */

static int open_dir(watched_dir_t *d, const char *path) {
    wchar_t wide[WZSH_PATH_CHARS];
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (wzsh_path_to_win32(path, wide, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL) {
        errno = ENOTDIR;
        return -1;
    }
    HANDLE h = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    d->dir = h;
    /* GetFileInformationByHandle は使わない。共有フォルダでは、その後の最初の監視がすぐにエラーで終わる (実測) */
    FILE_BASIC_INFO info;
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &info, sizeof(info)) && !(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        errno = ENOTDIR;
        return -1;
    }
    DWORD n = GetFullPathNameW(wide, WZSH_PATH_CHARS, d->full, NULL);
    if (n == 0 || n >= WZSH_PATH_CHARS) {
        errno = ENAMETOOLONG;
        return -1;
    }
    d->shown = path;
    return 0;
}

static int open_dirs(watcher_t *w, int *failed) {
    for (int i = 0; i < w->spec->count; i++) {
        if (open_dir(&w->dirs[i], w->spec->dirs[i]) != 0) {
            *failed = i;
            return -1;
        }
        w->live++;
    }
    return 0;
}

/* 結果を流すパイプを作る。書き込み側を w->pipe に置き、読み取り側を返す */
static HANDLE create_event_pipe(watcher_t *w) {
    static LONG seq;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    wchar_t name[128];
    _snwprintf(name, 128, L"\\\\.\\pipe\\winzsh-watch-%lu-%ld-%llu", (unsigned long)g_real_pid, (long)++seq,
               (unsigned long long)GetTickCount64());
    w->pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &sa);
    if (w->pipe == INVALID_HANDLE_VALUE) {
        w->pipe = NULL;
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileW(name, GENERIC_READ, 0, &sa, OPEN_EXISTING, 0, NULL);
}

/* 監視プロセスの準備完了を待つ。先に終了した場合は 0 を返す */
static int wait_until_ready(HANDLE ready, pid_t pid) {
    HANDLE waits[2] = { ready, OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid) };
    DWORD r = WaitForMultipleObjects(waits[1] ? 2 : 1, waits, FALSE, READY_TIMEOUT_MS);
    if (waits[1]) CloseHandle(waits[1]);
    return r == WAIT_OBJECT_0;
}

/* 監視プロセスを起動し、読み取り側を FD にして返す */
static int launch_watcher(watcher_t *w, HANDLE reader) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE ready = CreateEventW(&sa, TRUE, FALSE, NULL);
    pid_t pid = ready ? wzsh_fork() : -1;
    if (pid == 0) {
        CloseHandle(reader);
        watcher_main(w, ready);
    }
    int ok = pid > 0 && wait_until_ready(ready, pid);
    if (ready) CloseHandle(ready);
    if (!ok) {
        errno = pid > 0 ? EIO : EAGAIN;
        return -1;
    }
    int fd = _open_osfhandle((intptr_t)reader, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(fd, WZSH_FD_PIPE, 1, O_RDONLY);
    g_fd_meta[fd].is_watch = 1;
    return fd;
}

int wzsh_watch_start(const wzsh_watch_spec_t *spec, int *failed) {
    *failed = -1;
    if (spec->count < 1 || spec->count > WZSH_WATCH_MAX_DIRS) {
        errno = EINVAL;
        return -1;
    }
    watcher_t *w = (watcher_t *)calloc(1, sizeof(*w));
    if (!w) return -1;
    w->spec = spec;
    int fd = -1;
    if (open_dirs(w, failed) == 0) {
        HANDLE reader = create_event_pipe(w);
        if (reader == INVALID_HANDLE_VALUE) {
            wzsh_win32_err_to_errno(GetLastError());
        } else {
            fd = launch_watcher(w, reader);
            if (fd < 0) CloseHandle(reader);
        }
    }
    int saved = errno;
    if (w->pipe) CloseHandle(w->pipe);
    for (int i = 0; i < spec->count; i++) {
        if (w->dirs[i].dir) CloseHandle(w->dirs[i].dir);
    }
    free(w);
    errno = saved;
    return fd;
}

int wzsh_is_watch_fd(int fd) {
    return fd >= 0 && fd < WZSH_MAX_FDS && g_fd_meta[fd].is_watch;
}
