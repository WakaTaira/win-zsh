/*
 * setsid: 端末から切り離した新しいセッションでコマンドを実行する。使い方と終了コードは util-linux に合わせる
 *
 * util-linux の setsid は、自分がプロセスグループの代表 (プロンプトから起動したジョブ) なら子を作ってすぐに終わり、
 * そうでなければ (スクリプトの中など) 自分自身がコマンドに置き換わる。ここでは「置き換わる」代わりに、
 * コマンドが終わるまで残って、受け取ったシグナルと終了コードを取り次ぐ。
 */
#include "wintools.mdh"

struct setsid_request {
    int fork, wait;
};

enum { SETSID_FAILED = 1, SETSID_CANNOT_RUN = 126, SETSID_NOT_FOUND = 127 };

#define SETSID_POLL_US 10000
#define SETSID_GO (-1)

/* まだ取り次いでいないシグナルが、何番目に届いたか (0 = 届いていない) */
static volatile unsigned int arrived[NSIG];
static volatile unsigned int arrivals;
/* 取り次いだことのあるシグナルか */
static int forwarded[NSIG];

#include "winsetsid.pro"

/**/
static void
remember_signal(int sig)
{
    if (!arrived[sig])
	arrived[sig] = ++arrivals;
}

/*
 * シグナルを受け取って取り次げるようにする。自分が無視しているものも含める。背景のジョブは INT と QUIT を
 * 無視した状態で始まるが、コマンドは自分で trap を設定できるため、無視するかどうかはコマンドに決めさせる。
 * CHLD は自分の子についての、WINCH は自分の端末についての知らせであるため、取り次がない。
 */
/**/
static void
setsid_catch_signals(void)
{
    struct sigaction catch;
    int sig;

    memset(&catch, 0, sizeof(catch));
    catch.sa_handler = remember_signal;
    for (sig = 1; sig < NSIG; sig++)
	if (sig != SIGKILL && sig != SIGSTOP && sig != SIGCHLD && sig != SIGWINCH)
	    sigaction(sig, &catch, NULL);
}

/* 最も早く届いたシグナルを返す。無ければ 0 */
/**/
static int
setsid_first_arrived(void)
{
    int sig, first = 0;

    for (sig = 1; sig < NSIG; sig++)
	if (arrived[sig] && (!first || arrived[sig] < arrived[first]))
	    first = sig;
    return first;
}

/*
 * 受け取ったシグナルを、届いた順に取り次ぐ。相手の起動の途中と、相手の Broker が起動し直されている間は届けられない。
 * 順番を守るため、後のものも残して次の機会に回す。
 */
/**/
static void
setsid_forward(const wzsh_session_t *session)
{
    int sig;

    while ((sig = setsid_first_arrived())) {
	unsigned int order = arrived[sig];
	arrived[sig] = 0;
	if (wzsh_session_signal(session, sig) < 0 && errno != ESRCH) {
	    arrived[sig] = order;
	    return;
	}
	forwarded[sig] = 1;
    }
}

/* コマンドの終了を待ち、終了コードを返す */
/**/
static int
setsid_wait(const wzsh_session_t *session)
{
    int code = 0;

    while (!wzsh_session_poll(session, &code)) {
	setsid_forward(session);
	zsleep(SETSID_POLL_US);
    }
    return code;
}

/*
 * 取り次いだシグナルでコマンドが終わったら、自分も同じシグナルで終わる。普通の終了コードで返すと、Ctrl-C で
 * 止めたことが呼び出し元の timeout やシェルに伝わらず、ループなどが続いてしまう。
 */
/**/
static void
setsid_die_like(int code)
{
    int sig = code - 128;

    if (sig <= 0 || sig >= NSIG || !forwarded[sig] || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU)
	return;
    signal_default(sig);
    signal_unblock(signal_mask(sig));
    kill(getpid(), sig);
}

