/*
 * winzsh_clipboard.h - /dev/clipboard の zsh 側 (shim_clipboard.c) と補助プロセス (shim_clipboard_helper.c) の取り決め
 *
 * 補助プロセスは「zsh.exe --winzsh-clipboard <操作> <形式>」で起動し、内容を標準入出力で受け渡す。
 * 操作は get・set・append、形式は text・png・html・files・formats である。
 */
#ifndef WINZSH_CLIPBOARD_H
#define WINZSH_CLIPBOARD_H

#define WZSH_CLIP_OPTION "--winzsh-clipboard"

/* 補助プロセスの終了コード */
typedef enum {
    WZSH_CLIP_OK = 0,
    WZSH_CLIP_FAILED = 1,
    WZSH_CLIP_NO_FORMAT = 10,   /* 求めた形式がクリップボードに無い */
    WZSH_CLIP_BUSY,             /* 他のプログラムが開いたままで、時間内に使えない */
    WZSH_CLIP_BAD_TEXT,         /* UTF-8 ではないか、NUL を含む */
    WZSH_CLIP_BAD_PNG,
    WZSH_CLIP_INTERRUPTED,      /* 反映を待つ間に中断された (zsh 側で使う) */
    WZSH_CLIP_BAD_FILE          /* 書かれたファイル名のどれかが実在しない */
} wzsh_clip_status_t;

int wzsh_clipboard_helper_main(const char *action, const char *format);

#endif /* WINZSH_CLIPBOARD_H */
