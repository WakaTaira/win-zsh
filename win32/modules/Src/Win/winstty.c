/*
 * stty: 端末の設定を表示・変更する。使い方と表示は GNU coreutils に合わせる
 *
 * 端末の設定は、互換層が zsh のために保持しているもの (tcgetattr / tcsetattr) を対象とする。
 * 外部の stty は Windows コンソールの設定も zpty の設定も変えられない。
 * 端末が実現できない設定を名指しで指定されたときは、受け流さずにエラーにする。
 */
#include "wintools.mdh"

/* どの端末で効果があるか */
#define ON_CONSOLE 1
#define ON_PTY     2
#define ON_ALL     (ON_CONSOLE | ON_PTY)
#define INERT      4		/* 擬似端末では意味の無い設定。値だけを保持し、どちらの向きも受け付ける */

struct stty_flag {
    const char *name;
    char field;			/* 'i' 'o' 'c' 'l' (c_iflag など) */
    tcflag_t bits;		/* 0 なら、この互換層に無い設定。常に切れているものとして表示する */
    int where;
    int alias;			/* 表示には使わない別名 */
};

/* 並びは stty -a の表示順 */
static const struct stty_flag flags[] = {
    { "parenb", 'c', PARENB, 0, 0 }, { "parodd", 'c', PARODD, 0, 0 },
    { "cmspar", 'c', 0, 0, 0 },
    { "cs8", 'c', 0, 0, 0 },	/* 文字の長さ。stty_print_flags() が特別に扱う */
    { "hupcl", 'c', HUPCL, INERT, 0 }, { "hup", 'c', HUPCL, INERT, 1 },
    { "cstopb", 'c', CSTOPB, 0, 0 }, { "cread", 'c', CREAD, INERT, 0 },
    { "clocal", 'c', CLOCAL, INERT, 0 }, { "crtscts", 'c', 0, 0, 0 },

    { "ignbrk", 'i', IGNBRK, INERT, 0 }, { "brkint", 'i', BRKINT, INERT, 0 },
    { "ignpar", 'i', IGNPAR, INERT, 0 }, { "parmrk", 'i', PARMRK, INERT, 0 },
    { "inpck", 'i', INPCK, INERT, 0 }, { "istrip", 'i', ISTRIP, 0, 0 },
    { "inlcr", 'i', INLCR, ON_PTY, 0 }, { "igncr", 'i', IGNCR, ON_PTY, 0 },
    { "icrnl", 'i', ICRNL, ON_ALL, 0 }, { "ixon", 'i', IXON, INERT, 0 },
    { "ixoff", 'i', IXOFF, 0, 0 }, { "tandem", 'i', IXOFF, 0, 1 },
    { "iuclc", 'i', IUCLC, 0, 0 }, { "ixany", 'i', IXANY, 0, 0 },
    { "imaxbel", 'i', IMAXBEL, INERT, 0 }, { "iutf8", 'i', IUTF8, INERT, 0 },

    { "opost", 'o', OPOST, ON_ALL, 0 }, { "olcuc", 'o', OLCUC, 0, 0 },
    { "ocrnl", 'o', OCRNL, 0, 0 }, { "onlcr", 'o', ONLCR, ON_ALL, 0 },
    { "onocr", 'o', ONOCR, 0, 0 }, { "onlret", 'o', ONLRET, 0, 0 },
    { "ofill", 'o', OFILL, 0, 0 }, { "ofdel", 'o', OFDEL, 0, 0 },

    { "isig", 'l', ISIG, ON_ALL, 0 }, { "icanon", 'l', ICANON, ON_ALL, 0 },
    { "iexten", 'l', IEXTEN, INERT, 0 }, { "echo", 'l', ECHO, ON_ALL, 0 },
    { "echoe", 'l', ECHOE, INERT, 0 }, { "crterase", 'l', ECHOE, INERT, 1 },
    { "echok", 'l', ECHOK, INERT, 0 }, { "echonl", 'l', ECHONL, 0, 0 },
    { "noflsh", 'l', NOFLSH, ON_PTY, 0 }, { "xcase", 'l', 0, 0, 0 },
    { "tostop", 'l', TOSTOP, 0, 0 }, { "echoprt", 'l', ECHOPRT, 0, 0 },
    { "prterase", 'l', ECHOPRT, 0, 1 }, { "echoctl", 'l', ECHOCTL, ON_ALL, 0 },
    { "ctlecho", 'l', ECHOCTL, ON_ALL, 1 }, { "echoke", 'l', ECHOKE, INERT, 0 },
    { "crtkill", 'l', ECHOKE, INERT, 1 }, { "flusho", 'l', FLUSHO, 0, 0 },
    { "extproc", 'l', 0, 0, 0 },
    { NULL, 0, 0, 0, 0 }
};

