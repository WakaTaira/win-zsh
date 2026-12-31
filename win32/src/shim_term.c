/*
 * shim_term.c - ConPTY / Windows Terminal VT 入出力・termios・SIGWINCH
 */
#include "winzsh_internal.h"

/*
 * コンソールの端末設定。Unix と同じく、サブシェルでの stty が元のシェルにも効くよう共有メモリに置く。
 * 共有メモリを用意できる前の呼び出しに備え、プロセス内にも置き場を持つ。
 */
static struct termios s_local_tio;
static int s_local_tio_ready;
#define s_cur_tio (*(g_shm ? &g_shm->console_tio : &s_local_tio))

/* VT キー入力用の UTF-8 リングバッファ */
#define WZSH_KEYBUF_SIZE 4096
static unsigned char s_keybuf[WZSH_KEYBUF_SIZE];
static unsigned char s_key_shown[WZSH_KEYBUF_SIZE];   /* 対応する文字を画面へ出し終えている */
static size_t s_key_head = 0;
static size_t s_key_tail = 0;
static WCHAR s_high_surrogate = 0;
static LONG s_discard_seen = 0;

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
    volatile int *ready = g_shm ? &g_shm->console_tio_ready : &s_local_tio_ready;
    if (*ready) return;
    wzsh_default_termios(&s_cur_tio);
    *ready = 1;
}

/* ZLE が編集中に使う設定か。INLCR を立てるのは ZLE だけである */
static int is_zle_mode(const struct termios *tio) {
    return !(tio->c_lflag & ICANON) && (tio->c_iflag & INLCR);
}

/* 利用者が stty で選んだ、行単位でない設定か。ZLE の設定は、この印を引き継いでいても除く */
static int is_chosen_raw(const struct termios *tio) {
    return !(tio->c_lflag & ICANON) && (tio->c_lflag & WZSH_EXPLICIT_RAW) && !is_zle_mode(tio);
}

/* 割り込みのキー (Ctrl-C) が有効な設定か */
static int has_interrupt_key(const struct termios *tio) {
    return (tio->c_lflag & ISIG) && tio->c_cc[VINTR] != _POSIX_VDISABLE;
}

/* tio に対応するコンソールの入力モード。簡易編集モードなど、利用者のコンソール設定は current から引き継ぐ */
static DWORD input_mode_for(const struct termios *tio, DWORD current) {
    DWORD keep = current & (ENABLE_EXTENDED_FLAGS | ENABLE_QUICK_EDIT_MODE | ENABLE_INSERT_MODE);
    /* ZLE / raw モード: VT エスケープ入力とウィンドウリサイズイベントを有効化 */
    int intr_works = has_interrupt_key(tio);
    if (!(tio->c_lflag & ICANON)) {
        DWORD raw = ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | keep;
        /* stty -icanon で選ばれた設定は外部プログラムも使う。Unix と同じく、ISIG が残っていれば Ctrl-C を効かせる */
        return is_chosen_raw(tio) && intr_works ? raw | ENABLE_PROCESSED_INPUT : raw;
    }
    /* カノニカルモード / 外部コマンド実行時の標準コンソール設定 */
    DWORD mode = ENABLE_WINDOW_INPUT | ENABLE_LINE_INPUT;
    if (intr_works) mode |= ENABLE_PROCESSED_INPUT;
    if (tio->c_lflag & ECHO) mode |= ENABLE_ECHO_INPUT;
    return mode | keep;
}

/*
 * コンソールのモードを、だれがいつ戻すか
 *
 * モードは、同じコンソールを使うすべてのプログラムが共有する。Unix の端末と違い、他のプログラムが変えたまま終わることも、
 * 背景から変えることも、ふつうに起きる。そこで、あるべきモードを s_cur_tio から求め、次の決まりで合わせる。
 *
 * - セッションの中では、前面の持ち主が替わるときと、シェルが端末を取り戻したときに、実際のモードと比べて直す
 *   (sync_console_modes)。前面でプログラムが動いている間は、自分で選んだモードを使っている fzf などを妨げないよう触らない。
 * - ZLE が入力を待つ間に背景のジョブが動いていれば、一定の間隔で比べ直す (wzsh_console_watch_modes)。
 * - 起動した側の設定へ戻すのは、セッションを始めた zsh だけである。自分のセッションが変えたものに限り、他のプログラムが
 *   使っているモードには触らない (wzsh_term_restore)。
 */
enum { CONSOLE_IN, CONSOLE_OUT };
static const wchar_t *const s_console_names[] = { L"CONIN$", L"CONOUT$" };
#define WZSH_MODE_SET 0x80000000U

