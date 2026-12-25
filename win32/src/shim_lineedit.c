/*
 * shim_lineedit.c - コンソールのカノニカルモード (1 行ずつの入力) の行規律
 *
 * ReadConsoleW に行編集を任せると、改行が打たれるまで戻らず、待っている間に届いたシグナルの trap も
 * read -t の時間切れも処理できない。そこでキーイベントを 1 つずつ受け取り、行の組み立てとエコーを自前で行う。
 * 打ちかけの行は Linux の端末と同じく次の read() まで残る。
 *
 * 文字の表示幅は端末によって異なるため、出力の前後のカーソル位置の差から求める。
 * 画面上の位置は行頭からの相対で管理し、相対移動だけで描き直すため、画面が流れても崩れない。
 */
#include "winzsh_internal.h"

#define TAB_STOP 8
#define PEEK_RECORDS 64

__declspec(dllimport) BOOL WINAPI ReadConsoleInputExW(HANDLE console, PINPUT_RECORD buf, DWORD len, LPDWORD got,
                                                      USHORT flags);
#define CONSOLE_READ_NOWAIT_FLAG 2

/* 入力が無ければ待たずに戻る ReadConsoleInputW。Ctrl-C や他のプロセスが入力を先に取り除く競合で待たされないために使う */
BOOL wzsh_read_console_nowait(HANDLE h, INPUT_RECORD *buf, DWORD len, DWORD *got) {
    return ReadConsoleInputExW(h, buf, len, got, CONSOLE_READ_NOWAIT_FLAG);
}

typedef struct {
    uint32_t cp;
    int width;                  /* 画面上の桁数。タブは位置によって変わるため使わない */
} cell_t;

typedef struct { int row, col; } pos_t;

typedef struct {
    char *data;
    size_t len, cap;
} bytes_t;

/* 編集中の行 */
static cell_t *s_line;
static size_t s_len, s_cap, s_cur;
static WCHAR s_high;            /* 受信済みの上位サロゲート */
static int s_literal;           /* 直前が ^V であり、次の文字を制御文字として扱わない */

/* 読み出しを待つ確定済みの入力 */
static bytes_t s_done;
static size_t s_done_pos;
static int s_eof;               /* 空の行で ^D が打たれ、まだ報告していない */

/* 表示の状態 */
static int s_echo;
static int s_columns = 80;
static int s_origin;            /* 行頭を表示した桁 */
static pos_t s_pos;             /* 編集位置の、行頭の行を 0 とする座標 */
static HANDLE s_out;
static bytes_t s_pending;       /* まだ画面へ出していない出力 */

static int append_bytes(bytes_t *b, const char *data, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = (b->len + n) * 2 + 256;
        char *grown = (char *)realloc(b->data, cap);
        if (!grown) return -1;
        b->data = grown;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, n);
    b->len += n;
    return 0;
}

static size_t encode_utf8(uint32_t cp, char out[4]) {
    static const unsigned char lead[5] = { 0, 0, 0xC0, 0xE0, 0xF0 };
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    size_t n = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    for (size_t i = n - 1; i > 0; i--, cp >>= 6) out[i] = (char)(0x80 | (cp & 0x3F));
    out[0] = (char)(lead[n] | cp);
    return n;
}

/* --- 画面への出力 --- */

static void emit(const char *text, size_t n) {
    append_bytes(&s_pending, text, n);
}

static void flush_output(void) {
    DWORD written = 0;
    if (s_pending.len) WriteFile(s_out, s_pending.data, (DWORD)s_pending.len, &written, NULL);
    s_pending.len = 0;
}

/* 溜めた出力を済ませてからカーソルの桁を調べる。調べられなければ -1 を返す */
static int query_column(void) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    flush_output();
    if (!GetConsoleScreenBufferInfo(s_out, &info)) return -1;
    s_columns = info.dwSize.X > 0 ? info.dwSize.X : 80;
    return info.dwCursorPosition.X;
}

