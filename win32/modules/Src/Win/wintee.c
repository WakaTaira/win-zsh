/*
 * tee: 標準入力を標準出力とファイルへ同時に書き出す
 *
 * 外部の tee は「切り詰めて開く」操作でパイプを開けないため、tee >(cmd) が使えない。
 * 振る舞いは GNU coreutils に合わせる。SIGPIPE で終了する場面では、同じ終了コード (141) を返す。
 */
#include "wintools.mdh"

/* 書き込みエラーの扱い (--output-error の値) */
enum {
    TEE_DEFAULT,		/* パイプの切断では終了し、ほかは報告して続ける */
    TEE_WARN,
    TEE_WARN_NOPIPE,
    TEE_EXIT,
    TEE_EXIT_NOPIPE
};

struct tee_output {
    const char *name;		/* 報告に使う名前 */
    int fd;			/* -1 なら、開けなかったか、既に書き込みをやめた */
};

struct tee_state {
    char *nam;
    struct tee_output *outs;
    int count;
    int mode;
    int failed;
};

#define TEE_BUFFER 65536
#define TEE_SIGPIPE (128 + SIGPIPE)
#define TEE_CONTINUE (-1)

#include "wintee.pro"

/**/
static int
tee_parse_mode(const char *arg)
{
    static const char *const names[] = {
	"", "warn", "warn-nopipe", "exit", "exit-nopipe", NULL
    };
    int i;

    if (!arg)
	return TEE_WARN_NOPIPE;
    for (i = 1; names[i]; i++)
	if (!strcmp(arg, names[i]))
	    return i;
    return -1;
}

/**/
static void
tee_complain(struct tee_state *t, struct tee_output *out, int err)
{
    zwarnnam(t->nam, "%s: %e", out->name, err);
    t->failed = 1;
}

/* 書き込みや開くことの失敗で、すぐに終わる指定か */
/**/
static int
tee_exits_on_error(const struct tee_state *t)
{
    return t->mode == TEE_EXIT || t->mode == TEE_EXIT_NOPIPE;
}

/*
 * 出力先を順に開く。開けないものは報告し、残りだけで続ける。すぐに終わる指定なら、そこでやめて 0 を返す。
 */
/**/
static int
tee_open_outputs(struct tee_state *t, char **files, int append)
{
    int i, flags = O_WRONLY | O_CREAT | O_NOCTTY | (append ? O_APPEND : O_TRUNC);

    t->outs[0].name = "standard output";
    t->outs[0].fd = 1;
    for (i = 1; i < t->count; i++) {
	t->outs[i].name = files[i - 1];
	t->outs[i].fd = -1;
    }
    for (i = 1; i < t->count; i++) {
	struct tee_output *out = &t->outs[i];
	/* 利用者が使う 0 ～ 9 番の FD を塞がない */
	out->fd = movefd(open(unmeta(out->name), flags, 0666));
	if (out->fd < 0) {
	    tee_complain(t, out, errno);
	    if (tee_exits_on_error(t))
		return 0;
	}
    }
    return 1;
}

/**/
static void
tee_close(struct tee_state *t, struct tee_output *out)
{
    if (out->fd >= 0 && out != &t->outs[0] && zclose(out->fd) < 0)
	tee_complain(t, out, errno);
    out->fd = -1;
}

/* まだ書き込める出力先の数 */
/**/
static int
tee_live_outputs(struct tee_state *t)
{
    int i, live = 0;

    for (i = 0; i < t->count; i++)
	live += t->outs[i].fd >= 0;
    return live;
}

/* 書き込みの失敗を処理する。終了すべきなら終了コードを、続けるなら TEE_CONTINUE を返す */
/**/
static int
tee_write_failed(struct tee_state *t, struct tee_output *out, int err)
{
    int nopipe = t->mode == TEE_WARN_NOPIPE || t->mode == TEE_EXIT_NOPIPE;

    if (err == EPIPE && t->mode == TEE_DEFAULT)
	return TEE_SIGPIPE;
    if (err != EPIPE || !nopipe) {
	tee_complain(t, out, err);
	if (tee_exits_on_error(t))
	    return 1;
    }
    tee_close(t, out);
    return TEE_CONTINUE;
}

/* 1 つの出力先へすべて書く。戻り値は tee_write_failed() と同じ */
/**/
static int
tee_write(struct tee_state *t, struct tee_output *out, const char *buf, size_t len)
{
    while (len > 0) {
	ssize_t n = write(out->fd, buf, len);
	if (n > 0) {
	    buf += n;
	    len -= n;
	} else if (n < 0 && errno == EINTR) {
	    if (errflag)
		return 128 + SIGINT;
	} else
	    return tee_write_failed(t, out, n < 0 ? errno : ENOSPC);
    }
    return TEE_CONTINUE;
}

