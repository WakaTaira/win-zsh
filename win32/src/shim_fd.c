/*
 * shim_fd.c - 二層ファイルディスクリプタ管理 (CRT FD + wzsh_fd_meta)・パイプ・poll/select・mmap
 */
#include "winzsh_internal.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* FD から基底の Win32 HANDLE を安全に取得する */
HANDLE wzsh_fd_get_handle(int fd) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) return INVALID_HANDLE_VALUE;
    if (g_fd_meta[fd].type == WZSH_FD_NONE) {
        /* CRT が暗黙に開いた FD がある場合のフォールバック */
        intptr_t osf = _get_osfhandle(fd);
        if (osf == -1 || osf == -2) return INVALID_HANDLE_VALUE;
        return (HANDLE)osf;
    }
    intptr_t osf = _get_osfhandle(fd);
    if (osf == -1 || osf == -2) return INVALID_HANDLE_VALUE;
    return (HANDLE)osf;
}

/* FD メタデータを登録し、fork 継承のため NT ハンドルの HANDLE_FLAG_INHERIT を有効化する */
void wzsh_fd_register(int fd, wzsh_fd_type_t type, int cloexec, int fl_flags) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) return;
    ZeroMemory(&g_fd_meta[fd], sizeof(g_fd_meta[fd]));
    g_fd_meta[fd].type = type;
    g_fd_meta[fd].cloexec = cloexec ? 1 : 0;
    g_fd_meta[fd].fl_flags = fl_flags;

    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h && h != INVALID_HANDLE_VALUE) {
        SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    }
}

/*
 * コンソール系 FD の中身を複製へ差し替え、元のハンドルは開いたまま残す。
 * OS は起動時のハンドル値を記憶し、FreeConsole で閉じる。CRT に所有させておくと、FD を閉じた後に
 * 同じ値を再利用したパイプ等が、fork 先の FreeConsole で閉じられてしまう。
 */
static void reserve_original_console_handle(int fd) {
    HANDLE orig = (HANDLE)_get_osfhandle(fd), copy = NULL;
    HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, orig, self, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) return;
    int tmp = _open_osfhandle((intptr_t)copy, _O_BINARY | (fd == 0 ? _O_RDONLY : 0));
    if (tmp < 0) {
        CloseHandle(copy);
        return;
    }
    /* _dup2 が行う「旧ハンドルを閉じる」処理から元のハンドルを守る */
    SetHandleInformation(orig, HANDLE_FLAG_PROTECT_FROM_CLOSE, HANDLE_FLAG_PROTECT_FROM_CLOSE);
    _dup2(tmp, fd);
    SetHandleInformation(orig, HANDLE_FLAG_PROTECT_FROM_CLOSE, 0);
    _close(tmp);
    SetStdHandle(fd == 0 ? STD_INPUT_HANDLE : fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE,
                 (HANDLE)_get_osfhandle(fd));
}

static void replace_fd_handle(int fd, HANDLE h);

/* 追記の FD を受け継いだ場合は、FD 自身を追記専用のハンドルへ差し替える */
static void adopt_append_fd(int fd) {
    HANDLE limited = wzsh_append_adopt(fd);
    if (!limited) return;
    replace_fd_handle(fd, limited);
    if (fd == 1) SetStdHandle(STD_OUTPUT_HANDLE, wzsh_fd_get_handle(1));
    if (fd == 2) SetStdHandle(STD_ERROR_HANDLE, wzsh_fd_get_handle(2));
}

/* 起動時点で開いている FD の種別を判別して登録する */
static void register_inherited_fd(int fd) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    int access = fd == 0 ? O_RDONLY : fd <= 2 ? O_WRONLY : O_RDWR;
    DWORD mode = 0, events = 0;
    if (GetConsoleMode(h, &mode)) {
        int input = fd == 0 || (fd > 2 && GetNumberOfConsoleInputEvents(h, &events));
        if (fd <= 2) reserve_original_console_handle(fd);
        wzsh_fd_register(fd, input ? WZSH_FD_CONSOLE_IN : WZSH_FD_CONSOLE_OUT, 0, access);
    } else {
        DWORD type = GetFileType(h);
        wzsh_fd_register(fd, type == FILE_TYPE_PIPE ? WZSH_FD_PIPE : type == FILE_TYPE_CHAR ? WZSH_FD_DEVNULL : WZSH_FD_FILE,
                         0, access);
        /* ソケットもパイプと同じ種別で報告される */
        if (type == FILE_TYPE_PIPE) wzsh_socket_adopt(fd);
        if (fd != 0 && g_fd_meta[fd].type == WZSH_FD_FILE) adopt_append_fd(fd);
    }
    _setmode(fd, _O_BINARY);
}

/*
 * MSVCRT は、起動時に標準ハンドルが無いと stdin / stdout / stderr を無効な番号に固定する。
 * そのままでは後から FD を用意しても print 等の出力が捨てられるため、本来の番号へ戻す。
 */
static void bind_stdio_streams(void) {
    FILE *streams[3] = { stdin, stdout, stderr };
    for (int fd = 0; fd <= 2; fd++) {
        if (_fileno(streams[fd]) < 0) streams[fd]->_file = fd;
    }
}

/* 標準入出力 (FD 0, 1, 2) を用意し、親から引き継いだ FD を登録する */
void wzsh_fd_init_stdio(void) {
    ZeroMemory(g_fd_meta, sizeof(g_fd_meta));
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    for (int fd = 0; fd <= 2; fd++) {
        intptr_t osf = _get_osfhandle(fd);
        if (osf == -1 || osf == -2 || (HANDLE)osf == NULL) {
            /* ConPTY 配下で STARTF_USESTDHANDLES=NULL 起動された場合は CONIN$/CONOUT$ へ接続 */
            const wchar_t *dev = (fd == 0) ? L"CONIN$" : L"CONOUT$";
            HANDLE hCon = CreateFileW(dev, GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
            /* コンソールも無い場合は、後から開くファイルが 0 ～ 2 番に入らないよう NUL で埋める */
            if (hCon == INVALID_HANDLE_VALUE) {
                hCon = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
            }
            if (hCon != INVALID_HANDLE_VALUE) {
                int tmp = _open_osfhandle((intptr_t)hCon, _O_BINARY | (fd == 0 ? _O_RDONLY : 0));
                if (tmp >= 0) {
                    if (tmp != fd) { _dup2(tmp, fd); _close(tmp); }
                    if (fd == 0) SetStdHandle(STD_INPUT_HANDLE, wzsh_fd_get_handle(0));
                    if (fd == 1) SetStdHandle(STD_OUTPUT_HANDLE, wzsh_fd_get_handle(1));
                    if (fd == 2) SetStdHandle(STD_ERROR_HANDLE, wzsh_fd_get_handle(2));
                    osf = _get_osfhandle(fd);
                } else {
                    CloseHandle(hCon);
                }
            }
        }
        if (osf == -1 || osf == -2 || (HANDLE)osf == NULL) continue;
        register_inherited_fd(fd);
    }
    bind_stdio_streams();
    /* 親から番号付きで引き継いだ FD 3 以降 (CRT が起動時に復元済み) */
    for (int fd = 3; fd < WZSH_MAX_FDS; fd++) {
        if (_get_osfhandle(fd) != -1) register_inherited_fd(fd);
    }
    wzsh_fifo_adopt_write_ends();
}

/* コンソールに接続された FD を 1 つでも保持しているか判定する */
int wzsh_fd_has_console(void) {
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN || g_fd_meta[fd].type == WZSH_FD_CONSOLE_OUT) return 1;
    }
    return 0;
}

static const DWORD s_std_ids[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };

