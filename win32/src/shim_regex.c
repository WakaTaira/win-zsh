/*
 * shim_regex.c - 内蔵 POSIX 拡張正規表現 (ERE) エンジン (zsh/regex `=~` 演算子対応)
 *
 * 構文要素: ^, $, ., [...], [^...], [:class:], \d/\w/\s, (...), a|b, *, +, ?, {m,n}
 * キャプチャグループ pmatch[0..re_nsub] をサポートし、$MATCH / $match 配列を完全動作させる。
 */
#include "winzsh_internal.h"
#include "regex.h"

#define RE_MAX_GROUPS 32

typedef enum {
    NODE_CONCAT,
    NODE_ALT,
    NODE_QUANT,
    NODE_GROUP,
    NODE_CHAR,
    NODE_ANY,
    NODE_CLASS,
    NODE_BOL,
    NODE_EOL
} re_node_kind_t;

typedef struct re_node re_node_t;

typedef struct {
    int negated;
    uint8_t bitmap[32]; /* ASCII 256bit 高速判定テーブル */
    int match_non_ascii;
} re_cclass_t;

struct re_node {
    re_node_kind_t kind;
    int ch;
    int group_idx;
    int min_rep;
    int max_rep; /* -1 = 無制限 */
    re_cclass_t *cclass;
    re_node_t *left;
    re_node_t *right;
};

typedef struct {
    const char *src;
    size_t pos;
    int cflags;
    int err;
    size_t group_count;
} re_parser_t;

static void cclass_set(re_cclass_t *cc, unsigned char c) {
    cc->bitmap[c >> 3] |= (uint8_t)(1U << (c & 7));
}

static void cclass_set_icase(re_cclass_t *cc, unsigned char c, int icase) {
    cclass_set(cc, c);
    if (icase) {
        cclass_set(cc, (unsigned char)tolower(c));
        cclass_set(cc, (unsigned char)toupper(c));
    }
}

static void cclass_apply_named(re_cclass_t *cc, const char *name, size_t len) {
    for (int c = 0; c < 128; c++) {
        int hit = 0;
        if (len == 5 && strncmp(name, "alnum", 5) == 0) hit = isalnum(c);
        else if (len == 5 && strncmp(name, "alpha", 5) == 0) hit = isalpha(c);
        else if (len == 5 && strncmp(name, "blank", 5) == 0) hit = (c == ' ' || c == '\t');
        else if (len == 5 && strncmp(name, "cntrl", 5) == 0) hit = iscntrl(c);
        else if (len == 5 && strncmp(name, "digit", 5) == 0) hit = isdigit(c);
        else if (len == 5 && strncmp(name, "graph", 5) == 0) hit = isgraph(c);
        else if (len == 5 && strncmp(name, "lower", 5) == 0) hit = islower(c);
        else if (len == 5 && strncmp(name, "print", 5) == 0) hit = isprint(c);
        else if (len == 5 && strncmp(name, "punct", 5) == 0) hit = ispunct(c);
        else if (len == 5 && strncmp(name, "space", 5) == 0) hit = isspace(c);
        else if (len == 5 && strncmp(name, "upper", 5) == 0) hit = isupper(c);
        else if (len == 6 && strncmp(name, "xdigit", 6) == 0) hit = isxdigit(c);
        if (hit) cclass_set(cc, (unsigned char)c);
    }
}

static re_node_t *alloc_node(re_node_kind_t kind) {
    re_node_t *n = (re_node_t *)calloc(1, sizeof(re_node_t));
    if (n) n->kind = kind;
    return n;
}

static void free_node(re_node_t *n) {
    if (!n) return;
    free_node(n->left);
    free_node(n->right);
    free(n->cclass);
    free(n);
}

static re_node_t *parse_alt(re_parser_t *p);

static re_node_t *make_shorthand_class(char code) {
    re_node_t *n = alloc_node(NODE_CLASS);
    n->cclass = (re_cclass_t *)calloc(1, sizeof(re_cclass_t));
    if (code == 'd' || code == 'D') {
        cclass_apply_named(n->cclass, "digit", 5);
        n->cclass->negated = (code == 'D');
    } else if (code == 's' || code == 'S') {
        cclass_apply_named(n->cclass, "space", 5);
        n->cclass->negated = (code == 'S');
    } else if (code == 'w' || code == 'W') {
        cclass_apply_named(n->cclass, "alnum", 5);
        cclass_set(n->cclass, '_');
        n->cclass->negated = (code == 'W');
    }
    if (n->cclass->negated) n->cclass->match_non_ascii = 1;
    return n;
}

