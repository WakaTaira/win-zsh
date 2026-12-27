/*
 * timeout: 時間を限ってコマンドを実行する。使い方と終了コードは GNU coreutils に合わせる
 *
 * Windows 付属の timeout.exe は「指定した秒数だけ待つ」別のコマンドである。その書き方
 * (timeout /t 5、timeout 5 /nobreak、timeout 5) を受けたときは、そのまま timeout.exe へ渡す。
 */
#include "wintools.mdh"

struct timeout_request {
    char *nam;
    double limit, kill_after;	/* 秒。0 なら無効 */
    int sig;
    int foreground, preserve, verbose;
    int shared_group;		/* 他のプロセスと同じグループで動いている */
};

enum {
    TIMEOUT_EXPIRED = 124, TIMEOUT_FAILED = 125, TIMEOUT_CANNOT_RUN = 126, TIMEOUT_NOT_FOUND = 127
};

#define TIMEOUT_POLL_US 10000
#define TIMEOUT_GO (-1)

/* 実行中に自分へ届き、コマンドへ転送すべきシグナル */
static volatile sig_atomic_t received_signal;

#include "wintimeout.pro"

/**/
static void
remember_signal(int sig)
{
    received_signal = sig;
}

static const int forwarded[] = { SIGHUP, SIGINT, SIGQUIT, SIGTERM };
#define FORWARDED_COUNT ((int)(sizeof(forwarded)/sizeof(*forwarded)))

/* --- Windows 付属の timeout.exe の書き方 --- */

/**/
static int
is_windows_switch(const char *arg)
{
    static const char *const names[] = { "/?", "/t", "/nobreak", NULL };
    int i;

    for (i = 0; names[i]; i++)
	if (!strcasecmp(arg, names[i]))
	    return 1;
    return 0;
}

/**/
static int
is_windows_style(char **argv)
{
    char **arg;

    /* 数字だけの指定は、GNU では誤りだが timeout.exe では正しい */
    if (argv[0] && !argv[1] && idigit(argv[0][0]))
	return 1;
    /* コマンドの引数を見誤らないよう、先頭 2 個に限って調べる */
    for (arg = argv; *arg && arg < argv + 2; arg++)
	if (is_windows_switch(*arg))
	    return 1;
    return 0;
}

/**/
static int
run_windows_timeout(char *nam, char **argv)
{
    char *root = getenv("SystemRoot"), *words[2], *text;

    words[0] = zhtricat(root ? metafy(root, -1, META_HEAPDUP) : "C:/Windows",
			"/System32/", "timeout.exe");
    words[1] = NULL;
    text = zhtricat(tool_quote_words(words), " ", tool_quote_words(argv));
    return tool_run_text(text, 0, nam);
}

/* --- コマンドの起動と監視 --- */

/* コマンドを実行する子を作る。子は戻らない */
/**/
static pid_t
timeout_spawn(char *nam, char **words, char *text)
{
    pid_t pid;

    fflush(stdout);
    fflush(stderr);
    if ((pid = fork()) == 0) {
	child_unblock();
	/* 小道具をもう一度 fork すると、--foreground のシグナルが、間に残る zsh で止まる */
	if ((tool_runs_in_place = tool_is_own(*words))) {
	    struct sigaction now;
	    /* 受け継いだハンドラを外し、小道具が登録するものを自分のものにする。Ctrl-C で終わったことが親に伝わる */
	    sigaction(SIGINT, NULL, &now);
	    if (now.sa_handler != SIG_IGN)
		signal_default(SIGINT);
	}
	_exit(tool_run_text(text, 1, nam));
    }
    return pid;
}

/*
 * コマンドと、--foreground でなければ、入れ子の zsh とその外部プログラムへもシグナルを送る。
 * グループを共有しているときは、呼び出し元や仲間を巻き込まないよう、コマンドの子孫に限る。
 */
/**/
static void
timeout_send_one(const struct timeout_request *r, pid_t pid, int sig)
{
    if (!r->foreground && r->shared_group) {
	wzsh_signal_with_descendants(pid, sig);
	return;
    }
    kill(pid, sig);
    if (!r->foreground)
	wzsh_signal_group_others(sig, pid);
}