struct stty_char {
    const char *name;
    int index;
    int any_on_pty;		/* 擬似端末では任意の文字に変えられる */
    int alias;
};

/* 並びは stty -a の表示順 */
static const struct stty_char chars[] = {
    { "intr", VINTR, 1, 0 }, { "quit", VQUIT, 1, 0 }, { "erase", VERASE, 1, 0 },
    { "kill", VKILL, 1, 0 }, { "eof", VEOF, 1, 0 }, { "eol", VEOL, 0, 0 },
    { "eol2", VEOL2, 0, 0 }, { "swtch", VSWTC, 0, 0 }, { "start", VSTART, 1, 0 },
    { "stop", VSTOP, 1, 0 }, { "susp", VSUSP, 1, 0 }, { "rprnt", VREPRINT, 0, 0 },
    { "werase", VWERASE, 0, 0 }, { "lnext", VLNEXT, 0, 0 },
    { "discard", VDISCARD, 0, 0 }, { "flush", VDISCARD, 0, 1 },
    { NULL, 0, 0, 0 }
};

/* 複数の設定をまとめて変える指定。端末が実現できない成分も、GNU と同じ値にして受け付ける */
struct stty_combo {
    const char *name;
    int negatable;
    const char *on, *off;
};

#define STTY_RAW "-ignbrk -brkint -ignpar -parmrk -inpck -istrip -inlcr -igncr -icrnl -ixon " \
    "-ixoff -icanon -opost -isig -iuclc -ixany -imaxbel min=1 time=0"
#define STTY_COOKED "brkint ignpar istrip icrnl ixon opost isig icanon eof=^D"

static const struct stty_combo combos[] = {
    { "raw", 1, STTY_RAW, STTY_COOKED }, { "cooked", 1, STTY_COOKED, STTY_RAW },
    { "cbreak", 1, "-icanon", "icanon" },
    { "nl", 1, "-icrnl -onlcr", "icrnl -inlcr -igncr onlcr -ocrnl -onlret" },
    { "ek", 0, "erase=^? kill=^U", NULL },
    { "crt", 0, "echoe echoctl echoke", NULL },
    { "dec", 0, "echoe echoctl echoke -ixany intr=^C erase=^? kill=^U", NULL },
    { "decctlq", 1, "-ixany", "ixany" },
    { "pass8", 1, "-parenb -istrip", "istrip" },
    { "litout", 1, "-parenb -istrip -opost", "istrip opost" },
    { NULL, 0, NULL, NULL }
};

/* 通信速度の定数と bps の対応 */
static const struct { speed_t code; int bps; } speeds[] = {
    { B0, 0 }, { B50, 50 }, { B75, 75 }, { B110, 110 }, { B134, 134 }, { B150, 150 },
    { B200, 200 }, { B300, 300 }, { B600, 600 }, { B1200, 1200 }, { B1800, 1800 },
    { B2400, 2400 }, { B4800, 4800 }, { B9600, 9600 }, { B19200, 19200 },
    { B38400, 38400 }, { B57600, 57600 }, { B115200, 115200 }, { B230400, 230400 }
};
#define SPEED_COUNT ((int)(sizeof(speeds)/sizeof(*speeds)))

struct stty_state {
    char *nam;
    int fd;
    char *device;		/* 報告に使う名前 */
    int where;			/* ON_CONSOLE または ON_PTY */
    struct termios tio;
    struct winsize ws;
    int tio_changed, ws_changed;
    int icanon_named;		/* 行単位の入力にするかどうかを指定された */
    char **all;			/* 引数すべて (外部コマンドへの引き継ぎ用) */
};