/* 標準入力から読む。割り込まれたら errflag を見て判断する。戻り値は read() と同じ */
/**/
static ssize_t
tee_read(char *buf)
{
    ssize_t n;

    while ((n = read(0, buf, TEE_BUFFER)) < 0) {
	if (errno == EAGAIN) {
	    struct pollfd in = { 0, POLLIN, 0 };
	    if (poll(&in, 1, -1) >= 0)
		continue;
	}
	if (errno != EINTR || errflag)
	    break;
    }
    return n;
}

/* 入力の終わりまで複写し、終了コードを返す */
/**/
static int
tee_copy(struct tee_state *t)
{
    char *buf = (char *)zalloc(TEE_BUFFER);
    ssize_t n = 0;
    int i, rc = TEE_CONTINUE;

    while (rc == TEE_CONTINUE && tee_live_outputs(t) && (n = tee_read(buf)) > 0) {
	/* ファイルやデバイスの読み書きは待たないため、ここで調べないとシグナルに気付けない */
	wzsh_poll_signals_hook();
	if (errflag)
	    rc = 128 + SIGINT;
	for (i = 0; rc == TEE_CONTINUE && i < t->count; i++)
	    if (t->outs[i].fd >= 0)
		rc = tee_write(t, &t->outs[i], buf, (size_t)n);
    }
    if (rc == TEE_CONTINUE && n < 0) {
	if (errflag)
	    rc = 128 + SIGINT;
	else {
	    zwarnnam(t->nam, "read error: %e", errno);
	    rc = 1;
	}
    }
    zfree(buf, TEE_BUFFER);
    return rc == TEE_CONTINUE ? t->failed : rc;
}

/*
 * SIGPIPE と、-i のときは SIGINT を無視した状態で複写する。
 * 呼び出し元で SIGPIPE が無視されていたら、GNU と同じく切断も通常の書き込みエラーとして報告する。
 */
/**/
static int
tee_copy_guarded(struct tee_state *t, int ignore_interrupts)
{
    struct sigaction ignore, old_pipe, old_int;
    int rc;

    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ignore, &old_pipe);
    if (ignore_interrupts)
	sigaction(SIGINT, &ignore, &old_int);
    if (t->mode == TEE_DEFAULT && old_pipe.sa_handler == SIG_IGN)
	t->mode = TEE_WARN;
    rc = tee_copy(t);
    if (ignore_interrupts)
	sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGPIPE, &old_pipe, NULL);
    return rc;
}

/**/
static int
tee_run(char *nam, char **files, int append, int ignore_interrupts, int mode)
{
    struct tee_state t = { nam, NULL, arrlen(files) + 1, mode, 0 };
    int i, rc = 1;

    t.outs = (struct tee_output *)hcalloc(t.count * sizeof(*t.outs));
    fflush(stdout);
    if (tee_open_outputs(&t, files, append))
	rc = tee_copy_guarded(&t, ignore_interrupts);
    for (i = 1; i < t.count; i++)
	tee_close(&t, &t.outs[i]);
    return rc ? rc : t.failed;
}

/**/
int
bin_tee(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    static const struct tool_long longs[] = {
	{ "append", 0, 'a' },
	{ "ignore-interrupts", 0, 'i' },
	{ "output-error", 2, 'p' },
	{ NULL, 0, 0 }
    };
    struct tool_args a;
    int opt, append = 0, ignore_interrupts = 0, mode = TEE_DEFAULT;

    tool_begin_process();
    tool_args_init(&a, nam, argv, "aip", longs, 1);
    while ((opt = tool_next_option(&a)) != TOOL_END) {
	switch (opt) {
	case 'a':
	    append = 1;
	    break;
	case 'i':
	    ignore_interrupts = 1;
	    break;
	case 'p':
	    if ((mode = tee_parse_mode(a.optarg)) < 0) {
		zwarnnam(nam, "invalid argument '%s' for '--output-error'", a.optarg);
		return 1;
	    }
	    break;
	case TOOL_HELP:
	    puts("usage: tee [-aip] [--output-error[=MODE]] [file ...]");
	    return 0;
	case TOOL_MISUSE:
	    return tool_misuse(&a, 1);
	default:
	    return tool_fallback(&a, 1);
	}
    }
    return tee_run(nam, a.rest, append, ignore_interrupts, mode);
}