static re_node_t *parse_bracket(re_parser_t *p) {
    re_cclass_t *cc = (re_cclass_t *)calloc(1, sizeof(re_cclass_t));
    int icase = (p->cflags & REG_ICASE) != 0;
    if (p->src[p->pos] == '^') {
        cc->negated = 1;
        cc->match_non_ascii = 1;
        p->pos++;
    }
    int first = 1;
    while (p->src[p->pos]) {
        unsigned char c = (unsigned char)p->src[p->pos];
        if (c == ']' && !first) {
            p->pos++;
            re_node_t *n = alloc_node(NODE_CLASS);
            n->cclass = cc;
            return n;
        }
        first = 0;
        if (c == '[' && p->src[p->pos + 1] == ':') {
            const char *end = strstr(p->src + p->pos + 2, ":]");
            if (end) {
                cclass_apply_named(cc, p->src + p->pos + 2, (size_t)(end - (p->src + p->pos + 2)));
                if (icase) {
                    for (int k = 'a'; k <= 'z'; k++) {
                        if ((cc->bitmap[k >> 3] & (1U << (k & 7))) ||
                            (cc->bitmap[toupper(k) >> 3] & (1U << (toupper(k) & 7)))) {
                            cclass_set_icase(cc, (unsigned char)k, 1);
                        }
                    }
                }
                p->pos = (size_t)(end - p->src) + 2;
                continue;
            }
        }
        if (c == '\\' && p->src[p->pos + 1]) {
            p->pos++;
            c = (unsigned char)p->src[p->pos];
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        p->pos++;
        if (p->src[p->pos] == '-' && p->src[p->pos + 1] && p->src[p->pos + 1] != ']') {
            p->pos++;
            unsigned char hi = (unsigned char)p->src[p->pos++];
            if (c > hi) { free(cc); p->err = REG_ERANGE; return NULL; }
            for (int v = c; v <= hi; v++) {
                cclass_set_icase(cc, (unsigned char)v, icase);
            }
        } else {
            if (c >= 0x80) cc->match_non_ascii = !cc->negated;
            cclass_set_icase(cc, c, icase);
        }
    }
    free(cc);
    p->err = REG_EBRACK;
    return NULL;
}

static re_node_t *parse_atom(re_parser_t *p) {
    char c = p->src[p->pos];
    if (!c || c == ')' || c == '|') return NULL;

    if (c == '^') { p->pos++; return alloc_node(NODE_BOL); }
    if (c == '$') { p->pos++; return alloc_node(NODE_EOL); }
    if (c == '.') { p->pos++; return alloc_node(NODE_ANY); }
    if (c == '[') { p->pos++; return parse_bracket(p); }
    if (c == '(') {
        p->pos++;
        int gidx = (int)(++p->group_count);
        re_node_t *inner = parse_alt(p);
        if (p->err) { free_node(inner); return NULL; }
        if (p->src[p->pos] != ')') {
            free_node(inner);
            p->err = REG_EPAREN;
            return NULL;
        }
        p->pos++;
        re_node_t *g = alloc_node(NODE_GROUP);
        g->group_idx = gidx;
        g->left = inner;
        return g;
    }
    if (c == '*' || c == '+' || c == '?' || c == '{') {
        p->err = REG_BADRPT;
        return NULL;
    }
    if (c == '\\') {
        p->pos++;
        char esc = p->src[p->pos];
        if (!esc) { p->err = REG_EESCAPE; return NULL; }
        p->pos++;
        if (esc == 'd' || esc == 'D' || esc == 's' || esc == 'S' || esc == 'w' || esc == 'W') {
            return make_shorthand_class(esc);
        }
        if (esc == 'n') esc = '\n';
        else if (esc == 'r') esc = '\r';
        else if (esc == 't') esc = '\t';
        re_node_t *n = alloc_node(NODE_CHAR);
        n->ch = (unsigned char)esc;
        return n;
    }
    p->pos++;
    re_node_t *n = alloc_node(NODE_CHAR);
    n->ch = (unsigned char)c;
    return n;
}

static re_node_t *parse_piece(re_parser_t *p) {
    re_node_t *atom = parse_atom(p);
    if (!atom || p->err) return atom;

    while (1) {
        char c = p->src[p->pos];
        int min_r = -1, max_r = -2;
        if (c == '*')      { p->pos++; min_r = 0; max_r = -1; }
        else if (c == '+') { p->pos++; min_r = 1; max_r = -1; }
        else if (c == '?') { p->pos++; min_r = 0; max_r = 1;  }
        else if (c == '{') {
            if (!isdigit((unsigned char)p->src[p->pos + 1])) break;
            const char *endp = NULL;
            int m = (int)strtol(p->src + p->pos + 1, (char **)&endp, 10);
            int n = m;
            if (*endp == ',') {
                endp++;
                if (*endp == '}') {
                    n = -1;
                } else if (isdigit((unsigned char)*endp)) {
                    n = (int)strtol(endp, (char **)&endp, 10);
                } else {
                    free_node(atom); p->err = REG_BADBR; return NULL;
                }
            }
            if (*endp != '}') {
                free_node(atom); p->err = REG_EBRACE; return NULL;
            }
            if (n != -1 && m > n) {
                free_node(atom); p->err = REG_BADBR; return NULL;
            }
            p->pos = (size_t)(endp - p->src) + 1;
            min_r = m;
            max_r = n;
        } else {
            break;
        }

        re_node_t *q = alloc_node(NODE_QUANT);
        q->min_rep = min_r;
        q->max_rep = max_r;
        q->left = atom;
        atom = q;
    }
    return atom;
}

static re_node_t *parse_concat(re_parser_t *p) {
    re_node_t *head = NULL;
    while (p->src[p->pos] && p->src[p->pos] != ')' && p->src[p->pos] != '|') {
        re_node_t *piece = parse_piece(p);
        if (p->err) { free_node(head); free_node(piece); return NULL; }
        if (!piece) break;
        if (!head) {
            head = piece;
        } else {
            re_node_t *cat = alloc_node(NODE_CONCAT);
            cat->left = head;
            cat->right = piece;
            head = cat;
        }
    }
    return head;
}

static re_node_t *parse_alt(re_parser_t *p) {
    re_node_t *left = parse_concat(p);
    if (p->err) return NULL;
    while (p->src[p->pos] == '|') {
        p->pos++;
        re_node_t *right = parse_concat(p);
        if (p->err) { free_node(left); return NULL; }
        re_node_t *alt = alloc_node(NODE_ALT);
        alt->left = left;
        alt->right = right;
        left = alt;
    }
    return left;
}

int wzsh_regcomp(regex_t *preg, const char *regex, int cflags) {
    if (!preg || !regex) return REG_BADPAT;
    ZeroMemory(preg, sizeof(*preg));
    preg->cflags = cflags;

    re_parser_t parser = { regex, 0, cflags, 0, 0 };
    re_node_t *root = parse_alt(&parser);
    if (parser.err) {
        free_node(root);
        return parser.err;
    }
    if (regex[parser.pos] != '\0') {
        free_node(root);
        return REG_EPAREN;
    }
    preg->re_nsub = parser.group_count;
    preg->internal = root;
    return 0;
}

/* バックトラッキング評価コンテキスト */
typedef struct {
    const char *str;
    size_t len;
    int cflags;
    int eflags;
    regmatch_t groups[RE_MAX_GROUPS];
} re_eval_t;

typedef struct re_cont re_cont_t;
struct re_cont {
    const re_node_t *node;
    const re_cont_t *next;
    int close_group_idx;
    size_t group_start_pos;
};

static int eval_node(re_eval_t *ev, const re_node_t *node, size_t pos,
                     const re_cont_t *cont, size_t *out_end);

static int run_cont(re_eval_t *ev, size_t pos, const re_cont_t *cont, size_t *out_end) {
    if (!cont) {
        *out_end = pos;
        return 1;
    }
    if (cont->close_group_idx > 0 && cont->close_group_idx < RE_MAX_GROUPS) {
        regmatch_t saved = ev->groups[cont->close_group_idx];
        ev->groups[cont->close_group_idx].rm_so = (regoff_t)cont->group_start_pos;
        ev->groups[cont->close_group_idx].rm_eo = (regoff_t)pos;
        if (run_cont(ev, pos, cont->next, out_end)) return 1;
        ev->groups[cont->close_group_idx] = saved;
        return 0;
    }
    return eval_node(ev, cont->node, pos, cont->next, out_end);
}

static int eval_quant(re_eval_t *ev, const re_node_t *qnode, size_t pos,
                      int count, const re_cont_t *cont, size_t *out_end) {
    if (qnode->max_rep < 0 || count < qnode->max_rep) {
        /* 貪欲マッチ: まず1回多く繰り返しを試みる (空文字無限ループ防止付き) */
        size_t sub_end = pos;
        regmatch_t saved_groups[RE_MAX_GROUPS];
        memcpy(saved_groups, ev->groups, sizeof(saved_groups));

        /* qnode->left 単体を評価し、進んだ位置から再帰的に残りの繰り返し＋後続継続を試す */
        if (eval_node(ev, qnode->left, pos, NULL, &sub_end)) {
            if (sub_end > pos || count < qnode->min_rep) {
                if (eval_quant(ev, qnode, sub_end, count + 1, cont, out_end)) {
                    return 1;
                }
            }
        }
        memcpy(ev->groups, saved_groups, sizeof(saved_groups));
    }
    if (count >= qnode->min_rep) {
        return run_cont(ev, pos, cont, out_end);
    }
    return 0;
}

/* UTF-8 1文字分のバイト長を返す */
static size_t utf8_char_bytes(const char *s, size_t rem) {
    if (rem == 0) return 0;
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && rem >= 2) return 2;
    if ((c & 0xF0) == 0xE0 && rem >= 3) return 3;
    if ((c & 0xF8) == 0xF0 && rem >= 4) return 4;
    return 1;
}