/* 設定 1 個を処理した結果 */
enum { STTY_OK, STTY_ERROR, STTY_NOT_MINE };

/* --- 表示 --- */

/* 端末の幅で折り返しながら 1 語ずつ出力する */
struct stty_line {
    int column, width;
};

#include "winstty.pro"

/**/
static void
stty_word(struct stty_line *l, const char *text)
{
    int len = (int)strlen(text);

    if (l->column > 0) {
	if (l->column + 1 + len > l->width) {
	    putchar('\n');
	    l->column = 0;
	} else {
	    putchar(' ');
	    l->column++;
	}
    }
    fputs(text, stdout);
    l->column += len;
}

/**/
static void
stty_newline(struct stty_line *l)
{
    if (l->column)
	putchar('\n');
    l->column = 0;
}

/**/
static int
stty_output_width(void)
{
    struct winsize ws;

    if (isatty(1) && ioctl(1, TIOCGWINSZ, (char *)&ws) == 0 && ws.ws_col)
	return ws.ws_col;
    return 80;
}

/**/
static tcflag_t *
stty_field(struct termios *tio, char field)
{
    return field == 'i' ? &tio->c_iflag : field == 'o' ? &tio->c_oflag :
	field == 'c' ? &tio->c_cflag : &tio->c_lflag;
}

/* 制御文字を ^C や M-a の形にする */
/**/
static char *
stty_visible(cc_t c, char *buf)
{
    char *p = buf;

    if (c == _POSIX_VDISABLE)
	return strcpy(buf, "<undef>");
    if (c >= 0x80) {
	*p++ = 'M';
	*p++ = '-';
	c -= 0x80;
    }
    if (c < 0x20 || c == 0x7f) {
	*p++ = '^';
	c ^= 0x40;
    }
    *p++ = c;
    *p = '\0';
    return buf;
}

/**/
static int
stty_bps(speed_t code)
{
    int i;

    for (i = 0; i < SPEED_COUNT; i++)
	if (speeds[i].code == code)
	    return speeds[i].bps;
    return 0;
}

/**/
static void
stty_print_speed(const struct stty_state *s, struct stty_line *l)
{
    int in = stty_bps(s->tio.c_ispeed), out = stty_bps(s->tio.c_ospeed);
    char buf[80];

    if (in == out)
	sprintf(buf, "speed %d baud;", out);
    else
	sprintf(buf, "ispeed %d baud; ospeed %d baud;", in, out);
    stty_word(l, buf);
}

/* 特殊文字を表示する。base があれば、それと異なるものだけにする */
/**/
static void
stty_print_chars(const struct stty_state *s, struct stty_line *l, const struct termios *base)
{
    const struct stty_char *c;
    char buf[64], text[8];

    for (c = chars; c->name; c++) {
	if (c->alias || (base && base->c_cc[c->index] == s->tio.c_cc[c->index]))
	    continue;
	sprintf(buf, "%s = %s;", c->name, stty_visible(s->tio.c_cc[c->index], text));
	stty_word(l, buf);
    }
    if (!base || !(s->tio.c_lflag & ICANON)) {
	sprintf(buf, "min = %d;", s->tio.c_cc[VMIN]);
	stty_word(l, buf);
	sprintf(buf, "time = %d;", s->tio.c_cc[VTIME]);
	stty_word(l, buf);
    }
}

/* 設定の有無を表示する。base があれば、それと異なるものだけにする */
/**/
static void
stty_print_flags(struct stty_state *s, struct stty_line *l, struct termios *base)
{
    const struct stty_flag *f;
    char field = flags[0].field, buf[32];

    for (f = flags; f->name; f++) {
	int on = (*stty_field(&s->tio, f->field) & f->bits) != 0;
	if (f->field != field)
	    stty_newline(l);
	field = f->field;
	if (f->alias || (base && on == ((*stty_field(base, f->field) & f->bits) != 0)))
	    continue;
	sprintf(buf, "%s%s", on || !strcmp(f->name, "cs8") ? "" : "-", f->name);
	stty_word(l, buf);
    }
    stty_newline(l);
}

