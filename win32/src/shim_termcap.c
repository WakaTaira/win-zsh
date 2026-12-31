/*
 * shim_termcap.c - 外部ライブラリ不要の内蔵 xterm-256color Termcap / Terminfo エンジン
 */
#include "winzsh_internal.h"
#include <ctype.h>

char PC = '\0';
char *BC = "\b";
char *UP = "\x1b[A";
short ospeed = 15;

static int s_is_dumb = 0;

typedef struct {
    const char *tcap;
    const char *tinfo;
    int val;
} cap_num_t;

typedef struct {
    const char *tcap;
    const char *tinfo;
} cap_bool_t;

typedef struct {
    const char *tcap;
    const char *tinfo;
    const char *seq;
} cap_str_t;

static const cap_bool_t s_bools[] = {
    { "am", "am" },
    { "xn", "xenl" },
    { "mi", "mir" },
    { "ms", "msgr" },
    { "NP", "npc" },
    { "ut", "bce" },
    { "cc", "ccc" },
    { NULL, NULL }
};

static const cap_num_t s_nums[] = {
    { "Co", "colors", 256 },
    { "pa", "pairs",  32767 },
    { "it", "it",     8 },
    { NULL, NULL,     0 }
};

/*
 * terminfo の名前だけで引ける能力の印。
 *
 * 1 文字の削除 (dc / dch1) は、zsh の行編集に使わせない。zsh は全角文字を消すときに ESC[P を 2 回送る。
 * conhost は、全角文字の片側だけを消すと残りの半分を空白にし、次の ESC[P で隣の文字まで壊す。
 * tgetstr() が返さなければ、zsh は行の残りを書き直す。$terminfo[dch1] は今までどおり使える。
 *
 * 1 文字の挿入 (ic / ich1) は、表そのものに載せない。xterm-256color にも無い能力である。載せると、本家の
 * 行編集がふだん使わない挿入の処理に入り、行末を 1 桁数え間違えて、次の行の先頭を消す。
 */
#define NO_TERMCAP ""

