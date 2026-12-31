/*
 * flock: ファイルのロックを取得する。使い方と終了コードは util-linux に合わせる
 *
 *   flock [-snx] [-w 秒] [-E 番号] ファイル コマンド [引数 ...]
 *   flock [-snx] [-w 秒] [-E 番号] ファイル -c 文
 *   flock [-snxu] [-w 秒] [-E 番号] FD
 */
#include "wintools.mdh"

struct flock_request {
    char *nam;
    int operation;		/* LOCK_SH、LOCK_EX、LOCK_UN のいずれか */
    int nonblock;
    double timeout;		/* 負なら期限なし */
    int conflict_status;	/* 取得できなかったときの終了コード */
    int verbose;
    int no_fork;
};

/* 終了コード (sysexits.h と同じ番号) */
enum {
    FLOCK_USAGE = 64, FLOCK_DATAERR = 65, FLOCK_NOINPUT = 66, FLOCK_UNAVAILABLE = 69
};

#define FLOCK_POLL_US 5000
#define FLOCK_GOT (-1)

static const char flock_shorts[] = "sexnuoFw:E:";
static const struct tool_long flock_longs[] = {
    { "shared", 0, 's' }, { "exclusive", 0, 'x' }, { "unlock", 0, 'u' },
    { "nonblocking", 0, 'n' }, { "nonblock", 0, 'n' }, { "nb", 0, 'n' },
    { "timeout", 1, 'w' }, { "wait", 1, 'w' },
    { "conflict-exit-code", 1, 'E' }, { "close", 0, 'o' },
    { "no-fork", 0, 'F' }, { "verbose", 0, TOOL_LONG },
    { NULL, 0, 0 }
};

#include "winflock.pro"

/* 親の flock に代わってロックを取り、コマンドに置き換わる子である (flock_in_child) */
static int flock_has_parent;

/* 親の flock が先に終わっていれば、コマンドを実行せずに終わる */
/**/
static void
flock_follow_parent(void)
{
    if (flock_has_parent && !wzsh_parent_is_alive())
	_exit(FLOCK_UNAVAILABLE);
}

/* ロックを 1 回試みるか、期限が無ければ取得できるまで待つ。戻り値は wzsh_flock() と同じ */
/**/
static int
flock_attempt(const struct flock_request *r, int fd)
{
    int once = r->nonblock || r->timeout >= 0 || flock_has_parent, rc;

    do {
	rc = wzsh_flock(fd, r->operation | (once ? LOCK_NB : 0));
    } while (rc < 0 && errno == EINTR && !errflag);
    return rc;
}

/* 取得できなかったときの報告。戻り値は終了コード */
/**/
static int
flock_conflict(const struct flock_request *r)
{
    if (r->verbose)
	zwarnnam(r->nam, r->nonblock ? "failed to get lock" :
		 "timeout while waiting to get lock");
    return r->conflict_status;
}

/* ロックを取得する。取得できたら FLOCK_GOT、できなければ終了コードを返す */
/**/
static int
flock_acquire(const struct flock_request *r, int fd, const char *target)
{
    double start = tool_now();

    while (flock_attempt(r, fd) < 0) {
	if (errflag)
	    return 128 + SIGINT;
	if (errno == ENOTSUP) {
	    zwarnnam(r->nam, "%s: the lock is held by the parent shell; "
		     "a subshell cannot change it on Windows", target);
	    return FLOCK_DATAERR;
	}
	if (errno != EAGAIN) {
	    zwarnnam(r->nam, "%s: %e", target, errno);
	    return FLOCK_DATAERR;
	}
	flock_follow_parent();
	if (r->nonblock || (r->timeout >= 0 && tool_now() - start >= r->timeout))
	    return flock_conflict(r);
	zsleep(FLOCK_POLL_US);
    }
    if (r->verbose)
	fprintf(stderr, "%s: getting lock took %.6f seconds\n", r->nam, tool_now() - start);
    return FLOCK_GOT;
}

/* FD の形: このシェルがロックを持ち続ける */
/**/
static int
flock_descriptor(const struct flock_request *r, const char *arg)
{
    char *end;
    zlong fd = zstrtol(arg, &end, 10);
    int rc;

    if (!idigit(*arg) || *end || fd > INT_MAX) {
	zwarnnam(r->nam, "bad file descriptor: '%s'", arg);
	return FLOCK_USAGE;
    }
    rc = flock_acquire(r, (int)fd, arg);
    return rc == FLOCK_GOT ? 0 : rc;
}

/* ロックするファイルを開く。util-linux と同じく、無ければ作る */
/**/
static int
flock_open(const struct flock_request *r, char *file)
{
    int fd = movefd(open(unmeta(file), O_RDONLY | O_CREAT | O_NOCTTY | O_CLOEXEC, 0666));

    if (fd < 0)
	zwarnnam(r->nam, "cannot open lock file %s: %e", file, errno);
    return fd;
}

/* -c の文を、新しい zsh に実行させる引数の並び */
/**/
static char **
flock_shell_words(char *command)
{
    char **words = (char **)hcalloc(4 * sizeof(char *));

    words[0] = "/bin/zsh";
    words[1] = "-c";
    words[2] = command;
    return words;
}

