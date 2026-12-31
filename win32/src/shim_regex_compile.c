/*
 * shim_regex_compile.c - 正規表現の式を、照合用の命令の列に変える
 *
 * 命令の列は前から順に実行し、分岐 (RX_SPLIT) だけが 2 つの行き先を持つ。組み立ての間は行き先を
 * 相対位置で持つため、命令の並びをそのまま写したり、ずらしたりできる。
 * 分岐の順序と繰り返しの展開の仕方は、グループの範囲が Linux と同じになるように glibc に合わせる。
 */
#include "winzsh_internal.h"
#include "winzsh_regex.h"

#define RX_REPEAT_MAX 32767 /* {m,n} の上限 (glibc の RE_DUP_MAX) */
#define RX_NEST_MAX   1000  /* かっこの入れ子の上限。式の読み取りは再帰のため、スタックを守る */

typedef struct {
    const uint32_t *src;
    size_t pos, len;
    int err;
    int depth;
    uint32_t closed;  /* 閉じ終わったグループの番号ごとに 1 ビット。後方参照が使えるもの */
    rx_prog_t *prog;
} rx_parser_t;

static const char *const s_class_names[] = {
    "alnum", "alpha", "blank", "cntrl", "digit", "graph", "lower", "print", "punct", "space", "upper", "xdigit"
};
#define CLASS_COUNT (sizeof(s_class_names) / sizeof(s_class_names[0]))
enum { CLASS_ALNUM = 0, CLASS_DIGIT = 4, CLASS_SPACE = 9 };

static int (*const s_class_tests[CLASS_COUNT])(uint32_t) = {
    wzsh_iswalnum, wzsh_iswalpha, wzsh_iswblank, wzsh_iswcntrl, wzsh_iswdigit, wzsh_iswgraph,
    wzsh_iswlower, wzsh_iswprint, wzsh_iswpunct, wzsh_iswspace, wzsh_iswupper, wzsh_iswxdigit
};

/* --- 文字と文字の集合 --- */

/* C ロケールの 0x80 以上のバイトと、読めないバイトは、どの種類にも属さない */
static int is_classifiable(const rx_prog_t *prog, uint32_t c) {
    return c < 0x80 || (!prog->bytes && !(c & RX_BAD_BYTE));
}

uint32_t rx_fold(const rx_prog_t *prog, uint32_t c) {
    return prog->icase && is_classifiable(prog, c) ? wzsh_towupper(c) : c;
}

int rx_is_word(const rx_prog_t *prog, uint32_t c) {
    return c == '_' || (is_classifiable(prog, c) && wzsh_iswalnum(c));
}

static int set_has(const rx_prog_t *prog, const rx_set_t *set, uint32_t c) {
    for (size_t i = 0; i < set->count; i++) {
        if (c >= set->ranges[i].lo && c <= set->ranges[i].hi) return 1;
    }
    if (!set->classes || !is_classifiable(prog, c)) return 0;
    for (size_t k = 0; k < CLASS_COUNT; k++) {
        if ((set->classes >> k & 1U) && s_class_tests[k](c)) return 1;
    }
    return 0;
}

static int set_test(const rx_prog_t *prog, const rx_set_t *set, uint32_t c) {
    if (set->negated && ((prog->newline && c == '\n') || (c & RX_BAD_BYTE))) return 0;
    int hit = set_has(prog, set, c);
    if (!hit && prog->icase && is_classifiable(prog, c)) {
        hit = set_has(prog, set, wzsh_towupper(c)) || set_has(prog, set, wzsh_towlower(c));
    }
    return hit != set->negated;
}

int rx_set_contains(const rx_prog_t *prog, const rx_set_t *set, uint32_t c) {
    return c < 256 ? set->low[c >> 3] >> (c & 7) & 1 : set_test(prog, set, c);
}

