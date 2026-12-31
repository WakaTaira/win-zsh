/*
 * shim_regex_match.c - 正規表現の照合
 *
 * 後方参照の無い式は、次の 3 段で調べる。どれも時間は文字列の長さに比例し、再帰を使わない。
 *   1. 前から 1 文字ずつ、ありうる状態をすべて同時に進め、最も左で最も長い範囲を決める (scan)。
 *   2. 範囲の終わりから前へ、「ここから終わりまで届く」命令を求め、分岐ごとに控える (plan)。
 *   3. 始まりから、終わりへ届く候補のうち先に書かれたものを選んで進み、グループの範囲を決める (walk)。
 * 後方参照のある式は、段階 1 で大まかに絞り込んだ後、候補を順に試す (backtrack)。
 */
#include "winzsh_internal.h"
#include "winzsh_regex.h"

typedef struct {
    const rx_prog_t *prog;
    const uint32_t *text;
    size_t len;
    int eflags;
} rx_input_t;

static int32_t *alloc_nodes(size_t count) {
    return (int32_t *)calloc(count + 1, sizeof(int32_t));
}

/* --- 1 文字、1 つの位置の判定 --- */

static int accepts(const rx_input_t *in, const rx_inst_t *inst, size_t pos) {
    uint32_t c = in->text[pos];
    switch (inst->op) {
    case RX_CHAR: return c == inst->arg || (in->prog->icase && rx_fold(in->prog, c) == inst->arg);
    case RX_ANY:  return !(c & RX_BAD_BYTE) && !(in->prog->newline && c == '\n');
    case RX_SET:  return rx_set_contains(in->prog, &in->prog->sets[inst->arg], c);
    default:      return 0;
    }
}

static int consumes(const rx_inst_t *inst) {
    return inst->op == RX_CHAR || inst->op == RX_ANY || inst->op == RX_SET;
}

static int is_line_start(const rx_input_t *in, size_t pos) {
    if (pos == 0) return !(in->eflags & REG_NOTBOL);
    return in->prog->newline && in->text[pos - 1] == '\n';
}

static int is_line_end(const rx_input_t *in, size_t pos) {
    if (pos == in->len) return !(in->eflags & REG_NOTEOL);
    return in->prog->newline && in->text[pos] == '\n';
}

static int holds(const rx_input_t *in, uint32_t kind, size_t pos) {
    switch (kind) {
    case RX_LINE_START: return is_line_start(in, pos);
    case RX_LINE_END:   return is_line_end(in, pos);
    case RX_TEXT_START: return pos == 0;
    case RX_TEXT_END:   return pos == in->len;
    default:            break;
    }
    int before = pos > 0 && rx_is_word(in->prog, in->text[pos - 1]);
    int after = pos < in->len && rx_is_word(in->prog, in->text[pos]);
    switch (kind) {
    case RX_WORD_START: return !before && after;
    case RX_WORD_END:   return before && !after;
    case RX_WORD_EDGE:  return before != after;
    default:            return before == after;
    }
}

/* --- 段階 1: 範囲を決める --- */

typedef struct {
    int32_t node;
    size_t start; /* この状態に至る一致の始まり */
} rx_thread_t;

typedef struct {
    rx_thread_t *items;
    size_t count;
} rx_threads_t;

typedef struct {
    const rx_input_t *in;
    rx_threads_t now, next;
    uint32_t *seen; /* 命令ごとの、最後に加えた世代 */
    uint32_t round;
    int32_t *stack;
    int found;
    size_t start, end;
} rx_scan_t;

static int scan_open(rx_scan_t *s, const rx_input_t *in) {
    size_t count = in->prog->count;
    *s = (rx_scan_t){ .in = in, .round = 1 };
    s->now.items = (rx_thread_t *)malloc(count * sizeof(rx_thread_t));
    s->next.items = (rx_thread_t *)malloc(count * sizeof(rx_thread_t));
    s->seen = (uint32_t *)calloc(count, sizeof(uint32_t));
    s->stack = alloc_nodes(count * 2);
    return s->now.items && s->next.items && s->seen && s->stack;
}