static HANDLE open_console(const wchar_t *device) {
    return CreateFileW(device, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

/* 今の設定に対応する入力モード。ウィジェットが動く間だけ有効にした Ctrl-C も含める */
static DWORD wanted_input_mode(DWORD current) {
    int lent = g_shm && g_shm->zle_interrupt_lent && is_zle_mode(&s_cur_tio);
    return input_mode_for(&s_cur_tio, current) | (lent ? ENABLE_PROCESSED_INPUT : 0);
}

/* 今の設定に対応する出力モード。Linux の端末と同じく、色などの制御列と、右端での折り返しは常に有効とする */
static DWORD wanted_output_mode(DWORD current) {
    int returns = (s_cur_tio.c_oflag & OPOST) && (s_cur_tio.c_oflag & ONLCR);
    DWORD mode = current | ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    return returns ? mode & ~DISABLE_NEWLINE_AUTO_RETURN : mode | DISABLE_NEWLINE_AUTO_RETURN;
}

/* モードを替え、このセッションが設定したものとして記録する。変える必要が無く、一度も変えていなければ、記録しない */
static void set_console_mode(HANDLE h, int which, DWORD current, DWORD wanted) {
    volatile DWORD *set = g_shm ? &g_shm->console_modes_set[which] : NULL;
    if (wanted == current ? !set || !*set : !SetConsoleMode(h, wanted)) return;
    if (set) *set = wanted | WZSH_MODE_SET;
}

/* 実際のモードが、choose が求めるものと違えば直す */
static void sync_console_mode(int which, DWORD (*choose)(DWORD)) {
    HANDLE h = open_console(s_console_names[which]);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) set_console_mode(h, which, mode, choose(mode));
    CloseHandle(h);
}

static void sync_console_modes(void) {
    sync_console_mode(CONSOLE_OUT, wanted_output_mode);
    sync_console_mode(CONSOLE_IN, wanted_input_mode);
}

void wzsh_console_use_utf8_pages(void) {
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
}

/* 起動時のコンソール設定。終了時に呼び出し元 (cmd や PowerShell) へ返すために控えておく */
static struct {
    DWORD modes[2];
    int has_mode[2];
    UINT in_cp, out_cp;
} s_original;

/* 折り返しは、fzf のように切って使うプログラムの背景で起動することもあるため、対話で端末を使うときに直す */
static DWORD initial_output_mode(DWORD current) {
    return current | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
}

static void remember_original_settings(void) {
    for (int which = CONSOLE_IN; which <= CONSOLE_OUT; which++) {
        HANDLE h = open_console(s_console_names[which]);
        if (h == INVALID_HANDLE_VALUE) continue;
        s_original.has_mode[which] = GetConsoleMode(h, &s_original.modes[which]);
        CloseHandle(h);
    }
    s_original.in_cp = GetConsoleCP();
    s_original.out_cp = GetConsoleOutputCP();
}

/*
 * starts_session は、既にあるセッションに加わるのではなく、新しく始めるときに真とする。
 * コードページは、UTF-8 をそのまま書く外部プログラムのために替える。セッションの途中で利用者が選んだものは保つ。
 */
void wzsh_term_init(int starts_session) {
    init_default_termios();
    if (starts_session) {
        remember_original_settings();
        wzsh_console_use_utf8_pages();
    }
    sync_console_mode(CONSOLE_OUT, initial_output_mode);
}

/*
 * 今のモードが、このセッションの設定したものか。違っていれば、他のプログラムが今使っている。
 * ただし cmd.exe は、起動時に入力モードへ行単位の設定を足し、終わっても残す。足されただけのものは、このセッションの
 * 設定とみなす。自分でモードを選ぶ fzf や ZLE は、足すだけでなく、設定の一部を下ろすため、当てはまらない。
 */
static int is_mode_ours(int which, DWORD set, DWORD current) {
    if (!(set & WZSH_MODE_SET)) return 0;
    set &= ~WZSH_MODE_SET;
    return set == current || (which == CONSOLE_IN && (current & set) == set);
}

/* このセッションが起動時から変え、今もそのままになっているビットだけを、起動時の値へ戻したモード */
static DWORD mode_without_ours(int which, DWORD current) {
    DWORD set = g_shm ? g_shm->console_modes_set[which] : 0;
    if (!is_mode_ours(which, set, current)) return current;
    set &= ~WZSH_MODE_SET;
    return current ^ ((set ^ s_original.modes[which]) & ~(set ^ current));
}

static void restore_mode(int which, int owns_terminal) {
    HANDLE h = s_original.has_mode[which] ? open_console(s_console_names[which]) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        DWORD wanted = owns_terminal ? s_original.modes[which] : mode_without_ours(which, mode);
        if (wanted != mode) SetConsoleMode(h, wanted);
    }
    CloseHandle(h);
}

static int should_restore_page(UINT original, UINT current, int owns_terminal) {
    return original && (owns_terminal || (original != CP_UTF8 && current == CP_UTF8));
}

/*
 * 起動した側の設定へ戻す。加わったセッションでは何もしない (Unix と同じく、stty などで変えた設定が残る)。
 * 最上位の zsh が別の zsh を exec した場合は、ラッパとして残った側が戻す。
 * 他のプログラムを挟んで起動された zsh は、背景にいる間に、別の zsh が端末を使い始めていることがある。控えた設定は
 * 古くなっているため、自分のセッションが変えたものだけを戻す。行の編集に使ったセッションは、終わるまで端末の持ち主で
 * あるため、中で動かしたプログラムが残した設定も含めて戻す。
 */
void wzsh_term_restore(void) {
    int owns_terminal = g_shm && g_shm->zle_pid != 0;
    restore_mode(CONSOLE_IN, owns_terminal);
    restore_mode(CONSOLE_OUT, owns_terminal);
    if (should_restore_page(s_original.in_cp, GetConsoleCP(), owns_terminal)) SetConsoleCP(s_original.in_cp);
    if (should_restore_page(s_original.out_cp, GetConsoleOutputCP(), owns_terminal)) SetConsoleOutputCP(s_original.out_cp);
}

/*
 * 他のプログラムが変えたモードを、今の設定に合わせて戻す。例えば、MSYS 製のプログラムは起動時の設定を控えて終了時に
 * 書き戻すため、ZLE の編集中に起動したものが終わると、Ctrl-C が効かなくなる。
 * fzf のように自分で設定を変えたプログラムを妨げないよう、前面の持ち主が替わる瞬間 (tcsetpgrp) と、
 * 対話シェル自身が前面にいる間に背景のジョブが終わったときに限って呼ぶ。
 */
void wzsh_console_reassert_modes(void) {
    if (g_ctty == WZSH_CTTY_CONSOLE && g_shm && g_shm->console_tio_ready) sync_console_modes();
}

/* read -k や read -q が残す設定か。ZLE の設定は INLCR が立ち、利用者が stty で選んだ設定には印がある */
static int is_leftover_cbreak(const struct termios *tio) {
    return !(tio->c_lflag & (ICANON | WZSH_EXPLICIT_RAW)) && (tio->c_lflag & ISIG) && !is_zle_mode(tio);
}

static void disable_win32_input_mode(void);
static int s_win32_input_leftover;      /* win32-input-mode の解除を、次に入力を待つときまで見送っている */

static ULONGLONG s_zle_busy_since;      /* ZLE が最後に入力を待ち終えた時刻 (0 = ZLE の中ではない) */
#define ZLE_BUSY_MS 50