static int eval_node(re_eval_t *ev, const re_node_t *node, size_t pos,
                     const re_cont_t *cont, size_t *out_end) {
    if (!node) {
        return run_cont(ev, pos, cont, out_end);
    }

    switch (node->kind) {
    case NODE_CONCAT: {
        re_cont_t c2 = { node->right, cont, 0, 0 };
        return eval_node(ev, node->left, pos, &c2, out_end);
    }
    case NODE_ALT: {
        regmatch_t saved[RE_MAX_GROUPS];
        memcpy(saved, ev->groups, sizeof(saved));
        size_t e1 = 0, e2 = 0;
        int ok1 = eval_node(ev, node->left, pos, cont, &e1);
        regmatch_t g1[RE_MAX_GROUPS];
        if (ok1) memcpy(g1, ev->groups, sizeof(g1));
        memcpy(ev->groups, saved, sizeof(saved));
        int ok2 = eval_node(ev, node->right, pos, cont, &e2);
        if (ok1 && (!ok2 || e1 >= e2)) {
            memcpy(ev->groups, g1, sizeof(g1));
            *out_end = e1;
            return 1;
        }
        if (ok2) {
            *out_end = e2;
            return 1;
        }
        return 0;
    }
    case NODE_GROUP: {
        re_cont_t cg = { NULL, cont, node->group_idx, pos };
        return eval_node(ev, node->left, pos, &cg, out_end);
    }
    case NODE_QUANT:
        return eval_quant(ev, node, pos, 0, cont, out_end);
    case NODE_BOL: {
        int at_bol = (pos == 0 && !(ev->eflags & REG_NOTBOL)) ||
                     ((ev->cflags & REG_NEWLINE) && pos > 0 && ev->str[pos - 1] == '\n');
        return at_bol ? run_cont(ev, pos, cont, out_end) : 0;
    }
    case NODE_EOL: {
        int at_eol = (pos == ev->len && !(ev->eflags & REG_NOTEOL)) ||
                     ((ev->cflags & REG_NEWLINE) && pos < ev->len && ev->str[pos] == '\n');
        return at_eol ? run_cont(ev, pos, cont, out_end) : 0;
    }
    case NODE_ANY: {
        if (pos >= ev->len) return 0;
        if ((ev->cflags & REG_NEWLINE) && ev->str[pos] == '\n') return 0;
        size_t step = utf8_char_bytes(ev->str + pos, ev->len - pos);
        return run_cont(ev, pos + step, cont, out_end);
    }
    case NODE_CHAR: {
        if (pos >= ev->len) return 0;
        unsigned char sc = (unsigned char)ev->str[pos];
        unsigned char pc = (unsigned char)node->ch;
        if (ev->cflags & REG_ICASE) {
            if (tolower(sc) != tolower(pc)) return 0;
        } else {
            if (sc != pc) return 0;
        }
        return run_cont(ev, pos + 1, cont, out_end);
    }
    case NODE_CLASS: {
        if (pos >= ev->len) return 0;
        unsigned char sc = (unsigned char)ev->str[pos];
        if ((ev->cflags & REG_NEWLINE) && node->cclass->negated && sc == '\n') return 0;
        size_t step = utf8_char_bytes(ev->str + pos, ev->len - pos);
        int in_set = 0;
        if (sc < 0x80) {
            in_set = (node->cclass->bitmap[sc >> 3] & (1U << (sc & 7))) != 0;
            if (node->cclass->negated) in_set = !in_set;
        } else {
            in_set = node->cclass->match_non_ascii;
        }
        return in_set ? run_cont(ev, pos + step, cont, out_end) : 0;
    }
    }
    return 0;
}