static int is_control(uint32_t cp) {
    return cp < 0x20 || cp == 0x7F;
}

/* 幅を実測できない右端で使う、文字の幅の近似 */
static int guess_width(uint32_t cp) {
    static const struct { uint32_t first, last; } wide[] = {
        { 0x1100, 0x115F }, { 0x2E80, 0xA4CF }, { 0xAC00, 0xD7A3 }, { 0xF900, 0xFAFF }, { 0xFE30, 0xFE6F },
        { 0xFF00, 0xFF60 }, { 0xFFE0, 0xFFE6 }, { 0x1F300, 0x1FAFF }, { 0x20000, 0x3FFFD },
    };
    if ((cp >= 0x300 && cp <= 0x36F) || cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F)) return 0;
    for (size_t i = 0; i < sizeof(wide) / sizeof(wide[0]); i++) {
        if (cp >= wide[i].first && cp <= wide[i].last) return 2;
    }
    return 1;
}

/* 幅 width の文字を p に表示した後の位置。入りきらない全角文字は次の行へ送られる */
static pos_t step_width(pos_t p, int width) {
    if (p.col + width > s_columns) p = (pos_t){ p.row + 1, 0 };
    p.col += width;
    if (p.col >= s_columns) p = (pos_t){ p.row + 1, 0 };
    return p;
}

/* cell を p に表示した後の位置 */
static pos_t step_cell(pos_t p, const cell_t *cell) {
    if (cell->cp == '\t') {
        int next = (p.col / TAB_STOP + 1) * TAB_STOP;
        p.col = next < s_columns ? next : s_columns - 1;
        return p;
    }
    if (is_control(cell->cp)) p = step_width(p, 1);
    return step_width(p, cell->width);
}

static pos_t position_of(size_t index) {
    pos_t p = { 0, s_origin };
    for (size_t i = 0; i < index; i++) p = step_cell(p, &s_line[i]);
    return p;
}

/* 右端まで書いた直後の端末は折り返しを保留するため、空白を 1 つ書いて次の行の先頭へ確定させる */
static void settle_wrap(pos_t before, pos_t after) {
    if (after.row > before.row && after.col == 0) emit(" \r", 2);
}

/* s_pos に cell を表示し、s_pos を進める */
static void draw_cell(const cell_t *cell) {
    char text[4];
    pos_t before = s_pos;
    if (is_control(cell->cp) && cell->cp != '\t') {
        text[0] = '^';
        text[1] = (char)(cell->cp ^ 0x40);
        s_pos = step_width(before, 1);
        emit(text, 1);
        settle_wrap(before, s_pos);
        before = s_pos;
        s_pos = step_width(before, cell->width);
        emit(text + 1, 1);
    } else {
        s_pos = step_cell(before, cell);
        emit(text, encode_utf8(cell->cp, text));
    }
    settle_wrap(before, s_pos);
}

/* カーソルを s_pos から to へ相対移動させる */
static void move_cursor(pos_t to) {
    char seq[32];
    int rows = to.row - s_pos.row;
    if (rows == 0 && to.col == s_pos.col) return;
    if (rows) emit(seq, (size_t)snprintf(seq, sizeof(seq), "\x1b[%d%c", abs(rows), rows < 0 ? 'A' : 'B'));
    emit("\r", 1);
    if (to.col) emit(seq, (size_t)snprintf(seq, sizeof(seq), "\x1b[%dC", to.col));
    s_pos = to;
}

/* カーソルの位置から行の残りを描き直し、編集位置へ戻す */
static void redraw_from(size_t index) {
    if (!s_echo) return;
    /* 結合文字は前の文字と合わせて表示されるため、幅のある文字まで遡る */
    while (index > 0 && index < s_len && s_line[index].width == 0) index--;
    move_cursor(position_of(index));
    emit("\x1b[J", 3);
    for (size_t i = index; i < s_len; i++) draw_cell(&s_line[i]);
    move_cursor(position_of(s_cur));
}