static void set_add(rx_parser_t *p, rx_set_t *set, uint32_t lo, uint32_t hi) {
    if (set->count == set->cap) {
        size_t cap = set->cap ? set->cap * 2 : 8;
        rx_range_t *grown = (rx_range_t *)realloc(set->ranges, cap * sizeof(*grown));
        if (!grown) { p->err = REG_ESPACE; return; }
        set->ranges = grown;
        set->cap = cap;
    }
    set->ranges[set->count++] = (rx_range_t){ lo, hi };
}

/* --- 命令の列 --- */

static int reserve(rx_parser_t *p, size_t extra) {
    rx_prog_t *prog = p->prog;
    if (p->err) return 0;
    if (extra > RX_MAX_INSTS - prog->count) { p->err = REG_ESIZE; return 0; }
    if (prog->count + extra <= prog->cap) return 1;
    size_t cap = prog->cap ? prog->cap : 32;
    while (cap < prog->count + extra) cap *= 2;
    rx_inst_t *grown = (rx_inst_t *)realloc(prog->code, cap * sizeof(*grown));
    if (!grown) { p->err = REG_ESPACE; return 0; }
    prog->code = grown;
    prog->cap = cap;
    return 1;
}

static rx_inst_t make_inst(rx_op_t op, uint32_t arg) {
    return (rx_inst_t){ .op = (uint8_t)op, .arg = arg, .next = 1, .other = 1 };
}

static void emit(rx_parser_t *p, rx_inst_t inst) {
    if (reserve(p, 1)) p->prog->code[p->prog->count++] = inst;
}

static void emit_block(rx_parser_t *p, const rx_inst_t *block, size_t len) {
    if (!reserve(p, len)) return;
    memcpy(p->prog->code + p->prog->count, block, len * sizeof(*block));
    p->prog->count += len;
}

/* start に分岐を差し込む。中の行き先は相対位置のため、後ろへずらしても変わらない */
static void insert_split(rx_parser_t *p, size_t start, size_t other) {
    if (!reserve(p, 1)) return;
    rx_inst_t *at = p->prog->code + start;
    memmove(at + 1, at, (p->prog->count - start) * sizeof(*at));
    *at = make_inst(RX_SPLIT, 0);
    at->other = (int32_t)other;
    p->prog->count++;
}

/* 集合を登録し、それを使う命令を加える。登録の後は、prog が集合を解放する */
static void emit_set(rx_parser_t *p, rx_set_t *set) {
    rx_prog_t *prog = p->prog;
    if (!p->err && prog->nsets == prog->sets_cap) {
        size_t cap = prog->sets_cap ? prog->sets_cap * 2 : 8;
        rx_set_t *grown = (rx_set_t *)realloc(prog->sets, cap * sizeof(*grown));
        if (grown) {
            prog->sets = grown;
            prog->sets_cap = cap;
        } else {
            p->err = REG_ESPACE;
        }
    }
    if (p->err) { free(set->ranges); return; }
    for (uint32_t c = 0; c < 256; c++) {
        if (set_test(prog, set, c)) set->low[c >> 3] |= (uint8_t)(1U << (c & 7));
    }
    prog->sets[prog->nsets] = *set;
    emit(p, make_inst(RX_SET, (uint32_t)prog->nsets++));
}

/* --- 式の読み取り --- */

static uint32_t peek(const rx_parser_t *p, size_t ahead) {
    return ahead < p->len - p->pos ? p->src[p->pos + ahead] : 0;
}

static int at_end(const rx_parser_t *p) {
    return p->pos >= p->len;
}

static void parse_alternatives(rx_parser_t *p);

/* 角括弧の中の [:名前:]、[.字.]、[=字=]。中身の長さを返し、位置を閉じた後まで進める */
static size_t read_bracket_name(rx_parser_t *p, const uint32_t **name) {
    uint32_t kind = peek(p, 1);
    size_t start = p->pos + 2;
    for (size_t i = start; i + 1 < p->len; i++) {
        if (p->src[i] == kind && p->src[i + 1] == ']') {
            *name = p->src + start;
            p->pos = i + 2;
            return i - start;
        }
    }
    p->err = REG_EBRACK;
    return 0;
}