static void scan_close(rx_scan_t *s) {
    free(s->now.items);
    free(s->next.items);
    free(s->seen);
    free(s->stack);
}

static void record_match(rx_scan_t *s, size_t start, size_t end) {
    if (s->found && s->start < start) return;
    s->found = 1;
    s->start = start;
    s->end = end;
}

/* node から文字を消費せずに届く状態を、すべて list に加える */
static void add_thread(rx_scan_t *s, rx_threads_t *list, int32_t node, size_t start, size_t pos) {
    const rx_inst_t *code = s->in->prog->code;
    size_t top = 0;
    s->stack[top++] = node;
    while (top > 0) {
        node = s->stack[--top];
        if (s->seen[node] == s->round) continue;
        s->seen[node] = s->round;
        const rx_inst_t *inst = &code[node];
        switch (inst->op) {
        case RX_SPLIT:
            s->stack[top++] = inst->other;
            s->stack[top++] = inst->next;
            break;
        case RX_ASSERT:
            if (holds(s->in, inst->arg, pos)) s->stack[top++] = inst->next;
            break;
        case RX_BACKREF: /* ここでは、任意の文字列に一致するものとして大まかに調べる */
            list->items[list->count++] = (rx_thread_t){ node, start };
            s->stack[top++] = inst->next;
            break;
        case RX_OPEN: case RX_CLOSE:
            s->stack[top++] = inst->next;
            break;
        case RX_MATCH:
            record_match(s, start, pos);
            break;
        default:
            list->items[list->count++] = (rx_thread_t){ node, start };
        }
    }
}

/* now は始まりの位置の順に並ぶ。先に加えた状態が残るため、最も左の一致が必ず残る */
static void scan_step(rx_scan_t *s, size_t pos) {
    const rx_inst_t *code = s->in->prog->code;
    s->next.count = 0;
    s->round++;
    for (size_t i = 0; i < s->now.count; i++) {
        rx_thread_t t = s->now.items[i];
        if (s->found && t.start > s->start) break;
        const rx_inst_t *inst = &code[t.node];
        if (inst->op == RX_BACKREF) add_thread(s, &s->next, t.node, t.start, pos + 1);
        else if (accepts(s->in, inst, pos)) add_thread(s, &s->next, inst->next, t.start, pos + 1);
    }
    rx_threads_t used = s->now;
    s->now = s->next;
    s->next = used;
}

/* 一致が始まりえない文字を読み飛ばす。先頭 (pos が 0) だけは、^ で始まる候補があるため必ず調べる */
static size_t skip_to_candidate(const rx_input_t *in, size_t pos) {
    const rx_prog_t *prog = in->prog;
    if (pos == 0) return pos;
    if (prog->only_at_start) return in->len + 1;
    if (!prog->skippable) return pos;
    for (; pos < in->len; pos++) {
        uint32_t c = in->text[pos];
        if (c < 256 ? prog->first_low[c >> 3] >> (c & 7) & 1 : prog->first_wide) return pos;
    }
    return in->len + 1;
}

/* 最も左の一致のうち、最も長い範囲を探す。whole が 0 なら、一致があると分かった時点で終える */
static int scan(const rx_input_t *in, int whole, size_t *start, size_t *end) {
    rx_scan_t s;
    if (!scan_open(&s, in)) {
        scan_close(&s);
        return REG_ESPACE;
    }
    for (size_t pos = 0;; pos++) {
        if (!s.found) {
            if (s.now.count == 0) {
                pos = skip_to_candidate(in, pos);
                if (pos > in->len) break;
                s.round++;
            }
            add_thread(&s, &s.now, in->prog->entry, pos, pos);
        }
        if (pos == in->len || (s.found && (!whole || s.now.count == 0))) break;
        scan_step(&s, pos);
    }
    *start = s.start;
    *end = s.end;
    scan_close(&s);
    return s.found ? 0 : REG_NOMATCH;
}

/* --- グループの範囲の記録 --- */

/*
 * now は今の範囲、kept は空でない一致で最後に確定した範囲。
 * (a?)* のように省略できるグループが、文字を消費した後に空で一致したときは、kept へ戻す (glibc と同じ)。
 */
