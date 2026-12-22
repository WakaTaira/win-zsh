/*
 * shim_wide.c - zsh 本体に見せる 32bit wchar_t 用のワイド文字関数
 *
 * Win32 の wchar_t は 16bit であり、絵文字等の補助面文字を 1 要素で表せない。zsh の行編集は
 * 「1 要素 = 1 文字」を前提とするため、本体側の wchar_t は 32bit (UCS-4) に置き換えている。
 * この shim 層の内部では従来どおり 16bit の wchar_t を Win32 API のために使う。
 */
#include "winzsh_internal.h"
#include <wctype.h>

typedef struct {
    uint32_t from;
    uint32_t to;
} wzsh_case_pair_t;

#include "unicase_table.h"

/* from で昇順に並んだ表を二分探索する。該当がなければ元の文字を返す */
static uint32_t map_case(const wzsh_case_pair_t *table, size_t count, uint32_t c) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (table[mid].from == c) return table[mid].to;
        if (table[mid].from < c) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return c;
}

uint32_t wzsh_towupper(uint32_t c) {
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    return map_case(s_to_upper, sizeof(s_to_upper) / sizeof(s_to_upper[0]), c);
}

uint32_t wzsh_towlower(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    return map_case(s_to_lower, sizeof(s_to_lower) / sizeof(s_to_lower[0]), c);
}

int wzsh_iswlower(uint32_t c) {
    return wzsh_towupper(c) != c || (c <= 0xFFFF && iswlower((wint_t)c));
}

int wzsh_iswupper(uint32_t c) {
    return wzsh_towlower(c) != c || (c <= 0xFFFF && iswupper((wint_t)c));
}

/* 補助面のうち表意文字が割り当てられた範囲 (CJK 拡張 B 以降) */
static int is_supplementary_ideograph(uint32_t c) {
    return c >= 0x20000 && c <= 0x3FFFF;
}

int wzsh_iswalpha(uint32_t c) {
    return c > 0xFFFF ? is_supplementary_ideograph(c) || wzsh_iswlower(c) || wzsh_iswupper(c)
                      : iswalpha((wint_t)c) || wzsh_iswlower(c) || wzsh_iswupper(c);
}

int wzsh_iswdigit(uint32_t c)  { return c >= '0' && c <= '9'; }
int wzsh_iswxdigit(uint32_t c) { return c < 0x80 && isxdigit((int)c); }
int wzsh_iswalnum(uint32_t c)  { return wzsh_iswalpha(c) || (c <= 0xFFFF && iswalnum((wint_t)c)); }
int wzsh_iswspace(uint32_t c)  { return c <= 0xFFFF && iswspace((wint_t)c); }
int wzsh_iswblank(uint32_t c)  { return c == ' ' || c == '\t' || (c <= 0xFFFF && c != 0xA0 && iswblank((wint_t)c)); }
int wzsh_iswcntrl(uint32_t c)  { return c <= 0xFFFF && iswcntrl((wint_t)c); }
int wzsh_iswprint(uint32_t c)  { return c > 0xFFFF ? c <= 0x10FFFF : iswprint((wint_t)c); }
int wzsh_iswgraph(uint32_t c)  { return c > 0xFFFF ? c <= 0x10FFFF : iswgraph((wint_t)c); }

int wzsh_iswpunct(uint32_t c) {
    return c > 0xFFFF ? c <= 0x10FFFF && !wzsh_iswalpha(c) : iswpunct((wint_t)c);
}

size_t wzsh_wcslen(const uint32_t *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

uint32_t *wzsh_wcscpy(uint32_t *dst, const uint32_t *src) {
    memcpy(dst, src, (wzsh_wcslen(src) + 1) * sizeof(uint32_t));
    return dst;
}

uint32_t *wzsh_wmemcpy(uint32_t *dst, const uint32_t *src, size_t n) {
    return (uint32_t *)memcpy(dst, src, n * sizeof(uint32_t));
}

uint32_t *wzsh_wmemchr(const uint32_t *s, uint32_t c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == c) return (uint32_t *)(uintptr_t)(s + i);
    }
    return NULL;
}

uint32_t *wzsh_wmemmove(uint32_t *dst, const uint32_t *src, size_t n) {
    return (uint32_t *)memmove(dst, src, n * sizeof(uint32_t));
}

uint32_t *wzsh_wmemset(uint32_t *dst, uint32_t c, size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = c;
    return dst;
}

int wzsh_wmemcmp(const uint32_t *a, const uint32_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

int wzsh_wcsncmp(const uint32_t *a, const uint32_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
        if (!a[i]) break;
    }
    return 0;
}

uint32_t *wzsh_wcsncpy(uint32_t *dst, const uint32_t *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = 0;
    return dst;
}

uint32_t *wzsh_wcschr(const uint32_t *s, uint32_t c) {
    return wzsh_wmemchr(s, c, wzsh_wcslen(s) + 1);
}