/*
 * ファイルの形: ロックを持ったまま、コマンドに置き換わる。専用のプロセスの中で動く。
 * 戻るのは、コマンドを実行できなかったときと、組み込みコマンドを実行したときである。
 */
/**/
static int
flock_command(const struct flock_request *r, char *file, char **words)
{
    char *text;
    int rc, fd = flock_open(r, file);

    if (fd < 0)
	return FLOCK_NOINPUT;
    if ((rc = flock_acquire(r, fd, file)) == FLOCK_GOT) {
	if (!(text = tool_command_text(words))) {
	    zwarnnam(r->nam, "failed to execute %s: %e", *words, errno);
	    rc = FLOCK_UNAVAILABLE;
	} else {
	    if (r->verbose)
		fprintf(stderr, "%s: executing %s\n", r->nam, unmeta(*words));
	    flock_follow_parent();
	    flock_has_parent = 0;
	    wzsh_flock_keep(fd);
	    rc = tool_become(words, text, r->nam);
	}
    }
    zclose(fd);
    return rc;
}

/*
 * 同じ引数の flock を、fork しない形で子に実行させ、終了コードを返す。ロックはそれを取ったプロセスのものであるため、
 * コマンドになる子が取る。自分が取ると、自分だけがシグナルや時間切れで終わったときに、コマンドが動いているのにロックが
 * 外れてしまう。
 */
/**/
static int
flock_in_child(char *nam, char **argv)
{
    flock_has_parent = 1;
    return tool_run_text(dyncat("\\builtin flock -F ", tool_quote_words(argv)), 0, nam);
}

/* 終了コードの指定を読む。誤りなら -1 */
/**/
static int
flock_parse_status(char *nam, char *arg)
{
    char *end;
    zlong n = zstrtol(arg, &end, 10);

    if (!idigit(*arg) || *end)
	zwarnnam(nam, "invalid exit code: '%s'", arg);
    else if (n > 255)
	zwarnnam(nam, "exit code out of range (expected 0 to 255)");
    else
	return (int)n;
    return -1;
}

/* オプションを読む。続けられるなら FLOCK_GOT、終わるなら終了コードを返す */
/**/
static int
flock_parse(struct tool_args *a, struct flock_request *r)
{
    int opt;

    while ((opt = tool_next_option(a)) != TOOL_END) {
	switch (opt) {
	case 's':
	    r->operation = LOCK_SH;
	    break;
	case 'x':
	case 'e':
	    r->operation = LOCK_EX;
	    break;
	case 'u':
	    r->operation = LOCK_UN;
	    break;
	case 'n':
	    r->nonblock = 1;
	    break;
	case 'w':
	    if ((r->timeout = tool_parse_seconds(a->optarg, 0)) < 0) {
		zwarnnam(a->nam, "invalid timeout: '%s'", a->optarg);
		return FLOCK_USAGE;
	    }
	    break;
	case 'E':
	    if ((r->conflict_status = flock_parse_status(a->nam, a->optarg)) < 0)
		return FLOCK_USAGE;
	    break;
	case TOOL_LONG:
	    r->verbose = 1;
	    break;
	case 'o':		/* ロックは元からコマンドの子へ渡らない */
	    break;
	case 'F':
	    r->no_fork = 1;
	    break;
	case TOOL_HELP:
	    puts("usage: flock [-snxo] [-w seconds] [-E status] file command [arg ...]\n"
		 "       flock [-snxo] [-w seconds] [-E status] file -c command\n"
		 "       flock [-snxu] [-w seconds] [-E status] fd");
	    return 0;
	case TOOL_MISUSE:
	    return tool_misuse(a, FLOCK_USAGE);
	default:
	    return tool_fallback(a, FLOCK_USAGE);
	}
    }
    return FLOCK_GOT;
}

/* ファイルとコマンドを受け取る形か (FD の形ではないか) */
/**/
int
flock_runs_command(char **argv)
{
    struct tool_args a;
    int opt;

    tool_args_init(&a, "flock", argv, flock_shorts, flock_longs, 0);
    while ((opt = tool_next_option(&a)) != TOOL_END)
	if (opt == TOOL_UNKNOWN || opt == TOOL_MISUSE || opt == TOOL_HELP)
	    return 0;
    return a.nrest > 1;
}

/**/
int
bin_flock(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    struct flock_request r = { nam, LOCK_EX, 0, -1, 1, 0, 0 };
    struct tool_args a;
    int rc, is_text;

    tool_args_init(&a, nam, argv, flock_shorts, flock_longs, 0);
    if ((rc = flock_parse(&a, &r)) != FLOCK_GOT)
	return rc;
    if (!a.nrest) {
	zwarnnam(nam, "not enough arguments");
	return FLOCK_USAGE;
    }
    if (a.nrest == 1)
	return flock_descriptor(&r, a.rest[0]);
    tool_begin_process();
    is_text = !strcmp(a.rest[1], "-c") || !strcmp(a.rest[1], "--command");
    if (is_text && a.nrest != 3) {
	zwarnnam(nam, "%s requires exactly one command argument", a.rest[1]);
	return FLOCK_USAGE;
    }
    if (!r.no_fork)
	return flock_in_child(nam, argv);
    return flock_command(&r, a.rest[0], is_text ? flock_shell_words(a.rest[2]) : a.rest + 1);
}