typedef struct {
    regmatch_t *now, *kept;
    size_t count;
} rx_groups_t;

static void clear_groups(rx_groups_t *g) {
    for (size_t i = 0; i < g->count; i++) {
        g->now[i].rm_so = g->now[i].rm_eo = -1;
        g->kept[i] = g->now[i];
    }
}

static void open_group(rx_groups_t *g, uint32_t index, size_t pos) {
    g->now[index].rm_so = (regoff_t)pos;
    g->now[index].rm_eo = -1;
}

static void close_group(rx_groups_t *g, const rx_inst_t *inst, size_t pos) {
    regmatch_t *m = &g->now[inst->arg];
    if (m->rm_so < (regoff_t)pos) {
        m->rm_eo = (regoff_t)pos;
        memcpy(g->kept, g->now, g->count * sizeof(*g->now));
    } else if (inst->optional && g->kept[inst->arg].rm_so != -1) {
        memcpy(g->now, g->kept, g->count * sizeof(*g->now));
    } else {
        m->rm_eo = (regoff_t)pos;
    }
}

static int groups_open(rx_groups_t *g, size_t count) {
    g->count = count;
    g->now = (regmatch_t *)malloc(count * 2 * sizeof(regmatch_t));
    g->kept = g->now ? g->now + count : NULL;
    if (g->now) clear_groups(g);
    return g->now != NULL;
}

/* --- 段階 2: 終わりまで届く分岐を控える --- */

typedef struct {
    const rx_input_t *in;
    size_t start, end;
    int32_t *pred_at, *pred; /* 命令ごとの「直前になりうる命令」。pred[pred_at[i]] から pred[pred_at[i+1]] の前まで */
    uint32_t *seen;
    uint32_t round;
    int32_t *now, *next;     /* 今の位置と、1 つ後ろの位置で、終わりまで届く命令 */
    size_t now_count, next_count;
    uint8_t *rows;           /* 位置ごとに、分岐 1 つあたり 2 ビット (next、other) */
    size_t row_size;
} rx_plan_t;

static int build_preds(rx_plan_t *p) {
    const rx_prog_t *prog = p->in->prog;
    size_t count = prog->count;
    p->pred_at = alloc_nodes(count + 1);
    p->pred = alloc_nodes(count * 2);
    if (!p->pred_at || !p->pred) return 0;
    for (size_t i = 0; i < count; i++) {
        const rx_inst_t *inst = &prog->code[i];
        if (inst->op == RX_JUMP || inst->op == RX_MATCH) continue;
        p->pred_at[inst->next + 1]++;
        if (inst->op == RX_SPLIT) p->pred_at[inst->other + 1]++;
    }
    for (size_t i = 0; i < count; i++) p->pred_at[i + 1] += p->pred_at[i];
    int32_t *fill = alloc_nodes(count); /* 次に書く位置 */
    if (!fill) return 0;
    memcpy(fill, p->pred_at, count * sizeof(*fill));
    for (size_t i = 0; i < count; i++) {
        const rx_inst_t *inst = &prog->code[i];
        if (inst->op == RX_JUMP || inst->op == RX_MATCH) continue;
        p->pred[fill[inst->next]++] = (int32_t)i;
        if (inst->op == RX_SPLIT) p->pred[fill[inst->other]++] = (int32_t)i;
    }
    free(fill);
    return 1;
}

static int plan_open(rx_plan_t *p, const rx_input_t *in, size_t start, size_t end) {
    size_t count = in->prog->count, rows = end - start + 1;
    *p = (rx_plan_t){ .in = in, .start = start, .end = end, .row_size = (in->prog->splits * 2 + 7) / 8 };
    if (p->row_size > 0 && rows > SIZE_MAX / p->row_size) return 0;
    p->rows = (uint8_t *)calloc(rows, p->row_size ? p->row_size : 1);
    p->seen = (uint32_t *)calloc(count, sizeof(uint32_t));
    p->now = alloc_nodes(count);
    p->next = alloc_nodes(count);
    return p->rows && p->seen && p->now && p->next && build_preds(p);
}