static int is_console_fd(int fd) {
    return g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN || g_fd_meta[fd].type == WZSH_FD_CONSOLE_OUT;
}

/*
 * コンソールを切り離す前に、コンソール系 FD のハンドルを閉じて標準ハンドル欄も空にする。
 * FreeConsole は OS が記憶しているハンドルを閉じるため、CRT に値を残すと無効値になる。その値が
 * 新しいハンドルへ再利用されると、張り替え時の「旧ハンドルを閉じる」処理が無関係なハンドルを閉じる。
 * 種別は g_fd_meta に残し、wzsh_fd_rebind_console_after_fork() が開き直す対象とする。
 */
void wzsh_fd_release_console(void) {
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (is_console_fd(fd)) _close(fd);
    }
    for (int fd = 0; fd <= 2; fd++) SetStdHandle(s_std_ids[fd], NULL);
}

/* 閉じてあるコンソール系 FD を、開き直さずに登録から外す */
void wzsh_fd_drop_console(void) {
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (is_console_fd(fd)) ZeroMemory(&g_fd_meta[fd], sizeof(g_fd_meta[fd]));
    }
}

/* 閉じてあるコンソール系 FD を、付け替え先のコンソールで開き直す */
static int reopen_console_fd(int fd) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    int input = g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN;
    HANDLE h = CreateFileW(input ? L"CONIN$" : L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int tmp = _open_osfhandle((intptr_t)h, _O_BINARY | (input ? _O_RDONLY : 0));
    if (tmp < 0) {
        CloseHandle(h);
        return -1;
    }
    if (tmp == fd) return 0;
    int rc = _dup2(tmp, fd);
    _close(tmp);
    if (rc == 0) SetHandleInformation((HANDLE)_get_osfhandle(fd), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    return rc;
}

/*
 * fork 後の子で AttachConsole を終えた後に、コンソール系 FD を開き直して標準ハンドル欄を実際の FD に合わせる。
 * AttachConsole が欄に置いたハンドルは閉じない。OS は値を記憶し続けて次の FreeConsole で閉じるため、
 * 空けた番号がパイプ等に再利用されると、孫プロセスでそれが閉じられてしまう。
 */
void wzsh_fd_rebind_console_after_fork(void) {
    for (int fd = 0; fd < WZSH_MAX_FDS; fd++) {
        if (is_console_fd(fd) && reopen_console_fd(fd) != 0) ZeroMemory(&g_fd_meta[fd], sizeof(g_fd_meta[fd]));
    }
    for (int fd = 0; fd <= 2; fd++) {
        HANDLE h = wzsh_fd_get_handle(fd);
        SetStdHandle(s_std_ids[fd], h == INVALID_HANDLE_VALUE ? NULL : h);
    }
}

/* 複製元の FD の登録情報を複製先へ写す */
static void copy_fd_meta(int from, int to, int cloexec) {
    wzsh_fd_meta_t meta = g_fd_meta[from];
    wzsh_fd_register(to, meta.type, cloexec, meta.fl_flags);
    meta.cloexec = cloexec ? 1 : 0;
    g_fd_meta[to] = meta;
}

/* FD の中身を別のハンドルへ差し替える。登録情報は変えない */
static void replace_fd_handle(int fd, HANDLE h) {
    int tmp = h && h != INVALID_HANDLE_VALUE ? _open_osfhandle((intptr_t)h, _O_BINARY) : -1;
    if (tmp < 0) return;
    _dup2(tmp, fd);
    _close(tmp);
    SetHandleInformation((HANDLE)_get_osfhandle(fd), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
}

/*
 * Unix の端末 FD は読み書き両用だが、Win32 では入力と出力のハンドルが別である。
 * 端末 FD が標準入出力へ複製されるとき、CRT や外部プログラムが直接使えるよう向きを合わせる。
 */
static void retarget_tty_direction(int fd) {
    wzsh_fd_type_t t = g_fd_meta[fd].type;
    int want_write = fd != 0;
    if (t == WZSH_FD_PTY_SLAVE) {
        replace_fd_handle(fd, wzsh_pty_dup_slave_handle(fd, want_write));
    } else if ((t == WZSH_FD_CONSOLE_IN && want_write) || (t == WZSH_FD_CONSOLE_OUT && !want_write)) {
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        replace_fd_handle(fd, CreateFileW(want_write ? L"CONOUT$" : L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL));
        g_fd_meta[fd].type = want_write ? WZSH_FD_CONSOLE_OUT : WZSH_FD_CONSOLE_IN;
    }
}

/* 指定番号以上の最小の空き FD スロットへ複製する (F_DUPFD 共通実装) */
static int dup_to_min_fd(int oldfd, int min_fd, int cloexec) {
    if (oldfd < 0 || oldfd >= WZSH_MAX_FDS || min_fd < 0 || min_fd >= WZSH_MAX_FDS) {
        errno = EBADF;
        return -1;
    }
    HANDLE hOrig = wzsh_fd_get_handle(oldfd);
    if (hOrig == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }

    int target = -1;
    for (int fd = min_fd; fd < WZSH_MAX_FDS; fd++) {
        if (g_fd_meta[fd].type == WZSH_FD_NONE && _get_osfhandle(fd) == -1) {
            target = fd;
            break;
        }
    }
    if (target < 0) {
        errno = EMFILE;
        return -1;
    }

    if (_dup2(oldfd, target) < 0) {
        return -1;
    }
    copy_fd_meta(oldfd, target, cloexec);
    WZSH_TRACE("dup", "from=%d to=%d", oldfd, target);
    return target;
}

int wzsh_dup(int oldfd) {
    return dup_to_min_fd(oldfd, 0, 0);
}

int wzsh_dup2(int oldfd, int newfd) {
    if (oldfd < 0 || oldfd >= WZSH_MAX_FDS || newfd < 0 || newfd >= WZSH_MAX_FDS) {
        errno = EBADF;
        return -1;
    }
    if (wzsh_fd_get_handle(oldfd) == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    if (oldfd == newfd) {
        g_fd_meta[newfd].cloexec = 0;
        return newfd;
    }
    wzsh_pty_on_close(newfd);
    wzsh_lock_on_close(newfd);
    HANDLE clip = wzsh_clipboard_before_close(newfd);
    wzsh_socket_on_close(newfd);
    if (_dup2(oldfd, newfd) < 0) {
        return -1;
    }
    wzsh_append_release(newfd);
    wzsh_fifo_release(newfd);
    copy_fd_meta(oldfd, newfd, 0);
    if (newfd <= 2) retarget_tty_direction(newfd);
    if (newfd == 0) SetStdHandle(STD_INPUT_HANDLE, wzsh_fd_get_handle(0));
    if (newfd == 1) SetStdHandle(STD_OUTPUT_HANDLE, wzsh_fd_get_handle(1));
    if (newfd == 2) SetStdHandle(STD_ERROR_HANDLE, wzsh_fd_get_handle(2));
    wzsh_clipboard_after_close(clip);
    WZSH_TRACE("dup", "from=%d to=%d", oldfd, newfd);
    return newfd;
}

int wzsh_close(int fd) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) {
        errno = EBADF;
        return -1;
    }
    if (g_fd_meta[fd].type == WZSH_FD_NONE && _get_osfhandle(fd) == -1) {
        errno = EBADF;
        return -1;
    }
    wzsh_pty_on_close(fd);
    wzsh_lock_on_close(fd);
    HANDLE clip = wzsh_clipboard_before_close(fd);
    wzsh_socket_on_close(fd);
    wzsh_append_release(fd);
    wzsh_fifo_release(fd);
    ZeroMemory(&g_fd_meta[fd], sizeof(g_fd_meta[fd]));
    int rc = _close(fd);
    WZSH_TRACE("close", "fd=%d", fd);
    wzsh_clipboard_after_close(clip);
    return rc;
}

int wzsh_pipe(int pipefd[2]) {
    if (!pipefd) {
        errno = EFAULT;
        return -1;
    }
    HANDLE hRead, hWrite;
    if (wzsh_create_pipe_pair(WZSH_PIPE_INHERIT, &hRead, &hWrite) != 0) return -1;

    int rfd = _open_osfhandle((intptr_t)hRead, _O_RDONLY | _O_BINARY);
    if (rfd < 0) {
        CloseHandle(hRead);
        CloseHandle(hWrite);
        errno = EMFILE;
        return -1;
    }
    int wfd = _open_osfhandle((intptr_t)hWrite, _O_BINARY);
    if (wfd < 0) {
        _close(rfd);
        CloseHandle(hWrite);
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(rfd, WZSH_FD_PIPE, 0, O_RDONLY);
    wzsh_fd_register(wfd, WZSH_FD_PIPE, 0, O_WRONLY);
    g_fd_meta[wfd].pipe_unit = WZSH_PIPE_UNIT;
    pipefd[0] = rfd;
    pipefd[1] = wfd;
    WZSH_TRACE("pipe", "read=%d write=%d", rfd, wfd);
    return 0;
}

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

/* 通常のファイルを開いた結果 */
typedef struct {
    HANDLE file;
    HANDLE writable;    /* 追記のときに控える、書き込み可能なハンドル (shim_append.c) */
    int created;        /* 既にあったものを開いたのではなく、新しく作った */
} opened_t;

static void close_opened(opened_t *o) {
    if (o->file != INVALID_HANDLE_VALUE) CloseHandle(o->file);
    if (o->writable) CloseHandle(o->writable);
    o->file = INVALID_HANDLE_VALUE;
    o->writable = NULL;
}

/* 以下の open_* は、成功なら 1 を返す。失敗なら 0 を返し、理由は GetLastError で分かる */

/* O_ACCMODE と O_APPEND に合わせて開く */
static int open_as(opened_t *o, const wchar_t *wpath, int flags, DWORD disp, DWORD attributes) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    int acc = flags & O_ACCMODE;
    o->writable = NULL;
    if ((flags & O_APPEND) && acc != O_RDONLY) {
        o->file = wzsh_open_for_append(wpath, acc == O_RDWR, disp, attributes, &o->writable);
    } else {
        DWORD access = (acc != O_WRONLY ? GENERIC_READ : 0) | (acc != O_RDONLY ? GENERIC_WRITE : 0);
        o->file = CreateFileW(wpath, access, SHARE_ALL, &sa, disp, attributes, NULL);
    }
    o->created = disp == CREATE_NEW || (disp == OPEN_ALWAYS && GetLastError() != ERROR_ALREADY_EXISTS);
    return o->file != INVALID_HANDLE_VALUE;
}

/*
 * O_NOFOLLOW で開く。リンクであれば、中身にも行き先にも触れずに失敗する。
 * OneDrive の未取得のファイルなど、リンクではない再解析ポイントは、そのままでは中身を読めないため、普通に開き直す。
 */
static int open_nofollow(opened_t *o, const wchar_t *wpath, int flags, DWORD disp, DWORD attributes) {
    FILE_ATTRIBUTE_TAG_INFO info;
    if (!open_as(o, wpath, flags, disp, attributes | FILE_FLAG_OPEN_REPARSE_POINT)) return 0;
    if (!GetFileInformationByHandleEx(o->file, FileAttributeTagInfo, &info, sizeof(info)) ||
        !(info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return 1;
    close_opened(o);
    if (!IsReparseTagNameSurrogate(info.ReparseTag)) return open_as(o, wpath, flags, OPEN_EXISTING, attributes);
    SetLastError(ERROR_CANT_RESOLVE_FILENAME);
    return 0;
}

/* 普通のファイルとしては開けなかったフォルダを開く。読むだけの指定でなければ、フォルダであることを理由に失敗する */
static int open_folder(opened_t *o, const wchar_t *wpath, int flags) {
    int found = (flags & O_NOFOLLOW ? open_nofollow : open_as)(o, wpath, O_RDONLY, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    if (!found || ((flags & O_ACCMODE) == O_RDONLY && !(flags & (O_CREAT | O_TRUNC)))) return found;
    close_opened(o);
    SetLastError(ERROR_DIRECTORY_NOT_SUPPORTED);
    return 0;
}

/*
 * O_EXCL で新しく作る。行き先の無いリンクも「既にある」とみなす。たどらせると、行き先の側にファイルを作ろうとする。
 * 別のプロセスがその名前を消している途中であれば、消え終わるのを待ってから作る。Linux では、消した名前はすぐに使える。
 * 普通は一瞬で終わる。相手が開いたままで終わらないときは、「アクセス拒否」で諦める。「既にある」と返すと、
 * zsh の履歴のロックが、休まずに、いつまでもやり直す。
 */
static int create_exclusive(opened_t *o, const wchar_t *wpath, int flags) {
    const ULONGLONG WAIT_MS = 2000, start = GetTickCount64();
    int (*open_new)(opened_t *, const wchar_t *, int, DWORD, DWORD) = flags & O_NOFOLLOW ? open_nofollow : open_as;
    while (!open_new(o, wpath, flags, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT)) {
        DWORD err = GetLastError();
        if (wzsh_is_being_deleted(err) && GetTickCount64() - start < WAIT_MS) {
            Sleep(10);
            continue;
        }
        /* 同じ名前のフォルダがある場合も「アクセス拒否」になる */
        int exists = err == ERROR_ACCESS_DENIED && GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES;
        SetLastError(exists ? ERROR_FILE_EXISTS : wzsh_missing_path_error(wpath, err));
        return 0;
    }
    return 1;
}

/*
 * 通常のファイルかフォルダを開く。O_TRUNC の切り詰めは、開いたものを確かめた後に truncate_opened で行う。
 * CREATE_ALWAYS は、隠し属性のファイルを拒み、拡張属性 (代替データストリーム) も消す。リンクや FIFO の目印と
 * 分かる前に、中身を消すことにもなる。
 */
static int open_regular(opened_t *o, const wchar_t *wpath, int flags) {
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return create_exclusive(o, wpath, flags);
    DWORD disp = (flags & O_CREAT) ? OPEN_ALWAYS : OPEN_EXISTING;
    if ((flags & O_NOFOLLOW ? open_nofollow : open_as)(o, wpath, flags, disp, FILE_ATTRIBUTE_NORMAL)) return 1;

    DWORD err = GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
        DWORD attr = GetFileAttributesW(wpath);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return open_folder(o, wpath, flags);
    }
    SetLastError(wzsh_missing_path_error(wpath, err));
    return 0;
}

/*
 * 開いたファイルの長さを 0 にする。空のファイルでも、更新時刻を進めるために行う。
 * 作ったばかりのファイルでは行わない。監視している側に、作成とは別の変更として伝わるためである。
 * デバイスには長さが無いため、何もしない。
 */
static int truncate_opened(const opened_t *o, int flags) {
    if (o->created || GetFileType(o->file) != FILE_TYPE_DISK) return 1;
    if ((flags & O_ACCMODE) != O_RDONLY) return SetEndOfFile(o->writable ? o->writable : o->file);
    /* 読むだけのハンドルでは切り詰められない */
    HANDLE h = ReOpenFile(o->file, GENERIC_WRITE, SHARE_ALL, 0);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BOOL ok = SetEndOfFile(h);
    DWORD err = GetLastError();
    CloseHandle(h);
    SetLastError(err);
    return ok;
}

/* 仮想デバイス・Named Pipe FIFO・FILE_SHARE_DELETE 付き通常ファイルを開く */
static int open_path(const char *pathname, int flags) {
    if (!pathname) {
        errno = EFAULT;
        return -1;
    }

    int cloexec = (flags & O_CLOEXEC) ? 1 : 0;
    int pty_fd = wzsh_pty_open(pathname, flags);
    if (pty_fd != WZSH_PTY_NOT_MINE) return pty_fd;
    int fifo_fd = wzsh_fifo_open_server(pathname, flags, cloexec);
    if (fifo_fd != WZSH_FIFO_NOT_MINE) return fifo_fd;

    int device_fd = wzsh_device_open(pathname, flags, cloexec);
    if (device_fd != WZSH_DEVICE_NOT_MINE) return device_fd;
    int clip_fd = wzsh_clipboard_open(pathname, flags, cloexec);
    if (clip_fd != WZSH_DEVICE_NOT_MINE) return clip_fd;

    wchar_t wpath[WZSH_PATH_CHARS];
    int dev_fd = -1;
    wzsh_special_path_t sp = wzsh_path_to_win32(pathname, wpath, WZSH_PATH_CHARS, &dev_fd);

    if (sp == WZSH_PATH_DEV_FD) {
        return dup_to_min_fd(dev_fd, 0, cloexec);
    }

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (sp == WZSH_PATH_DEV_NULL) {
        HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        if (hNul == INVALID_HANDLE_VALUE) {
            wzsh_win32_err_to_errno(GetLastError());
            return -1;
        }
        int fd = _open_osfhandle((intptr_t)hNul, _O_BINARY);
        if (fd < 0) { CloseHandle(hNul); errno = EMFILE; return -1; }
        wzsh_fd_register(fd, WZSH_FD_DEVNULL, cloexec, flags);
        return fd;
    }

    if (sp == WZSH_PATH_DEV_TTY) {
        int acc = flags & O_ACCMODE;
        const wchar_t *con_name = (acc == O_WRONLY) ? L"CONOUT$" : L"CONIN$";
        wzsh_fd_type_t ctype = (acc == O_WRONLY) ? WZSH_FD_CONSOLE_OUT : WZSH_FD_CONSOLE_IN;
        /* O_RDWR で /dev/tty を開いた場合 (zsh の SHTTY!): 入出力両対応のため CONIN$ を軸にし write 時に CONOUT$ へルーティング */
        HANDLE hCon = CreateFileW(con_name, GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        if (hCon == INVALID_HANDLE_VALUE) {
            errno = ENXIO;
            return -1;
        }
        int fd = _open_osfhandle((intptr_t)hCon, _O_BINARY);
        if (fd < 0) { CloseHandle(hCon); errno = EMFILE; return -1; }
        wzsh_fd_register(fd, ctype, cloexec, flags);
        return fd;
    }

    /* Named Pipe パス (//./pipe/...) へのクライアント接続オープン */
    if (wcsncmp(wpath, L"\\\\.\\pipe\\", 9) == 0) {
        /* 親プロセス自身の余剰サーバハンドルが接続枠を塞がないよう先に解放 */
        wzsh_release_pending_fifo_by_path(pathname);
        DWORD access_mask = 0;
        int acc = flags & O_ACCMODE;
        if (acc == O_RDONLY) access_mask = GENERIC_READ;
        else if (acc == O_WRONLY) access_mask = GENERIC_WRITE;
        else access_mask = GENERIC_READ | GENERIC_WRITE;

        HANDLE hCli = INVALID_HANDLE_VALUE;
        for (int retry = 0; retry < 100; retry++) {
            hCli = CreateFileW(wpath, access_mask, 0, &sa, OPEN_EXISTING, 0, NULL);
            if (hCli != INVALID_HANDLE_VALUE) break;
            DWORD err = GetLastError();
            if (err == ERROR_PIPE_BUSY) {
                WaitNamedPipeW(wpath, 50);
                continue;
            }
            if (err == ERROR_FILE_NOT_FOUND && retry < 20) {
                Sleep(10);
                continue;
            }
            break;
        }
        if (hCli == INVALID_HANDLE_VALUE) {
            wzsh_win32_err_to_errno(GetLastError());
            return -1;
        }
        int fd = _open_osfhandle((intptr_t)hCli, _O_BINARY);
        if (fd < 0) { CloseHandle(hCli); errno = EMFILE; return -1; }
        wzsh_fd_register(fd, WZSH_FD_PIPE, cloexec, flags);
        return fd;
    }

    /* 通常ファイル */
    opened_t o;
    if (!open_regular(&o, wpath, flags)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }

    LARGE_INTEGER size;
    if (GetFileSizeEx(o.file, &size) && wzsh_may_be_fifo_size((uint64_t)size.QuadPart) && wzsh_is_fifo_file(wpath)) {
        close_opened(&o);
        return wzsh_open_fifo_file(wpath, flags, cloexec);
    }
    if ((flags & O_TRUNC) && !truncate_opened(&o, flags)) {
        wzsh_win32_err_to_errno(GetLastError());
        close_opened(&o);
        return -1;
    }

    int crt_flags = _O_BINARY;
    if ((flags & O_ACCMODE) == O_RDONLY) crt_flags |= _O_RDONLY;
    /* _O_APPEND は付けない。CRT が書き込みのたびに位置を動かすようになる。ハンドルが追記専用のため、付けなくても末尾へ書かれる */

    int fd = _open_osfhandle((intptr_t)o.file, crt_flags);
    if (fd < 0) {
        close_opened(&o);
        errno = EMFILE;
        return -1;
    }
    wzsh_fd_register(fd, WZSH_FD_FILE, cloexec, flags);
    g_fd_meta[fd].append_writable = o.writable;
    return fd;
}

/* open() 実装。NTFS に権限のビットが無いため、第 3 引数の mode は使わない */
int wzsh_open(const char *pathname, int flags, ...) {
    int fd = open_path(pathname, flags);
    if (g_trace_enabled) wzsh_trace_open(pathname, flags, fd);
    return fd;
}

/* 通常の待機は 15.6ms 単位に丸められるため、短い待機に使う高分解能タイマー。非継承であるため、fork した子では作り直す */
static HANDLE tick_timer(void) {
    static HANDLE s_timer;
    static DWORD s_timer_owner;
    if (s_timer_owner != g_real_pid) {
        s_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        s_timer_owner = g_real_pid;
    }
    return s_timer;
}

/*
 * span (100ns 単位) が過ぎるか、シグナルが届くか、terminal に入力が届くまで待つ。terminal は NULL でもよい。
 * terminal のために起きたなら 1 を返す。
 */
static int wait_for_tick(int64_t span, HANDLE terminal) {
    HANDLE waits[3], timer = tick_timer();
    DWORD n = 0;
    LARGE_INTEGER due = { .QuadPart = -span };
    if (terminal) waits[n++] = terminal;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) waits[n++] = timer;
    if (g_my_sig_event) waits[n++] = g_my_sig_event;
    DWORD woke = n ? WaitForMultipleObjects(n, waits, FALSE, (DWORD)(span / 10000) + 1) : WAIT_FAILED;
    /* 閉じられた端末は待てない。間を置かずに戻ると、呼び出し元が CPU を使い続ける */
    if (woke == WAIT_FAILED) Sleep(1);
    return terminal && woke == WAIT_OBJECT_0;
}

/* 待ち始めてから idle 回目の間隔 (100ns 単位)。$(...) などを遅くしないよう短く始め、負荷を抑えるために延ばしていく */
static int64_t tick_span(unsigned idle) {
    return idle < 50 ? 2000 : idle < 100 ? 10000 : 50000;
}

/* パイプのポーリング 1 回分の待機。シグナルイベントでも起きる */
void wzsh_wait_poll_tick(unsigned idle) {
    wzsh_wait_poll_tick_or(idle, NULL);
}

/* extra が NULL でなければ、それが知らせられたときにも戻る */
void wzsh_wait_poll_tick_or(unsigned idle, HANDLE extra) {
    wait_for_tick(tick_span(idle), extra);
}

/* 相手側が閉じたことを表すエラーか。パイプの読み手には、入力の終わりとして見せる */
static int is_disconnected(DWORD err) {
    return err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_NO_DATA;
}

/*
 * パイプにデータが届くまで待ち、すぐに読める長さを返す。終わりなら 0、失敗や中断なら -1 を返す。
 * delim が負でなければ、区切りの後ろを読まずに済むよう、その次までの長さにする。buf は中身の下見に使う。
 * Peek できないハンドルでは、待たずに count を返す。ソケットだと分かれば、FD の種別を直して -1 を返す。
 */
static ssize_t wait_pipe_data(int fd, HANDLE h, char *buf, DWORD count, int delim) {
    ULONGLONG wait_start = GetTickCount64();
    for (unsigned idle = 0;; idle++) {
        wzsh_console_note_wait(wait_start);
        if (wzsh_check_signals() > 0) {
            errno = EINTR;
            return -1;
        }
        DWORD avail = 0, seen = 0;
        if (!PeekNamedPipe(h, delim >= 0 ? buf : NULL, delim >= 0 ? count : 0, &seen, &avail, NULL)) {
            if (is_disconnected(GetLastError())) return 0;
            return wzsh_socket_adopt(fd) ? -1 : (ssize_t)count;
        }
        if (avail > 0) {
            const char *end = seen ? (const char *)memchr(buf, delim, seen) : NULL;
            DWORD ready = end ? (DWORD)(end - buf) + 1 : seen ? seen : avail;
            return ready < count ? ready : count;
        }
        if (g_fd_meta[fd].fl_flags & O_NONBLOCK) {
            errno = EAGAIN;
            return -1;
        }
        wzsh_wait_poll_tick(idle);
    }
}

static ssize_t read_handle(HANDLE h, void *buf, DWORD count) {
    DWORD got = 0;
    if (ReadFile(h, buf, count, &got, NULL)) return (ssize_t)got;
    DWORD err = GetLastError();
    if (err == ERROR_HANDLE_EOF || is_disconnected(err)) return 0;
    wzsh_win32_err_to_errno(err);
    return -1;
}

static int is_pipe_type(wzsh_fd_type_t t) {
    return t == WZSH_FD_PIPE || t == WZSH_FD_FIFO_SERVER;
}

/* パイプから読む。delim の意味は wait_pipe_data() と同じ */
static ssize_t read_pipe(int fd, HANDLE h, void *buf, DWORD count, int delim) {
    ssize_t ready = wait_pipe_data(fd, h, (char *)buf, count, delim);
    if (ready < 0 && g_fd_meta[fd].type == WZSH_FD_SOCKET) return wzsh_socket_read(fd, buf, count);
    return ready > 0 ? read_handle(h, buf, (DWORD)ready) : ready;
}

ssize_t wzsh_read(int fd, void *buf, size_t count) {
    if (fd < 0 || fd >= WZSH_MAX_FDS || !buf) {
        errno = (fd < 0 || fd >= WZSH_MAX_FDS) ? EBADF : EFAULT;
        return -1;
    }
    if (count == 0) return 0;

    wzsh_fd_type_t t = g_fd_meta[fd].type;
    if (t == WZSH_FD_CONSOLE_IN) {
        return wzsh_console_read(fd, buf, count);
    }
    if (t == WZSH_FD_PTY_SLAVE) return wzsh_pty_slave_read(fd, buf, count);
    if (t == WZSH_FD_PTY_MASTER) return wzsh_pty_master_read(fd, buf, count);
    if (t == WZSH_FD_DEVNULL) {
        return 0;
    }
    if (wzsh_is_device_type(t)) return wzsh_device_read(t, buf, count);
    if (t == WZSH_FD_SOCKET) return wzsh_socket_read(fd, buf, count);

    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }

    DWORD to_read = (count > 0x7fffffff) ? 0x7fffffff : (DWORD)count;
    return is_pipe_type(t) ? read_pipe(fd, h, buf, to_read, -1) : read_handle(h, buf, to_read);
}

/* --- 組み込みの read の先読み --- */

void wzsh_readahead_init(struct wzsh_readahead *ahead, int delim) {
    ahead->delim = delim;
    ahead->pos = ahead->len = 0;
}

/* ファイルを区切りまで読む。まとめて読み、区切りの次まで位置を戻す。後に続くコマンドが、残りを続きから読めるようにする */
static ssize_t read_file_through(HANDLE h, char *buf, DWORD count, int delim) {
    ssize_t got = read_handle(h, buf, count);
    const char *end = got > 0 ? (const char *)memchr(buf, delim, (size_t)got) : NULL;
    if (!end) return got;
    ssize_t used = end + 1 - buf;
    LARGE_INTEGER back = { .QuadPart = used - got };
    if (used < got && !SetFilePointerEx(h, back, NULL, FILE_CURRENT)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return used;
}

/*
 * read(fd, c, 1) と同じ結果を返す。OS の読み取りは 1 回に 1 マイクロ秒ほどかかるため、区切りまでをまとめて読む。
 * 端末やソケットなど、先に読んだ分を戻すことも、消費せずに見ることもできないものは、1 バイトずつ読む。
 */
int wzsh_read_byte(int fd, char *c, struct wzsh_readahead *ahead) {
    if (ahead->pos == ahead->len) {
        HANDLE h = ahead->delim >= 0 ? wzsh_fd_get_handle(fd) : INVALID_HANDLE_VALUE;
        wzsh_fd_type_t t = h == INVALID_HANDLE_VALUE ? WZSH_FD_NONE : g_fd_meta[fd].type;
        ssize_t got;
        if (is_pipe_type(t)) {
            got = read_pipe(fd, h, ahead->data, sizeof(ahead->data), ahead->delim);
        } else if (t == WZSH_FD_FILE && GetFileType(h) == FILE_TYPE_DISK) {
            got = read_file_through(h, ahead->data, sizeof(ahead->data), ahead->delim);
        } else {
            return (int)wzsh_read(fd, c, 1);
        }
        if (got <= 0) return (int)got;
        ahead->pos = 0;
        ahead->len = (size_t)got;
    }
    *c = ahead->data[ahead->pos++];
    return 1;
}

/* 書き込みに使うハンドルを返す。読み書き両用で開いた FIFO だけは、読み取りとは別のハンドルになる */
HANDLE wzsh_fd_write_handle(int fd) {
    return g_fd_meta[fd].fifo_write ? g_fd_meta[fd].fifo_write : wzsh_fd_get_handle(fd);
}

ssize_t wzsh_write(int fd, const void *buf, size_t count) {
    if (fd < 0 || fd >= WZSH_MAX_FDS || (!buf && count > 0)) {
        errno = (fd < 0 || fd >= WZSH_MAX_FDS) ? EBADF : EFAULT;
        return -1;
    }
    if (count == 0) return 0;

    wzsh_fd_type_t t = g_fd_meta[fd].type;
    if (t == WZSH_FD_CONSOLE_OUT || t == WZSH_FD_CONSOLE_IN) {
        return wzsh_console_write(fd, buf, count);
    }
    if (t == WZSH_FD_PTY_SLAVE) return wzsh_pty_slave_write(fd, buf, count);
    if (t == WZSH_FD_PTY_MASTER) return wzsh_pty_master_write(fd, buf, count);
    if (t == WZSH_FD_DEVNULL) {
        return (ssize_t)count;
    }
    if (wzsh_is_device_type(t)) return wzsh_device_write(t, count);
    if (t == WZSH_FD_SOCKET) return wzsh_socket_write(fd, buf, count);

    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }

    if (t == WZSH_FD_PIPE || t == WZSH_FD_FIFO_SERVER) {
        ssize_t done = wzsh_pipe_write(fd, wzsh_fd_write_handle(fd), buf, count);
        if (done < 0 && errno == EPIPE) {
            wzsh_raise(SIGPIPE);
            errno = EPIPE;
        }
        return done;
    }

    /* 追記専用のハンドルは OS が末尾へ書く。位置を動かすと、位置を共有する MSYS 製の出力を上書きさせてしまう */
    if (t == WZSH_FD_FILE && (g_fd_meta[fd].fl_flags & O_APPEND) && !g_fd_meta[fd].append_writable) {
        LARGE_INTEGER zero = {0};
        SetFilePointerEx(h, zero, NULL, FILE_END);
    }

    DWORD to_write = (count > 0x7fffffff) ? 0x7fffffff : (DWORD)count;
    DWORD written = 0;
    if (!WriteFile(h, buf, to_write, &written, NULL)) {
        DWORD err = GetLastError();
        if (err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA || err == ERROR_PIPE_NOT_CONNECTED) {
            wzsh_raise(SIGPIPE);
            errno = EPIPE;
            return -1;
        }
        wzsh_win32_err_to_errno(err);
        return -1;
    }
    return (ssize_t)written;
}

/*
 * ファイルの現在位置を調べる。SetFilePointerEx(h, 0, &pos, FILE_CURRENT) は、調べた位置を設定し直すため、
 * 同じ位置を共有するプロセスが書いている間に呼ぶと、相手の位置を戻して出力を上書きさせる
 * (実測: 60000 行のうち 28422 行だけが残った)。
 */
BOOL wzsh_query_file_position(HANDLE h, LARGE_INTEGER *pos) {
    enum { FILE_POSITION_INFORMATION_CLASS = 14 };
    ULONG_PTR io_status[2];
    return g_NtQueryInformationFile(h, io_status, pos, sizeof(*pos), FILE_POSITION_INFORMATION_CLASS) >= 0;
}

off_t wzsh_lseek(int fd, off_t offset, int whence) {
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (g_fd_meta[fd].type == WZSH_FD_PIPE || g_fd_meta[fd].type == WZSH_FD_SOCKET ||
        g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN ||
        g_fd_meta[fd].type == WZSH_FD_CONSOLE_OUT) {
        errno = ESPIPE;
        return -1;
    }
    DWORD method = (whence == SEEK_SET) ? FILE_BEGIN :
                   (whence == SEEK_CUR) ? FILE_CURRENT : FILE_END;
    LARGE_INTEGER li, newpos;
    if (whence == SEEK_CUR && offset == 0 && wzsh_query_file_position(h, &newpos)) return (off_t)newpos.QuadPart;
    li.QuadPart = offset;
    if (!SetFilePointerEx(h, li, &newpos, method)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return (off_t)newpos.QuadPart;
}

int wzsh_ftruncate(int fd, off_t length) {
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    LARGE_INTEGER orig, target;
    LARGE_INTEGER zero = {0};
    if (!SetFilePointerEx(h, zero, &orig, FILE_CURRENT)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    target.QuadPart = length;
    if (!SetFilePointerEx(h, target, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    SetFilePointerEx(h, orig, NULL, FILE_BEGIN);
    return 0;
}

/* fcntl() 実装: F_DUPFD / FD_CLOEXEC / O_NONBLOCK / ファイルロック (LockFileEx) */
int wzsh_fcntl(int fd, int cmd, ...) {
    if (fd < 0 || fd >= WZSH_MAX_FDS || wzsh_fd_get_handle(fd) == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    va_list ap;
    va_start(ap, cmd);
    int res = -1;

    switch (cmd) {
    case F_DUPFD: {
        int min_fd = va_arg(ap, int);
        res = dup_to_min_fd(fd, min_fd, 0);
        break;
    }
    case F_DUPFD_CLOEXEC: {
        int min_fd = va_arg(ap, int);
        res = dup_to_min_fd(fd, min_fd, 1);
        break;
    }
    case F_GETFD:
        res = g_fd_meta[fd].cloexec ? FD_CLOEXEC : 0;
        break;
    case F_SETFD: {
        int arg = va_arg(ap, int);
        g_fd_meta[fd].cloexec = (arg & FD_CLOEXEC) ? 1 : 0;
        res = 0;
        break;
    }
    case F_GETFL:
        res = g_fd_meta[fd].fl_flags;
        break;
    case F_SETFL: {
        int arg = va_arg(ap, int);
        g_fd_meta[fd].fl_flags = (g_fd_meta[fd].fl_flags & O_ACCMODE) | (arg & ~O_ACCMODE);
        res = 0;
        break;
    }
    case F_GETLK: {
        struct flock *fl = va_arg(ap, struct flock *);
        if (fl) fl->l_type = F_UNLCK;
        res = 0;
        break;
    }
    case F_SETLK:
    case F_SETLKW:
        res = wzsh_fcntl_lock(fd, cmd, va_arg(ap, struct flock *));
        break;
    default:
        errno = EINVAL;
        break;
    }

    va_end(ap);
    return res;
}

/*
 * パイプの読み取り側を調べる。切断は、Linux と同じく、まだ読めるデータが残っていても、POLLIN を求められていなくても知らせる。
 * ZLE は、切断を一度見た FD の番号を、次からは events を 0 にして見張る。関数の中で閉じて開き直した FD が同じ番号に
 * なると、この知らせだけが頼りになる。
 */
static short probe_pipe(int fd, HANDLE h, short events) {
    DWORD avail = 0;
    if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) {
        if (wzsh_socket_adopt(fd)) return wzsh_socket_probe(h, events);
        return POLLHUP | (events & POLLIN);
    }
    if (avail == 0) return 0;
    return (events & POLLIN) | (wzsh_pipe_is_closing(h) ? POLLHUP : 0);
}

static short probe_pty(int fd, short events) {
    int n = wzsh_pty_readable(fd);
    if (n == 0) return 0;
    return (events & POLLIN) | (n < 0 || wzsh_pty_is_closing(fd) ? POLLHUP : 0);
}

/* 単一 FD の読み書き可能状態をノンブロッキング検査する */
static short probe_fd_events(int fd, short events) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) return POLLNVAL;
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) return POLLNVAL;

    short rev = 0;
    wzsh_fd_type_t t = g_fd_meta[fd].type;
    if (t == WZSH_FD_SOCKET) return wzsh_socket_probe(h, events);

    /* 書き込めるかだけを尋ねられたパイプは、読み取り側として調べない */
    int reading = (events & POLLIN) || events == 0;
    if (t == WZSH_FD_PTY_MASTER || t == WZSH_FD_PTY_SLAVE) {
        if (reading) rev |= probe_pty(fd, events);
    } else if (t == WZSH_FD_PIPE || t == WZSH_FD_FIFO_SERVER) {
        if (reading) rev |= probe_pipe(fd, h, events);
    } else if ((events & POLLIN) && (t != WZSH_FD_CONSOLE_IN || wzsh_console_input_ready(h))) {
        rev |= POLLIN;
    }
    if (events & POLLOUT) {
        rev |= POLLOUT;
    }
    return rev;
}

/* 端末の入力を待つなら、そのハンドルを返す。待たなければ NULL を返す */
static HANDLE polled_terminal(const struct wzsh_pollfd *fds, nfds_t nfds) {
    for (nfds_t i = 0; i < nfds; i++) {
        int fd = fds[i].fd;
        if (fd < 0 || fd >= WZSH_MAX_FDS || !(fds[i].events & POLLIN) || g_fd_meta[fd].type != WZSH_FD_CONSOLE_IN) continue;
        HANDLE h = wzsh_fd_get_handle(fd);
        return h == INVALID_HANDLE_VALUE ? NULL : h;
    }
    return NULL;
}

/* 繰り返し調べなければ変化に気付けない FD があるか。端末は入力が届いた時点で起きられ、ファイルは待つ必要がない */
static int needs_polling(const struct wzsh_pollfd *fds, nfds_t nfds) {
    for (nfds_t i = 0; i < nfds; i++) {
        int fd = fds[i].fd;
        if (fd >= 0 && fd < WZSH_MAX_FDS && g_fd_meta[fd].type != WZSH_FD_CONSOLE_IN) return 1;
    }
    return 0;
}

/*
 * poll() で次に調べるまでの間隔 (100ns 単位)。プロンプトで FD を見張り続けても負荷にならないよう、
 * 約 2 秒動きが無ければさらに延ばす。端末だけを待つときも、端末のクローズなどに気付けるよう時々起きる。
 */
static int64_t poll_span(unsigned idle, int polling) {
    enum { QUIET_TICKS = 500, QUIET_SPAN = 150000 };
    return polling && idle < QUIET_TICKS ? tick_span(idle) : QUIET_SPAN;
}

/* timeout_ms が負なら無期限に待つ */
static int poll_until_ready(struct wzsh_pollfd *fds, nfds_t nfds, int64_t timeout_ms, HANDLE terminal) {
    uint64_t start = wzsh_monotonic_100ns();
    int polling = needs_polling(fds, nfds), terminal_woke = 0;
    for (unsigned idle = 0;; idle++) {
        /* 待たずに調べるだけなら、Linux と同じく中断とは扱わない。本家の ztcp -t と zsocket -t は、中断をエラーとみなす */
        if (wzsh_check_signals() > 0 && timeout_ms != 0) {
            errno = EINTR;
            return -1;
        }

        int ready_count = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            short r = probe_fd_events(fds[i].fd, fds[i].events);
            fds[i].revents = r;
            if (r != 0) ready_count++;
        }
        if (ready_count > 0 || timeout_ms == 0) {
            return ready_count;
        }

        if (terminal) wzsh_console_watch_modes();
        else wzsh_console_check_busy_widget();
        int64_t span = poll_span(terminal_woke ? 0 : idle, polling || terminal_woke);
        if (timeout_ms > 0) {
            int64_t left = timeout_ms * 10000 - (int64_t)(wzsh_monotonic_100ns() - start);
            if (left <= 0) return 0;
            if (left < span) span = left;
        }
        /* 起きても読めるものが無かった端末は、続けて待たない。起き続ける端末で CPU を使い切らないためである */
        terminal_woke = wait_for_tick(span, terminal_woke ? NULL : terminal);
    }
}

static int poll_fds(struct wzsh_pollfd *fds, nfds_t nfds, int64_t timeout_ms) {
    HANDLE terminal = polled_terminal(fds, nfds);
    if (!terminal) return poll_until_ready(fds, nfds, timeout_ms, NULL);
    wzsh_console_begin_read();
    int n = poll_until_ready(fds, nfds, timeout_ms, terminal);
    wzsh_console_end_read();
    return n;
}

int wzsh_poll(struct wzsh_pollfd *fds, nfds_t nfds, int timeout) {
    return poll_fds(fds, nfds, timeout);
}

int wzsh_select(int nfds, wzsh_fd_set *readfds, wzsh_fd_set *writefds,
                wzsh_fd_set *exceptfds, struct timeval *timeout) {
    if (nfds < 0 || nfds > WZSH_FD_SETSIZE) {
        errno = EINVAL;
        return -1;
    }
    struct wzsh_pollfd pfds[WZSH_FD_SETSIZE];
    nfds_t pcnt = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (readfds && WZSH_FD_ISSET(fd, readfds)) ev |= POLLIN;
        if (writefds && WZSH_FD_ISSET(fd, writefds)) ev |= POLLOUT;
        if (exceptfds && WZSH_FD_ISSET(fd, exceptfds)) ev |= POLLPRI;
        if (ev) {
            pfds[pcnt].fd = fd;
            pfds[pcnt].events = ev;
            pfds[pcnt].revents = 0;
            pcnt++;
        }
    }

    int64_t timeout_ms = -1;
    if (timeout) {
        /* tv_sec は 32 ビットであり、そのままミリ秒に直すと約 25 日であふれる */
        timeout_ms = (int64_t)timeout->tv_sec * 1000 + (timeout->tv_usec + 999) / 1000;
        if (timeout_ms < 0) timeout_ms = 0;
    }

    int rc = poll_fds(pfds, pcnt, timeout_ms);
    if (rc < 0) return -1;

    if (readfds) WZSH_FD_ZERO(readfds);
    if (writefds) WZSH_FD_ZERO(writefds);
    if (exceptfds) WZSH_FD_ZERO(exceptfds);

    int total = 0;
    for (nfds_t i = 0; i < pcnt; i++) {
        int fd = pfds[i].fd;
        short rev = pfds[i].revents;
        if (rev & POLLNVAL) {
            errno = EBADF;
            return -1;
        }
        if (readfds && (rev & (POLLIN | POLLHUP | POLLERR))) {
            WZSH_FD_SET(fd, readfds);
            total++;
        }
        if (writefds && (rev & POLLOUT)) {
            WZSH_FD_SET(fd, writefds);
            total++;
        }
    }
    return total;
}

/*
 * 共有の書き込みマップ。Win32 のファイルマップは空のファイルに作れず、作っている間はファイルを縮められない。
 * zsh/mapfile はマップを保持したまま ftruncate() で長さを決めるため、メモリ上の写しで代用し、
 * msync() と munmap() でファイルへ書き戻す。
 */
#define SHARED_MAPS_MAX 8
static struct { void *addr; HANDLE file; int64_t offset; } s_shared_maps[SHARED_MAPS_MAX];

/* 写しとファイルの間で length バイトを転送する。FD の現在位置は変えない */
static int transfer_shared_map(HANDLE file, int64_t offset, void *buf, size_t length, int to_file) {
    LARGE_INTEGER zero = {0}, saved, pos;
    if (!SetFilePointerEx(file, zero, &saved, FILE_CURRENT)) return -1;
    int rc = 0;
    size_t done = 0;
    while (done < length) {
        DWORD chunk = (DWORD)(length - done > 0x40000000 ? 0x40000000 : length - done), n = 0;
        pos.QuadPart = offset + (int64_t)done;
        BOOL ok = SetFilePointerEx(file, pos, NULL, FILE_BEGIN) &&
                  (to_file ? WriteFile(file, (char *)buf + done, chunk, &n, NULL)
                           : ReadFile(file, (char *)buf + done, chunk, &n, NULL));
        if (!ok) rc = -1;
        if (!ok || n == 0) break;
        done += n;
    }
    SetFilePointerEx(file, saved, NULL, FILE_BEGIN);
    return rc;
}

static void *map_shared_writable(HANDLE file, size_t length, int64_t offset) {
    int i = 0;
    while (i < SHARED_MAPS_MAX && s_shared_maps[i].addr) i++;
    if (i == SHARED_MAPS_MAX) { errno = ENOMEM; return MAP_FAILED; }
    HANDLE dup = NULL;
    void *p = VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) { errno = ENOMEM; return MAP_FAILED; }
    if (!DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) ||
        transfer_shared_map(dup, offset, p, length, 0) != 0) {
        wzsh_win32_err_to_errno(GetLastError());
        if (dup) CloseHandle(dup);
        VirtualFree(p, 0, MEM_RELEASE);
        return MAP_FAILED;
    }
    s_shared_maps[i].addr = p;
    s_shared_maps[i].file = dup;
    s_shared_maps[i].offset = offset;
    return p;
}

