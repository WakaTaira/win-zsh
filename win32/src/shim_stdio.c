/*
 * shim_stdio.c - stdio 出力関数の薄いラッパ
 *
 * C ランタイムの stdio は切断されたパイプへの書き込みを EINVAL として返し、SIGPIPE を発生させない。
 * zsh の組み込み (print / echo 等) は stdio で出力するため、このままでは
 * `while :; do print x; done | head -1` のような書き手が終了しない。
 * 失敗時だけ OS エラーを調べ、パイプ切断であれば SIGPIPE と EPIPE に、/dev/full への書き込みであれば ENOSPC に変換する。
 * パイプへの書き出しは、待っている間もシグナルを受け取れるよう、CRT に任せず自前で行う。コンソールへの書き出しも、
 * コードページの影響を受けないよう、自前で行う (shim_conout.c)。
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
    if (fd >= 0 && fd < WZSH_MAX_FDS && g_fd_meta[fd].type == WZSH_FD_SOCKET && _doserrno) {
        DWORD err = _doserrno;
        _doserrno = 0;
        wzsh_socket_report_failure(err, 1);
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

/* --- メモリへの出力 --- */

/*
 * open_memstream() の代わり。print -v や printf -v は、書いた内容をこれで受け取る。
 * FILE * として渡すのは CRT の FILE ではなくこの構造体であるため、CRT の関数へは渡せない。
 * 数式関数の中でさらに printf -v を呼べるため、開いているものを一覧にする。
 */
typedef struct mem_stream {
    struct mem_stream *next;
    char **out_buf;
    size_t *out_size;
    char *data;
    size_t len, cap;
    int failed;
} mem_stream_t;

static mem_stream_t *s_mem_streams;

/* メモリへの出力でなければ NULL を返す。普通の出力を遅くしないよう、一覧が空であることを先に見る */
static mem_stream_t *mem_stream_of(const FILE *fp) {
    mem_stream_t *m = s_mem_streams;
    while (m && (const FILE *)m != fp) m = m->next;
    return m;
}

/* 終わりの NUL を含めて total バイトを加えられる大きさにする */
static int mem_reserve(mem_stream_t *m, size_t total) {
    if (m->len + total < m->cap) return 0;
    size_t cap = (m->len + total) * 2 + 64;
    char *grown = (char *)realloc(m->data, cap);
    if (!grown) {
        m->failed = 1;
        errno = ENOMEM;
        return -1;
    }
    m->data = grown;
    m->cap = cap;
    return 0;
}

static size_t mem_write(mem_stream_t *m, const void *buf, size_t total) {
    if (mem_reserve(m, total) != 0) return 0;
    memcpy(m->data + m->len, buf, total);
    m->len += total;
    return total;
}