/* 実測した幅を返す。右端に近いと折り返しと区別できないため、近似の値を使う */
static int measure_width(uint32_t cp) {
    char text[4];
    if (s_pos.col + 2 >= s_columns) return guess_width(cp);
    emit(text, encode_utf8(cp, text));
    int width = query_column() - s_pos.col;
    if (width < 0 || width > 2) width = guess_width(cp);
    if (width) {
        /* 測るために書いた分を戻す。続く描画が同じ場所へ書き直す */
        char back[16];
        emit(back, (size_t)snprintf(back, sizeof(back), "\x1b[%dD", width));
    }
    return width;
}

/*
 * 打ちかけの行の途中へ trap の出力などが割り込んでいれば、現在の位置から行全体を表示し直す。
 * 行が空であれば、現在の位置を行頭とする。
 */
static void sync_origin(void) {
    int col = query_column();
    if (col < 0) return;
    if (s_len > 0 && col == s_pos.col) return;
    s_origin = col;
    s_pos = (pos_t){ 0, col };
    if (s_len > 0) redraw_from(0);
}

/* --- 行の編集 --- */

static void insert_char(uint32_t cp) {
    if (s_len == s_cap) {
        size_t cap = s_cap ? s_cap * 2 : 256;
        cell_t *grown = (cell_t *)realloc(s_line, cap * sizeof(cell_t));
        if (!grown) return;
        s_line = grown;
        s_cap = cap;
    }
    cell_t cell = { cp, cp < 0x80 ? 1 : s_echo ? measure_width(cp) : guess_width(cp) };
    memmove(s_line + s_cur + 1, s_line + s_cur, (s_len - s_cur) * sizeof(cell_t));
    s_line[s_cur++] = cell;
    s_len++;
    if (!s_echo) return;
    if (s_cur == s_len && cell.width > 0) {
        draw_cell(&cell);
    } else {
        redraw_from(s_cur - 1);
    }
}

/* first から last の手前までを取り除き、編集位置を first へ移す */
static void erase_range(size_t first, size_t last) {
    if (first >= last) return;
    memmove(s_line + first, s_line + last, (s_len - last) * sizeof(cell_t));
    s_len -= last - first;
    s_cur = first;
    if (!s_echo) return;
    /* 末尾の結合文字を消した場合に備え、直前の文字から描き直す */
    redraw_from(first == s_len && first > 0 ? first - 1 : first);
}

static void set_cursor(size_t index) {
    s_cur = index;
    if (s_echo) move_cursor(position_of(index));
}

static int is_blank(uint32_t cp) {
    return cp == ' ' || cp == '\t';
}

static size_t word_start(void) {
    size_t i = s_cur;
    while (i > 0 && is_blank(s_line[i - 1].cp)) i--;
    while (i > 0 && !is_blank(s_line[i - 1].cp)) i--;
    return i;
}

/* 行を確定し、読み出せるようにする。newline が偽なら改行を付けない (^D による確定) */
static void finish_line(int newline, const struct termios *tio) {
    char text[4];
    /* Windows の作法に合わせ、^Z で始まる行も入力の終わりとする */
    if (s_len == 0 ? !newline : s_line[0].cp == 0x1A) s_eof = 1;
    for (size_t i = 0; i < s_len && !s_eof; i++) append_bytes(&s_done, text, encode_utf8(s_line[i].cp, text));
    if (newline && !s_eof) append_bytes(&s_done, "\n", 1);
    if (newline && (s_echo || (tio->c_lflag & ECHONL))) {
        if (s_echo) move_cursor(position_of(s_len));
        emit("\r\n", 2);
    }
    s_len = s_cur = 0;
}

static int is_cc(const struct termios *tio, uint32_t cp, int which) {
    return cp != _POSIX_VDISABLE && cp == tio->c_cc[which];
}

