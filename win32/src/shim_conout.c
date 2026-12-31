/*
 * shim_conout.c - コンソールへの文字の出力
 *
 * zsh の出力は UTF-8 である。WriteFile でそのまま渡すと、conhost はコンソールのコードページで読み解くため、
 * 他のプログラムが chcp などで変えた後は、以後の表示がすべて化ける。コードページは全プロセスで共有され、
 * 利用者が次のプログラムのために選んだものでもありうる。そこで、戻すのではなく、UTF-16 に直して渡し、影響を受けないようにする。
 */
#include "winzsh_internal.h"

#define CHUNK_BYTES 8192
#define PARTIAL_BYTES 3

/*
 * 書き込みの境目で途切れた文字の前半。続きと合わせるため、次の書き込みまで持ち越す。
 * プロセスごとに持つ。共有すると、長い日本語を並べて出力するジョブどうしが、互いの前半を自分の文字とつなぎ、両方が化ける。
 * 引き換えに、1 文字の前半と後半を、親とサブシェルに分けて出すと、親の手元の前半は置き換え文字になる。
 */
static char s_partial[PARTIAL_BYTES];
static size_t s_partial_len;

/* 先頭のバイトが表す文字の長さ。文字の先頭になれないバイトは、それだけで完結したものとして 1 を返す */
static size_t character_length(unsigned char lead) {
    if (lead < 0xC2 || lead > 0xF4) return 1;
    return lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
}

/* 末尾にある、途中で切れた文字のバイト数 */
static size_t partial_tail(const char *text, size_t len) {
    for (size_t back = 1; back <= PARTIAL_BYTES && back <= len; back++) {
        unsigned char c = (unsigned char)text[len - back];
        if ((c & 0xC0) == 0x80) continue;
        return character_length(c) > back ? back : 0;
    }
    return 0;
}

/* 文字の途中で切れていない UTF-8 を書く。UTF-8 にならないバイトは U+FFFD に置き換わる */
static int write_text(HANDLE out, const char *text, size_t len) {
    WCHAR wide[CHUNK_BYTES + PARTIAL_BYTES];
    DWORD total = (DWORD)MultiByteToWideChar(CP_UTF8, 0, text, (int)len, wide, (int)(sizeof(wide) / sizeof(wide[0])));
    for (DWORD done = 0, n = 0; done < total; done += n) {
        if (!WriteConsoleW(out, wide + done, total - done, &n, NULL)) return -1;
        if (n == 0) break;
    }
    return 0;
}

/* 持ち越した分と合わせて 1 回分を書き、末尾の途切れた文字を持ち越す */
static int write_chunk(HANDLE out, const char *data, size_t len) {
    char text[CHUNK_BYTES + PARTIAL_BYTES];
    size_t total = s_partial_len + len;
    memcpy(text, s_partial, s_partial_len);
    memcpy(text + s_partial_len, data, len);
    s_partial_len = partial_tail(text, total);
    memcpy(s_partial, text + total - s_partial_len, s_partial_len);
    return write_text(out, text, total - s_partial_len);
}

/* UTF-8 の文字列をコンソールへ書き、書いたバイト数を返す。失敗時は -1 を返し、理由は GetLastError() で分かる */
ssize_t wzsh_conout_write(HANDLE out, const char *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        size_t n = len - done < CHUNK_BYTES ? len - done : CHUNK_BYTES;
        if (write_chunk(out, data + done, n) < 0) return done ? (ssize_t)done : -1;
        done += n;
    }
    return (ssize_t)done;
}