int wzsh_regexec(const regex_t *preg, const char *string, size_t nmatch, regmatch_t pmatch[], int eflags) {
    if (!preg || !string) return REG_NOMATCH;
    const re_node_t *root = (const re_node_t *)preg->internal;
    size_t slen = strlen(string);

    re_eval_t ev;
    ev.str = string;
    ev.len = slen;
    ev.cflags = preg->cflags;
    ev.eflags = eflags;

    for (size_t start = 0; start <= slen; ) {
        for (int i = 0; i < RE_MAX_GROUPS; i++) {
            ev.groups[i].rm_so = -1;
            ev.groups[i].rm_eo = -1;
        }
        size_t end_pos = start;
        if (eval_node(&ev, root, start, NULL, &end_pos)) {
            if (!(preg->cflags & REG_NOSUB) && pmatch && nmatch > 0) {
                pmatch[0].rm_so = (regoff_t)start;
                pmatch[0].rm_eo = (regoff_t)end_pos;
                for (size_t g = 1; g < nmatch; g++) {
                    if (g < RE_MAX_GROUPS) pmatch[g] = ev.groups[g];
                    else { pmatch[g].rm_so = -1; pmatch[g].rm_eo = -1; }
                }
            }
            return 0;
        }
        if (start == slen) break;
        size_t step = utf8_char_bytes(string + start, slen - start);
        start += (step > 0) ? step : 1;
    }
    return REG_NOMATCH;
}