/* stty (引数なし): 初期設定との違い。stty -a: すべて */
/**/
static void
stty_print_settings(struct stty_state *s, int all)
{
    struct stty_line l = { 0, stty_output_width() };
    struct termios sane;
    char buf[64];

    wzsh_default_termios(&sane);
    stty_print_speed(s, &l);
    if (all) {
	sprintf(buf, "rows %d; columns %d;", s->ws.ws_row, s->ws.ws_col);
	stty_word(&l, buf);
    }
    stty_word(&l, "line = 0;");
    stty_newline(&l);
    stty_print_chars(s, &l, all ? NULL : &sane);
    stty_newline(&l);
    stty_print_flags(s, &l, all ? NULL : &sane);
}

/* stty -g: 後で stty に渡して復元できる形 */
/**/
static void
stty_print_saved(const struct stty_state *s)
{
    int i;

    printf("%x:%x:%x:%x", s->tio.c_iflag, s->tio.c_oflag, s->tio.c_cflag,
	   s->tio.c_lflag & ~WZSH_EXPLICIT_RAW);
    for (i = 0; i < NCCS; i++)
	printf(":%x", s->tio.c_cc[i]);
    putchar('\n');
}

/* --- 変更 --- */

/* この端末では実現できない設定であることを報告する */
/**/
static int
stty_unsupported(const struct stty_state *s, const char *what)
{
    zwarnnam(s->nam, "%s: not supported by %s", what,
	     s->where == ON_CONSOLE ? "the Windows console" : "zsh pseudo-terminals");
    return STTY_ERROR;
}

/* 10 進・8 進・16 進の数を読む。誤りなら -1 */
/**/
static long
stty_number(const struct stty_state *s, const char *arg, long max)
{
    char *end;
    long n = strtol(arg, &end, 0);

    if (idigit(*arg) && !*end && n <= max)
	return n;
    zwarnnam(s->nam, "invalid integer argument: '%s'", arg);
    return -1;
}

/* 特殊文字の指定 (^C、undef、文字そのもの、番号) を読む。誤りなら -1 */
/**/
static int
stty_parse_char(const struct stty_state *s, char *arg)
{
    char *text = unmetafy(dupstring(arg), NULL);

    if (!*text || !strcmp(text, "^-") || !strcmp(text, "undef"))
	return _POSIX_VDISABLE;
    if (!text[1] && !idigit(*text))
	return (unsigned char)(*text);
    if (text[0] == '^' && text[1] && !text[2])
	return text[1] == '?' ? 0x7f : (unsigned char)(text[1]) & 0x1f;
    return (int)stty_number(s, text, 255);
}

/*
 * 名指しで指定された特殊文字が、この端末で効くか。コンソールの行編集や Ctrl-C は Windows 側が
 * 決まったキーで処理するため、初期値か無効にしかできない (後退キーは ^H と ^? を区別しない)。
 */
/**/
static int
stty_char_works(const struct stty_state *s, const struct stty_char *c, int value)
{
    struct termios sane;

    wzsh_default_termios(&sane);
    if (value == sane.c_cc[c->index] || value == s->tio.c_cc[c->index])
	return 1;
    if (s->where == ON_PTY)
	return c->any_on_pty || value == _POSIX_VDISABLE;
    if (c->index == VERASE)
	return value == '\b';
    return value == _POSIX_VDISABLE && c->index != VKILL && c->index != VWERASE;
}

/**/
static int
stty_set_char(struct stty_state *s, const struct stty_char *c, char *arg)
{
    int value = stty_parse_char(s, arg);

    if (value < 0)
	return STTY_ERROR;
    if (!stty_char_works(s, c, value))
	return stty_unsupported(s, zhtricat(c->name, " ", arg));
    s->tio.c_cc[c->index] = (cc_t)value;
    s->tio_changed = 1;
    return STTY_OK;
}