/* 共有マップの添字を返す。該当しなければ -1 */
static int find_shared_map(const void *addr) {
    for (int i = 0; i < SHARED_MAPS_MAX; i++) {
        if (addr && s_shared_maps[i].addr == addr) return i;
    }
    return -1;
}

/* 写しをファイルへ書き戻す。POSIX と同じく、ファイルの終わりより先は書かない */
static int sync_shared_map(int i, size_t length) {
    LARGE_INTEGER size;
    if (!GetFileSizeEx(s_shared_maps[i].file, &size)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    int64_t room = size.QuadPart - s_shared_maps[i].offset;
    if (room <= 0) return 0;
    if ((uint64_t)room < length) length = (size_t)room;
    if (transfer_shared_map(s_shared_maps[i].file, s_shared_maps[i].offset, s_shared_maps[i].addr, length, 1) == 0) return 0;
    wzsh_win32_err_to_errno(GetLastError());
    return -1;
}

/* mmap / munmap / msync 実装 (VirtualAlloc + ファイルマップ対応) */
void *wzsh_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    (void)addr;
    if (length == 0) { errno = EINVAL; return MAP_FAILED; }

    if ((flags & MAP_ANONYMOUS) || fd < 0) {
        DWORD flProtect = (prot & PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY;
        void *p = VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT, flProtect);
        if (!p) { errno = ENOMEM; return MAP_FAILED; }
        return p;
    }

    HANDLE hFile = wzsh_fd_get_handle(fd);
    if (hFile == INVALID_HANDLE_VALUE) { errno = EBADF; return MAP_FAILED; }
    if ((prot & PROT_WRITE) && (flags & MAP_SHARED)) return map_shared_writable(hFile, length, offset);

    DWORD flProtect = (prot & PROT_WRITE) ? PAGE_WRITECOPY : PAGE_READONLY;
    HANDLE hMap = CreateFileMappingW(hFile, NULL, flProtect, 0, 0, NULL);
    if (!hMap) {
        wzsh_win32_err_to_errno(GetLastError());
        return MAP_FAILED;
    }

    DWORD access = (prot & PROT_WRITE) ? FILE_MAP_COPY : FILE_MAP_READ;
    DWORD off_hi = (DWORD)((uint64_t)offset >> 32);
    DWORD off_lo = (DWORD)((uint64_t)offset & 0xffffffff);
    void *view = MapViewOfFile(hMap, access, off_hi, off_lo, length);
    CloseHandle(hMap);
    if (!view) {
        wzsh_win32_err_to_errno(GetLastError());
        return MAP_FAILED;
    }
    return view;
}