/* Ctrl-C を有効にする。他の設定は変えず、行単位の設定になっている間は触らない */
static DWORD mode_with_interrupt_key(DWORD current) {
    return current & ENABLE_LINE_INPUT ? current : current | ENABLE_PROCESSED_INPUT;
}

/*
 * ZLE の設定では、Ctrl-C はただの文字として入力の列に入る。そのままでは、ウィジェットの中の処理や
 * 外部プログラムを止められない。その間だけ Ctrl-C を有効にし、ZLE が次に入力を待つときに戻す。
 * 編集中も有効にすると、プロンプトで押した Ctrl-C が、zsh を起動した側のプログラムにも届いてしまう。
 * 有効にするのは一度だけであり、後から起動したプログラムが、先に動いている fzf などの設定を壊すことはない。
 */
static void lend_interrupt_key(void) {
    if (!is_zle_mode(&s_cur_tio) || !has_interrupt_key(&s_cur_tio)) return;
    if (InterlockedExchange(&g_shm->zle_interrupt_lent, 1) == 0) sync_console_mode(CONSOLE_IN, mode_with_interrupt_key);
}

/* 編集中のモードを最後に確かめた時刻と、確かめ直す間隔 */
static ULONGLONG s_modes_checked;
#define MODE_CHECK_MS 250

static void sync_editing_modes(void) {
    sync_console_modes();
    s_modes_checked = GetTickCount64();
}

/* ZLE で編集している zsh 自身か。サブシェルは、親の編集中のモードを受け持たない */
static int is_editor(void) {
    return g_shm && !g_is_forked_child && is_zle_mode(&s_cur_tio);
}

/*
 * ZLE が端末の入力を待つ間に、繰り返し呼ぶ。背景の cmd.exe などは、起動した時点でモードを変える。変わったことを知らせる
 * 仕組みは Windows に無く、次の打鍵まで放っておくと、その打鍵が Ctrl-C なら、zsh を起動した側へ届いてしまう。
 */
void wzsh_console_watch_modes(void) {
    if (is_editor() && GetTickCount64() - s_modes_checked >= MODE_CHECK_MS) sync_editing_modes();
}

/* この zsh より後に始まったプロセスが、同じセッションで動いているか。編集中であれば、背景のジョブである */
static int has_background_process(void) {
    int found = 0;
    wzsh_shm_lock();
    for (int i = 0; g_my_slot && i < g_shm->procs_used && !found; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        found = s->in_use && s->state == WZSH_PROC_RUNNING && s->birth_seq - g_my_slot->birth_seq > 0 &&
                !wzsh_shm_drop_stale_slot(s);
    }
    wzsh_shm_unlock();
    return found;
}

/* 入力を待つ長さを、モードを確かめ直す間隔までに抑える。背景のジョブが無ければ、無駄に起きないようそのまま返す */
static DWORD limit_editing_wait(DWORD limit) {
    return limit > MODE_CHECK_MS && is_editor() && has_background_process() ? MODE_CHECK_MS : limit;
}

static size_t keybuf_count(void) {
    return (s_key_tail + WZSH_KEYBUF_SIZE - s_key_head) % WZSH_KEYBUF_SIZE;
}

/*
 * ZLE が入力を待ち始めるときに、端末を編集中の設定へ戻す。貸した Ctrl-C もここで返す。ウィジェットの中や背景で動いた
 * プログラムが変えたままにすると、修飾キーと、貼り付けの始まりを示す列が届かず、貼り付けた行がその場で実行される。
 * 貼り付けを遅くしないよう、手元に残りがある間は調べない。
 */
static void take_terminal_for_zle(void) {
    if (!g_shm || !is_zle_mode(&s_cur_tio)) return;
    g_shm->zle_pid = g_my_pid;
    int lent = g_shm->zle_interrupt_lent && InterlockedExchange(&g_shm->zle_interrupt_lent, 0);
    if (lent || (!g_is_forked_child && keybuf_count() == 0)) sync_editing_modes();
}

/*
 * ウィジェットの処理が長引いていれば Ctrl-C を有効にする。コマンドの実行と、端末以外を待つ間に繰り返し呼ぶ。
 * 打鍵のたびに動く短いウィジェットを遅くしないよう、一定時間続いたものに限る。
 */
void wzsh_console_check_busy_widget(void) {
    if (!s_zle_busy_since || g_is_forked_child || g_ctty != WZSH_CTTY_CONSOLE || !g_shm) return;
    if (g_shm->zle_interrupt_lent || (g_my_slot && g_my_slot->terminal_reads > 0)) return;
    if (GetTickCount64() - s_zle_busy_since >= ZLE_BUSY_MS) lend_interrupt_key();
}

/* 端末の入力を待ち始めたことと、待ち終えたことを記録する。待つ間に動くトラップも、待っている間に含まれる */
void wzsh_console_begin_read(void) {
    if (g_my_slot) InterlockedIncrement(&g_my_slot->terminal_reads);
    take_terminal_for_zle();
    if (s_win32_input_leftover && !g_is_forked_child) disable_win32_input_mode();
}

void wzsh_console_end_read(void) {
    if (g_my_slot) InterlockedDecrement(&g_my_slot->terminal_reads);
    s_zle_busy_since = is_zle_mode(&s_cur_tio) ? GetTickCount64() : 0;
}

/* いずれかの zsh が端末の入力を待っているか */
static int is_terminal_being_read(void) {
    int found = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used && !found; i++) {
        wzsh_proc_slot_t *s = &g_shm->procs[i];
        found = s->in_use && s->state == WZSH_PROC_RUNNING && s->terminal_reads > 0 && !wzsh_shm_drop_stale_slot(s);
    }
    wzsh_shm_unlock();
    return found;
}

/*
 * 外部プログラムを起動する前に呼び、Ctrl-C が効く設定にする。ZLE のウィジェットからの起動では lend_interrupt_key() による。
 * read -k や read -q は、端末を 1 文字ずつの入力 (cbreak) のままにする。Unix ではその後に起動したプログラムにも
 * Ctrl-C が効くが、コンソールでは効かないため、行単位の設定へ戻す。
 * 戻すのは一度だけであり、後から起動したプログラムが、先に動いている fzf などの設定を壊すことはない。
 * 端末の設定は共有しているため、サブシェルや別の zsh が残したものも戻せる。入力を待っている zsh がいれば、
 * その read -k が Enter を待つようになってしまうため触らない。
 */
