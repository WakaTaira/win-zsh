/*
 * shim_term.c - ConPTY / Windows Terminal VT 入出力・termios・SIGWINCH
 */
#include "winzsh_internal.h"

static struct termios s_cur_tio;
static int s_tio_inited = 0;

/* VT キー入力用の UTF-8 リングバッファ */
#define WZSH_KEYBUF_SIZE 4096
static unsigned char s_keybuf[WZSH_KEYBUF_SIZE];
static size_t s_key_head = 0;
static size_t s_key_tail = 0;
static WCHAR s_high_surrogate = 0;
static volatile LONG s_discard_requested = 0;

/* 一般的な Unix 端末の初期設定 (stty sane 相当) */
void wzsh_default_termios(struct termios *tio) {
    ZeroMemory(tio, sizeof(*tio));
    tio->c_iflag = ICRNL | IXON | IUTF8;
    tio->c_oflag = OPOST | ONLCR;
    tio->c_cflag = CS8 | CREAD | CLOCAL;
    tio->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    tio->c_ispeed = B38400;
    tio->c_ospeed = B38400;
    tio->c_cc[VINTR]    = 0x03; /* ^C */
    tio->c_cc[VQUIT]    = 0x1C; /* ^\ */
    tio->c_cc[VERASE]   = 0x7F; /* DEL / Backspace */
    tio->c_cc[VKILL]    = 0x15; /* ^U */
    tio->c_cc[VEOF]     = 0x04; /* ^D */
    tio->c_cc[VSTART]   = 0x11; /* ^Q */
    tio->c_cc[VSTOP]    = 0x13; /* ^S */
    tio->c_cc[VSUSP]    = 0x1A; /* ^Z */
    tio->c_cc[VREPRINT] = 0x12; /* ^R */
    tio->c_cc[VWERASE]  = 0x17; /* ^W */
    tio->c_cc[VLNEXT]   = 0x16; /* ^V */
    tio->c_cc[VMIN]     = 1;
    tio->c_cc[VTIME]    = 0;
}

static void init_default_termios(void) {
    if (s_tio_inited) return;
    wzsh_default_termios(&s_cur_tio);
    s_tio_inited = 1;
}

static void apply_console_modes_from_termios(const struct termios *tio) {
    HANDLE hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hOut != INVALID_HANDLE_VALUE) {
        DWORD out_mode = 0;
        if (GetConsoleMode(hOut, &out_mode)) {
            out_mode |= ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
            if ((tio->c_oflag & OPOST) && (tio->c_oflag & ONLCR)) {
                out_mode &= ~DISABLE_NEWLINE_AUTO_RETURN;
            } else {
                out_mode |= DISABLE_NEWLINE_AUTO_RETURN;
            }
            SetConsoleMode(hOut, out_mode);
        }
        CloseHandle(hOut);
    }

    HANDLE hIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hIn != INVALID_HANDLE_VALUE) {
        DWORD in_mode = 0;
        if (GetConsoleMode(hIn, &in_mode)) {
            /* 簡易編集モードなど、利用者のコンソール設定は保つ */
            DWORD keep = in_mode & (ENABLE_EXTENDED_FLAGS | ENABLE_QUICK_EDIT_MODE | ENABLE_INSERT_MODE);
            if (tio->c_lflag & ICANON) {
                /* カノニカルモード / 外部コマンド実行時の標準コンソール設定 */
                in_mode = ENABLE_WINDOW_INPUT;
                if (tio->c_lflag & ISIG) in_mode |= ENABLE_PROCESSED_INPUT;
                in_mode |= ENABLE_LINE_INPUT;
                if (tio->c_lflag & ECHO) in_mode |= ENABLE_ECHO_INPUT;
            } else {
                /* ZLE / raw モード: VT エスケープ入力とウィンドウリサイズイベントを有効化 */
                in_mode = ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT;
            }
            SetConsoleMode(hIn, in_mode | keep);
        }
        CloseHandle(hIn);
    }
}