int wzsh_munmap(void *addr, size_t length) {
    if (!addr || addr == MAP_FAILED) { errno = EINVAL; return -1; }
    int shared = find_shared_map(addr);
    if (shared >= 0) {
        int rc = sync_shared_map(shared, length);
        CloseHandle(s_shared_maps[shared].file);
        ZeroMemory(&s_shared_maps[shared], sizeof(s_shared_maps[shared]));
        VirtualFree(addr, 0, MEM_RELEASE);
        return rc;
    }
    if (!UnmapViewOfFile(addr)) {
        if (!VirtualFree(addr, 0, MEM_RELEASE)) {
            errno = EINVAL;
            return -1;
        }
    }
    return 0;
}

int wzsh_msync(void *addr, size_t length, int flags) {
    (void)flags;
    int shared = find_shared_map(addr);
    if (shared >= 0) return sync_shared_map(shared, length);
    FlushViewOfFile(addr, length);
    return 0;
}

/*
 * 書き込みのための fdopen() を断るべき FD か。CRT は向きを調べず、書き出すまで失敗しないため、
 * 長い出力ではエラーを見落とす。受け継いだ標準入力は、実際に書けるハンドルであることがあるため、権限を調べる。
 */
static int refuses_writing(int fd) {
    if ((g_fd_meta[fd].fl_flags & O_ACCMODE) != O_RDONLY) return 0;
    return g_fd_meta[fd].type == WZSH_FD_DEVNULL || !wzsh_is_writable_handle(wzsh_fd_get_handle(fd));
}