void wzsh_console_prepare_for_program(int is_shell) {
    if (g_ctty != WZSH_CTTY_CONSOLE || !g_shm || !g_shm->console_tio_ready) return;
    if (g_shm->fg_pgid != 0 && g_shm->fg_pgid != g_my_pgid) return;
    int in_widget = is_zle_mode(&s_cur_tio);
    if (!in_widget && (is_shell || !is_leftover_cbreak(&s_cur_tio))) return;
    if (is_terminal_being_read()) return;
    if (in_widget) {
        lend_interrupt_key();
        return;
    }
    s_cur_tio.c_lflag |= ICANON;
    sync_console_modes();
}

/* 入力に並んだ記録のうち、最初の Ctrl-C の位置を返す。無ければ count を返す */
static DWORD find_interrupt_key(const INPUT_RECORD *irs, DWORD count) {
    DWORD i = 0;
    while (i < count && !(wzsh_is_character_event(&irs[i]) && irs[i].Event.KeyEvent.uChar.UnicodeChar == 0x03)) i++;
    return i;
}

/*
 * 未読の入力を、並んでいる Ctrl-C の手前まで捨てる。Ctrl-C が並ぶのは、処理が遅れている間に ZLE へ戻り、
 * 次の Ctrl-C が押された場合である。FlushConsoleInputBuffer() では、それまで失われる。
 */
static void drop_unread_input(HANDLE hIn) {
    INPUT_RECORD irs[256];
    DWORD queued, next, dropped;
    do {
        if (!PeekConsoleInputW(hIn, irs, 256, &queued)) return;
        next = find_interrupt_key(irs, queued);
        if (next == 0 || !wzsh_read_console_nowait(hIn, irs, next, &dropped)) return;
    } while (next == queued);
}

/*
 * 端末の Ctrl-C で、まだ読まれていない入力を捨てる (POSIX で NOFLSH が無いときの動作)。
 * 捨てないと、直前に打った文字が、中断した行ではなく次の行に現れる。
 * ハンドラスレッドから呼ばれるため、手元に読み込んだ分の消去は、各プロセスのメインスレッドの次の読み取りに任せる。
 */
void wzsh_console_discard_input(void) {
    HANDLE hIn = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
    if (g_shm) InterlockedIncrement(&g_shm->input_discards);
    if (hIn == INVALID_HANDLE_VALUE) return;
    drop_unread_input(hIn);
    CloseHandle(hIn);
}

/* 手元に読み込んだ入力をすべて捨てる */
static void discard_local_input(void) {
    s_key_head = s_key_tail = 0;
    wzsh_lineedit_discard();
}

static void apply_discard_request(void) {
    LONG seq = g_shm ? g_shm->input_discards : 0;
    if (seq != s_discard_seen) discard_local_input();
    s_discard_seen = seq;
}

/* 打ちかけの行を端末へ返す。Ctrl-C で捨てるべきものは返さない */
void wzsh_console_return_input(void) {
    apply_discard_request();
    wzsh_lineedit_return_input();
}

static void keybuf_push_byte(unsigned char b) {
    size_t next = (s_key_tail + 1) % WZSH_KEYBUF_SIZE;
    if (next != s_key_head) {
        s_keybuf[s_key_tail] = b;
        s_key_shown[s_key_tail] = 0;
        s_key_tail = next;
    }
}

/*
 * 文字を運ぶキーイベントであるか判定する。キーボード配列に無い文字 (絵文字等) と Alt + テンキー入力は、
 * 押下ではなく Alt キーの離上イベントに載って届く。
 */
int wzsh_is_character_event(const INPUT_RECORD *ir) {
    if (ir->EventType != KEY_EVENT) return 0;
    const KEY_EVENT_RECORD *key = &ir->Event.KeyEvent;
    return key->bKeyDown || (key->wVirtualKeyCode == VK_MENU && key->uChar.UnicodeChar != 0);
}

/*
 * NUL を表す打鍵 (Ctrl-Space と Ctrl-@) か。文字が 0 であるため、修飾キーだけの押下と区別する必要がある。
 * conhost は、NUL を今のキー配列で打てるキー ('2' など) か、キーの番号の無い記録として渡す。
 */
int wzsh_is_nul_key(const KEY_EVENT_RECORD *key) {
    if (!key->bKeyDown || key->uChar.UnicodeChar != 0) return 0;
    WORD vk = key->wVirtualKeyCode;
    /* AltGr は Ctrl と Alt の同時押しとして届く。AltGr と '2' のデッドキーも、文字が 0 になる */
    int ctrl_only = (key->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0 &&
                    !(key->dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED));
    return vk == 0 || (ctrl_only && (vk == '2' || vk == VK_SPACE || vk == VK_OEM_3));
}

/*
 * 行単位でない入力のエコー (stty -icanon や read -k)。行単位の入力では conhost がエコーするが、
 * 1 文字ずつ読むときは行わないため、端末の規約どおりここで補う。
 */
static void echo_raw_input(size_t start) {
    int echo = (s_cur_tio.c_lflag & ECHO) != 0;
    for (size_t i = start; i != s_key_tail; i = (i + 1) % WZSH_KEYBUF_SIZE) s_key_shown[i] = (unsigned char)echo;
    if (!echo) return;
    unsigned char out[256];
    size_t n = 0;
    for (size_t i = start; i != s_key_tail && n < sizeof(out) - 2; i = (i + 1) % WZSH_KEYBUF_SIZE) {
        unsigned char c = s_keybuf[i];
        if ((s_cur_tio.c_lflag & ECHOCTL) && (c < 0x20 || c == 0x7F) && c != '\t' && c != '\n') {
            out[n++] = '^';
            c ^= 0x40;
        }
        out[n++] = c;
    }
    HANDLE hOut = open_console(L"CONOUT$");
    if (hOut == INVALID_HANDLE_VALUE) return;
    wzsh_conout_write(hOut, (const char *)out, n);
    CloseHandle(hOut);
}

