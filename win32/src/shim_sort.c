/*
 * shim_sort.c - 安定な qsort
 *
 * zsh の補完などは、同順位の要素が元の順序を保つこと (glibc の qsort はマージソート) を
 * 暗黙に期待している。msvcrt の qsort は不安定なため、マージソートで置き換える。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"

typedef int (*compare_fn)(const void *, const void *);

static void insertion_sort(char *a, size_t n, size_t size, compare_fn cmp, char *tmp) {
    for (size_t i = 1; i < n; i++) {
        size_t j = i;
        while (j > 0 && cmp(a + (j - 1) * size, a + i * size) > 0) j--;
        if (j == i) continue;
        memcpy(tmp, a + i * size, size);
        memmove(a + (j + 1) * size, a + j * size, (i - j) * size);
        memcpy(a + j * size, tmp, size);
    }
}

/* tmp には前半部を退避できる大きさ (最低 1 要素) が必要。 */
static void merge_sort(char *a, size_t n, size_t size, compare_fn cmp, char *tmp) {
    if (n <= 8) {
        insertion_sort(a, n, size, cmp, tmp);
        return;
    }
    size_t half = n / 2;
    char *right = a + half * size;
    merge_sort(a, half, size, cmp, tmp);
    merge_sort(right, n - half, size, cmp, tmp);
    if (cmp(right - size, right) <= 0) return;

    memcpy(tmp, a, half * size);
    char *l = tmp, *l_end = tmp + half * size;
    char *r = right, *r_end = a + n * size;
    char *out = a;
    while (l < l_end && r < r_end) {
        char **src = cmp(l, r) <= 0 ? &l : &r;
        memcpy(out, *src, size);
        *src += size;
        out += size;
    }
    memcpy(out, l, (size_t)(l_end - l));
}

void wzsh_qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    if (n < 2 || size == 0) return;
    char *tmp = malloc((n / 2 + 1) * size);
    if (!tmp) {
        qsort(base, n, size, cmp);
        return;
    }
    merge_sort(base, n, size, cmp, tmp);
    free(tmp);
}