static void plan_close(rx_plan_t *p) {
    free(p->rows);
    free(p->seen);
    free(p->now);
    free(p->next);
    free(p->pred_at);
    free(p->pred);
}

static void plan_add(rx_plan_t *p, int32_t node) {
    if (p->seen[node] == p->round) return;
    p->seen[node] = p->round;
    p->now[p->now_count++] = node;
}

/* now にある命令へ、文字を消費せずに届く命令を加えていく */
static void plan_spread(rx_plan_t *p, size_t pos) {
    const rx_inst_t *code = p->in->prog->code;
    for (size_t i = 0; i < p->now_count; i++) {
        int32_t node = p->now[i];
        for (int32_t k = p->pred_at[node]; k < p->pred_at[node + 1]; k++) {
            const rx_inst_t *inst = &code[p->pred[k]];
            if (consumes(inst)) continue;
            if (inst->op == RX_ASSERT && !holds(p->in, inst->arg, pos)) continue;
            plan_add(p, p->pred[k]);
        }
    }
}

static void plan_store(rx_plan_t *p, size_t pos) {
    const rx_inst_t *code = p->in->prog->code;
    uint8_t *row = p->rows + (pos - p->start) * p->row_size;
    for (size_t i = 0; i < p->now_count; i++) {
        const rx_inst_t *inst = &code[p->now[i]];
        if (inst->op != RX_SPLIT) continue;
        unsigned bits = (p->seen[inst->next] == p->round ? 1U : 0U) | (p->seen[inst->other] == p->round ? 2U : 0U);
        row[inst->arg / 4] |= (uint8_t)(bits << (inst->arg % 4 * 2));
    }
}

/* 1 つ後ろの位置で届く命令から、pos の文字を消費してそこへ進む命令を求める */
static void plan_step(rx_plan_t *p, size_t pos) {
    const rx_inst_t *code = p->in->prog->code;
    for (size_t i = 0; i < p->next_count; i++) {
        int32_t node = p->next[i];
        for (int32_t k = p->pred_at[node]; k < p->pred_at[node + 1]; k++) {
            if (accepts(p->in, &code[p->pred[k]], pos)) plan_add(p, p->pred[k]);
        }
    }
}

static void plan_fill(rx_plan_t *p) {
    for (size_t pos = p->end;; pos--) {
        p->round++;
        p->now_count = 0;
        if (pos == p->end) plan_add(p, (int32_t)p->in->prog->count - 1);
        else plan_step(p, pos);
        plan_spread(p, pos);
        plan_store(p, pos);
        if (pos == p->start) return;
        int32_t *used = p->next;
        p->next = p->now;
        p->next_count = p->now_count;
        p->now = used;
    }
}

/* --- 段階 3: グループの範囲を決める --- */

typedef struct {
    const rx_plan_t *plan;
    uint32_t *via;     /* 今の位置で通った命令 */
    uint32_t round;
    size_t steps;      /* 今の位置で続けて通った命令の数 */
    uint8_t *turn;     /* 分岐ごとの、次に選ぶ側 */
} rx_walk_t;

/*
 * 終わりまで届く候補のうち、先に書かれたものを選ぶ。(a*)* のような式で同じ所を回り続けないよう、
 * この位置で既に通った候補は避ける。それでも回り続けるときは、2 つの候補を交互に選んで必ず抜ける。
 */
static int32_t choose(rx_walk_t *w, const rx_inst_t *inst, size_t pos) {
    const rx_plan_t *p = w->plan;
    const uint8_t *row = p->rows + (pos - p->start) * p->row_size;
    unsigned bits = row[inst->arg / 4] >> (inst->arg % 4 * 2) & 3U;
    if (bits != 3U) return bits == 1U ? inst->next : inst->other;
    if (w->steps > p->in->prog->count * 4) {
        w->turn[inst->arg] ^= 1;
        return w->turn[inst->arg] ? inst->next : inst->other;
    }
    return w->via[inst->next] == w->round ? inst->other : inst->next;
}