static const cap_str_t s_strs[] = {
    /* カーソル移動 */
    { "up", "cuu1",  "\x1b[A" },
    { "do", "cud1",  "\n" },
    { "le", "cub1",  "\b" },
    { "bc", "cub1",  "\b" },
    { "nd", "cuf1",  "\x1b[C" },
    { "UP", "cuu",   "\x1b[%p1%dA" },
    { "DO", "cud",   "\x1b[%p1%dB" },
    { "RI", "cuf",   "\x1b[%p1%dC" },
    { "LE", "cub",   "\x1b[%p1%dD" },
    { "cm", "cup",   "\x1b[%i%p1%d;%p2%dH" },
    { "ch", "hpa",   "\x1b[%i%p1%dG" },
    { "cv", "vpa",   "\x1b[%i%p1%dd" },
    { "ho", "home",  "\x1b[H" },
    { "cr", "cr",    "\r" },
    { "sc", "sc",    "\x1b" "7" },
    { "rc", "rc",    "\x1b" "8" },

    /* 画面・行消去・挿入削除 */
    { "cl", "clear", "\x1b[H\x1b[2J" },
    { "cd", "ed",    "\x1b[J" },
    { "ce", "el",    "\x1b[K" },
    { "cb", "el1",   "\x1b[1K" },
    { "al", "il1",   "\x1b[L" },
    { "AL", "il",    "\x1b[%p1%dL" },
    { "dl", "dl1",   "\x1b[M" },
    { "DL", "dl",    "\x1b[%p1%dM" },
    { NO_TERMCAP, "dch1", "\x1b[P" },
    { "DC", "dch",   "\x1b[%p1%dP" },
    { "IC", "ich",   "\x1b[%p1%d@" },
    { "im", "smir",  "\x1b[4h" },
    { "ei", "rmir",  "\x1b[4l" },
    { "cs", "csr",   "\x1b[%i%p1%d;%p2%dr" },
    { "sf", "ind",   "\n" },
    { "sr", "ri",    "\x1bM" },

    /* 文字属性・256色制御 */
    { "me", "sgr0",  "\x1b[m" },
    { "md", "bold",  "\x1b[1m" },
    { "mh", "dim",   "\x1b[2m" },
    { "ZH", "sitm",  "\x1b[3m" },
    { "ZR", "ritm",  "\x1b[23m" },
    { "us", "smul",  "\x1b[4m" },
    { "ue", "rmul",  "\x1b[24m" },
    { "mb", "blink", "\x1b[5m" },
    { "mr", "rev",   "\x1b[7m" },
    { "so", "smso",  "\x1b[7m" },
    { "se", "rmso",  "\x1b[27m" },
    { "mk", "invis", "\x1b[8m" },
    { "AF", "setaf", "\x1b[%?%p1%{8}%<%t3%p1%d%e%p1%{16}%<%t9%p1%{8}%-%d%e38;5;%p1%d%;m" },
    { "AB", "setab", "\x1b[%?%p1%{8}%<%t4%p1%d%e%p1%{16}%<%t10%p1%{8}%-%d%e48;5;%p1%d%;m" },
    { "op", "op",    "\x1b[39;49m" },

    /* カーソル表示・代替画面・キーパッドモード */
    { "vi", "civis", "\x1b[?25l" },
    { "ve", "cnorm", "\x1b[?12l\x1b[?25h" },
    { "vs", "cvvis", "\x1b[?12;25h" },
    { "ti", "smcup", "\x1b[?1049h" },
    { "te", "rmcup", "\x1b[?1049l" },
    { "ks", "smkx",  "\x1b[?1h\x1b=" },
    { "ke", "rmkx",  "\x1b[?1l\x1b>" },
    { "bl", "bel",   "\a" },
    { "ta", "ht",    "\t" },

    /* 矢印キーなどは xterm-256color と同じくアプリケーションモード (smkx 後) の列を持つ */
    /* キー入力定義 ($terminfo[kcuu1] 等で oh-my-zsh / ZLE 設定から頻繁に参照される) */
    { "ku", "kcuu1", "\x1bOA" },
    { "kd", "kcud1", "\x1bOB" },
    { "kr", "kcuf1", "\x1bOC" },
    { "kl", "kcub1", "\x1bOD" },
    { "kh", "khome", "\x1bOH" },
    { "@7", "kend",  "\x1bOF" },
    { "kI", "kich1", "\x1b[2~" },
    { "kD", "kdch1", "\x1b[3~" },
    { "kP", "kpp",   "\x1b[5~" },
    { "kN", "knp",   "\x1b[6~" },
    { "kb", "kbs",   "\x7f" },
    { "kB", "kcbt",  "\x1b[Z" },
    { "k1", "kf1",   "\x1bOP" },
    { "k2", "kf2",   "\x1bOQ" },
    { "k3", "kf3",   "\x1bOR" },
    { "k4", "kf4",   "\x1bOS" },
    { "k5", "kf5",   "\x1b[15~" },
    { "k6", "kf6",   "\x1b[17~" },
    { "k7", "kf7",   "\x1b[18~" },
    { "k8", "kf8",   "\x1b[19~" },
    { "k9", "kf9",   "\x1b[20~" },
    { "k;", "kf10",  "\x1b[21~" },
    { "F1", "kf11",  "\x1b[23~" },
    { "F2", "kf12",  "\x1b[24~" },
    { NULL, NULL,    NULL }
};

