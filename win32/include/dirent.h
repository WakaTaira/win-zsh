/*
 * dirent.h - UTF-8 ネイティブ対応ディレクトリ走査シャドウヘッダ
 */
#ifndef WINZSH_DIRENT_H
#define WINZSH_DIRENT_H

#include "winzsh_types.h"

#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12

struct wzsh_dirent {
    uint64_t d_ino;
    unsigned char d_type;
    char d_name[1024];
};

typedef struct wzsh_dir WZSH_DIR;

WZSH_DIR *wzsh_opendir(const char *name);
struct wzsh_dirent *wzsh_readdir(WZSH_DIR *dirp);
int wzsh_closedir(WZSH_DIR *dirp);
void wzsh_rewinddir(WZSH_DIR *dirp);
/* 直前に readdir が返した項目の種別 (DT_*)。リンクなどの再解析ポイントは DT_LNK */
int wzsh_dirent_type(const WZSH_DIR *dirp);

#ifndef WINZSH_SHIM_IMPL
#define dirent    wzsh_dirent
#define DIR       WZSH_DIR
#define opendir   wzsh_opendir
#define readdir   wzsh_readdir
#define closedir  wzsh_closedir
#define rewinddir wzsh_rewinddir
#endif

#endif /* WINZSH_DIRENT_H */