static void walk(rx_walk_t *w, rx_groups_t *groups) {
    const rx_input_t *in = w->plan->in;
    int32_t node = in->prog->entry;
    size_t pos = w->plan->start;
    w->round = 1;
    for (;;) {
        const rx_inst_t *inst = &in->prog->code[node];
        if (inst->op == RX_MATCH) return;
        if (consumes(inst)) {
            pos++;
            w->round++;
            w->steps = 0;
            node = inst->next;
            continue;
        }
        w->via[node] = w->round;
        w->steps++;
        if (inst->op == RX_OPEN) open_group(groups, inst->arg, pos);
        else if (inst->op == RX_CLOSE) close_group(groups, inst, pos);
        node = inst->op == RX_SPLIT ? choose(w, inst, pos) : inst->next;
    }
}

static int find_groups(const rx_input_t *in, size_t start, size_t end, rx_groups_t *groups) {
    rx_plan_t plan;
    rx_walk_t w = { .plan = &plan };
    int ok = plan_open(&plan, in, start, end);
    w.via = (uint32_t *)calloc(in->prog->count, sizeof(uint32_t));
    w.turn = (uint8_t *)calloc(in->prog->splits + 1, 1);
    ok = ok && w.via && w.turn;
    if (ok) {
        plan_fill(&plan);
        walk(&w, groups);
    }
    free(w.turn);
    free(w.via);
    plan_close(&plan);
    return ok ? 0 : REG_ESPACE;
}

/* --- 後方参照のある式 --- */

/*
 * 覚える組の表の大きさ (バイト)。FREE までは、いっぱいになるたびに広げる。その先は、同じ組に何度も出会う
 * ときだけ MAX まで広げ、そうでなければ SMALL に縮めて、いっぱいになるたびに忘れながら続ける。
 * ^(.*) (.*) \1$ のような式と長い文字列では、同じ組にほとんど出会わず、小さい表のほうが速い。
 */
#define RX_SMALL_VISIT_BYTES ((size_t)1 << 20)
#define RX_FREE_VISIT_BYTES ((size_t)64 << 20)
#define RX_MAX_VISIT_BYTES ((size_t)256 << 20)

/* 忘れた組の数の上限。候補が指数的に増える式で、終わらなくなるのを防ぐ */
#define RX_MAX_FORGOTTEN ((size_t)1 << 29)

/*
 * 試した「分岐、位置、参照されるグループの範囲」の組を覚え、同じ試みを繰り返さないための表。
 * 先頭の値は、始まりの位置を変えるたびに大きくする base から数える。base 以下の件は古く、空きとみなす。
 * そのため、位置を変えるたびに表を消す必要が無い。
 */
typedef struct {
    uint32_t *keys;   /* 1 件が width 個 */
    size_t width, count, cap;
    size_t hits;      /* 試した組に、また出会った回数 */
    size_t forgotten; /* 表がいっぱいになって忘れた組の数 */
    uint32_t base;
    int shrunk;       /* 小さい表に切り替えた */
    int detours;      /* 試し済みの分岐から、もう一方へ進んだことがある */
} rx_visits_t;

/* 後で試す候補。groups の写しを後ろに続けて置く */
typedef struct {
    int32_t node;
    size_t pos;
} rx_choice_t;

typedef struct {
    const rx_input_t *in;
    rx_groups_t groups;
    rx_visits_t visits;
    uint32_t *key;
    unsigned char *stack;
    size_t frame, depth, cap;
    regmatch_t *best;
    int found;
    size_t start, end;
} rx_backtrack_t;

static uint32_t *find_slot(const rx_visits_t *v, const uint32_t *key) {
    uint64_t hash = 0;
    for (size_t i = 0; i < v->width; i++) hash = (hash ^ key[i]) * 0x9E3779B97F4A7C15ULL;
    for (size_t i = (hash >> 32) & (v->cap - 1);; i = (i + 1) & (v->cap - 1)) {
        uint32_t *slot = v->keys + i * v->width;
        if (slot[0] <= v->base || memcmp(slot, key, v->width * sizeof(*key)) == 0) return slot;
    }
}