/* 起動時のコンソール設定。終了時に呼び出し元 (cmd や PowerShell) へ返すために控えておく */
static struct {
    DWORD in_mode, out_mode;
    UINT in_cp, out_cp;
    int has_in, has_out;
} s_original;

static HANDLE open_console(const wchar_t *device) {
    return CreateFileW(device, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

void wzsh_term_init(void) {
    init_default_termios();
    s_original.in_cp = GetConsoleCP();
    s_original.out_cp = GetConsoleOutputCP();
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);

    HANDLE hIn = open_console(L"CONIN$");
    if (hIn != INVALID_HANDLE_VALUE) {
        s_original.has_in = GetConsoleMode(hIn, &s_original.in_mode);
        CloseHandle(hIn);
    }
    /* 初期状態で VT 出力シーケンスを有効化する */
    HANDLE hOut = open_console(L"CONOUT$");
    if (hOut != INVALID_HANDLE_VALUE) {
        s_original.has_out = GetConsoleMode(hOut, &s_original.out_mode);
        if (s_original.has_out) {
            SetConsoleMode(hOut, s_original.out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
        CloseHandle(hOut);
    }
}

void wzsh_term_restore(void) {
    HANDLE hIn = s_original.has_in ? open_console(L"CONIN$") : INVALID_HANDLE_VALUE;
    HANDLE hOut = s_original.has_out ? open_console(L"CONOUT$") : INVALID_HANDLE_VALUE;
    if (hIn != INVALID_HANDLE_VALUE) {
        SetConsoleMode(hIn, s_original.in_mode);
        CloseHandle(hIn);
    }
    if (hOut != INVALID_HANDLE_VALUE) {
        SetConsoleMode(hOut, s_original.out_mode);
        CloseHandle(hOut);
    }
    if (s_original.in_cp) SetConsoleCP(s_original.in_cp);
    if (s_original.out_cp) SetConsoleOutputCP(s_original.out_cp);
}

static size_t keybuf_count(void) {
    return (s_key_tail + WZSH_KEYBUF_SIZE - s_key_head) % WZSH_KEYBUF_SIZE;
}

/*
 * 端末の Ctrl-C で、まだ読まれていない入力を捨てる (POSIX で NOFLSH が無いときの動作)。
 * 捨てないと、直前に打った文字が、中断した行ではなく次の行に現れる。
 * ハンドラスレッドから呼ばれるため、リングバッファの消去はメインスレッドの次の読み取りに任せる。
 */
void wzsh_console_discard_input(void) {
    HANDLE hIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
    InterlockedExchange(&s_discard_requested, 1);
    if (hIn == INVALID_HANDLE_VALUE) return;
    FlushConsoleInputBuffer(hIn);
    CloseHandle(hIn);
}

static void apply_discard_request(void) {
    if (InterlockedExchange(&s_discard_requested, 0)) s_key_head = s_key_tail = 0;
}

static void keybuf_push_byte(unsigned char b) {
    size_t next = (s_key_tail + 1) % WZSH_KEYBUF_SIZE;
    if (next != s_key_head) {
        s_keybuf[s_key_tail] = b;
        s_key_tail = next;
    }
}

static void keybuf_push_codepoint_utf8(uint32_t cp) {
    if (cp <= 0x7F) {
        keybuf_push_byte((unsigned char)cp);
    } else if (cp <= 0x7FF) {
        keybuf_push_byte((unsigned char)(0xC0 | (cp >> 6)));
        keybuf_push_byte((unsigned char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        keybuf_push_byte((unsigned char)(0xE0 | (cp >> 12)));
        keybuf_push_byte((unsigned char)(0x80 | ((cp >> 6) & 0x3F)));
        keybuf_push_byte((unsigned char)(0x80 | (cp & 0x3F)));
    } else {
        keybuf_push_byte((unsigned char)(0xF0 | (cp >> 18)));
        keybuf_push_byte((unsigned char)(0x80 | ((cp >> 12) & 0x3F)));
        keybuf_push_byte((unsigned char)(0x80 | ((cp >> 6) & 0x3F)));
        keybuf_push_byte((unsigned char)(0x80 | (cp & 0x3F)));
    }
}

/*
 * 文字を運ぶキーイベントであるか判定する。キーボード配列に無い文字 (絵文字等) と Alt + テンキー入力は、
 * 押下ではなく Alt キーの離上イベントに載って届く。
 */
static int is_character_event(const INPUT_RECORD *ir) {
    if (ir->EventType != KEY_EVENT) return 0;
    const KEY_EVENT_RECORD *key = &ir->Event.KeyEvent;
    return key->bKeyDown || (key->wVirtualKeyCode == VK_MENU && key->uChar.UnicodeChar != 0);
}

/* コンソール入力イベントを処理してリングバッファへ UTF-8 VT バイト列を積む */
static void pump_console_input_record(const INPUT_RECORD *ir) {
    if (ir->EventType == WINDOW_BUFFER_SIZE_EVENT) {
        wzsh_post_signal_to_self(SIGWINCH);
        return;
    }
    if (!is_character_event(ir)) return;

    WORD repeat = ir->Event.KeyEvent.wRepeatCount;
    if (repeat == 0) repeat = 1;
    WCHAR wc = ir->Event.KeyEvent.uChar.UnicodeChar;

    if (wc == 0) {
        /* ENABLE_VIRTUAL_TERMINAL_INPUT 非対応端末向けの最低限の VK フォールバック */
        const char *seq = NULL;
        switch (ir->Event.KeyEvent.wVirtualKeyCode) {
        case VK_UP:     seq = "\x1b[A"; break;
        case VK_DOWN:   seq = "\x1b[B"; break;
        case VK_RIGHT:  seq = "\x1b[C"; break;
        case VK_LEFT:   seq = "\x1b[D"; break;
        case VK_HOME:   seq = "\x1b[H"; break;
        case VK_END:    seq = "\x1b[F"; break;
        case VK_DELETE: seq = "\x1b[3~"; break;
        case VK_INSERT: seq = "\x1b[2~"; break;
        case VK_PRIOR:  seq = "\x1b[5~"; break;
        case VK_NEXT:   seq = "\x1b[6~"; break;
        default: break;
        }
        if (seq) {
            for (WORD r = 0; r < repeat; r++) {
                for (const char *p = seq; *p; p++) keybuf_push_byte((unsigned char)*p);
            }
        }
        return;
    }

    /* UTF-16 サロゲートペア合成 */
    if (wc >= 0xD800 && wc <= 0xDBFF) {
        s_high_surrogate = wc;
        return;
    }
    uint32_t cp = wc;
    if (wc >= 0xDC00 && wc <= 0xDFFF && s_high_surrogate != 0) {
        cp = 0x10000 + (((uint32_t)(s_high_surrogate - 0xD800) << 10) | (uint32_t)(wc - 0xDC00));
        s_high_surrogate = 0;
    } else {
        s_high_surrogate = 0;
    }

    if ((s_cur_tio.c_iflag & ICRNL) && cp == '\r') {
        cp = '\n';
    }
    if ((s_cur_tio.c_lflag & ISIG) && cp == 0x03) {
        wzsh_post_signal_to_self(SIGINT);
        return;
    }

    for (WORD r = 0; r < repeat; r++) {
        keybuf_push_codepoint_utf8(cp);
    }
}

/* コンソールに読み取り可能なキー入力が存在するかノンブロッキング確認する */
int wzsh_console_input_ready(HANDLE hConIn) {
    apply_discard_request();
    if (keybuf_count() > 0) return 1;
    INPUT_RECORD ir;
    DWORD peeked = 0;
    while (PeekConsoleInputW(hConIn, &ir, 1, &peeked) && peeked > 0) {
        if (is_character_event(&ir)) {
            if (ir.Event.KeyEvent.uChar.UnicodeChar != 0 ||
                (ir.Event.KeyEvent.wVirtualKeyCode >= VK_PRIOR && ir.Event.KeyEvent.wVirtualKeyCode <= VK_DELETE)) {
                return 1;
            }
        }
        if (ir.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            ReadConsoleInputW(hConIn, &ir, 1, &peeked);
            wzsh_post_signal_to_self(SIGWINCH);
            continue;
        }
        /* キー離上やモディファイア単体押下は破棄して次を見る */
        ReadConsoleInputW(hConIn, &ir, 1, &peeked);
    }
    return 0;
}

/* コンソール (CONIN$) からの UTF-8 / VT シーケンス読み取り */
ssize_t wzsh_console_read(int fd, void *buf, size_t count) {
    init_default_termios();
    apply_discard_request();
    HANDLE hIn = wzsh_fd_get_handle(fd);
    if (hIn == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }

    /* カノニカルモード時は ReadConsoleW で行編集付き入力を取得 */
    if (s_cur_tio.c_lflag & ICANON) {
        if (keybuf_count() == 0) {
            WCHAR wline[2048];
            DWORD got_w = 0;
            if (!ReadConsoleW(hIn, wline, 2047, &got_w, NULL)) {
                if (wzsh_check_signals() > 0) { errno = EINTR; return -1; }
                wzsh_win32_err_to_errno(GetLastError());
                return -1;
            }
            if (wzsh_check_signals() > 0) { errno = EINTR; return -1; }
            for (DWORD i = 0; i < got_w; i++) {
                if (wline[i] == L'\r' && i + 1 < got_w && wline[i + 1] == L'\n') continue;
                if (wline[i] == 0x04 && i == 0) return 0; /* ^D EOF */
                if (wline[i] == 0x1A && i == 0) return 0; /* ^Z EOF */
                uint32_t cp = wline[i];
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < got_w) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (uint32_t)(wline[++i] - 0xDC00);
                }
                keybuf_push_codepoint_utf8(cp);
            }
        }
    } else {
        /* Raw / ZLE モード: イベント駆動でシグナルと CONIN$ を同時待機 */
        DWORD timeout_ms = INFINITE;
        if (s_cur_tio.c_cc[VMIN] == 0) {
            timeout_ms = (DWORD)s_cur_tio.c_cc[VTIME] * 100U;
        }
        while (keybuf_count() == 0) {
            if (wzsh_check_signals() > 0) {
                errno = EINTR;
                return -1;
            }
            HANDLE waits[2] = { hIn, g_my_sig_event };
            DWORD wcnt = g_my_sig_event ? 2 : 1;
            DWORD wr = WaitForMultipleObjects(wcnt, waits, FALSE, timeout_ms);
            if (wr == WAIT_TIMEOUT) {
                return 0;
            }
            if (g_my_sig_event && wr == WAIT_OBJECT_0 + 1) {
                if (wzsh_check_signals() > 0) {
                    errno = EINTR;
                    return -1;
                }
                continue;
            }
            /*
             * Ctrl-C のように conhost が先に取り除いた入力でもハンドルは一度シグナル状態になる。
             * 空のまま ReadConsoleInputW を呼ぶと次のキーまで戻らず、シグナルの処理も止まる。
             */
            DWORD queued = 0;
            if (GetNumberOfConsoleInputEvents(hIn, &queued) && queued == 0) continue;
            INPUT_RECORD irs[32];
            DWORD got_ev = 0;
            if (!ReadConsoleInputW(hIn, irs, 32, &got_ev)) {
                wzsh_win32_err_to_errno(GetLastError());
                return -1;
            }
            for (DWORD i = 0; i < got_ev; i++) {
                pump_console_input_record(&irs[i]);
            }
            if (wzsh_check_signals() > 0) {
                errno = EINTR;
                return -1;
            }
        }
    }

    unsigned char *dst = (unsigned char *)buf;
    size_t n = 0;
    while (n < count && keybuf_count() > 0) {
        dst[n++] = s_keybuf[s_key_head];
        s_key_head = (s_key_head + 1) % WZSH_KEYBUF_SIZE;
    }
    return (ssize_t)n;
}

/* コンソール (CONOUT$) への VT / UTF-8 出力 */
ssize_t wzsh_console_write(int fd, const void *buf, size_t count) {
    HANDLE hOut = wzsh_fd_get_handle(fd);
    BOOL opened_temp = FALSE;
    /* /dev/tty が O_RDWR (CONIN$) で開かれている場合は書き込み先を CONOUT$ へ振り向ける */
    if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN) {
        hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (hOut == INVALID_HANDLE_VALUE) {
            errno = EBADF;
            return -1;
        }
        opened_temp = TRUE;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hOut, buf, (DWORD)(count > 0x7fffffff ? 0x7fffffff : count), &written, NULL);
    DWORD err = ok ? 0 : GetLastError();
    if (opened_temp) CloseHandle(hOut);

    if (!ok) {
        wzsh_win32_err_to_errno(err);
        return -1;
    }
    return (ssize_t)written;
}

/* --- termios / ioctl / tty --- */
speed_t cfgetispeed(const struct termios *t) { return t ? t->c_ispeed : B38400; }
speed_t cfgetospeed(const struct termios *t) { return t ? t->c_ospeed : B38400; }
int cfsetispeed(struct termios *t, speed_t s) { if (t) t->c_ispeed = s; return 0; }
int cfsetospeed(struct termios *t, speed_t s) { if (t) t->c_ospeed = s; return 0; }

int wzsh_isatty(int fd) {
    if (fd < 0 || fd >= WZSH_MAX_FDS) { errno = EBADF; return 0; }
    wzsh_fd_type_t t = g_fd_meta[fd].type;
    if (t == WZSH_FD_CONSOLE_IN || t == WZSH_FD_CONSOLE_OUT || wzsh_pty_from_fd(fd)) {
        return 1;
    }
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(h, &mode)) return 1;
    }
    errno = ENOTTY;
    return 0;
}