static void add_class(rx_parser_t *p, rx_set_t *set, const uint32_t *name, size_t len) {
    for (size_t k = 0; k < CLASS_COUNT; k++) {
        const char *want = s_class_names[k];
        size_t i = 0;
        while (i < len && want[i] && name[i] == (unsigned char)want[i]) i++;
        if (i == len && !want[i]) {
            set->classes |= 1U << k;
            return;
        }
    }
    p->err = REG_ECTYPE;
}

/* 角括弧の中の 1 要素を読む。1 文字なら *c に入れて 1 を返し、文字の種類なら集合に加えて 0 を返す */
static int read_bracket_item(rx_parser_t *p, rx_set_t *set, uint32_t *c) {
    uint32_t kind = peek(p, 1);
    if (peek(p, 0) != '[' || (kind != ':' && kind != '.' && kind != '=')) {
        *c = p->src[p->pos++];
        return 1;
    }
    const uint32_t *name = NULL;
    size_t len = read_bracket_name(p, &name);
    if (p->err) return 0;
    if (kind == ':') {
        add_class(p, set, name, len);
        return 0;
    }
    if (len != 1) { p->err = REG_ECOLLATE; return 0; }
    *c = name[0];
    return 1;
}

static void parse_bracket_items(rx_parser_t *p, rx_set_t *set) {
    for (int first = 1; !p->err; first = 0) {
        if (at_end(p)) { p->err = REG_EBRACK; return; }
        if (peek(p, 0) == ']' && !first) { p->pos++; return; }
        uint32_t lo = 0, hi = 0;
        int single = read_bracket_item(p, set, &lo);
        if (!single || p->err) continue;
        hi = lo;
        if (peek(p, 0) == '-' && p->pos + 1 < p->len && peek(p, 1) != ']') {
            p->pos++;
            /* 範囲の終わりに文字の種類は書けない */
            if (!read_bracket_item(p, set, &hi) && !p->err) p->err = REG_ERANGE;
            if (!p->err && lo > hi) p->err = REG_ERANGE;
        }
        if (!p->err) set_add(p, set, lo, hi);
    }
}

static void parse_bracket(rx_parser_t *p) {
    rx_set_t set = { 0 };
    if (peek(p, 0) == '^') {
        set.negated = 1;
        p->pos++;
    }
    parse_bracket_items(p, &set);
    emit_set(p, &set);
}

static void emit_shorthand(rx_parser_t *p, int class_index, int underscore, int negated) {
    rx_set_t set = { .negated = negated, .classes = 1U << class_index };
    if (underscore) set_add(p, &set, '_', '_');
    emit_set(p, &set);
}

static void parse_group(rx_parser_t *p) {
    uint32_t index = (uint32_t)++p->prog->groups;
    if (++p->depth > RX_NEST_MAX) { p->err = REG_ESIZE; return; }
    emit(p, make_inst(RX_OPEN, index));
    parse_alternatives(p);
    p->depth--;
    if (p->err) return;
    if (peek(p, 0) != ')') { p->err = REG_EPAREN; return; }
    p->pos++;
    emit(p, make_inst(RX_CLOSE, index));
    if (index < 10) p->closed |= 1U << index;
}

static void emit_backref(rx_parser_t *p, uint32_t index) {
    if (!(p->closed >> index & 1U)) { p->err = REG_ESUBREG; return; }
    p->prog->backrefs |= 1U << index;
    emit(p, make_inst(RX_BACKREF, index));
}

static void emit_char(rx_parser_t *p, uint32_t c) {
    emit(p, make_inst(RX_CHAR, rx_fold(p->prog, c)));
}

/* 「\」に続く文字。位置を示すもの (\b など) は parse_assertion が先に処理する */
static void parse_escape(rx_parser_t *p) {
    if (at_end(p)) { p->err = REG_EESCAPE; return; }
    uint32_t c = p->src[p->pos++];
    switch (c) {
    case 'w': case 'W': emit_shorthand(p, CLASS_ALNUM, 1, c == 'W'); break;
    case 's': case 'S': emit_shorthand(p, CLASS_SPACE, 0, c == 'S'); break;
    case 'd': case 'D': emit_shorthand(p, CLASS_DIGIT, 0, c == 'D'); break;
    case 'n': emit_char(p, '\n'); break;
    case 'r': emit_char(p, '\r'); break;
    case 't': emit_char(p, '\t'); break;
    default:
        if (c >= '1' && c <= '9') emit_backref(p, c - '0');
        else emit_char(p, c);
    }
}

