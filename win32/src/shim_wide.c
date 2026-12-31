/*
 * shim_wide.c - zsh 本体に見せる 32bit wchar_t 用のワイド文字関数
 *
 * Win32 の wchar_t は 16bit であり、絵文字等の補助面文字を 1 要素で表せない。zsh の行編集は
 * 「1 要素 = 1 文字」を前提とするため、本体側の wchar_t は 32bit (UCS-4) に置き換えている。
 * この shim 層の内部では従来どおり 16bit の wchar_t を Win32 API のために使う。
 */
#include "winzsh_internal.h"

typedef struct {
    uint32_t from;
    uint32_t to;
} wzsh_case_pair_t;

typedef struct {
    uint32_t first;
    uint32_t last;
} wzsh_range_t;

#include "unicode_table.h"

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

/* 昇順に並んだ範囲の表を二分探索し、c を含む範囲があるかを返す */
static int in_ranges(const wzsh_range_t *table, size_t count, uint32_t c) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c < table[mid].first) {
            hi = mid;
        } else if (c > table[mid].last) {
            lo = mid + 1;
        } else {
            return 1;
        }
    }
    return 0;
}

#define COUNT(table) (sizeof(table) / sizeof((table)[0]))
#define IN_TABLE(table, c) in_ranges(table, COUNT(table), c)

uint32_t wzsh_towupper(uint32_t c) {
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    return map_case(s_to_upper, COUNT(s_to_upper), c);
}

uint32_t wzsh_towlower(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    return map_case(s_to_lower, COUNT(s_to_lower), c);
}

/*
 * 文字の分類。CRT の関数は、→ や € を記号とみなさず、U+00A0 を空白とみなすなど、Linux と結果が違う。
 * Windows の版によっても変わるため、生成した表だけで判定する。
 */
int wzsh_iswlower(uint32_t c)  { return wzsh_towupper(c) != c || IN_TABLE(s_lower_unpaired, c); }
int wzsh_iswupper(uint32_t c)  { return wzsh_towlower(c) != c || IN_TABLE(s_upper_unpaired, c); }
int wzsh_iswalpha(uint32_t c)  { return IN_TABLE(s_alpha, c); }
int wzsh_iswdigit(uint32_t c)  { return c >= '0' && c <= '9'; }
int wzsh_iswxdigit(uint32_t c) { return c < 0x80 && isxdigit((int)c); }
int wzsh_iswalnum(uint32_t c)  { return wzsh_iswdigit(c) || wzsh_iswalpha(c); }
int wzsh_iswspace(uint32_t c)  { return IN_TABLE(s_space, c); }
int wzsh_iswprint(uint32_t c)  { return IN_TABLE(s_print, c); }
int wzsh_iswgraph(uint32_t c)  { return wzsh_iswprint(c) && !wzsh_iswspace(c); }
int wzsh_iswpunct(uint32_t c)  { return wzsh_iswgraph(c) && !wzsh_iswalnum(c); }

/* U+2028 と U+2029 は、行と段落の区切りである */
static int is_line_separator(uint32_t c) {
    return c == 0x2028 || c == 0x2029;
}

int wzsh_iswcntrl(uint32_t c) {
    return c < 0x20 || (c >= 0x7F && c < 0xA0) || is_line_separator(c);
}

/* 横に並ぶ空白。改行などの制御文字のうち、含めるのはタブだけである */
int wzsh_iswblank(uint32_t c) {
    return c == '\t' || (wzsh_iswspace(c) && !wzsh_iswcntrl(c));
}

/* 表示に使う桁数。表示できない文字には -1 を返す */
int wzsh_wcwidth(uint32_t c) {
    if (c >= 0x20 && c < 0x7F) return 1;
    if (!c) return 0;
    if (!wzsh_iswprint(c)) return -1;
    if (IN_TABLE(s_zero_width, c)) return 0;
    return IN_TABLE(s_double_width, c) ? 2 : 1;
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