char *wzsh_ttyname(int fd) {
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    if (pty) {
        static char name[32];
        snprintf(name, sizeof(name), "/dev/pts/%d", wzsh_pty_index(pty));
        return name;
    }
    if (wzsh_isatty(fd)) {
        return "/dev/tty";
    }
    return NULL;
}

int wzsh_tcgetattr(int fd, struct termios *termios_p) {
    if (!termios_p) { errno = EFAULT; return -1; }
    if (!wzsh_isatty(fd)) { errno = ENOTTY; return -1; }
    init_default_termios();
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    *termios_p = pty ? pty->tio : s_cur_tio;
    return 0;
}

int wzsh_tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    if (!termios_p) { errno = EFAULT; return -1; }
    if (!wzsh_isatty(fd)) { errno = ENOTTY; return -1; }
    init_default_termios();
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    if (pty) {
        if (optional_actions == TCSAFLUSH) wzsh_pty_discard_input(fd);
        pty->tio = *termios_p;
        return 0;
    }
    if (optional_actions == TCSAFLUSH) {
        s_key_head = s_key_tail = 0;
    }
    s_cur_tio = *termios_p;
    apply_console_modes_from_termios(&s_cur_tio);
    return 0;
}

int wzsh_tcdrain(int fd) { (void)fd; return 0; }
int wzsh_tcflow(int fd, int action) { (void)fd; (void)action; return 0; }
int wzsh_tcflush(int fd, int queue_selector) {
    if (queue_selector == TCIFLUSH || queue_selector == TCIOFLUSH) {
        if (wzsh_pty_from_fd(fd)) {
            wzsh_pty_discard_input(fd);
            return 0;
        }
        s_key_head = s_key_tail = 0;
    }
    return 0;
}
int wzsh_tcsendbreak(int fd, int duration) { (void)fd; (void)duration; return 0; }