FILE *wzsh_open_memstream(char **buf, size_t *size) {
    mem_stream_t *m = (mem_stream_t *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    if (mem_reserve(m, 0) != 0) {
        free(m);
        return NULL;
    }
    m->out_buf = buf;
    m->out_size = size;
    m->next = s_mem_streams;
    s_mem_streams = m;
    return (FILE *)m;
}

/* 書いた内容を呼び出し元へ渡す。内容は呼び出し元が free() する */
static void mem_publish(mem_stream_t *m) {
    m->data[m->len] = '\0';
    *m->out_buf = m->data;
    *m->out_size = m->len;
}

/* fp がメモリへの出力なら閉じて 1 を返し、fclose() の戻り値を rc に入れる */
int wzsh_memstream_close(FILE *fp, int *rc) {
    mem_stream_t *m = mem_stream_of(fp);
    if (!m) return 0;
    mem_stream_t **link = &s_mem_streams;
    while (*link != m) link = &(*link)->next;
    *link = m->next;
    mem_publish(m);
    *rc = m->failed ? EOF : 0;
    free(m);
    return 1;
}

/* --- パイプとコンソールへの出力 --- */

/*
 * CRT の stdio は、パイプが詰まると WriteFile から戻らず、シグナルで中断できない。
 * 書き出しだけを自前で行い、バッファの管理は CRT の FILE のまま使う。
 * _ptr - _base が未出力の長さ、_cnt がバッファの残りであり、_cnt を 0 にすれば CRT は次の出力で仕切り直す。
 */

static int is_pipe_stream(FILE *fp) {
    int fd = _fileno(fp);
    if (fd < 0 || fd >= WZSH_MAX_FDS || (fp->_flag & _IORW)) return 0;
    wzsh_fd_type_t type = g_fd_meta[fd].type;
    return type == WZSH_FD_PIPE || type == WZSH_FD_FIFO_SERVER || type == WZSH_FD_SOCKET;
}

static int is_console_stream(FILE *fp) {
    int fd = _fileno(fp);
    return fd >= 0 && fd < WZSH_MAX_FDS && (fp->_flag & _IOWRT) && g_fd_meta[fd].type == WZSH_FD_CONSOLE_OUT;
}

/* 書き出しを CRT に任せず、自前で行う出力先か */
static int writes_through_shim(FILE *fp) {
    return is_pipe_stream(fp) || is_console_stream(fp);
}

/* 失敗した出力先への未出力分を捨てる。残すと、終了時などに同じ失敗を繰り返す */
static void discard_buffer(FILE *fp) {
    if (fp->_base) fp->_ptr = fp->_base;
    fp->_cnt = 0;
}

/* 詰まった書き込みから抜けてシグナルのハンドラを実行している深さ */
static int s_interrupt_depth;

static int run_pending_handlers(void) {
    s_interrupt_depth++;
    int count = wzsh_check_signals();
    s_interrupt_depth--;
    return count;
}

/* ソケットへの write_step()。待つ前に届いていたシグナルは先に処理し、待っている間に届いたものだけを中断とする */
static ssize_t socket_write_step(FILE *fp, int fd, const void *buf, size_t n) {
    run_pending_handlers();
    s_interrupt_depth++;
    ssize_t done = wzsh_socket_write(fd, buf, n);
    s_interrupt_depth--;
    if (done < 0 && errno != EINTR) {
        int err = errno;
        discard_buffer(fp);
        errno = err;
    }
    return done;
}

/*
 * 1 回分の書き込みを行い、書けた長さを返す。0 はシグナルの処理後に続けてよいこと、-1 は失敗を表す。
 * 何も書けないままハンドラを実行した場合は、glibc の stdio と同じく EINTR で失敗させる。
 */
static ssize_t write_step(FILE *fp, const void *buf, size_t n) {
    int fd = _fileno(fp);
    if (g_fd_meta[fd].type == WZSH_FD_SOCKET) return socket_write_step(fp, fd, buf, n);
    if (g_fd_meta[fd].type == WZSH_FD_CONSOLE_OUT) return wzsh_console_write(fd, buf, n);
    ssize_t done = wzsh_pipe_write_once(fd, wzsh_fd_write_handle(fd), buf, n);
    if (done < 0) {
        int err = errno;
        discard_buffer(fp);
        if (err == EPIPE) wzsh_raise(SIGPIPE);
        errno = err;
    } else if (done == 0 && run_pending_handlers() > 0) {
        errno = EINTR;
        return -1;
    }
    return done;
}

/*
 * バッファの中身を書き出す。失敗した場合は、glibc の stdio と同じく残りを捨てる。
 * ハンドラの中の出力が先に書き出すことがあるため、毎回長さを調べ直す。
 */
static int drain_stream(FILE *fp) {
    size_t left;
    while (fp->_base && (fp->_flag & _IOWRT) && (left = (size_t)(fp->_ptr - fp->_base)) > 0) {
        ssize_t done = write_step(fp, fp->_base, left);
        if (done < 0) {
            fp->_flag |= _IOERR;
            discard_buffer(fp);
            return EOF;
        }
        if (done == 0) continue;
        memmove(fp->_base, fp->_base + done, left - (size_t)done);
        fp->_ptr -= done;
        fp->_cnt = 0;
    }
    return 0;
}

/*
 * バッファを通さずに書き出し、書けた長さを返す。
 * 一部を書いてから中断された write() は書けた分を返すため、glibc の stdio は続きを書く。
 * 続きの write() が何も書けずに中断されれば、そこで失敗とする。
 */
static size_t write_direct(FILE *fp, const char *buf, size_t total) {
    size_t done = 0, resumed_at = 0;
    while (done < total) {
        ssize_t n = write_step(fp, buf + done, total - done);
        if (n < 0 && errno == EINTR && done > resumed_at) {
            resumed_at = done;
            continue;
        }
        if (n < 0) {
            fp->_flag |= _IOERR;
            break;
        }
        done += (size_t)n;
    }
    return done;
}

/* CRT は、端末につながった標準出力と標準エラー出力には、setvbuf() を呼ぶまでバッファを作らず、1 バイトずつ直接書く */
static int has_no_buffer(FILE *fp) {
    return (fp->_flag & _IONBF) || (!fp->_base && (fp == stdout || fp == stderr) && is_console_stream(fp));
}

/* バッファに収まる長さか。収まらないものを CRT へ渡すと、CRT が出力先へ直接書いてしまう */
static int fits_in_buffer(FILE *fp, size_t total) {
    size_t capacity = fp->_bufsiz > 0 ? (size_t)fp->_bufsiz : 512;
    return !has_no_buffer(fp) && total < capacity;
}

static size_t shim_fwrite(const void *buf, size_t total, FILE *fp) {
    if (fp->_cnt > 0 && total <= (size_t)fp->_cnt) return fwrite(buf, 1, total, fp);
    if (is_pipe_stream(fp)) wzsh_poll_signals_hook();
    if (drain_stream(fp) != 0) return 0;
    if (fits_in_buffer(fp, total)) return fwrite(buf, 1, total, fp);
    return write_direct(fp, (const char *)buf, total);
}

/* CRT に任せずに書き出す。メモリへの出力にも使う */
static size_t write_formatted(FILE *fp, const char *text, size_t len) {
    mem_stream_t *m = mem_stream_of(fp);
    return m ? mem_write(m, text, len) : shim_fwrite(text, len, fp);
}

static int format_and_write(FILE *fp, const char *fmt, va_list ap) {
    char small[1024];
    char *text = small;
    va_list again;
    va_copy(again, ap);
    int len = vsnprintf(small, sizeof(small), fmt, ap);
    if (len >= (int)sizeof(small)) {
        text = (char *)malloc((size_t)len + 1);
        if (text) vsnprintf(text, (size_t)len + 1, fmt, again);
    }
    va_end(again);
    if (len < 0 || !text) return -1;
    size_t done = write_formatted(fp, text, (size_t)len);
    if (text != small) free(text);
    return done == (size_t)len ? len : -1;
}

/* 標準出力と標準エラー出力のうち、パイプであるものに残った出力を捨てる */
static void discard_pipe_streams(void) {
    if (is_pipe_stream(stdout)) discard_buffer(stdout);
    if (is_pipe_stream(stderr)) discard_buffer(stderr);
}

/* 溜まっている出力をすべて書き出す。CRT に任せる前に、コンソールの分を自前で済ませる */
static int flush_all(void) {
    int failed = 0;
    for (int i = 0; i < _IOB_ENTRIES; i++) {
        if (is_console_stream(&_iob[i]) && drain_stream(&_iob[i]) != 0) failed = 1;
    }
    return fflush(NULL) != 0 || failed ? EOF : 0;
}

/* fork と exec の前に、溜まっている出力を書き出す。詰まったパイプの分は、書き出すと戻れないため手元に残す */
void wzsh_stdio_flush_before_fork(void) {
    if (s_interrupt_depth == 0) flush_all();
}

/* fork した子の初期化。親の手元に残した出力を子が重ねて書かないようにする */
void wzsh_stdio_init_forked_child(void) {
    if (s_interrupt_depth) discard_pipe_streams();
    s_interrupt_depth = 0;
}

/*
 * 終了時に残りの出力を書き出す。パイプの分は、詰まってもシグナルで中断できるよう自前で書く。
 * 書き込みを中断して実行した trap の中でサブシェルが終わる場合は、本家が _exit() を使うのに合わせて捨てる。
 */
void wzsh_stdio_flush_at_exit(void) {
    if (s_interrupt_depth && g_is_forked_child) discard_pipe_streams();
    FILE *streams[2] = { stdout, stderr };
    for (int i = 0; i < 2; i++) {
        if (is_pipe_stream(streams[i]) && drain_stream(streams[i]) != 0) discard_buffer(streams[i]);
    }
    flush_all();
}

/* --- 端末やパイプからの入力 --- */

/*
 * CRT の入力関数は wzsh_read() を通らない。端末では、改行の CR が残り、Ctrl-D も Ctrl-C も正しく扱えない。
 * パイプとソケットでは、待っている間に届いたシグナルを処理できない。これらを読む場合は、自前で 1 バイトずつ読む。
 * 先読みをしないため、続けて同じ入力を読むコマンドが残りを受け取れる。
 */
static int reads_through_shim(FILE *fp) {
    int fd = _fileno(fp);
    if (fd < 0 || fd >= WZSH_MAX_FDS || fp->_cnt > 0) return 0;
    switch (g_fd_meta[fd].type) {
    case WZSH_FD_CONSOLE_IN:
    case WZSH_FD_PTY_SLAVE:
    case WZSH_FD_PIPE:
    case WZSH_FD_FIFO_SERVER:
    case WZSH_FD_SOCKET:
        return 1;
    default:
        return 0;
    }
}

/* 入力待ちの中断とみなさないシグナル。背景のジョブの終了や大きさの変更で、select を終わらせないためである */
#define QUIET_SIGNALS ((1ULL << SIGCHLD) | (1ULL << SIGWINCH))

/* 1 バイトを読む。戻り値は read() と同じ */
static ssize_t read_stream_byte(FILE *fp, unsigned char *byte) {
    for (;;) {
        wzsh_take_handled_signals();
        ssize_t n = wzsh_read(_fileno(fp), byte, 1);
        if (n > 0) return n;
        if (n < 0 && errno == EINTR && !(wzsh_take_handled_signals() & ~QUIET_SIGNALS)) continue;
        fp->_flag |= n < 0 ? _IOERR : _IOEOF;
        return n;
    }
}

/* --- zsh 本体から呼ばれる stdio 関数 --- */

/* 中断と失敗では、glibc と同じく、読みかけの分があっても NULL を返す */
char *wzsh_fgets(char *buf, int size, FILE *fp) {
    if (size <= 1 || !reads_through_shim(fp)) return fgets(buf, size, fp);
    int len = 0;
    while (len < size - 1 && (len == 0 || buf[len - 1] != '\n')) {
        ssize_t n = read_stream_byte(fp, (unsigned char *)&buf[len]);
        if (n < 0 || (n == 0 && len == 0)) return NULL;
        if (n == 0) break;
        len++;
    }
    buf[len] = '\0';
    return buf;
}

int wzsh_getchar(void) {
    unsigned char byte;
    if (!reads_through_shim(stdin)) return getchar();
    return read_stream_byte(stdin, &byte) > 0 ? byte : EOF;
}

int wzsh_fflush(FILE *fp) {
    mem_stream_t *m = mem_stream_of(fp);
    if (m) {
        mem_publish(m);
        return 0;
    }
    if (!fp) return checked(flush_all(), stdout);
    if (!writes_through_shim(fp)) return checked(fflush(fp), fp);
    if (is_pipe_stream(fp)) wzsh_poll_signals_hook();
    return drain_stream(fp);
}

size_t wzsh_fwrite(const void *buf, size_t size, size_t n, FILE *fp) {
    mem_stream_t *m = mem_stream_of(fp);
    if (m) return size ? mem_write(m, buf, size * n) / size : 0;
    if (size && n && writes_through_shim(fp)) return shim_fwrite(buf, size * n, fp) / size;
    size_t done = fwrite(buf, size, n, fp);
    if (done < n) report_failure(fp);
    return done;
}

/*
 * メモリへの出力では、書いた長さを返す。
 * 本家の printf -v は、nan と inf の長さとして戻り値を足し、配列の区切りの位置を決めるためである。
 */
int wzsh_fputs(const char *s, FILE *fp) {
    mem_stream_t *m = mem_stream_of(fp);
    if (m) {
        size_t len = strlen(s);
        return mem_write(m, s, len) == len ? (int)len : EOF;
    }
    if (writes_through_shim(fp)) {
        size_t len = strlen(s);
        return shim_fwrite(s, len, fp) == len ? 0 : EOF;
    }
    return checked(fputs(s, fp), fp);
}

int wzsh_fputc(int c, FILE *fp) {
    mem_stream_t *m = mem_stream_of(fp);
    if (m) {
        unsigned char byte = (unsigned char)c;
        return mem_write(m, &byte, 1) == 1 ? byte : EOF;
    }
    if (fp->_cnt <= 0 && writes_through_shim(fp)) {
        unsigned char byte = (unsigned char)c;
        return shim_fwrite(&byte, 1, fp) == 1 ? byte : EOF;
    }
    return checked(fputc(c, fp), fp);
}

int wzsh_puts(const char *s) {
    if (wzsh_fputs(s, stdout) == EOF) return EOF;
    return wzsh_fputc('\n', stdout) == EOF ? EOF : 0;
}

static int stream_vfprintf(FILE *fp, const char *fmt, va_list ap) {
    if (mem_stream_of(fp) || writes_through_shim(fp)) return format_and_write(fp, fmt, ap);
    return checked(vfprintf(fp, fmt, ap), fp);
}

int wzsh_fprintf(FILE *fp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = stream_vfprintf(fp, fmt, ap);
    va_end(ap);
    return rc;
}

int wzsh_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = stream_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return rc;
}