size_t wzsh_regerror(int errcode, const regex_t *preg, char *errbuf, size_t errbuf_size) {
    (void)preg;
    const char *msg = "regex error";
    switch (errcode) {
    case 0:           msg = "success"; break;
    case REG_NOMATCH: msg = "no match"; break;
    case REG_BADPAT:  msg = "invalid regular expression"; break;
    case REG_EESCAPE: msg = "trailing backslash"; break;
    case REG_EBRACK:  msg = "unmatched '['"; break;
    case REG_EPAREN:  msg = "unmatched '(' or ')'"; break;
    case REG_EBRACE:  msg = "unmatched '{'"; break;
    case REG_BADBR:   msg = "invalid '{}' range"; break;
    case REG_ERANGE:  msg = "invalid character range"; break;
    case REG_BADRPT:  msg = "invalid repetition"; break;
    default: break;
    }
    size_t len = strlen(msg) + 1;
    if (errbuf && errbuf_size > 0) {
        strncpy(errbuf, msg, errbuf_size - 1);
        errbuf[errbuf_size - 1] = '\0';
    }
    return len;
}

void wzsh_regfree(regex_t *preg) {
    if (preg && preg->internal) {
        free_node((re_node_t *)preg->internal);
        preg->internal = NULL;
    }
}