/* Ctrl-Z で止めてよいか。再開させるシェルのいない、最上位の zsh のグループは止めない */
static int can_suspend_job(void) {
    if (!g_shm || g_shm->fg_pgid == 0 || g_shm->fg_pgid != g_my_pgid || g_my_pgid == g_shm->root_pid) return 0;
    return !g_my_slot || !((g_my_slot->ignored_sigs >> SIGTSTP) & 1ULL);
}

/* 1 文字の入力を処理する */
static void input_char(uint32_t cp, const struct termios *tio) {
    if (s_literal) {
        s_literal = 0;
        insert_char(cp);
    } else if (cp == '\r' || cp == '\n') {
        finish_line(1, tio);
    } else if (is_cc(tio, cp, VERASE) || cp == '\b') {
        if (s_cur > 0) erase_range(s_cur - 1, s_cur);
    } else if (is_cc(tio, cp, VWERASE)) {
        erase_range(word_start(), s_cur);
    } else if (is_cc(tio, cp, VKILL)) {
        s_cur = s_len;
        erase_range(0, s_len);
    } else if (is_cc(tio, cp, VEOF)) {
        finish_line(0, tio);
    } else if (is_cc(tio, cp, VREPRINT)) {
        redraw_from(0);
    } else if (is_cc(tio, cp, VLNEXT)) {
        s_literal = 1;
    } else if ((tio->c_iflag & IXON) && (is_cc(tio, cp, VSTART) || is_cc(tio, cp, VSTOP))) {
        return;
    } else if ((tio->c_lflag & ISIG) && is_cc(tio, cp, VINTR)) {
        s_len = s_cur = 0;
        wzsh_post_signal_to_self(SIGINT);
    } else if ((tio->c_lflag & ISIG) && is_cc(tio, cp, VSUSP) && can_suspend_job()) {
        s_len = s_cur = 0;
        /* 自分も止まるため、捨てた文字の表示を再開後へ持ち越さない */
        flush_output();
        wzsh_killpg((pid_t)g_shm->fg_pgid, SIGTSTP);
    } else {
        insert_char(cp);
    }
}

/* 文字を伴わないキー。ReadConsoleW の行編集で使えたものを引き継ぐ */
static void input_special_key(WORD vk) {
    switch (vk) {
    case VK_LEFT:   if (s_cur > 0) set_cursor(s_cur - 1); break;
    case VK_RIGHT:  if (s_cur < s_len) set_cursor(s_cur + 1); break;
    case VK_HOME:   set_cursor(0); break;
    case VK_END:    set_cursor(s_len); break;
    case VK_DELETE: if (s_cur < s_len) erase_range(s_cur, s_cur + 1); break;
    default: break;
    }
}

/* 打鍵 1 回分を処理する */
static void input_key(const KEY_EVENT_RECORD *key, const struct termios *tio) {
    WCHAR wc = key->uChar.UnicodeChar;
    if (wc == 0) {
        input_special_key(key->wVirtualKeyCode);
    } else if (key->wVirtualKeyCode == VK_ESCAPE && !s_literal) {
        /* Windows の行編集と同じく、入力した行を取り消す */
        s_cur = s_len;
        erase_range(0, s_len);
    } else if (wc >= 0xD800 && wc <= 0xDBFF) {
        s_high = wc;
    } else if (wc >= 0xDC00 && wc <= 0xDFFF) {
        if (s_high) input_char(0x10000 + (((uint32_t)(s_high - 0xD800) << 10) | (uint32_t)(wc - 0xDC00)), tio);
        s_high = 0;
    } else {
        s_high = 0;
        input_char(wc, tio);
    }
}

/* --- 入力の取り込み --- */