static int escape_assertion(uint32_t c) {
    switch (c) {
    case '`':  return RX_TEXT_START;
    case '\'': return RX_TEXT_END;
    case '<':  return RX_WORD_START;
    case '>':  return RX_WORD_END;
    case 'b':  return RX_WORD_EDGE;
    case 'B':  return RX_NOT_WORD_EDGE;
    default:   return -1;
    }
}

/* ^ や \b のように、文字を消費しない要素を読む。該当しなければ 0 を返す */
static int parse_assertion(rx_parser_t *p) {
    uint32_t c = peek(p, 0);
    int kind = c == '^' ? RX_LINE_START : c == '$' ? RX_LINE_END : c == '\\' ? escape_assertion(peek(p, 1)) : -1;
    if (kind < 0) return 0;
    p->pos += c == '\\' ? 2 : 1;
    emit(p, make_inst(RX_ASSERT, (uint32_t)kind));
    return 1;
}

static void parse_atom(rx_parser_t *p) {
    uint32_t c = p->src[p->pos++];
    switch (c) {
    case '.':  emit(p, make_inst(RX_ANY, 0)); break;
    case '[':  parse_bracket(p); break;
    case '(':  parse_group(p); break;
    case '\\': parse_escape(p); break;
    case '*': case '+': case '?': case '{':
        p->err = REG_BADRPT;
        break;
    default:   emit_char(p, c);
    }
}

/* 数字の並びを読む。無ければ -1、上限を超えれば「上限 + 1」を返す */
static int read_number(rx_parser_t *p) {
    int n = -1;
    while (peek(p, 0) >= '0' && peek(p, 0) <= '9') {
        n = (n < 0 ? 0 : n) * 10 + (int)(p->src[p->pos++] - '0');
        if (n > RX_REPEAT_MAX) n = RX_REPEAT_MAX + 1;
    }
    return n;
}

/* {m} {m,} {,n} {m,n} を読む。「{」は読み終えている。上限が無ければ *max を -1 にする */
static void parse_braces(rx_parser_t *p, int *min, int *max) {
    *min = read_number(p);
    *max = *min;
    if (peek(p, 0) == ',') {
        p->pos++;
        if (*min < 0) *min = 0;
        *max = read_number(p);
    } else if (*min < 0) {
        p->err = at_end(p) ? REG_EBRACE : REG_BADBR;
        return;
    }
    if (peek(p, 0) != '}') p->err = at_end(p) ? REG_EBRACE : REG_BADBR;
    else if (*max >= 0 && *min > *max) p->err = REG_BADBR;
    else if (*min > RX_REPEAT_MAX || *max > RX_REPEAT_MAX) p->err = REG_ESIZE;
    else p->pos++;
}

static int parse_repeat_count(rx_parser_t *p, int *min, int *max) {
    switch (peek(p, 0)) {
    case '*': *min = 0; *max = -1; break;
    case '+': *min = 1; *max = -1; break;
    case '?': *min = 0; *max = 1; break;
    case '{':
        p->pos++;
        parse_braces(p, min, max);
        return 1;
    default:
        return 0;
    }
    p->pos++;
    return 1;
}

/* 省略できるという印は、元の 1 つだけに付ける。写しには付けない (glibc と同じ) */
static void clear_optional(rx_inst_t *body, size_t len) {
    for (size_t i = 0; i < len; i++) body[i].optional = 0;
}

/* ((x?x)?x)? の形に展開する。x(x(x)?)? とは候補の順序が違い、グループの範囲が glibc と変わる */
static void emit_optional_copies(rx_parser_t *p, rx_inst_t *body, size_t len, size_t copies) {
    for (size_t i = copies; i > 0 && !p->err; i--) {
        rx_inst_t split = make_inst(RX_SPLIT, 0);
        split.other = (int32_t)(i + i * len);
        emit(p, split);
    }
    for (size_t i = 0; i < copies && !p->err; i++) {
        emit_block(p, body, len);
        clear_optional(body, len);
    }
}