/* zsh/terminfo & zsh/termcap 連想配列構築用の公開配列 */
char *boolnames[] = { "am", "xenl", "mir", "msgr", "npc", "bce", "ccc", NULL };
char *boolcodes[] = { "am", "xn",   "mi",  "ms",   "NP",  "ut",  "cc",  NULL };
char *numnames[]  = { "colors", "pairs", "it", NULL };
char *numcodes[]  = { "Co",     "pa",    "it", NULL };
char *strnames[]  = {
    "cuu1","cud1","cub1","cuf1","cuu","cud","cuf","cub","cup","hpa","vpa","home","cr","sc","rc",
    "clear","ed","el","el1","il1","il","dl1","dl","dch1","dch","ich","smir","rmir","csr","ind","ri",
    "sgr0","bold","dim","sitm","ritm","smul","rmul","blink","rev","smso","rmso","invis","setaf","setab","op",
    "civis","cnorm","cvvis","smcup","rmcup","smkx","rmkx","bel","ht",
    "kcuu1","kcud1","kcuf1","kcub1","khome","kend","kich1","kdch1","kpp","knp","kbs","kcbt",
    "kf1","kf2","kf3","kf4","kf5","kf6","kf7","kf8","kf9","kf10","kf11","kf12",
    NULL
};
char *strcodes[]  = {
    "up","do","le","nd","UP","DO","RI","LE","cm","ch","cv","ho","cr","sc","rc",
    "cl","cd","ce","cb","al","AL","dl","DL","DC","IC","im","ei","cs","sf","sr",
    "me","md","mh","ZH","ZR","us","ue","mb","mr","so","se","mk","AF","AB","op",
    "vi","ve","vs","ti","te","ks","ke","bl","ta",
    "ku","kd","kr","kl","kh","@7","kI","kD","kP","kN","kb","kB",
    "k1","k2","k3","k4","k5","k6","k7","k8","k9","k;","F1","F2",
    NULL
};

/*
 * 内蔵の能力表 (xterm-256color 相当) を当てはめてよい端末の系統。
 * これ以外の名前は、端末データベースに載っていない場合と同じく「不明」として扱う。
 */
static const char *const s_known_terms[] = {
    "xterm", "vt", "ansi", "linux", "cygwin", "msys", "mintty", "ms-terminal", "screen", "tmux",
    "rxvt", "alacritty", "kitty", "wezterm", "foot", "ghostty", "contour", "konsole", "gnome", "vte",
    "iterm", "iterm2", "nsterm", "putty", "st", "eterm", "dtterm", "vscode", "zellij", "rio", NULL
};

static int is_known_term(const char *name) {
    for (int i = 0; s_known_terms[i]; i++) {
        size_t n = strlen(s_known_terms[i]);
        if (_strnicmp(name, s_known_terms[i], n) == 0 && !isalpha((unsigned char)name[n])) return 1;
    }
    return 0;
}

int tgetent(char *bp, char *name) {
    if (bp) bp[0] = '\0';
    if (!name || !*name) {
        s_is_dumb = 1;
        return 0;
    }
    if (strcmp(name, "dumb") == 0 || strcmp(name, "unknown") == 0) {
        s_is_dumb = 1;
        return 1;
    }
    s_is_dumb = !is_known_term(name);
    return s_is_dumb ? 0 : 1;
}

struct wzsh_terminal {
    int dummy;
};
static struct wzsh_terminal s_dummy_term = { 1 };
TERMINAL *cur_term = &s_dummy_term;

int del_curterm(TERMINAL *oterm) {
    (void)oterm;
    return 0;
}

int setupterm(char *term, int filedes, int *errret) {
    (void)filedes;
    const char *t = term ? term : getenv("TERM");
    int found = tgetent(NULL, (char *)t);
    cur_term = &s_dummy_term;
    if (errret) *errret = found;
    return found ? 0 : -1;
}

int tgetflag(char *id) {
    if (!id) return 0;
    if (s_is_dumb) return (strcmp(id, "am") == 0) ? 1 : 0;
    for (int i = 0; s_bools[i].tcap; i++) {
        if (strcmp(s_bools[i].tcap, id) == 0) return 1;
    }
    return 0;
}