/* 端末の設定とコンソールの実際の設定 (外部の stty が変える) の両方が許すときだけエコーする */
static int echo_enabled(HANDLE hIn, const struct termios *tio) {
    DWORD mode = 0;
    if (!(tio->c_lflag & ECHO)) return 0;
    return !GetConsoleMode(hIn, &mode) || !(mode & ENABLE_LINE_INPUT) || (mode & ENABLE_ECHO_INPUT);
}

static void open_output(void) {
    s_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, 0, NULL);
}

static int begin_echo(HANDLE hIn, const struct termios *tio) {
    open_output();
    s_echo = s_out != INVALID_HANDLE_VALUE && echo_enabled(hIn, tio);
    if (s_echo) sync_origin();
    return s_echo;
}

static void end_echo(void) {
    flush_output();
    if (s_out != INVALID_HANDLE_VALUE) CloseHandle(s_out);
    s_out = INVALID_HANDLE_VALUE;
}

int wzsh_lineedit_ready(void) {
    return s_eof || s_done_pos < s_done.len;
}

/* 行を確定させ得る文字まで含めた、取り出してよいイベントの数を返す */
static DWORD count_until_line_end(const INPUT_RECORD *records, DWORD count, const struct termios *tio) {
    for (DWORD i = 0; i < count; i++) {
        WCHAR wc = wzsh_is_character_event(&records[i]) ? records[i].Event.KeyEvent.uChar.UnicodeChar : 0;
        if (wc == L'\r' || wc == L'\n' || (wc && is_cc(tio, wc, VEOF))) return i + 1;
    }
    return count;
}

/*
 * 届いている入力イベントを、行が確定するところまで処理する。確定した行より後のイベントは、
 * 次に端末を読むプログラムのために残す。
 */
void wzsh_lineedit_pump(HANDLE hIn, const struct termios *tio) {
    INPUT_RECORD records[PEEK_RECORDS];
    DWORD count = 0;
    int drawing = 0;
    if (wzsh_lineedit_ready() || !PeekConsoleInputW(hIn, records, PEEK_RECORDS, &count) || count == 0) return;
    count = count_until_line_end(records, count, tio);
    if (!wzsh_read_console_nowait(hIn, records, count, &count)) return;
    for (DWORD i = 0; i < count; i++) {
        const KEY_EVENT_RECORD *key = &records[i].Event.KeyEvent;
        if (records[i].EventType == WINDOW_BUFFER_SIZE_EVENT) wzsh_post_signal_to_self(SIGWINCH);
        if (!wzsh_is_character_event(&records[i])) continue;
        if (!drawing) begin_echo(hIn, tio);
        drawing = 1;
        for (int r = key->wRepeatCount ? key->wRepeatCount : 1; r > 0; r--) input_key(key, tio);
    }
    if (drawing) end_echo();
}

/* 既に画面へ出ている文字を行へ加え、表示の位置だけを合わせる */
static void feed_shown(const struct termios *tio, uint32_t cp) {
    open_output();
    s_echo = 0;
    input_char(cp, tio);
    int col = query_column();
    s_origin = 0;
    pos_t end = position_of(s_len);
    if (col >= 0) {
        s_origin = end.row == 0 && col >= end.col ? col - end.col : col;
        s_pos = (pos_t){ 0, col };
    }
    end_echo();
}

/* ZLE や read -k が先に読み取っていた入力を、打たれた文字として処理する。shown は画面へ出し終えた文字であること */
void wzsh_lineedit_feed(HANDLE hIn, const struct termios *tio, uint32_t cp, int shown) {
    if (shown) {
        feed_shown(tio, cp);
        return;
    }
    begin_echo(hIn, tio);
    input_char(cp, tio);
    end_echo();
}

