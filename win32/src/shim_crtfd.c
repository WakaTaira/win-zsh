/*
 * shim_crtfd.c - 開いていない FD を安全に調べるための _get_osfhandle() の代わり
 *
 * MSVCRT の _get_osfhandle() は、開いていない FD を渡すと OutputDebugString を呼ぶ。kernelbase.dll はそこで使う
 * DBWinMutex のハンドルを非継承のまま記憶しているため、fork した子では同じ値の別のハンドルを待ち、
 * 止まってしまうことがある (実測: 200 接続を同時に処理すると 1〜3% の子が停止した)。
 * _set_invalid_parameter_handler() では防げない。msvcrt.dll に存在せず、MinGW の代用品は何も変えない。
 */
#include "winzsh_internal.h"
#include <malloc.h>
#undef _get_osfhandle

#define FDS_PER_BLOCK 32

/* CRT の FD 表。要素の先頭が OS のハンドルで、開いていなければ -1 である。要素の大きさは OS の版で異なる */
__declspec(dllimport) extern char *__pioinfo[];

static size_t s_entry_size;

static intptr_t read_entry(int fd, size_t size) {
    const char *block = __pioinfo[fd / FDS_PER_BLOCK];
    return block ? *(const intptr_t *)(const void *)(block + (size_t)(fd % FDS_PER_BLOCK) * size) : -1;
}

/* 表の読み方が正しいことを、実際に開いた FD で確かめる。違っていれば本来の関数に任せる (0 を返す) */
static size_t measure_entry(void) {
    size_t size = _msize(__pioinfo[0]) / FDS_PER_BLOCK;
    int a = _open("NUL", _O_RDONLY), b = _open("NUL", _O_RDONLY);
    int ok = size >= sizeof(intptr_t) && a >= 0 && b >= 0 && read_entry(a, size) == _get_osfhandle(a) &&
             read_entry(b, size) == _get_osfhandle(b);
    if (a >= 0) _close(a);
    if (b >= 0) _close(b);
    return ok && read_entry(b, size) == -1 ? size : 0;
}

intptr_t wzsh_osfhandle(int fd) {
    static int s_measured;
    if (!s_measured) {
        s_measured = 1;
        s_entry_size = measure_entry();
    }
    if (fd < 0 || fd >= WZSH_MAX_FDS) return -1;
    return s_entry_size ? read_entry(fd, s_entry_size) : _get_osfhandle(fd);
}