int tigetflag(char *capname) {
    if (!capname) return -1;
    if (s_is_dumb) return (strcmp(capname, "am") == 0) ? 1 : 0;
    for (int i = 0; s_bools[i].tinfo; i++) {
        if (strcmp(s_bools[i].tinfo, capname) == 0) return 1;
    }
    /* 真偽値でない名前には -1 を返す規約。0 を返すと echoti が文字列型の能力まで "no" と表示してしまう */
    for (int i = 0; boolnames[i]; i++) {
        if (strcmp(boolnames[i], capname) == 0) return 0;
    }
    return -1;
}

int tgetnum(char *id) {
    if (!id || s_is_dumb) {
        if (id && (strcmp(id, "co") == 0 || strcmp(id, "li") == 0)) {
            struct winsize ws;
            if (wzsh_ioctl(1, TIOCGWINSZ, &ws) == 0) {
                return (strcmp(id, "co") == 0) ? ws.ws_col : ws.ws_row;
            }
            return (strcmp(id, "co") == 0) ? 80 : 24;
        }
        return -1;
    }
    if (strcmp(id, "co") == 0 || strcmp(id, "li") == 0) {
        struct winsize ws;
        if (wzsh_ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
            return (strcmp(id, "co") == 0) ? ws.ws_col : ws.ws_row;
        }
        return (strcmp(id, "co") == 0) ? 80 : 24;
    }
    for (int i = 0; s_nums[i].tcap; i++) {
        if (strcmp(s_nums[i].tcap, id) == 0) return s_nums[i].val;
    }
    return -1;
}

int tigetnum(char *capname) {
    if (!capname) return -2;
    if (strcmp(capname, "cols") == 0) return tgetnum("co");
    if (strcmp(capname, "lines") == 0) return tgetnum("li");
    if (s_is_dumb) return -1;
    for (int i = 0; s_nums[i].tinfo; i++) {
        if (strcmp(s_nums[i].tinfo, capname) == 0) return s_nums[i].val;
    }
    return -1;
}

char *tgetstr(char *id, char **area) {
    if (!id || !*id) return NULL;
    if (s_is_dumb) {
        if (strcmp(id, "cr") == 0 || strcmp(id, "do") == 0 || strcmp(id, "bl") == 0) {
            /* dumb 端末でも最低限の改行・ベルのみ許可 */
        } else {
            return NULL;
        }
    }
    for (int i = 0; s_strs[i].tcap; i++) {
        if (strcmp(s_strs[i].tcap, id) == 0) {
            const char *val = s_strs[i].seq;
            if (area && *area) {
                size_t len = strlen(val) + 1;
                memcpy(*area, val, len);
                char *ret = *area;
                *area += len;
                return ret;
            }
            return (char *)val;
        }
    }
    return NULL;
}

char *tigetstr(char *capname) {
    if (!capname || s_is_dumb) return NULL;
    for (int i = 0; s_strs[i].tinfo; i++) {
        if (strcmp(s_strs[i].tinfo, capname) == 0) {
            return (char *)s_strs[i].seq;
        }
    }
    return NULL;
}