/* 文字を伴わない特殊キーの列。ENABLE_VIRTUAL_TERMINAL_INPUT に対応しない端末のために持つ。無ければ NULL */
static const char *special_key_sequence(WORD vk) {
    switch (vk) {
    case VK_UP:     return "\x1b[A";
    case VK_DOWN:   return "\x1b[B";
    case VK_RIGHT:  return "\x1b[C";
    case VK_LEFT:   return "\x1b[D";
    case VK_HOME:   return "\x1b[H";
    case VK_END:    return "\x1b[F";
    case VK_DELETE: return "\x1b[3~";
    case VK_INSERT: return "\x1b[2~";
    case VK_PRIOR:  return "\x1b[5~";
    case VK_NEXT:   return "\x1b[6~";
    default:        return NULL;
    }
}

#define KEY_BYTES 8

/*
 * 打鍵 1 回分が表すバイト列を out に入れ、長さを返す。文字を生まない記録では 0 を返す。
 * high は、2 つの記録に分かれて届く文字の前半を、次の呼び出しまで覚えておく場所である。
 */
static size_t encode_key(const INPUT_RECORD *ir, WCHAR *high, char out[KEY_BYTES]) {
    if (!wzsh_is_character_event(ir)) return 0;
    const KEY_EVENT_RECORD *key = &ir->Event.KeyEvent;
    WCHAR wc = key->uChar.UnicodeChar;
    if (wc == 0 && !wzsh_is_nul_key(key)) {
        const char *seq = special_key_sequence(key->wVirtualKeyCode);
        size_t n = seq ? strlen(seq) : 0;
        if (n) memcpy(out, seq, n);
        return n;
    }
    WCHAR first = *high;
    *high = wc >= 0xD800 && wc <= 0xDBFF ? wc : 0;
    if (*high) return 0;
    uint32_t cp = wc;
    if (wc >= 0xDC00 && wc <= 0xDFFF && first) {
        cp = 0x10000 + (((uint32_t)(first - 0xD800) << 10) | (uint32_t)(wc - 0xDC00));
    } else if ((s_cur_tio.c_iflag & ICRNL) && cp == '\r') {
        cp = '\n';
    } else if ((s_cur_tio.c_iflag & INLCR) && cp == '\n') {
        /* ZLE は読んだ後に CR と LF を入れ替える。変えないと、Ctrl-J が Enter になる */
        cp = '\r';
    }
    return wzsh_encode_utf8(cp, out);
}

/* 記録が表す、打鍵の繰り返しの数 */
static int repeat_count(const INPUT_RECORD *ir) {
    return ir->Event.KeyEvent.wRepeatCount ? ir->Event.KeyEvent.wRepeatCount : 1;
}

/* 今の設定で、届いた Ctrl-C を割り込みとして扱うか */
static int takes_interrupt_key(void) {
    return (s_cur_tio.c_lflag & ISIG) && s_cur_tio.c_cc[VINTR] == 0x03;
}

/* コンソール入力イベントを処理してリングバッファへ UTF-8 VT バイト列を積む */
static void pump_console_input_record(const INPUT_RECORD *ir) {
    if (ir->EventType == WINDOW_BUFFER_SIZE_EVENT) {
        wzsh_post_signal_to_self(SIGWINCH);
        return;
    }
    if (takes_interrupt_key() && find_interrupt_key(ir, 1) == 0) {
        /* 残すと、打ちかけの行の続きだけが、次の行のコマンドとして実行される */
        discard_local_input();
        wzsh_post_signal_to_self(SIGINT);
        return;
    }
    char bytes[KEY_BYTES];
    size_t n = encode_key(ir, &s_high_surrogate, bytes), start = s_key_tail;
    for (int r = n ? repeat_count(ir) : 0; r > 0; r--) {
        for (size_t i = 0; i < n; i++) keybuf_push_byte((unsigned char)bytes[i]);
    }
    echo_raw_input(start);
}

/* リングバッファから UTF-8 の 1 文字を取り出す */
static uint32_t keybuf_pop_codepoint(void) {
    uint32_t cp = s_keybuf[s_key_head];
    int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
    if (extra) cp &= 0x3F >> extra;
    s_key_head = (s_key_head + 1) % WZSH_KEYBUF_SIZE;
    while (extra-- > 0 && s_key_head != s_key_tail) {
        cp = (cp << 6) | (s_keybuf[s_key_head] & 0x3F);
        s_key_head = (s_key_head + 1) % WZSH_KEYBUF_SIZE;
    }
    return cp;
}

/* ZLE の先行入力の残りと、届いているキー入力から行を組み立てる。待たずに戻る */
static void prepare_canonical_line(HANDLE hIn) {
    while (keybuf_count() > 0 && !wzsh_lineedit_ready()) {
        int shown = s_key_shown[s_key_head];
        wzsh_lineedit_feed(hIn, &s_cur_tio, keybuf_pop_codepoint(), shown);
    }
    wzsh_lineedit_pump(hIn, &s_cur_tio);
}

/*
 * 端末の入力が終わったか。閉じられて消えた端末の入力は二度と届かず、待っても戻らない。ログオフとシャットダウンでは、
 * 通知を受けた後も端末がしばらく残る。待ち続けると、履歴を保存する前に OS に終了させられるため、通知を受けた時点で
 * 終わりとみなす。通知のシグナルを先に処理できるよう、読み取る側は、この結果を得てからシグナルを確かめる。
 */
static int is_console_lost(HANDLE hIn) {
    DWORD mode;
    if (g_my_slot && g_my_slot->hangup_delivered != WZSH_HANGUP_NONE) return 1;
    return g_shm && g_shm->console_closing && !GetConsoleMode(hIn, &mode);
}

/*
 * 前面のジョブの中で、対話でない zsh が作ったグループにいるか。setopt monitor を使うスクリプトは、子を別のグループに
 * するが、前面には移さない。背景とみなして止めると、再開させる者がおらず、スクリプトは Ctrl-C でも終わらない。
 * 前面を移すシェルに着く前に、前面のグループにいる親が見つかれば、その一部とみなす。
 */