static void emit_star(rx_parser_t *p, const rx_inst_t *body, size_t len) {
    rx_inst_t split = make_inst(RX_SPLIT, 0), back = make_inst(RX_JUMP, 0);
    split.other = (int32_t)len + 2;
    back.next = -(int32_t)len - 1;
    emit(p, split);
    emit_block(p, body, len);
    emit(p, back);
}

/* 並びの全体が 1 つのグループか。(a){2} の展開後は、両端の番号が同じでも 1 つではない */
static int is_single_group(const rx_inst_t *body, size_t len) {
    if (body[0].op != RX_OPEN) return 0;
    for (size_t i = 1; i < len; i++) {
        if (body[i].op == RX_CLOSE && body[i].arg == body[0].arg) return i == len - 1;
    }
    return 0;
}

/* start 以降の命令を、min 回から max 回の繰り返しに置き換える。max が負なら上限は無い */
static void repeat_block(rx_parser_t *p, size_t start, int min, int max) {
    rx_prog_t *prog = p->prog;
    size_t len = prog->count - start;
    if (len == 0 || (min == 1 && max == 1)) return;
    rx_inst_t *body = (rx_inst_t *)malloc(len * sizeof(*body));
    if (!body) { p->err = REG_ESPACE; return; }
    memcpy(body, prog->code + start, len * sizeof(*body));
    prog->count = start;
    for (int i = 0; i < min && !p->err; i++) {
        emit_block(p, body, len);
        clear_optional(body, len);
    }
    if (is_single_group(body, len)) body[len - 1].optional = 1;
    if (max < 0) emit_star(p, body, len);
    else emit_optional_copies(p, body, len, (size_t)(max - min));
    free(body);
}

static void parse_piece(rx_parser_t *p) {
    /* 位置を示す要素には繰り返しを付けられない。^* は、次の要素の読み取りで誤りになる */
    if (parse_assertion(p)) return;
    size_t start = p->prog->count;
    parse_atom(p);
    int min, max;
    while (!p->err && parse_repeat_count(p, &min, &max)) {
        if (!p->err) repeat_block(p, start, min, max);
    }
}

/* 対応する「(」の無い「)」は、普通の文字として扱う */
static void parse_sequence(rx_parser_t *p) {
    while (!p->err && !at_end(p) && peek(p, 0) != '|' && !(peek(p, 0) == ')' && p->depth > 0)) {
        parse_piece(p);
    }
}

/* start から今までの命令を左側とする分岐を作る。(|a) のように左が空なら、右側を先に試す (glibc と同じ) */
static void begin_alternative(rx_parser_t *p, size_t start) {
    size_t len = p->prog->count - start;
    insert_split(p, start, len + 2);
    if (len > 0 || p->err) return;
    p->prog->code[start].next = 2;
    p->prog->code[start].other = 1;
}

static void parse_alternatives(rx_parser_t *p) {
    size_t start = p->prog->count;
    uint32_t before = p->closed, closed;
    parse_sequence(p);
    closed = p->closed;
    while (!p->err && peek(p, 0) == '|') {
        p->pos++;
        /* 左側だけを通ったグループは、右側からは参照できない */
        p->closed = before;
        begin_alternative(p, start);
        size_t jump = p->prog->count;
        emit(p, make_inst(RX_JUMP, 0));
        parse_sequence(p);
        closed |= p->closed;
        if (!p->err) p->prog->code[jump].next = (int32_t)(p->prog->count - jump);
    }
    p->closed = closed;
}

/* --- 仕上げ --- */

static int32_t follow_jumps(const rx_prog_t *prog, int32_t at) {
    while (prog->code[at].op == RX_JUMP) at += prog->code[at].next;
    return at;
}