static int grow_visits(rx_visits_t *v) {
    rx_visits_t grown = *v;
    grown.cap = v->cap ? v->cap * 2 : 256;
    grown.keys = (uint32_t *)calloc(grown.cap * grown.width, sizeof(uint32_t));
    if (!grown.keys) return 0;
    for (size_t i = 0; i < v->cap; i++) {
        const uint32_t *key = v->keys + i * v->width;
        if (key[0] > v->base) memcpy(find_slot(&grown, key), key, v->width * sizeof(*key));
    }
    free(v->keys);
    *v = grown;
    return 1;
}

static void forget_visits(rx_visits_t *v, size_t nodes) {
    uint32_t step = (uint32_t)nodes * 2;
    if (v->base > UINT32_MAX - step * 2) {
        memset(v->keys, 0, v->cap * v->width * sizeof(*v->keys));
        v->base = 0;
    } else {
        v->base += step;
    }
    v->count = v->hits = 0;
    v->detours = 0;
}

static size_t visit_bytes(const rx_visits_t *v, size_t cap) {
    return cap * v->width * sizeof(uint32_t);
}

/* 以後、表の先頭だけを使う。空のループを抜ける判定も表に頼るため、式の長さに見合う件数は残す */
static void shrink_visits(rx_visits_t *v, size_t nodes) {
    while (visit_bytes(v, v->cap) > RX_SMALL_VISIT_BYTES && v->cap / 2 >= nodes * 8) v->cap /= 2;
    v->shrunk = 1;
}

/* 同じ組によく出会うか。そのような式で組を忘れると、試みが際限なく増える */
static int visits_repeat(const rx_visits_t *v) {
    return v->hits >= v->count / 8;
}

static int may_grow(const rx_visits_t *v) {
    size_t bytes = visit_bytes(v, v->cap * 2);
    if (v->shrunk) return 0;
    return bytes <= RX_FREE_VISIT_BYTES || (bytes <= RX_MAX_VISIT_BYTES && visits_repeat(v));
}

/*
 * 表に空きを作る。広げないときは、覚えた組をすべて忘れて続ける。表は同じ試みを省くためのもので、
 * 忘れても一致する範囲は変わらない。続けられなければ 0 を返す。
 */
static int make_room(rx_visits_t *v, size_t nodes) {
    if (v->count * 4 < v->cap * 3) return 1;
    if (may_grow(v)) return grow_visits(v);
    v->forgotten += v->count;
    if (v->forgotten > RX_MAX_FORGOTTEN || (!v->shrunk && visits_repeat(v))) return 0;
    shrink_visits(v, nodes);
    forget_visits(v, nodes);
    return 1;
}

/* 初めての組なら 1、試した組なら 0、続けられなければ -1 を返す */
static int visit(rx_backtrack_t *b, int32_t node, int side, size_t pos) {
    rx_visits_t *v = &b->visits;
    size_t n = 0;
    if (!make_room(v, b->in->prog->count)) return -1;
    b->key[n++] = v->base + (uint32_t)node * 2 + (uint32_t)side + 1;
    b->key[n++] = (uint32_t)pos;
    for (uint32_t g = 1; g < 10; g++) {
        if (!(b->in->prog->backrefs >> g & 1U)) continue;
        b->key[n++] = (uint32_t)b->groups.now[g].rm_so;
        b->key[n++] = (uint32_t)b->groups.now[g].rm_eo;
    }
    uint32_t *slot = find_slot(v, b->key);
    if (slot[0] > v->base) {
        v->hits++;
        return 0;
    }
    memcpy(slot, b->key, v->width * sizeof(*slot));
    v->count++;
    return 1;
}

static int push_choice(rx_backtrack_t *b, int32_t node, size_t pos) {
    if (b->depth == b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 64;
        unsigned char *grown = (unsigned char *)realloc(b->stack, cap * b->frame);
        if (!grown) return 0;
        b->stack = grown;
        b->cap = cap;
    }
    unsigned char *at = b->stack + b->depth++ * b->frame;
    *(rx_choice_t *)(void *)at = (rx_choice_t){ node, pos };
    memcpy(at + sizeof(rx_choice_t), b->groups.now, b->frame - sizeof(rx_choice_t));
    return 1;
}