/**/
static void
timeout_send(const struct timeout_request *r, pid_t pid, int sig)
{
    timeout_send_one(r, pid, sig);
    /* 停止中のプロセスにもシグナルを処理させる */
    if (sig != SIGKILL && sig != SIGCONT)
	timeout_send_one(r, pid, SIGCONT);
}

/**/
static void
timeout_announce(const struct timeout_request *r, const char *command, int sig)
{
    if (r->verbose)
	zwarnnam(r->nam, "sending signal %s to command '%s'",
		 sig ? getsigname(SIGIDX(sig)) : "0", command);
}

/*
 * コマンドの終了を待つ。期限が来たらシグナルを送り、*timed_out を真にする。戻り値は waitpid() の状態。
 * interrupts は、コマンドを起動する前に数えた端末の Ctrl-C の回数である。
 */
/**/
static int
timeout_wait(const struct timeout_request *r, pid_t pid, const char *command, long interrupts, int *timed_out)
{
    double deadline = r->limit > 0 ? tool_now() + r->limit : 0;
    int status = 0, sig = r->sig;
    pid_t got;

    while ((got = waitpid(pid, &status, WNOHANG)) != pid) {
	if (got < 0 && errno != EINTR)
	    return TIMEOUT_FAILED << 8;
	if (received_signal) {
	    /*
	     * 端末の Ctrl-C はグループの全員に届いている。重ねて送ると、コマンドの後始末や trap の途中に
	     * 2 回目が割り込み、終了コードが変わったり、後始末が打ち切られたりする。届かない相手にだけ取り次ぐ
	     */
	    int got_signal = received_signal, by_terminal;
	    received_signal = 0;
	    by_terminal = wzsh_interrupted_by_terminal(&interrupts);
	    if (got_signal != SIGINT || !by_terminal)
		timeout_send(r, pid, got_signal);
	    else {
		wzsh_relay_terminal_interrupt(pid, !r->foreground && !r->shared_group);
		/* 停止中のプロセスにも処理させる。パイプラインの中では、仲間と一緒に止めたものを勝手に動かさない */
		if (!r->shared_group)
		    timeout_send_one(r, pid, SIGCONT);
	    }
	}
	if (deadline > 0 && tool_now() >= deadline) {
	    *timed_out = 1;
	    timeout_announce(r, command, sig);
	    timeout_send(r, pid, sig);
	    deadline = r->kill_after > 0 && sig != SIGKILL ? tool_now() + r->kill_after : 0;
	    sig = SIGKILL;
	    continue;
	}
	zsleep(TIMEOUT_POLL_US);
    }
    return status;
}

/* waitpid() の状態を終了コードにする */
/**/
static int
timeout_status(const struct timeout_request *r, int status, int timed_out)
{
    int code = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);

    if (!timed_out || r->preserve || code == 128 + SIGKILL)
	return code;
    return TIMEOUT_EXPIRED;
}

/*
 * コマンドが時間切れでなくシグナルで終わったら、GNU と同じく自分も同じシグナルで終わる。
 * 普通の終了コードで返すと、Ctrl-C で止めたことが呼び出し元に伝わらず、ループなどが続いてしまう。
 */
/**/
static void
timeout_die_like(int status, int timed_out)
{
    int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;

    if (!sig || timed_out)
	return;
    signal_default(sig);
    signal_unblock(signal_mask(sig));
    kill(getpid(), sig);
}