int wzsh_is_part_of_foreground_job(void) {
    int found = 0;
    wzsh_shm_lock();
    const wzsh_proc_slot_t *s = wzsh_shm_find_proc(g_my_pid);
    while (s && !found && s->pgid != g_shm->shell_pgid) {
        found = s->pgid == g_shm->fg_pgid || s->left_pgid == g_shm->fg_pgid;
        s = wzsh_shm_find_proc(s->ppid);
    }
    wzsh_shm_unlock();
    return found;
}

/* 前面でないジョブにいるか。別のセッションへ移ったプロセス (setsid) は、Unix と同じく制限を受けない */
static int is_background_group(void) {
    if (g_ctty != WZSH_CTTY_CONSOLE || !g_shm || g_shm->fg_pgid == 0) return 0;
    return g_shm->fg_pgid != (DWORD)wzsh_getpgrp() && !wzsh_is_part_of_foreground_job();
}

/*
 * 前面でなくても、端末を使おうとしたときに止めてはならないグループか。次の 2 つが当たる。
 * シェル自身のグループは、止めても再開させる者がいない。パイプラインの右側の read のように、ジョブを前面にしたまま
 * 読むことがある。<(...) の中を止めると、受け取るプログラムはパイプを読む前で待ち続け、Ctrl-C でも終わらない。
 */
static int must_not_stop(void) {
    if (wzsh_shell_group() == (DWORD)wzsh_getpgrp()) return 1;
    wzsh_shm_lock();
    const wzsh_proc_slot_t *leader = wzsh_shm_find_proc(g_my_pgid);
    int feeding = leader && leader->feeds_procsubst;
    wzsh_shm_unlock();
    return feeding;
}

/* 背景のジョブとして端末を読もうとしているか */
static int is_background_reader(void) {
    return is_background_group() && !must_not_stop();
}

/* 背景にいる間は、前面へ戻されるまで止まって待つ。読めるようになれば 0 を、読めなければ errno を設定して -1 を返す */
static int wait_until_foreground(void) {
    while (is_background_reader()) {
        if (wzsh_stop_for_terminal(SIGTTIN) < 0) return -1;
    }
    return 0;
}

/* コンソールに読み取り可能なキー入力が存在するかノンブロッキング確認する。入力の終わりも、読み取り可能とする */
int wzsh_console_input_ready(HANDLE hConIn) {
    apply_discard_request();
    if (is_console_lost(hConIn)) return 1;
    /* 調べるだけでも行の組み立てのために入力を取り出すため、前面のシェルへ打たれた文字に触れない */
    if (is_background_reader()) return 0;
    if (s_cur_tio.c_lflag & ICANON) {
        /* Linux の端末と同じく、行が確定するまでは読み取り可能としない */
        prepare_canonical_line(hConIn);
        return wzsh_lineedit_ready();
    }
    if (keybuf_count() > 0) return 1;
    INPUT_RECORD ir;
    DWORD peeked = 0;
    while (PeekConsoleInputW(hConIn, &ir, 1, &peeked) && peeked > 0) {
        if (wzsh_is_character_event(&ir)) {
            if (ir.Event.KeyEvent.uChar.UnicodeChar != 0 || wzsh_is_nul_key(&ir.Event.KeyEvent) ||
                (ir.Event.KeyEvent.wVirtualKeyCode >= VK_PRIOR && ir.Event.KeyEvent.wVirtualKeyCode <= VK_DELETE)) {
                return 1;
            }
        }
        if (ir.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            wzsh_read_console_nowait(hConIn, &ir, 1, &peeked);
            wzsh_post_signal_to_self(SIGWINCH);
            continue;
        }
        /* キー離上やモディファイア単体押下は破棄して次を見る */
        wzsh_read_console_nowait(hConIn, &ir, 1, &peeked);
    }
    return 0;
}

/* 並んでいる入力の写しを返す。取り出さない。無ければ NULL を返す */
static INPUT_RECORD *peek_queued_input(HANDLE hIn, DWORD *count) {
    DWORD queued = 0;
    *count = 0;
    if (!GetNumberOfConsoleInputEvents(hIn, &queued) || queued == 0) return NULL;
    INPUT_RECORD *irs = (INPUT_RECORD *)malloc(queued * sizeof(*irs));
    if (irs && !PeekConsoleInputW(hIn, irs, queued, count)) *count = 0;
    return irs;
}

/*
 * ZLE の設定では、Ctrl-C も普通のキーとして入力に並び、zsh が読んだ時点でシグナルになる。読まずに終わる場合に備え、
 * 並んでいる分を取り出してシグナルにする。それより前の先行入力は捨てる。取り出せば 1 を返す。
 */
static int take_unread_interrupt(HANDLE hIn) {
    DWORD queued;
    INPUT_RECORD *irs = takes_interrupt_key() ? peek_queued_input(hIn, &queued) : NULL;
    if (!irs) return 0;
    DWORD i = find_interrupt_key(irs, queued);
    int found = i < queued;
    if (found) {
        wzsh_read_console_nowait(hIn, irs, i + 1, &queued);
        discard_local_input();
        wzsh_post_signal_to_self(SIGINT);
    }
    free(irs);
    return found;
}

/* 数えている途中の入力。行単位の設定では、改行までそろった分だけが読める */
typedef struct {
    size_t total, readable;
} input_size_t;

static void add_input_byte(input_size_t *size, char byte) {
    size->total++;
    if (!(s_cur_tio.c_lflag & ICANON) || byte == '\n') size->readable = size->total;
}

/*
 * 待たずに読めるバイト数 (FIONREAD)。続けて起動するプログラムが先行入力を受け取れるよう、入力は取り出さずに数える。
 * zsh は返した数だけ 1 バイトずつ読むため、多く答えると、次のキーが打たれるまで待たせてしまう。
 */