/* 相対位置の行き先を、命令の番号に直す */
static void link_program(rx_prog_t *prog) {
    int32_t count = (int32_t)prog->count;
    prog->entry = follow_jumps(prog, 0);
    for (int32_t i = 0; i < count; i++) {
        rx_inst_t *in = &prog->code[i];
        if (in->op == RX_JUMP || in->op == RX_MATCH) continue;
        in->next = follow_jumps(prog, i + in->next);
        if (in->op != RX_SPLIT) continue;
        in->other = follow_jumps(prog, i + in->other);
        in->arg = (uint32_t)prog->splits++;
    }
}

static void add_first(rx_prog_t *prog, const rx_inst_t *in) {
    for (uint32_t c = 0; c < 256; c++) {
        int hit = in->op == RX_ANY || (in->op == RX_CHAR ? rx_fold(prog, c) == in->arg
                                                         : rx_set_contains(prog, &prog->sets[in->arg], c));
        if (hit) prog->first_low[c >> 3] |= (uint8_t)(1U << (c & 7));
    }
    /* 大小を区別しないときは、256 以上の文字が ASCII の文字に対応することがある (K の記号など) */
    if (in->op != RX_CHAR || in->arg >= 256 || prog->icase) prog->first_wide = 1;
}

/*
 * 先頭から文字を消費せずに届く命令を調べ、一致が始まりうる文字を集める。
 * 位置を示す要素は成り立つものとみなすが、文字列の先頭を示すものだけは区別する。
 */
static int find_first_chars(rx_prog_t *prog) {
    int32_t *stack = (int32_t *)malloc((prog->count * 2 + 1) * sizeof(*stack));
    uint8_t *seen = (uint8_t *)calloc(prog->count, 1);
    size_t top = 0;
    int ok = stack && seen;
    prog->skippable = 1;
    prog->only_at_start = 1;
    if (ok) stack[top++] = prog->entry;
    while (ok && top > 0) {
        int32_t at = stack[--top];
        const rx_inst_t *in = &prog->code[at];
        if (seen[at]) continue;
        seen[at] = 1;
        if (in->op == RX_SPLIT) {
            stack[top++] = in->other;
            stack[top++] = in->next;
        } else if (in->op == RX_ASSERT && (in->arg == RX_TEXT_START || (in->arg == RX_LINE_START && !prog->newline))) {
            continue;
        } else if (in->op == RX_OPEN || in->op == RX_CLOSE || in->op == RX_ASSERT) {
            stack[top++] = in->next;
        } else {
            prog->only_at_start = 0;
            if (in->op == RX_MATCH || in->op == RX_BACKREF) prog->skippable = 0;
            else add_first(prog, in);
        }
    }
    free(stack);
    free(seen);
    return ok ? 0 : REG_ESPACE;
}

static int parse_program(rx_prog_t *prog, const char *pattern) {
    uint32_t *src;
    size_t *off;
    rx_parser_t p = { .prog = prog };
    int err = rx_decode(pattern, strlen(pattern), prog->bytes, &src, &off, &p.len);
    if (err) return err;
    p.src = src;
    parse_alternatives(&p);
    emit(&p, make_inst(RX_MATCH, 0));
    free(off);
    free(src);
    if (p.err) return p.err;
    link_program(prog);
    return find_first_chars(prog);
}

int rx_compile(const char *pattern, int cflags, rx_prog_t **out) {
    rx_prog_t *prog = (rx_prog_t *)calloc(1, sizeof(*prog));
    if (!prog) return REG_ESPACE;
    prog->bytes = wzsh_mb_cur_max() == 1;
    prog->icase = (cflags & REG_ICASE) != 0;
    prog->newline = (cflags & REG_NEWLINE) != 0;
    int err = parse_program(prog, pattern);
    if (err) {
        rx_free(prog);
        return err;
    }
    *out = prog;
    return 0;
}

void rx_free(rx_prog_t *prog) {
    if (!prog) return;
    for (size_t i = 0; i < prog->nsets; i++) free(prog->sets[i].ranges);
    free(prog->sets);
    free(prog->code);
    free(prog);
}
