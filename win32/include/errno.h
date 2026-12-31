/*
 * errno.h - エラー番号の追加。`zsh/system` の $errnos も、このファイルから作る (scripts/gen_zsh_code.py)
 */
#ifndef WINZSH_ERRNO_H
#define WINZSH_ERRNO_H

#include_next <errno.h>

/* 主要な Unix では同値であり、本家も片方だけを検査する。MinGW では別の値であるため揃える */
#undef EWOULDBLOCK
#define EWOULDBLOCK EAGAIN

/* MinGW に無い番号。MinGW が使う番号 (140 まで) と重ねない */
#ifndef ESTALE
#define ESTALE  141
#endif
#ifndef EDQUOT
#define EDQUOT  142
#endif

#endif /* WINZSH_ERRNO_H */
