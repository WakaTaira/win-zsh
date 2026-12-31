/*
 * winzsh_compat.h - 全 zsh ソースへ -include で先頭注入するマスター互換ヘッダ
 *
 * 先に標準 C / MinGW ヘッダをすべて読み込んでインクルードガードを確定させてから
 * POSIX シャドウヘッダおよび関数差し替えマクロを有効化する。
 */
#ifndef WINZSH_COMPAT_H
#define WINZSH_COMPAT_H

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/* 1. 標準ヘッダ群をマクロ汚染前に先行インクルード */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <errno.h>

/* `command -p` が使う既定のコマンド検索パス (shim_env.c) */
char *wzsh_default_path(void);
#include <locale.h>
#include <setjmp.h>
#include <time.h>
#include <sys/types.h>
#include <sys/time.h>
#include <wchar.h>
#include <wctype.h>
#include <uchar.h>
#include <io.h>
#include <process.h>
#include <direct.h>

/* 主要な Unix と同じ大きさにする。MSVCRT の 512 では、1 行の出力がパイプ上で細切れになる */
#undef BUFSIZ
#define BUFSIZ 8192

#undef PATH_MAX
#define PATH_MAX 4096
#undef alloca

/* 2. POSIX シャドウヘッダ群をインクルード (<...> 経由で #include_next を正しく連鎖させる) */
#include <winzsh_types.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/utsname.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <termios.h>
#include <pwd.h>
#include <grp.h>
#include <poll.h>
#include <dlfcn.h>
#include <langinfo.h>
#include <termcap.h>

/* 3. stdlib / stdio / time 系の追加 POSIX 関数プロトタイプ */
extern char **wzsh_environ;
char *wzsh_getenv(const char *name);
struct tm *wzsh_localtime(const time_t *t);
struct tm *wzsh_gmtime(const time_t *t);
time_t wzsh_mktime(struct tm *tm);
int wzsh_setenv(const char *name, const char *value, int overwrite);
int wzsh_unsetenv(const char *name);
int wzsh_putenv(char *string);
int wzsh_mkstemp(char *tmpl);
char *wzsh_mktemp(char *tmpl);
char *wzsh_realpath(const char *path, char *resolved_path);
int wzsh_rename(const char *oldpath, const char *newpath);
/* 履歴ファイルの保存 (shim_history.c) */
void wzsh_history_save_begins(int may_wait);
int wzsh_history_open(const char *path, int flags, ...);
int wzsh_history_replace(const char *from, const char *to, int is_saved);
void wzsh_copy_protection(const char *from, const char *to);
FILE *wzsh_fopen(const char *pathname, const char *mode);
FILE *wzsh_fdopen(int fd, const char *mode);
int wzsh_fclose(FILE *fp);
FILE *wzsh_open_memstream(char **buf, size_t *size);

/* 切断されたパイプへの出力を SIGPIPE に変換する stdio ラッパ (shim_stdio.c) */
int wzsh_fflush(FILE *fp);
int wzsh_fputs(const char *s, FILE *fp);
int wzsh_fputc(int c, FILE *fp);
int wzsh_puts(const char *s);
size_t wzsh_fwrite(const void *buf, size_t size, size_t n, FILE *fp);
char *wzsh_fgets(char *buf, int size, FILE *fp);
int wzsh_getchar(void);
int wzsh_fprintf(FILE *fp, const char *fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
int wzsh_printf(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));

/* フォーク安全な UTF-8 ロケール・マルチバイト変換 API (KERNELBASE ViewUnmap NLS 回避) */
char *wzsh_setlocale(int category, const char *locale);
int wzsh_mb_cur_max(void);
size_t wzsh_mbrtowc(uint32_t *pwc, const char *s, size_t n, mbstate_t *ps);
size_t wzsh_wcrtomb(char *s, uint32_t wc, mbstate_t *ps);
int wzsh_mbtowc(uint32_t *pwc, const char *s, size_t n);
int wzsh_wctomb(char *s, uint32_t wc);
int wzsh_mblen(const char *s, size_t n);
size_t wzsh_strftime(char *s, size_t max, const char *format, const struct tm *tm);