/*
 * fdopen() 実装:
 * zsh の SHTTY (/dev/tty を O_RDWR で開いた FD) は入力待機の都合上 CONIN$ を保持しているため、
 * shout = fdopen(SHTTY, "w") で書き込みストリームを作る際は専用の CONOUT$ FD を割り当てて結合する。
 * これにより fwrite/fprintf/fflush(shout) が CONOUT$ へ出力される (shim_stdio.c)。
 */
FILE *wzsh_fdopen(int fd, const char *mode) {
    if (fd < 0 || fd >= WZSH_MAX_FDS || !mode) {
        errno = EINVAL;
        return NULL;
    }
    if (g_fd_meta[fd].type == WZSH_FD_PTY_SLAVE && (mode[0] == 'w' || mode[0] == 'a')) {
        replace_fd_handle(fd, wzsh_pty_dup_slave_handle(fd, 1));
        return _fdopen(fd, mode);
    }
    if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN && (mode[0] == 'w' || mode[0] == 'a')) {
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        HANDLE hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        if (hOut != INVALID_HANDLE_VALUE) {
            int tmp_fd = _open_osfhandle((intptr_t)hOut, _O_BINARY);
            if (tmp_fd >= 0) {
                wzsh_fd_register(tmp_fd, WZSH_FD_CONSOLE_OUT, 1, O_WRONLY);
                int hi_fd = dup_to_min_fd(tmp_fd, 10, 1);
                if (hi_fd >= 0 && hi_fd != tmp_fd) {
                    wzsh_close(tmp_fd);
                } else {
                    hi_fd = tmp_fd;
                }
                FILE *fp = _fdopen(hi_fd, mode);
                if (fp) return fp;
                wzsh_close(hi_fd);
            } else {
                CloseHandle(hOut);
            }
        }
    }
    if ((mode[0] == 'w' || mode[0] == 'a') && refuses_writing(fd)) {
        errno = EINVAL;
        return NULL;
    }
    return _fdopen(fd, mode);
}

/* fclose() 実装: CRT が背後で FD を閉じる際に g_fd_meta スロットも同期解放する */
int wzsh_fclose(FILE *fp) {
    if (!fp) {
        errno = EINVAL;
        return EOF;
    }
    int mem_rc;
    if (wzsh_memstream_close(fp, &mem_rc)) return mem_rc;
    int fd = _fileno(fp);
    int flush_rc = wzsh_fflush(fp); /* 切断されたパイプなら、ここで SIGPIPE になる */
    int known = fd >= 0 && fd < WZSH_MAX_FDS;
    HANDLE clip = known ? wzsh_clipboard_before_close(fd) : NULL;
    int rc = (fclose)(fp);
    if (known) {
        wzsh_append_release(fd);
    wzsh_fifo_release(fd);
        ZeroMemory(&g_fd_meta[fd], sizeof(g_fd_meta[fd]));
    }
    wzsh_clipboard_after_close(clip);
    return flush_rc ? flush_rc : rc;
}