static rx_choice_t pop_choice(rx_backtrack_t *b) {
    const unsigned char *at = b->stack + --b->depth * b->frame;
    memcpy(b->groups.now, at + sizeof(rx_choice_t), b->frame - sizeof(rx_choice_t));
    return *(const rx_choice_t *)(const void *)at;
}

/* グループと同じ文字列が pos から続くか。続けば、その後の位置を *pos に入れる */
static int follow_backref(const rx_backtrack_t *b, uint32_t index, size_t *pos) {
    const rx_input_t *in = b->in;
    regmatch_t m = b->groups.now[index];
    if (m.rm_so < 0 || m.rm_eo < 0) return 0;
    size_t len = (size_t)(m.rm_eo - m.rm_so);
    if (len > in->len - *pos) return 0;
    for (size_t i = 0; i < len; i++) {
        uint32_t a = in->text[(size_t)m.rm_so + i], c = in->text[*pos + i];
        if (a != c && rx_fold(in->prog, a) != rx_fold(in->prog, c)) return 0;
    }
    *pos += len;
    return 1;
}

static void record_longer(rx_backtrack_t *b, size_t start, size_t end) {
    if (b->found && end <= b->end) return;
    b->found = 1;
    b->start = start;
    b->end = end;
    memcpy(b->best, b->groups.now, b->groups.count * sizeof(*b->best));
}

typedef enum { RX_BLOCKED, RX_UNSURE, RX_ADVANCES } rx_outlook_t;

/* node へ進むと、すぐ行き止まりになるか、次の文字へ必ず進めるかを調べる */
static rx_outlook_t look_ahead(const rx_input_t *in, int32_t node, size_t pos) {
    const rx_inst_t *inst = &in->prog->code[node];
    while (inst->op == RX_OPEN || inst->op == RX_CLOSE) inst = &in->prog->code[inst->next];
    if (consumes(inst)) return pos < in->len && accepts(in, inst, pos) ? RX_ADVANCES : RX_BLOCKED;
    return inst->op == RX_ASSERT && !holds(in, inst->arg, pos) ? RX_BLOCKED : RX_UNSURE;
}

/*
 * 分岐で進む先を決める。試し済みなら -1、続けられなければ -2 を返す。
 * 片方がすぐ行き止まりで、もう片方が次の文字へ進めるときは、選ぶ余地が無いため、組を覚えずに進む。
 * 長い文字列では、ほとんどの位置がこれに当たる。
 */
static int32_t take_split(rx_backtrack_t *b, int32_t node, size_t pos) {
    const rx_inst_t *inst = &b->in->prog->code[node];
    rx_outlook_t next = look_ahead(b->in, inst->next, pos), other = look_ahead(b->in, inst->other, pos);
    if (next == RX_BLOCKED && other == RX_BLOCKED) return -1;
    if (next == RX_ADVANCES && other == RX_BLOCKED) return inst->next;
    if (next == RX_BLOCKED && other == RX_ADVANCES) return inst->other;
    int fresh = visit(b, node, 0, pos);
    if (fresh > 0) return push_choice(b, node, pos) ? inst->next : -2;
    if (fresh == 0) {
        fresh = visit(b, node, 1, pos);
        b->visits.detours = 1;
    }
    return fresh > 0 ? inst->other : fresh == 0 ? -1 : -2;
}

/* node から、行き止まりか式の終わりまで進む。続けられなければ 0 を返す */
static int follow_path(rx_backtrack_t *b, int32_t node, size_t start, size_t pos) {
    const rx_input_t *in = b->in;
    while (node >= 0) {
        const rx_inst_t *inst = &in->prog->code[node];
        switch (inst->op) {
        case RX_MATCH:
            record_longer(b, start, pos);
            return 1;
        case RX_SPLIT:
            node = take_split(b, node, pos);
            continue;
        case RX_OPEN:
            open_group(&b->groups, inst->arg, pos);
            break;
        case RX_CLOSE:
            close_group(&b->groups, inst, pos);
            break;
        case RX_ASSERT:
            if (!holds(in, inst->arg, pos)) return 1;
            break;
        case RX_BACKREF:
            if (!follow_backref(b, inst->arg, &pos)) return 1;
            break;
        default:
            if (pos == in->len || !accepts(in, inst, pos)) return 1;
            pos++;
        }
        node = inst->next;
    }
    return node == -1;
}