/* 32bit wchar_t 用のワイド文字関数 (shim_wide.c) */
uint32_t wzsh_towupper(uint32_t c);
uint32_t wzsh_towlower(uint32_t c);
int wzsh_iswalpha(uint32_t c);
int wzsh_iswalnum(uint32_t c);
int wzsh_iswblank(uint32_t c);
int wzsh_iswcntrl(uint32_t c);
int wzsh_iswdigit(uint32_t c);
int wzsh_iswgraph(uint32_t c);
int wzsh_iswlower(uint32_t c);
int wzsh_iswprint(uint32_t c);
int wzsh_iswpunct(uint32_t c);
int wzsh_iswspace(uint32_t c);
int wzsh_iswupper(uint32_t c);
int wzsh_iswxdigit(uint32_t c);
int wzsh_wcwidth(uint32_t c);
size_t wzsh_wcslen(const uint32_t *s);
uint32_t *wzsh_wcscpy(uint32_t *dst, const uint32_t *src);
uint32_t *wzsh_wmemcpy(uint32_t *dst, const uint32_t *src, size_t n);
uint32_t *wzsh_wmemchr(const uint32_t *s, uint32_t c, size_t n);
uint32_t *wzsh_wmemmove(uint32_t *dst, const uint32_t *src, size_t n);
uint32_t *wzsh_wmemset(uint32_t *dst, uint32_t c, size_t n);
int wzsh_wmemcmp(const uint32_t *a, const uint32_t *b, size_t n);
int wzsh_wcsncmp(const uint32_t *a, const uint32_t *b, size_t n);
uint32_t *wzsh_wcsncpy(uint32_t *dst, const uint32_t *src, size_t n);
uint32_t *wzsh_wcschr(const uint32_t *s, uint32_t c);
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME  0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif

int wzsh_gettimeofday(struct timeval *tv, void *tz);
int wzsh_clock_gettime(int clk_id, struct timespec *tp);
int wzsh_nanosleep(const struct timespec *req, struct timespec *rem);
char *wzsh_strptime(const char *s, const char *format, struct tm *tm);
time_t wzsh_timelocal(struct tm *tm);
double wzsh_erand48(unsigned short xsubi[3]);
unsigned short *wzsh_seed48(unsigned short seed16v[3]);
ssize_t wzsh_getrandom(void *buf, size_t buflen, unsigned int flags);

/* 同順位の順序を保つ qsort (shim_sort.c) */
void wzsh_qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));

/* エントリポイントフックおよびランタイム状態チェック */
int wzsh_runtime_init(int *argc, char ***argv);
/* 端末に打鍵できる人がいないか (shim_console.c)。zsh -i がコマンドを標準入力から読むかを決める */
int wzsh_console_is_unattended(void);
/* 組み込みコマンドだけのループ中でもシグナルを受け取るための安全点。execlist() から呼ばれる */
void wzsh_poll_signals_hook(void);
void wzsh_interrupt_note_handler_run(void);
/* 直前に閉じた /dev/clipboard の反映が失敗していれば 1 を返し、記録を消す */
int wzsh_clipboard_take_failure(void);

/* 外部コマンドの代わりをする組み込みコマンドか、自分のプロセスを必要とするか (zsh/win/tools。引数は Builtin と LinkList) */
int wzsh_tool_is_builtin(void *builtin);
int wzsh_tool_needs_process(void *builtin, void *args);
const char *wzsh_normalize_cd_path(const char *path);
void wzsh_slashes_to_posix(char *p);
int wzsh_has_parent_component(const char *path);
size_t wzsh_root_length(const char *path);
size_t wzsh_crlf_to_lf(char *text, size_t len);
int wzsh_is_drive_colon(const char *start, const char *colon_pos);
int wzsh_has_win32_executable(const char *posix_path);
int wzsh_is_drive_mount(const char *path);
int wzsh_is_data_name(const char *name);
char *wzsh_alloc_namedpipe_path(void);
/* 以後、このシェル自身はパイプ path を開かない。本家が /dev/fd/N の FD を手放すのと同じ場所で呼ぶ */
void wzsh_fifo_shell_done(const char *path);

/* zsh/zpty 用の擬似端末 */
int wzsh_posix_openpt(int flags);
int wzsh_grantpt(int fd);
int wzsh_unlockpt(int fd);
char *wzsh_ptsname(int fd);

/* ソケット関係を含むエラー文言 (shim_strerror.c) */
char *wzsh_strerror(int num);

/* ネットワーク補助 */
uint16_t wzsh_htons(uint16_t hostshort);
uint16_t wzsh_ntohs(uint16_t netshort);
const char *wzsh_inet_ntop(int af, const void *src, char *dst, size_t size);
int wzsh_inet_pton(int af, const char *src, void *dst);
int wzsh_inet_aton(const char *cp, void *inp);

/* 環境変数は shim_env.c の UTF-8 表に一本化する (shim 自身も同じ表を参照する) */
#undef environ
#define environ    wzsh_environ
#define getenv     wzsh_getenv