/* 設定の有無を変える。named が真なら、この端末で効かない変更を拒む */
/**/
static int
stty_set_flag(struct stty_state *s, const char *name, int on, int named)
{
    const struct stty_flag *f;
    tcflag_t *field;

    for (f = flags; f->name && strcmp(f->name, name); f++)
	;
    if (!f->name || !strcmp(name, "cs8"))
	return STTY_NOT_MINE;
    field = stty_field(&s->tio, f->field);
    if (named && on != ((*field & f->bits) != 0) && !(f->where & (s->where | INERT)))
	/* 切る方向は、まとめ指定で入った値を戻すだけなので常に認める */
	if (on)
	    return stty_unsupported(s, name);
    *field = on ? *field | f->bits : *field & ~f->bits;
    if (f->field == 'l' && f->bits == ICANON)
	s->icanon_named = 1;
    s->tio_changed = 1;
    return STTY_OK;
}

/* まとめ指定の成分 ("-icanon"、"min=1"、"eof=^D" の並び) を適用する */
/**/
static void
stty_apply_list(struct stty_state *s, const char *list)
{
    char **words = sepsplit(dupstring(list), " ", 0, 1), text[8];
    const struct stty_char *c;

    for (; *words; words++) {
	char *value = strchr(*words, '=');
	if (!value) {
	    int on = **words != '-';
	    stty_set_flag(s, *words + !on, on, 0);
	    continue;
	}
	*value++ = '\0';
	if (!strcmp(*words, "min") || !strcmp(*words, "time")) {
	    s->tio.c_cc[**words == 'm' ? VMIN : VTIME] = (cc_t)atoi(value);
	    continue;
	}
	for (c = chars; c->name; c++)
	    if (!strcmp(c->name, *words))
		s->tio.c_cc[c->index] = (cc_t)stty_parse_char(s, strcpy(text, value));
    }
    s->tio_changed = 1;
}

/**/
static int
stty_set_combo(struct stty_state *s, const char *name, int on)
{
    const struct stty_combo *c;

    for (c = combos; c->name && strcmp(c->name, name); c++)
	;
    if (!c->name || (!on && !c->negatable))
	return STTY_NOT_MINE;
    stty_apply_list(s, on ? c->on : c->off);
    return STTY_OK;
}

/* stty sane。通信速度は変えない */
/**/
static int
stty_set_sane(struct stty_state *s)
{
    speed_t in = s->tio.c_ispeed, out = s->tio.c_ospeed;

    wzsh_default_termios(&s->tio);
    s->tio.c_ispeed = in;
    s->tio.c_ospeed = out;
    s->tio_changed = 1;
    return STTY_OK;
}

/* 通信速度。擬似端末でもコンソールでも値を記憶するだけで、GNU と同じく動作には影響しない */
/**/
static int
stty_set_speed(struct stty_state *s, const char *arg, int in, int out)
{
    int i, bps = atoi(arg);

    for (i = 0; i < SPEED_COUNT; i++) {
	if (!idigit(*arg) || speeds[i].bps != bps)
	    continue;
	if (in)
	    s->tio.c_ispeed = speeds[i].code;
	if (out)
	    s->tio.c_ospeed = speeds[i].code;
	s->tio_changed = 1;
	return STTY_OK;
    }
    zwarnnam(s->nam, "invalid speed: '%s'", arg);
    return STTY_ERROR;
}

/* 端末の大きさ。コンソールの大きさはウィンドウが決めるため、変更できない */
/**/
static int
stty_set_size(struct stty_state *s, const char *name, const char *arg)
{
    unsigned short *side = *name == 'r' ? &s->ws.ws_row : &s->ws.ws_col;
    long n = stty_number(s, arg, 65535);

    if (n < 0)
	return STTY_ERROR;
    if (n != *side && s->where == ON_CONSOLE)
	return stty_unsupported(s, zhtricat(name, " ", arg));
    s->ws_changed |= n != *side;
    *side = (unsigned short)n;
    return STTY_OK;
}

/* stty -g の出力を読み戻す。形が違えば STTY_NOT_MINE */
/**/
static int
stty_restore(struct stty_state *s, const char *arg)
{
    struct termios tio = s->tio;
    tcflag_t *fields[4] = { &tio.c_iflag, &tio.c_oflag, &tio.c_cflag, &tio.c_lflag };
    char *end;
    int i;

    for (i = 0; i < 4 + NCCS; i++, arg = end + 1) {
	unsigned long v = strtoul(arg, &end, 16);
	if (end == arg || *end != (i == 3 + NCCS ? '\0' : ':') || (i >= 4 && v > 255))
	    return STTY_NOT_MINE;
	if (i < 4)
	    *fields[i] = (tcflag_t)v;
	else
	    tio.c_cc[i - 4] = (cc_t)v;
    }
    s->tio = tio;
    s->tio_changed = s->icanon_named = 1;
    return STTY_OK;
}