/* start から始まる一致を、書かれた順に試す。最も長いもののうち、最初に見つけたものを残す */
static int try_start(rx_backtrack_t *b, size_t start) {
    clear_groups(&b->groups);
    b->depth = 0;
    forget_visits(&b->visits, b->in->prog->count);
    int ok = follow_path(b, b->in->prog->entry, start, start);
    while (ok && b->depth > 0 && !(b->found && b->end == b->in->len)) {
        rx_choice_t c = pop_choice(b);
        int fresh = b->visits.detours ? visit(b, c.node, 1, c.pos) : 1;
        ok = fresh >= 0;
        if (fresh > 0) ok = follow_path(b, b->in->prog->code[c.node].other, start, c.pos);
    }
    return ok ? 0 : REG_ESPACE;
}

static size_t count_bits(uint32_t v) {
    size_t n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

static int backtrack_open(rx_backtrack_t *b, const rx_input_t *in) {
    size_t groups = in->prog->groups + 1;
    *b = (rx_backtrack_t){ .in = in, .frame = sizeof(rx_choice_t) + groups * 2 * sizeof(regmatch_t) };
    b->visits.width = 2 + 2 * count_bits(in->prog->backrefs);
    b->key = (uint32_t *)malloc(b->visits.width * sizeof(uint32_t));
    b->best = (regmatch_t *)malloc(groups * sizeof(*b->best));
    return groups_open(&b->groups, groups) && b->key && b->best;
}

static void backtrack_close(rx_backtrack_t *b) {
    free(b->groups.now);
    free(b->visits.keys);
    free(b->key);
    free(b->stack);
    free(b->best);
}

static int match_with_backrefs(const rx_input_t *in, size_t from, regmatch_t *spans) {
    rx_backtrack_t b;
    /* 表には、位置を 32 ビットで控える */
    int err = backtrack_open(&b, in) && in->len < UINT32_MAX ? 0 : REG_ESPACE;
    for (size_t pos = from; !err && !b.found && pos <= in->len; pos++) {
        pos = skip_to_candidate(in, pos);
        if (pos <= in->len) err = try_start(&b, pos);
    }
    if (!err && !b.found) err = REG_NOMATCH;
    if (!err && spans) {
        memcpy(spans, b.best, b.groups.count * sizeof(*spans));
        spans[0].rm_so = (regoff_t)b.start;
        spans[0].rm_eo = (regoff_t)b.end;
    }
    backtrack_close(&b);
    return err;
}

/* --- 入口 --- */

static int fill_spans(const rx_input_t *in, size_t start, size_t end, regmatch_t *spans) {
    rx_groups_t groups;
    int err = 0;
    if (in->prog->groups > 0) {
        if (!groups_open(&groups, in->prog->groups + 1)) return REG_ESPACE;
        err = find_groups(in, start, end, &groups);
        if (!err) memcpy(spans, groups.now, groups.count * sizeof(*spans));
        free(groups.now);
    }
    spans[0].rm_so = (regoff_t)start;
    spans[0].rm_eo = (regoff_t)end;
    return err;
}

int rx_match(const rx_prog_t *prog, const uint32_t *text, size_t len, int eflags, regmatch_t *spans) {
    rx_input_t in = { prog, text, len, eflags };
    size_t start, end;
    int err = scan(&in, spans || prog->backrefs, &start, &end);
    if (err) return err;
    /* 後方参照を任意の文字列とみなした検査で見つかった始まりより前からは、一致しない */
    if (prog->backrefs) return match_with_backrefs(&in, start, spans);
    return spans ? fill_spans(&in, start, end, spans) : 0;
}