#ifndef WINZSH_SHIM_IMPL
#define localtime  wzsh_localtime
#define gmtime     wzsh_gmtime
#define mktime     wzsh_mktime
#define qsort(b, n, sz, cmp) wzsh_qsort(b, n, sz, cmp)
#define exit       wzsh_exit
#define setenv     wzsh_setenv
#define posix_openpt wzsh_posix_openpt
#define grantpt    wzsh_grantpt
#define unlockpt   wzsh_unlockpt
#define ptsname    wzsh_ptsname
#define unsetenv   wzsh_unsetenv
#define putenv     wzsh_putenv
#define mkstemp    wzsh_mkstemp
#define mktemp     wzsh_mktemp
#define _mktemp    wzsh_mktemp
#define realpath   wzsh_realpath
#define rename     wzsh_rename
#define fopen      wzsh_fopen
#define fdopen     wzsh_fdopen
#define fclose     wzsh_fclose
#define open_memstream wzsh_open_memstream
/* 属性指定 format(printf, ...) や関数ポインタとしての参照を壊さないよう、関数形式のマクロにする */
#undef putc
#undef putchar
#undef getchar
#define fgets(s, n, fp)       wzsh_fgets(s, n, fp)
#define getchar()             wzsh_getchar()
#define fflush(fp)            wzsh_fflush(fp)
#define fputs(s, fp)          wzsh_fputs(s, fp)
#define fputc(c, fp)          wzsh_fputc(c, fp)
#define putc(c, fp)           wzsh_fputc(c, fp)
#define putchar(c)            wzsh_fputc(c, stdout)
#define puts(s)               wzsh_puts(s)
#define fwrite(b, sz, n, fp)  wzsh_fwrite(b, sz, n, fp)
#define fprintf(...)          wzsh_fprintf(__VA_ARGS__)
#define printf(...)           wzsh_printf(__VA_ARGS__)
#undef setlocale
#define setlocale  wzsh_setlocale
#undef MB_CUR_MAX
#define MB_CUR_MAX (wzsh_mb_cur_max())
#define mbrtowc    wzsh_mbrtowc
#define wcrtomb    wzsh_wcrtomb
#undef mbrlen
#define mbrlen(s, n, ps) wzsh_mbrtowc(NULL, s, n, ps)
#define mbtowc     wzsh_mbtowc
#define wctomb     wzsh_wctomb
#define mblen      wzsh_mblen
#define strftime   wzsh_strftime
#undef gettimeofday
#define gettimeofday  wzsh_gettimeofday
#undef clock_gettime
#define clock_gettime wzsh_clock_gettime
#undef nanosleep
#define nanosleep     wzsh_nanosleep
#define strptime   wzsh_strptime
#define timelocal  wzsh_timelocal
#define erand48    wzsh_erand48
#define seed48     wzsh_seed48
#define getrandom  wzsh_getrandom
#define strerror   wzsh_strerror
#define htons      wzsh_htons
#define ntohs      wzsh_ntohs
#define inet_ntop  wzsh_inet_ntop
#define inet_pton  wzsh_inet_pton
#define inet_aton  wzsh_inet_aton

/* MinGW の ino_t は 16bit で、stat の 64bit 値が切り詰められて [[ -ef ]] 等が壊れるため広げる */
#define ino_t      uint64_t
#define dev_t      uint64_t

/* zsh 本体の wchar_t は 32bit (UCS-4) とし、絵文字等も 1 要素で扱えるようにする */
#define wchar_t    char32_t
#undef wint_t
#define wint_t     uint32_t
#undef WEOF
#define WEOF       ((wint_t)-1)
#ifndef __STDC_ISO_10646__
#define __STDC_ISO_10646__ 201706L
#endif
#undef towupper
#define towupper   wzsh_towupper
#undef towlower
#define towlower   wzsh_towlower
#undef iswalpha
#define iswalpha   wzsh_iswalpha
#undef iswalnum
#define iswalnum   wzsh_iswalnum
#undef iswblank
#define iswblank   wzsh_iswblank
#undef iswcntrl
#define iswcntrl   wzsh_iswcntrl
#undef iswdigit
#define iswdigit   wzsh_iswdigit
#undef iswgraph
#define iswgraph   wzsh_iswgraph
#undef iswlower
#define iswlower   wzsh_iswlower
#undef iswprint
#define iswprint   wzsh_iswprint
#undef iswpunct
#define iswpunct   wzsh_iswpunct
#undef iswspace
#define iswspace   wzsh_iswspace
#undef iswupper
#define iswupper   wzsh_iswupper
#undef iswxdigit
#define iswxdigit  wzsh_iswxdigit
#undef wcwidth
#define wcwidth    wzsh_wcwidth
#undef wcslen
#define wcslen     wzsh_wcslen
#undef wcscpy
#define wcscpy     wzsh_wcscpy
#undef wmemcpy
#define wmemcpy    wzsh_wmemcpy
#undef wmemmove
#define wmemmove   wzsh_wmemmove
#undef wmemset
#define wmemset    wzsh_wmemset
#undef wmemcmp
#define wmemcmp    wzsh_wmemcmp
#undef wcsncmp
#define wcsncmp    wzsh_wcsncmp
#undef wcsncpy
#define wcsncpy    wzsh_wcsncpy
#undef wcschr
#define wcschr     wzsh_wcschr
#undef wmemchr
#define wmemchr    wzsh_wmemchr
#endif

#endif /* WINZSH_COMPAT_H */