/* 値を 1 個取る設定を処理する */
/**/
static int
stty_set_with_value(struct stty_state *s, char *name, char *value)
{
    const struct stty_char *c;
    long n;

    for (c = chars; c->name; c++)
	if (!strcmp(c->name, name))
	    return stty_set_char(s, c, value);
    if (!strcmp(name, "ispeed"))
	return stty_set_speed(s, value, 1, 0);
    if (!strcmp(name, "ospeed"))
	return stty_set_speed(s, value, 0, 1);
    if (*name == 'r' || *name == 'c')
	return stty_set_size(s, name, value);
    if ((n = stty_number(s, value, *name == 'l' ? 0 : 255)) < 0)
	return STTY_ERROR;
    if (*name != 'l') {		/* line (回線規約) は 0 しか無い */
	s->tio.c_cc[*name == 'm' ? VMIN : VTIME] = (cc_t)n;
	s->tio_changed = 1;
    }
    return STTY_OK;
}

/**/
static int
stty_takes_value(const char *name)
{
    static const char *const names[] = {
	"rows", "cols", "columns", "min", "time", "ispeed", "ospeed", "line", NULL
    };
    const struct stty_char *c;
    int i;

    for (i = 0; names[i]; i++)
	if (!strcmp(names[i], name))
	    return 1;
    for (c = chars; c->name; c++)
	if (!strcmp(c->name, name))
	    return 1;
    return 0;
}

/* 値を取らない設定を処理する */
/**/
static int
stty_set_plain(struct stty_state *s, char *arg)
{
    int on = *arg != '-', rc;
    char *name = arg + !on;

    if (!strcmp(arg, "sane"))
	return stty_set_sane(s);
    if (!strcmp(name, "tabs") || !strcmp(arg, "tab0") || !strcmp(arg, "cs8") ||
	!strcmp(name, "drain"))
	return on || *name == 'd' ? STTY_OK : stty_unsupported(s, arg);
    if (!strcmp(arg, "size")) {
	printf("%d %d\n", s->ws.ws_row, s->ws.ws_col);
	return STTY_OK;
    }
    if (!strcmp(arg, "speed")) {
	printf(s->tio.c_ispeed == s->tio.c_ospeed ? "%d\n" : "%d %d\n",
	       stty_bps(s->tio.c_ispeed), stty_bps(s->tio.c_ospeed));
	return STTY_OK;
    }
    if ((rc = stty_set_combo(s, name, on)) != STTY_NOT_MINE ||
	(rc = stty_set_flag(s, name, on, 1)) != STTY_NOT_MINE)
	return rc;
    if (strchr(arg, ':'))
	return stty_restore(s, arg);
    if (idigit(*arg) && !arg[strspn(arg, "0123456789")])
	return stty_set_speed(s, arg, 1, 1);
    return STTY_NOT_MINE;
}

/* --- 端末への適用 --- */

/*
 * zsh が次の行編集の後で戻す設定 (shttyinfo) を、変更後の状態に合わせる。外部コマンドの終了時に
 * zsh が行うことと同じで、ttyctl -f で固定されていれば、逆に端末の方を固定した設定へ戻す。
 */
/**/
static void
stty_sync_shell(void)
{
    if (SHTTY == -1 || zleactive || !tool_in_main_shell() || !interact)
	return;
    if (ttyfrozen)
	settyinfo(&shttyinfo);
    else
	gettyinfo(&shttyinfo);
}

/**/
static int
stty_commit(struct stty_state *s)
{
    if (s->ws_changed && ioctl(s->fd, TIOCSWINSZ, (char *)&s->ws) < 0) {
	zwarnnam(s->nam, "%s: %e", s->device, errno);
	return 1;
    }
    /* 指定が無ければ、read -k の残した設定を、利用者が選んだものとは扱わない */
    if (s->tio.c_lflag & ICANON)
	s->tio.c_lflag &= ~WZSH_EXPLICIT_RAW;
    else if (s->icanon_named)
	s->tio.c_lflag |= WZSH_EXPLICIT_RAW;
    if (s->tio_changed && tcsetattr(s->fd, TCSADRAIN, &s->tio) < 0) {
	zwarnnam(s->nam, "%s: %e", s->device, errno);
	return 1;
    }
    if (s->tio_changed || s->ws_changed)
	stty_sync_shell();
    return 0;
}