pid_t wzsh_tcgetpgrp(int fd) {
    if (!wzsh_isatty(fd)) { errno = ENOTTY; return -1; }
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    if (pty) return pty->fg_pgid ? (pid_t)pty->fg_pgid : (pid_t)g_my_pgid;
    if (g_shm && g_shm->fg_pgid != 0) {
        return (pid_t)g_shm->fg_pgid;
    }
    return (pid_t)g_my_pgid;
}

int wzsh_tcsetpgrp(int fd, pid_t pgrp) {
    if (!wzsh_isatty(fd)) { errno = ENOTTY; return -1; }
    if (pgrp <= 0) { errno = EINVAL; return -1; }
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    if (pty) {
        pty->fg_pgid = (DWORD)pgrp;
        return 0;
    }
    if (g_shm) {
        InterlockedExchange((volatile LONG *)&g_shm->fg_pgid, (LONG)pgrp);
    }
    return 0;
}

int wzsh_ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    int res = -1;
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);

    switch (request) {
    case TIOCGWINSZ: {
        struct winsize *ws = va_arg(ap, struct winsize *);
        if (!ws) { errno = EFAULT; break; }
        if (pty) { *ws = pty->ws; res = 0; break; }
        ZeroMemory(ws, sizeof(*ws));

        HANDLE hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        CONSOLE_SCREEN_BUFFER_INFO csbi;
        if (hOut != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hOut, &csbi)) {
            ws->ws_col = (unsigned short)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
            ws->ws_row = (unsigned short)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
            CloseHandle(hOut);
            res = 0;
            break;
        }
        if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);

        if (wzsh_isatty(fd)) {
            ws->ws_col = 80;
            ws->ws_row = 24;
            res = 0;
        } else {
            errno = ENOTTY;
        }
        break;
    }
    case TIOCSWINSZ: {
        struct winsize *ws = va_arg(ap, struct winsize *);
        res = 0;
        if (ws && pty) {
            int changed = memcmp(&pty->ws, ws, sizeof(*ws)) != 0;
            pty->ws = *ws;
            if (changed && pty->fg_pgid) wzsh_killpg((pid_t)pty->fg_pgid, SIGWINCH);
        }
        break;
    }
    case FIONREAD: {
        int *nbytes = va_arg(ap, int *);
        if (!nbytes) { errno = EFAULT; break; }
        *nbytes = 0;
        if (pty) {
            int n = wzsh_pty_readable(fd);
            *nbytes = n > 0 ? n : 0;
            res = 0;
        } else if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN) {
            *nbytes = (int)keybuf_count();
            res = 0;
        } else {
            HANDLE h = wzsh_fd_get_handle(fd);
            DWORD avail = 0;
            if (h != INVALID_HANDLE_VALUE && PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) {
                *nbytes = (int)avail;
                res = 0;
            } else {
                errno = ENOTTY;
            }
        }
        break;
    }
    case TIOCSCTTY:
        if (pty) {
            g_ctty = g_fd_meta[fd].pty_id;
            pty->fg_pgid = (DWORD)wzsh_getpgrp();
        }
        res = 0;
        break;
    case TIOCGPGRP: {
        pid_t *p = va_arg(ap, pid_t *);
        if (p) { *p = wzsh_tcgetpgrp(fd); res = (*p > 0) ? 0 : -1; }
        break;
    }
    case TIOCSPGRP: {
        pid_t *p = va_arg(ap, pid_t *);
        if (p) { res = wzsh_tcsetpgrp(fd, *p); }
        break;
    }
    default:
        errno = EINVAL;
        break;
    }

    va_end(ap);
    return res;
}