/* 引数の並びを、メタ文字を戻した形で複製する */
/**/
static char **
setsid_plain_words(char **words)
{
    char **out = (char **)zhalloc((arrlen(words) + 1) * sizeof(char *)), **p = out;

    while (*words)
	*p++ = unmetafy(dupstring(*words++), NULL);
    *p = NULL;
    return out;
}

/*
 * 実行するプログラムと引数を決める。外部コマンドを優先し、無ければ組み込みコマンドを新しい zsh に実行させる。
 * 見つからなければ -1 を返し、errno に理由を入れる。*program が NULL なら zsh 自身を動かす。
 */
/**/
static int
setsid_resolve(char **words, char **program, char ***args)
{
    int own = tool_is_own(*words);
    char *path = own ? NULL : findcmd(*words, 1, 0), *text;

    if (path) {
	*program = unmetafy(dupstring(path), NULL);
	*args = setsid_plain_words(words);
	if (wzsh_is_own_program_path(*program))
	    *program = NULL;
	return 0;
    }
    if (!(text = tool_command_text(words)))
	return -1;
    /* 小道具を fork させると、シグナルが間に残る zsh で止まる */
    if (own)
	text = dyncat("\\exec ", text);
    words = (char **)zhalloc(5 * sizeof(char *));
    words[0] = "zsh";
    words[1] = "-f";
    words[2] = "-c";
    words[3] = text;
    words[4] = NULL;
    *program = NULL;
    *args = setsid_plain_words(words);
    return 0;
}

/**/
static int
setsid_run(char *nam, const struct setsid_request *r, char **words)
{
    int leaves = r->fork || getpgrp() == getpid(), code;
    wzsh_session_t session;
    char *program, **args;

    if (setsid_resolve(words, &program, &args) < 0) {
	int found = errno == EACCES;
	zwarnnam(nam, "failed to execute %s: %e", *words, errno);
	return found ? SETSID_CANNOT_RUN : SETSID_NOT_FOUND;
    }
    if (!leaves) {
	/* 端末の Ctrl-C と、端末を閉じたときの HUP は、新しいセッションには届かない */
	wzsh_session_mark_waiting();
	setpgid(0, 0);
	setsid_catch_signals();
    }
    fflush(stdout);
    fflush(stderr);
    if (wzsh_session_start(program, args, !leaves, &session) < 0) {
	zwarnnam(nam, "failed to execute %s: %e", *words, errno);
	return SETSID_CANNOT_RUN;
    }
    if (leaves && !r->wait)
	return 0;
    wzsh_session_release_fds();
    code = setsid_wait(&session);
    setsid_die_like(code);
    return code;
}

/* オプションを読む。続けられるなら SETSID_GO、終わるなら終了コードを返す */
/**/
static int
setsid_parse(struct tool_args *a, struct setsid_request *r)
{
    int opt;

    while ((opt = tool_next_option(a)) != TOOL_END) {
	switch (opt) {
	case 'f':
	    r->fork = 1;
	    break;
	case 'w':
	    r->wait = 1;
	    break;
	case 'h':
	case TOOL_HELP:
	    puts("usage: setsid [-fw] command [arg ...]");
	    return 0;
	case TOOL_MISUSE:
	    return tool_misuse(a, SETSID_FAILED);
	default:
	    return tool_fallback(a, SETSID_FAILED);
	}
    }
    return SETSID_GO;
}

/**/
int
bin_setsid(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    static const struct tool_long longs[] = {
	{ "fork", 0, 'f' }, { "wait", 0, 'w' }, { NULL, 0, 0 }
    };
    struct setsid_request r = { 0, 0 };
    struct tool_args a;
    int rc;

    tool_begin_process();
    tool_args_init(&a, nam, argv, "fhw", longs, 0);
    if ((rc = setsid_parse(&a, &r)) != SETSID_GO)
	return rc;
    if (!a.nrest) {
	zwarnnam(nam, "no command specified");
	return SETSID_FAILED;
    }
    return setsid_run(nam, &r, a.rest);
}