/* 知らない設定を受けたときの処理。同名の外部コマンドがあれば引き継ぐ */
/**/
static int
stty_unknown(struct stty_state *s, const char *arg)
{
    struct tool_args a;

    tool_args_init(&a, s->nam, s->all, "", NULL, 0);
    a.problem = zhtricat("invalid argument '", arg, "'");
    return tool_fallback(&a, 1);
}

/* 設定を順に読み取り、すべて正しければまとめて適用する */
/**/
static int
stty_change(struct stty_state *s, char **settings)
{
    int rc;

    for (; *settings; settings++) {
	char *name = *settings;
	if (stty_takes_value(name)) {
	    if (!settings[1]) {
		zwarnnam(s->nam, "missing argument to '%s'", name);
		return 1;
	    }
	    rc = stty_set_with_value(s, name, *++settings);
	} else
	    rc = stty_set_plain(s, name);
	if (rc == STTY_NOT_MINE)
	    return stty_unknown(s, name);
	if (rc != STTY_OK)
	    return 1;
    }
    return stty_commit(s);
}

/* 対象の端末の現在の設定を読む */
/**/
static int
stty_load(struct stty_state *s)
{
    if (tcgetattr(s->fd, &s->tio) < 0) {
	zwarnnam(s->nam, "%s: %e", s->device, errno);
	return -1;
    }
    s->where = wzsh_tty_is_console(s->fd) ? ON_CONSOLE : ON_PTY;
    ioctl(s->fd, TIOCGWINSZ, (char *)&s->ws);
    return 0;
}

/**/
static int
stty_run(struct stty_state *s, int show, char **settings)
{
    if (stty_load(s) < 0)
	return 1;
    if (show == 'g')
	stty_print_saved(s);
    else if (show == 'a' || !*settings)
	stty_print_settings(s, show == 'a');
    else
	return stty_change(s, settings);
    return 0;
}

/* オプションと設定を分ける。"-echo" のような設定もあるため、共通の解釈は使えない */
/**/
int
bin_stty(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    struct stty_state s;
    char **settings = (char **)zhalloc((arrlen(argv) + 1) * sizeof(char *)), **out = settings;
    char *device = NULL, **arg;
    int show = 0, rc;

    memset(&s, 0, sizeof(s));
    s.nam = nam;
    s.all = argv;
    for (arg = argv; *arg; arg++) {
	int mode = !strcmp(*arg, "-a") || !strcmp(*arg, "--all") ? 'a' :
	    !strcmp(*arg, "-g") || !strcmp(*arg, "--save") ? 'g' : 0;
	if (mode && show && show != mode) {
	    zwarnnam(nam, "-a and -g are mutually exclusive");
	    return 1;
	}
	if (mode)
	    show = mode;
	else if ((!strcmp(*arg, "-F") || !strcmp(*arg, "--file")) && arg[1])
	    device = *++arg;
	else if (!strncmp(*arg, "--file=", 7))
	    device = *arg + 7;
	else if (!strncmp(*arg, "-F", 2) && (*arg)[2])
	    device = *arg + 2;
	else if (!strcmp(*arg, "--help")) {
	    puts("usage: stty [-F device] [-a | -g | setting ...]");
	    return 0;
	} else
	    *out++ = *arg;
    }
    *out = NULL;
    if (show && *settings) {
	zwarnnam(nam, "settings cannot be combined with -a or -g");
	return 1;
    }
    s.device = device ? device : "standard input";
    s.fd = device ? movefd(open(unmeta(device), O_RDWR | O_NOCTTY)) : 0;
    if (s.fd < 0) {
	zwarnnam(nam, "%s: %e", device, errno);
	return 1;
    }
    rc = stty_run(&s, show, settings);
    if (device)
	zclose(s.fd);
    return rc;
}
