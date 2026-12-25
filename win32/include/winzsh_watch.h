/*
 * winzsh_watch.h - フォルダの変更監視 (shim_watch.c) と組み込みコマンド (winwatch.c) の取り決め
 *
 * 監視 FD からは、1 件につき「種別 NUL パス NUL 改名前のパス NUL」の 3 項目が読める。
 * ひとまとまりの終わりは、種別 "end" と空の 2 項目で示す。
 */
#ifndef WINZSH_WATCH_H
#define WINZSH_WATCH_H

#define WZSH_WATCH_CREATE 0x01
#define WZSH_WATCH_DELETE 0x02
#define WZSH_WATCH_MODIFY 0x04
#define WZSH_WATCH_RENAME 0x08
#define WZSH_WATCH_ALL    0x0F

#define WZSH_WATCH_MAX_DIRS 32
#define WZSH_WATCH_BATCH_END "end"

typedef struct {
    char **dirs;                        /* 監視するフォルダ。結果のパスはこの表記で始まる */
    int count;
    int recursive;
    int settle_ms;                      /* 最後の変更からこの時間だけ静かになるまで、まとめて待つ */
    unsigned kinds;                     /* WZSH_WATCH_* の組み合わせ */
    int (*accept)(const char *relative);/* 名前の絞り込み。NULL ならすべて通す */
} wzsh_watch_spec_t;

/* 監視を始めて FD を返す。失敗時は -1 を返し、原因のフォルダがあれば failed に番号を置く */
int wzsh_watch_start(const wzsh_watch_spec_t *spec, int *failed);
/* wzsh_watch_start() が返した FD (またはその複製) であるか判定する */
int wzsh_is_watch_fd(int fd);

#endif /* WINZSH_WATCH_H */