static int count_unread_input(HANDLE hIn) {
    input_size_t size = { 0, 0 };
    apply_discard_request();
    if (is_background_reader()) return 0;
    if (!(s_cur_tio.c_lflag & ICANON)) {
        while (take_unread_interrupt(hIn)) { }
    }
    for (size_t i = s_key_head; i != s_key_tail; i = (i + 1) % WZSH_KEYBUF_SIZE) add_input_byte(&size, (char)s_keybuf[i]);

    DWORD count;
    WCHAR high = s_high_surrogate;
    INPUT_RECORD *irs = peek_queued_input(hIn, &count);
    for (DWORD i = 0; i < count && size.total < WZSH_KEYBUF_SIZE; i++) {
        char bytes[KEY_BYTES];
        size_t n = encode_key(&irs[i], &high, bytes);
        for (int r = n ? repeat_count(&irs[i]) : 0; r > 0; r--) {
            for (size_t k = 0; k < n; k++) add_input_byte(&size, bytes[k]);
        }
    }
    free(irs);
    /* 手元の置き場に収まらない分は、読まれずに捨てられる */
    size_t readable = size.readable < WZSH_KEYBUF_SIZE ? size.readable : WZSH_KEYBUF_SIZE - 1;
    return (int)(readable + wzsh_lineedit_readable());
}

/* 端末から最後に入力を読み取った時刻 ($TTYIDLE と TMOUT の判定用) */
static time_t s_last_input_time;
#define LONG_WAIT_MS 500

/*
 * カノニカルモードの read()。行の組み立ては shim_lineedit.c で行い、待つ間もシグナルを処理する。
 */
static ssize_t read_canonical_line(HANDLE hIn, void *buf, size_t count) {
    for (;;) {
        if (wait_until_foreground() < 0) return -1;
        apply_discard_request();
        prepare_canonical_line(hIn);
        if (wzsh_lineedit_ready()) break;
        int lost = is_console_lost(hIn);
        if (wzsh_check_signals() > 0) {
            errno = EINTR;
            return -1;
        }
        if (lost) {
            errno = EIO;
            return -1;
        }
        HANDLE waits[2] = { hIn, g_my_sig_event };
        DWORD wr = WaitForMultipleObjects(g_my_sig_event ? 2 : 1, waits, FALSE, wzsh_alarm_limit_wait(INFINITE));
        if (wr == WAIT_FAILED) {
            wzsh_win32_err_to_errno(GetLastError());
            return -1;
        }
    }
    s_last_input_time = time(NULL);
    return wzsh_lineedit_take(buf, count);
}