/* 確定した入力を取り出す。1 回に返すのは 1 行までとする。^D が打たれていれば 0 を返す */
ssize_t wzsh_lineedit_take(void *buf, size_t count) {
    if (s_eof && s_done_pos == s_done.len) {
        s_eof = 0;
        return 0;
    }
    const char *next = s_done.data + s_done_pos;
    size_t n = s_done.len - s_done_pos;
    const char *newline = (const char *)memchr(next, '\n', n);
    if (newline) n = (size_t)(newline - next) + 1;
    if (n > count) n = count;
    memcpy(buf, next, n);
    s_done_pos += n;
    if (s_done_pos == s_done.len) s_done.len = s_done_pos = 0;
    return (ssize_t)n;
}

size_t wzsh_lineedit_readable(void) {
    return s_done.len - s_done_pos;
}

void wzsh_lineedit_discard(void) {
    s_len = s_cur = 0;
    s_done.len = s_done_pos = 0;
    s_eof = s_literal = 0;
    s_high = 0;
}

/* 非カノニカルモードへ移るときに、確定済みの入力と打ちかけの行を sink へ渡して空にする */
void wzsh_lineedit_release(void (*sink)(unsigned char)) {
    char text[4];
    for (; s_done_pos < s_done.len; s_done_pos++) sink((unsigned char)s_done.data[s_done_pos]);
    for (size_t i = 0; i < s_len; i++) {
        size_t n = encode_utf8(s_line[i].cp, text);
        for (size_t k = 0; k < n; k++) sink((unsigned char)text[k]);
    }
    wzsh_lineedit_discard();
}

/* --- 端末への返却 --- */

static void make_key(INPUT_RECORD *ir, WCHAR wc) {
    ZeroMemory(ir, sizeof(*ir));
    ir->EventType = KEY_EVENT;
    ir->Event.KeyEvent.bKeyDown = TRUE;
    ir->Event.KeyEvent.wRepeatCount = 1;
    ir->Event.KeyEvent.uChar.UnicodeChar = wc;
}

/* 打ちかけの行をキーイベントの並びへ戻し、その数を返す。out には s_len の 2 倍の空きを要する */
static DWORD line_to_records(INPUT_RECORD *out) {
    DWORD n = 0;
    for (size_t i = 0; i < s_len; i++) {
        uint32_t cp = s_line[i].cp;
        if (cp >= 0x10000) {
            make_key(&out[n++], (WCHAR)(0xD800 + ((cp - 0x10000) >> 10)));
            cp = 0xDC00 + ((cp - 0x10000) & 0x3FF);
        }
        make_key(&out[n++], (WCHAR)cp);
    }
    return n;
}

/* 表示した打ちかけの行を画面から消す。割り込んだ出力で位置が分からなくなっていれば、そのまま残す */
static void erase_echo(void) {
    s_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, 0, NULL);
    if (s_out == INVALID_HANDLE_VALUE) return;
    if (query_column() == s_pos.col) {
        move_cursor((pos_t){ 0, s_origin });
        emit("\x1b[J", 3);
    }
    end_echo();
}

/*
 * 打ちかけの行を端末へ返す。fork や終了の前に呼び、子や親のシェル、外部プログラムが続きを受け取れるようにする。
 * 表示も消し、次に読む側が表示し直す。まだ読んでいない入力より前へ入れるため、いったん全部を取り出す。
 */
void wzsh_lineedit_return_input(void) {
    DWORD queued = 0, got = 0, written = 0;
    if (s_len == 0) return;
    HANDLE hIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
    if (hIn == INVALID_HANDLE_VALUE) return;
    GetNumberOfConsoleInputEvents(hIn, &queued);
    INPUT_RECORD *records = (INPUT_RECORD *)malloc((s_len * 2 + queued) * sizeof(INPUT_RECORD));
    if (records) {
        if (s_echo) erase_echo();
        DWORD n = line_to_records(records);
        if (queued) wzsh_read_console_nowait(hIn, records + n, queued, &got);
        WriteConsoleInputW(hIn, records, n + got, &written);
        free(records);
        s_len = s_cur = 0;
    }
    CloseHandle(hIn);
}