/* terminfo パラメータ展開機 (%p1..%p9, %d, %s, %i, %{N}, %+, %-, %<, %?%t%e%; 対応) */
static char *eval_terminfo_params(const char *fmt, intptr_t p[9]) {
    static char out[4][256];
    static int slot = 0;
    char *buf = out[slot];
    slot = (slot + 1) & 3;

    intptr_t stack[32];
    int sp = 0;
    size_t pos = 0;
    const char *s = fmt;

    while (*s && pos + 16 < 255) {
        if (*s != '%') {
            buf[pos++] = *s++;
            continue;
        }
        s++;
        if (!*s) break;

        switch (*s) {
        case '%':
            buf[pos++] = '%';
            s++;
            break;
        case 'i':
            p[0]++;
            p[1]++;
            s++;
            break;
        case 'p':
            s++;
            if (*s >= '1' && *s <= '9' && sp < 31) {
                stack[sp++] = p[*s - '1'];
                s++;
            }
            break;
        case '{': {
            s++;
            long val = strtol(s, (char **)&s, 10);
            if (*s == '}') s++;
            if (sp < 31) stack[sp++] = val;
            break;
        }
        case 'd': {
            long v = (sp > 0) ? (long)stack[--sp] : 0;
            pos += (size_t)snprintf(buf + pos, 255 - pos, "%ld", v);
            s++;
            break;
        }
        case 's': {
            const char *sv = (sp > 0) ? (const char *)stack[--sp] : "";
            if (sv) pos += (size_t)snprintf(buf + pos, 255 - pos, "%s", sv);
            s++;
            break;
        }
        case '+':
            if (sp >= 2) { intptr_t b = stack[--sp]; stack[sp - 1] += b; }
            s++;
            break;
        case '-':
            if (sp >= 2) { intptr_t b = stack[--sp]; stack[sp - 1] -= b; }
            s++;
            break;
        case '<':
            if (sp >= 2) { intptr_t b = stack[--sp]; stack[sp - 1] = (stack[sp - 1] < b) ? 1 : 0; }
            s++;
            break;
        case '=':
            if (sp >= 2) { intptr_t b = stack[--sp]; stack[sp - 1] = (stack[sp - 1] == b) ? 1 : 0; }
            s++;
            break;
        case '?':
            s++;
            break;
        case 't': {
            s++;
            intptr_t cond = (sp > 0) ? stack[--sp] : 0;
            if (!cond) {
                /* 対応する %e または %; までスキップ */
                int depth = 0;
                while (*s) {
                    if (s[0] == '%' && s[1] == '?') { depth++; s += 2; continue; }
                    if (s[0] == '%' && s[1] == ';') {
                        if (depth == 0) { s += 2; break; }
                        depth--; s += 2; continue;
                    }
                    if (s[0] == '%' && s[1] == 'e' && depth == 0) { s += 2; break; }
                    s++;
                }
            }
            break;
        }
        case 'e': {
            /* then 節を実行済みなので %; までスキップ */
            s++;
            int depth = 0;
            while (*s) {
                if (s[0] == '%' && s[1] == '?') { depth++; s += 2; continue; }
                if (s[0] == '%' && s[1] == ';') {
                    if (depth == 0) { s += 2; break; }
                    depth--; s += 2; continue;
                }
                s++;
            }
            break;
        }
        case ';':
            s++;
            break;
        default:
            s++;
            break;
        }
    }
    buf[pos] = '\0';
    return buf;
}

/* tgoto(cap, col, row): 注意 - termcap の tgoto は第2引数が col(p2)、第3引数が row(p1) */
char *tgoto(const char *cap, int col, int row) {
    if (!cap) return "";
    intptr_t p[9] = {0};
    if (strstr(cap, "%p2")) {
        p[0] = row;
        p[1] = col;
    } else {
        /* 単一パラメータ (%p1%d) シーケンスでは zsh は tgoto(tcstr[...], count, count) と呼ぶ */
        p[0] = row;
        p[1] = col;
    }
    return eval_terminfo_params(cap, p);
}

char *tparm(const char *str, ...) {
    if (!str) return "";
    intptr_t p[9] = {0};
    va_list ap;
    va_start(ap, str);
    for (int i = 0; i < 9; i++) p[i] = va_arg(ap, intptr_t);
    va_end(ap);
    return eval_terminfo_params(str, p);
}

char *tiparm(const char *str, ...) {
    if (!str) return "";
    intptr_t p[9] = {0};
    va_list ap;
    va_start(ap, str);
    for (int i = 0; i < 9; i++) p[i] = va_arg(ap, intptr_t);
    va_end(ap);
    return eval_terminfo_params(str, p);
}

int tputs(char *str, int affcnt, int (*putc_fn)(int)) {
    (void)affcnt;
    if (!str || !putc_fn) return -1;
    while (*str) {
        putc_fn((unsigned char)*str++);
    }
    return 0;
}

int putp(const char *str) {
    if (!str) return -1;
    fputs(str, stdout);
    return 0;
}