/* コンソール (CONIN$) からの UTF-8 / VT シーケンス読み取り */
static ssize_t read_console(HANDLE hIn, void *buf, size_t count) {

    if (s_cur_tio.c_lflag & ICANON) {
        return read_canonical_line(hIn, buf, count);
    } else {
        /* Raw / ZLE モード: イベント駆動でシグナルと CONIN$ を同時待機 */
        int has_timeout = s_cur_tio.c_cc[VMIN] == 0;
        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)s_cur_tio.c_cc[VTIME] * 100U;
        while (keybuf_count() == 0) {
            wzsh_console_watch_modes();
            int lost = is_console_lost(hIn);
            if (wzsh_check_signals() > 0) {
                errno = EINTR;
                return -1;
            }
            if (lost) {
                errno = EIO;
                return -1;
            }
            HANDLE waits[2] = { hIn, g_my_sig_event };
            DWORD wcnt = g_my_sig_event ? 2 : 1;
            ULONGLONG now = GetTickCount64();
            DWORD wait_ms = !has_timeout ? INFINITE : now < deadline ? (DWORD)(deadline - now) : 0;
            DWORD wr = WaitForMultipleObjects(wcnt, waits, FALSE, wzsh_alarm_limit_wait(limit_editing_wait(wait_ms)));
            if (wr == WAIT_TIMEOUT) {
                if (has_timeout && GetTickCount64() >= deadline) return 0;
                /* alarm() かモードの確認の期限が来た。先頭へ戻って、SIGALRM の配送かモードの確認を行う */
                continue;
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
             * 空のまま待つ読み取りを行うと次のキーまで戻らず、シグナルの処理も止まる。
             */
            if (wait_until_foreground() < 0) return -1;
            DWORD queued = 0;
            if (GetNumberOfConsoleInputEvents(hIn, &queued) && queued == 0) continue;
            INPUT_RECORD irs[32];
            DWORD got_ev = 0;
            /* 同じ端末を読む他のプロセスが先に取り切ることがある。待つと、次のキーまでシグナルを処理できない */
            if (!wzsh_read_console_nowait(hIn, irs, 32, &got_ev)) {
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
    if (n > 0) s_last_input_time = time(NULL);
    return (ssize_t)n;
}

ssize_t wzsh_console_read(int fd, void *buf, size_t count) {
    init_default_termios();
    apply_discard_request();
    HANDLE hIn = wzsh_fd_get_handle(fd);
    if (hIn == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    if (wait_until_foreground() < 0) return -1;
    wzsh_console_begin_read();
    ssize_t n = read_console(hIn, buf, count);
    wzsh_console_end_read();
    return n;
}

/*
 * 端末以外を待ち始めた時刻 since を受け取り、待ちが続いていれば、その間は端末を操作していたものとみなす。
 * 他のプログラムが端末から読んだ時刻は調べられない。みなさないと、ZLE ウィジェットから起動した
 * プログラムを TMOUT 秒より長く操作しただけでログアウトする。
 * プロンプトの更新などで走る短いコマンドまで操作とみなすと TMOUT が効かなくなるため、一定時間続いたものに限る。
 */
void wzsh_console_note_wait(ULONGLONG since) {
    wzsh_console_check_busy_widget();
    if (GetTickCount64() - since >= LONG_WAIT_MS) s_last_input_time = time(NULL);
}

/* 端末から最後に入力を読み取った時刻。まだ無ければ、最初に問い合わせた時刻を返す */
time_t wzsh_console_last_input(void) {
    if (s_last_input_time == 0) s_last_input_time = time(NULL);
    return s_last_input_time;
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

    ssize_t written = wzsh_conout_write(hOut, (const char *)buf, count);
    DWORD err = written < 0 ? GetLastError() : 0;
    if (opened_temp) CloseHandle(hOut);
    if (written < 0) wzsh_win32_err_to_errno(err);
    return written;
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

/*
 * 前面でないグループからの設定の変更か。設定は共有しているため、許すと、前面の zsh が編集中でも切り替わる。
 * SIGTTOU を無視している場合は、Unix と同じく変更できる。
 */
static int is_background_of_terminal(void) {
    return is_background_group() && !(g_my_slot && ((g_my_slot->ignored_sigs >> SIGTTOU) & 1ULL));
}

/*
 * 設定を変えられるようになるまで待つ。拒むだけでは、続く read -k や read -s が、前面へ戻された後も元の設定のまま
 * 読み取り、Enter を待ったり、入力を表示したりする。変えられなければ errno を設定して -1 を返す。
 */
static int wait_to_change_terminal(void) {
    while (is_background_of_terminal()) {
        if (must_not_stop()) {
            errno = EIO;
            return -1;
        }
        if (wzsh_stop_for_terminal(SIGTTOU) < 0) return -1;
    }
    return 0;
}

/*
 * win32-input-mode を解除する。Codex 等の TUI がこのモードを残して終わると、conhost は以後のキー入力を
 * 「ESC [ 仮想キー ; ... _」の列で渡し、ZLE では文字として入力される。解除の指示は conhost が受け取り、
 * 外側の端末へは届かない。
 */
static void disable_win32_input_mode(void) {
    s_win32_input_leftover = 0;
    static const char sequence[] = "\x1b[?9001l";
    HANDLE hOut = open_console(L"CONOUT$");
    if (hOut == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (GetConsoleMode(hOut, &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        wzsh_conout_write(hOut, sequence, sizeof(sequence) - 1);
    }
    CloseHandle(hOut);
}

/* 自分の子が、前面のグループでまだ動いているか */
int wzsh_has_foreground_child(void) {
    int found = 0;
    wzsh_shm_lock();
    for (int i = 0; i < g_shm->procs_used && !found; i++) {
        const wzsh_proc_slot_t *s = &g_shm->procs[i];
        found = s->in_use && s->state == WZSH_PROC_RUNNING && s->ppid == g_my_pid && s->pgid == g_shm->fg_pgid;
    }
    wzsh_shm_unlock();
    return found;
}

/*
 * ZLE の編集中に、ウィジェットや背景のプログラムが終わったときに呼ぶ。この間は tcsetattr() を通らない。変わったモードと、
 * 残された win32-input-mode を戻す。前面のグループに他の子が残っていれば、それらを使っている最中の TUI でありうるため、
 * ZLE が次に入力を待つときに行う。
 */
void wzsh_console_reset_after_child(void) {
    if (g_ctty != WZSH_CTTY_CONSOLE || !g_shm || !g_shm->console_tio_ready || g_is_forked_child) return;
    if (!is_zle_mode(&s_cur_tio)) return;
    if (wzsh_has_foreground_child()) {
        s_win32_input_leftover = 1;
        return;
    }
    sync_console_modes();
    disable_win32_input_mode();
}

/* ZLE が行を読み終えてから設定を戻すまでに押された Ctrl-C は、誰も読まない。設定を戻した後に取り出す */
static void take_interrupt_after_zle(void) {
    HANDLE hIn = open_console(L"CONIN$");
    if (hIn == INVALID_HANDLE_VALUE) return;
    take_unread_interrupt(hIn);
    CloseHandle(hIn);
}

static int set_terminal_attributes(int fd, int optional_actions, const struct termios *termios_p) {
    if (!termios_p) { errno = EFAULT; return -1; }
    if (!wzsh_isatty(fd)) { errno = ENOTTY; return -1; }
    init_default_termios();
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    if (pty) {
        if (optional_actions == TCSAFLUSH) wzsh_pty_discard_input(fd);
        pty->tio = *termios_p;
        return 0;
    }
    if (wait_to_change_terminal() < 0) return -1;
    if (optional_actions == TCSAFLUSH) discard_local_input();
    if (!(termios_p->c_lflag & ICANON)) wzsh_lineedit_release(keybuf_push_byte);
    int was_zle = is_zle_mode(&s_cur_tio);
    s_cur_tio = *termios_p;
    if (g_shm) g_shm->zle_interrupt_lent = 0;
    s_zle_busy_since = 0;
    sync_console_modes();
    if (!(s_cur_tio.c_lflag & ICANON)) disable_win32_input_mode();
    else if (was_zle) take_interrupt_after_zle();
    return 0;
}

int wzsh_tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    int rc = set_terminal_attributes(fd, optional_actions, termios_p);
    if (termios_p) {
        WZSH_TRACE("tcsetattr", "fd=%d icanon=%d echo=%d isig=%d result=%d", fd, !!(termios_p->c_lflag & ICANON),
                   !!(termios_p->c_lflag & ECHO), !!(termios_p->c_lflag & ISIG), rc);
    }
    return rc;
}

int wzsh_tcdrain(int fd) { (void)fd; return 0; }
int wzsh_tcflow(int fd, int action) { (void)fd; (void)action; return 0; }
int wzsh_tcflush(int fd, int queue_selector) {
    if (queue_selector == TCIFLUSH || queue_selector == TCIOFLUSH) {
        if (wzsh_pty_from_fd(fd)) {
            wzsh_pty_discard_input(fd);
            return 0;
        }
        discard_local_input();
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
    WZSH_TRACE("tcsetpgrp", "fd=%d pgrp=%d", fd, (int)pgrp);
    wzsh_pty_t *pty = wzsh_pty_from_fd(fd);
    if (pty) {
        pty->fg_pgid = (DWORD)pgrp;
        return 0;
    }
    if (g_shm) {
        LONG old = InterlockedExchange((volatile LONG *)&g_shm->fg_pgid, (LONG)pgrp);
        if ((DWORD)pgrp == (DWORD)wzsh_getpgrp()) wzsh_interrupt_after_foreground();
        if (old != (LONG)pgrp) wzsh_console_reassert_modes();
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
            *nbytes = count_unread_input(wzsh_fd_get_handle(fd));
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
            wzsh_pty_set_leader(pty);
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
