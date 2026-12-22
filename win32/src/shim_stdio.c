/*
 * shim_stdio.c - stdio 出力関数の薄いラッパ
 *
 * C ランタイムの stdio は切断されたパイプへの書き込みを EINVAL として返し、SIGPIPE を発生させない。
 * zsh の組み込み (print / echo 等) は stdio で出力するため、このままでは
 * `while :; do print x; done | head -1` のような書き手が終了しない。
 * 失敗時だけ OS エラーを調べ、パイプ切断であれば SIGPIPE と EPIPE に、/dev/full への書き込みであれば ENOSPC に変換する。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"

/* 直前の失敗の原因を調べ、errno とシグナルを POSIX に合わせる */
static void report_failure(FILE *fp) {
    int fd = _fileno(fp);
    if (fd >= 0 && fd < WZSH_MAX_FDS && g_fd_meta[fd].type == WZSH_FD_DEV_FULL) {
        errno = ENOSPC;
        return;
    }
    switch (_doserrno) {
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
    case ERROR_PIPE_NOT_CONNECTED:
        _doserrno = 0;
        wzsh_raise(SIGPIPE);
        errno = EPIPE;
        break;
    default:
        break;
    }
}

static int checked(int rc, FILE *fp) {
    if (rc < 0) report_failure(fp);
    return rc;
}

int wzsh_fflush(FILE *fp) { return checked(fflush(fp), fp ? fp : stdout); }
int wzsh_fputs(const char *s, FILE *fp) { return checked(fputs(s, fp), fp); }
int wzsh_fputc(int c, FILE *fp) { return checked(fputc(c, fp), fp); }
int wzsh_puts(const char *s) { return checked(puts(s), stdout); }

size_t wzsh_fwrite(const void *buf, size_t size, size_t n, FILE *fp) {
    size_t done = fwrite(buf, size, n, fp);
    if (done < n) report_failure(fp);
    return done;
}

int wzsh_fprintf(FILE *fp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = vfprintf(fp, fmt, ap);
    va_end(ap);
    return checked(rc, fp);
}

int wzsh_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return checked(rc, stdout);
}
