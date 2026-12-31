/*
 * winzsh_regex.h - 内蔵の正規表現エンジンの内部の型 (shim_regex*.c だけが使う)
 */
#ifndef WINZSH_REGEX_INTERNAL_H
#define WINZSH_REGEX_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include "regex.h"

/* 文字として読めないバイト。同じバイトとだけ一致し、「.」や [^...] とは一致しない (glibc と同じ) */
#define RX_BAD_BYTE 0x80000000U

/* 命令の数の上限。(((a{1000}){1000}){1000}) のような式で、メモリを使い切らないようにする */
#define RX_MAX_INSTS 500000

typedef enum {
    RX_CHAR,     /* arg: 文字 */
    RX_ANY,
    RX_SET,      /* arg: sets の番号 */
    RX_BACKREF,  /* arg: グループの番号 */
    RX_OPEN,     /* arg: グループの番号 */
    RX_CLOSE,    /* arg: グループの番号 */
    RX_ASSERT,   /* arg: rx_assert_t */
    RX_SPLIT,    /* next を先に試し、次に other を試す。arg: 分岐の通し番号 */
    RX_JUMP,     /* 組み立ての間だけ使う */
    RX_MATCH
} rx_op_t;

typedef enum {
    RX_LINE_START,   /* ^ */
    RX_LINE_END,     /* $ */
    RX_TEXT_START,   /* \` */
    RX_TEXT_END,     /* \' */
    RX_WORD_START,   /* \< */
    RX_WORD_END,     /* \> */
    RX_WORD_EDGE,    /* \b */
    RX_NOT_WORD_EDGE /* \B */
} rx_assert_t;

typedef struct {
    uint8_t op;
    uint8_t optional; /* RX_CLOSE: 省略できる繰り返しの中のグループ */
    uint32_t arg;
    int32_t next;     /* 組み立ての間は相対位置。完成後は命令の番号 */
    int32_t other;
} rx_inst_t;

typedef struct {
    uint32_t lo, hi;
} rx_range_t;

typedef struct {
    int negated;
    uint32_t classes;    /* 文字の種類の番号ごとに 1 ビット */
    rx_range_t *ranges;
    size_t count, cap;
    uint8_t low[32];     /* 256 未満の文字の答え (否定も反映済み) */
} rx_set_t;

typedef struct {
    rx_inst_t *code;
    size_t count, cap;
    rx_set_t *sets;
    size_t nsets, sets_cap;
    size_t groups;
    size_t splits;
    uint32_t backrefs;      /* 後方参照が指すグループの番号ごとに 1 ビット */
    int bytes;              /* C ロケール: 1 バイトを 1 文字とする */
    int icase, newline;
    int32_t entry;
    /* 一致がどの文字から始まりうるか。長い文字列を速く読み飛ばすために使う */
    int skippable;
    int first_wide;
    uint8_t first_low[32];
    int only_at_start;      /* 文字列の先頭以外からは一致しない */
} rx_prog_t;

/* バイト列を文字の番号の並びに変える。*offsets は、文字とバイトの位置が同じなら NULL になる */
int rx_decode(const char *s, size_t len, int bytes, uint32_t **chars, size_t **offsets, size_t *count);

uint32_t rx_fold(const rx_prog_t *prog, uint32_t c);
int rx_is_word(const rx_prog_t *prog, uint32_t c);
int rx_set_contains(const rx_prog_t *prog, const rx_set_t *set, uint32_t c);

int rx_compile(const char *pattern, int cflags, rx_prog_t **out);
void rx_free(rx_prog_t *prog);

/* spans には、全体と各グループの範囲を、文字の位置で groups + 1 組書く。NULL なら一致の有無だけを調べる */
int rx_match(const rx_prog_t *prog, const uint32_t *text, size_t len, int eflags, regmatch_t *spans);

#endif /* WINZSH_REGEX_INTERNAL_H */