/* 監視の間だけシグナルの扱いとプロセスグループを変えて、コマンドを実行する。専用のプロセスの中で動く */
/**/
static int
timeout_supervise(struct timeout_request *r, char **words)
{
    struct sigaction catch, saved[FORWARDED_COUNT];
    char *text = tool_command_text(words);
    pid_t pid, group = getpgrp();
    long interrupts;
    int i, status, timed_out = 0;

    if (!text) {
	int found = errno == EACCES;
	zwarnnam(r->nam, "failed to run command '%s': %e", *words, errno);
	return found ? TIMEOUT_CANNOT_RUN : TIMEOUT_NOT_FOUND;
    }
    /* パイプラインのジョブの一員なら、グループを離れると Ctrl-Z で一緒に止まらず、グループへ送ると仲間まで止めてしまう */
    r->shared_group = group != getpid() && group != mypgrp;
    if (!r->foreground && !r->shared_group)
	setpgid(0, 0);
    child_block();
    interrupts = wzsh_count_interrupts();
    if ((pid = timeout_spawn(r->nam, words, text)) < 0) {
	zwarnnam(r->nam, "fork failed: %e", errno);
	child_unblock();
	return TIMEOUT_FAILED;
    }
    received_signal = 0;
    memset(&catch, 0, sizeof(catch));
    catch.sa_handler = remember_signal;
    for (i = 0; i < FORWARDED_COUNT; i++) {
	sigaction(forwarded[i], NULL, &saved[i]);
	if (saved[i].sa_handler != SIG_IGN)
	    sigaction(forwarded[i], &catch, NULL);
    }
    status = timeout_wait(r, pid, unmeta(*words), interrupts, &timed_out);
    for (i = 0; i < FORWARDED_COUNT; i++)
	sigaction(forwarded[i], &saved[i], NULL);
    child_unblock();
    /* 元のグループへは戻らない。戻ると、コマンドが既に処理した Ctrl-C を、自分が受けたものとして扱ってしまう */
    timeout_die_like(status, timed_out);
    return timeout_status(r, status, timed_out);
}

/* --- 引数の解釈 --- */

/* 時間の指定を読む。誤りなら報告して -1 を返す */
/**/
static double
timeout_parse_interval(char *nam, const char *arg)
{
    double n = tool_parse_seconds(arg, 1);

    if (n < 0)
	zwarnnam(nam, "invalid time interval '%s'", arg);
    return n;
}

/* オプションを読む。続けられるなら TIMEOUT_GO、終わるなら終了コードを返す */
/**/
static int
timeout_parse(struct tool_args *a, struct timeout_request *r)
{
    int opt;

    while ((opt = tool_next_option(a)) != TOOL_END) {
	switch (opt) {
	case 'f':
	    r->foreground = 1;
	    break;
	case 'k':
	    if ((r->kill_after = timeout_parse_interval(a->nam, a->optarg)) < 0)
		return TIMEOUT_FAILED;
	    break;
	case 'p':
	    r->preserve = 1;
	    break;
	case 's':
	    if ((r->sig = tool_parse_signal(a->optarg)) < 0) {
		zwarnnam(a->nam, "'%s': invalid signal", a->optarg);
		return TIMEOUT_FAILED;
	    }
	    break;
	case 'v':
	    r->verbose = 1;
	    break;
	case TOOL_HELP:
	    puts("usage: timeout [-fpv] [-s signal] [-k duration] duration command [arg ...]\n"
		 "       timeout [/t] seconds [/nobreak]   (Windows timeout.exe)");
	    return 0;
	case TOOL_MISUSE:
	    return tool_misuse(a, TIMEOUT_FAILED);
	default:
	    return tool_fallback(a, TIMEOUT_FAILED);
	}
    }
    return TIMEOUT_GO;
}

/**/
int
bin_timeout(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    static const struct tool_long longs[] = {
	{ "foreground", 0, 'f' }, { "kill-after", 1, 'k' },
	{ "preserve-status", 0, 'p' }, { "signal", 1, 's' },
	{ "verbose", 0, 'v' }, { NULL, 0, 0 }
    };
    struct timeout_request r = { nam, 0, 0, SIGTERM, 0, 0, 0, 0 };
    struct tool_args a;
    int rc;

    tool_begin_process();
    if (is_windows_style(argv))
	return run_windows_timeout(nam, argv);
    tool_args_init(&a, nam, argv, "fk:ps:v", longs, 0);
    if ((rc = timeout_parse(&a, &r)) != TIMEOUT_GO)
	return rc;
    if (a.nrest < 2) {
	zwarnnam(nam, "a duration and a command are required");
	return TIMEOUT_FAILED;
    }
    if ((r.limit = timeout_parse_interval(nam, a.rest[0])) < 0)
	return TIMEOUT_FAILED;
    return timeout_supervise(&r, a.rest + 1);
}
