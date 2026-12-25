/*
 * pgrep / pkill / pidof: 名前などの条件に合うプロセスを探し、番号を表示するかシグナルを送る
 *
 * 使い方と終了コードは procps に合わせる。番号は $! や kill と同じ「zsh から見える番号」を使う。
 * このコマンドを実行しているシェル自身と、zsh の起動役 (Spawn Broker) は対象にしない。
 */
#include "wintools.mdh"

#include <regex.h>

enum { PGREP_FOUND = 0, PGREP_NONE = 1, PGREP_USAGE = 2, PGREP_FATAL = 3 };
#define PGREP_GO (-1)

struct pgrep_request {
    char *nam;
    int kill;			/* pkill として呼ばれた */
    int sig;
    int exact, full, icase, inverse, quiet;
    int newest, oldest, count, echo;
    int show;			/* 'l' なら名前、'a' ならコマンドラインも表示する */
    char *delimiter;
    int by_owner;		/* 自分のプロセスに限る */
    int *parents;		/* 親の番号の一覧 */
    int nparents;
    regex_t *pattern;
};

#include "winprocs.pro"

/* --- 条件の判定 --- */

/* 拡張子 .exe を除いた名前を返す */
/**/
static char *
strip_exe(const char *name)
{
    char *s = dupstring(name);
    size_t len = strlen(s);

    if (len > 4 && !strcasecmp(s + len - 4, ".exe"))
	s[len - 4] = '\0';
    return s;
}

/**/
static int
matches(const struct pgrep_request *r, const char *text)
{
    regmatch_t m;

    if (regexec(r->pattern, text, 1, &m, 0))
	return 0;
    return !r->exact || (m.rm_so == 0 && text[m.rm_eo] == '\0');
}

/*
 * 名前は「sleep」「sleep.exe」のどちらでも一致させる。コマンドラインは起動時の表記のほか、
 * Linux の表示に近い「名前 引数 ...」の形でも照合する。
 */
/**/
static int
pattern_matches(const struct pgrep_request *r, const wzsh_process_t *p)
{
    char *name = strip_exe(p->name);

    if (!r->pattern)
	return 1;
    if (r->full && p->cmdline)
	return matches(r, p->cmdline) || matches(r, dyncat(name, p->args));
    return matches(r, name) || matches(r, p->name);
}

/**/
static int
parent_matches(const struct pgrep_request *r, const wzsh_process_t *p)
{
    int i;

    for (i = 0; i < r->nparents; i++)
	if (r->parents[i] == p->ppid)
	    return 1;
    return !r->nparents;
}

/**/
static int
is_selected(const struct pgrep_request *r, const wzsh_process_t *p)
{
    int ok = pattern_matches(r, p) && parent_matches(r, p) && (!r->by_owner || p->mine);

    return p->pid != (int)getpid() && ok != r->inverse;
}

/* 条件に合うものを list の先頭へ集め、個数を返す。残りも含めて要素は入れ替えるだけで失わない */
/**/
static int
select_processes(const struct pgrep_request *r, wzsh_process_t *list, int total)
{
    int i, n = 0, best;

    for (i = 0; i < total; i++) {
	if (is_selected(r, &list[i])) {
	    wzsh_process_t tmp = list[n];
	    list[n++] = list[i];
	    list[i] = tmp;
	}
    }
    if (n < 2 || !(r->newest || r->oldest))
	return n;
    for (best = 0, i = 1; i < n; i++)
	if (r->newest ? list[i].started >= list[best].started :
	    list[i].started < list[best].started)
	    best = i;
    if (best) {
	wzsh_process_t tmp = list[0];
	list[0] = list[best];
	list[best] = tmp;
    }
    return 1;
}

/* --- 結果の処理 --- */

/**/
static void
print_processes(const struct pgrep_request *r, const wzsh_process_t *list, int n)
{
    int i;

    for (i = 0; i < n; i++) {
	if (i)
	    fputs(unmeta(r->delimiter), stdout);
	printf("%d", list[i].pid);
	if (r->show == 'a' && list[i].cmdline)
	    printf(" %s", list[i].cmdline);
	else if (r->show)
	    printf(" %s", strip_exe(list[i].name));
    }
    if (n)
	putchar('\n');
}

/* シグナルを送り、成功した数を返す */
/**/
static int
signal_processes(const struct pgrep_request *r, const wzsh_process_t *list, int n)
{
    int i, sent = 0;

    for (i = 0; i < n; i++) {
	if (kill(list[i].pid, r->sig) == 0) {
	    sent++;
	    if (r->echo)
		printf("%s killed (pid %d)\n", strip_exe(list[i].name), list[i].pid);
	} else if (errno != ESRCH)
	    zwarnnam(r->nam, "killing pid %d failed: %e", list[i].pid, errno);
    }
    return sent;
}

/**/
static int
pgrep_run(const struct pgrep_request *r)
{
    int what = (r->full || r->show == 'a' ? WZSH_PS_CMDLINE : 0) |
	(r->by_owner ? WZSH_PS_OWNER : 0);
    wzsh_process_t *list;
    int n, total = wzsh_list_processes(what, &list);

    if (total < 0) {
	zwarnnam(r->nam, "cannot list processes: %e", errno);
	return PGREP_FATAL;
    }
    n = select_processes(r, list, total);
    if (r->kill)
	n = signal_processes(r, list, n);
    else if (!r->count && !r->quiet)
	print_processes(r, list, n);
    if (r->count)
	printf("%d\n", n);
    wzsh_free_processes(list, total);
    return n ? PGREP_FOUND : PGREP_NONE;
}

/* --- 引数の解釈 --- */

/* 利用者の一覧を読む。Windows では自分の名前と番号だけを受け付ける。誤りなら -1 */
/**/
static int
parse_users(struct pgrep_request *r, char *arg)
{
    struct passwd *me = getpwuid(geteuid());
    char *name = getenv("USERNAME"), **users = sepsplit(arg, ",", 0, 1), *end;

    for (; *users; users++) {
	zlong uid = zstrtol(*users, &end, 10);
	char *plain = unmeta(*users);
	if ((idigit(**users) && !*end && uid == (zlong)geteuid()) ||
	    (me && !strcasecmp(plain, me->pw_name)) || (name && !strcasecmp(plain, name)))
	    continue;
	zwarnnam(r->nam, "only processes of the current user can be selected: %s", *users);
	return -1;
    }
    r->by_owner = 1;
    return 0;
}

/**/
static int
parse_parents(struct pgrep_request *r, char *arg)
{
    char **list = sepsplit(arg, ",", 0, 1), *end;
    int i;

    r->nparents = arrlen(list);
    r->parents = (int *)zhalloc((r->nparents + 1) * sizeof(int));
    for (i = 0; list[i]; i++) {
	zlong n = zstrtol(list[i], &end, 10);
	if (!idigit(*list[i]) || *end) {
	    zwarnnam(r->nam, "not a number: %s", list[i]);
	    return -1;
	}
	r->parents[i] = n ? (int)n : (int)getpid();
    }
    return 0;
}

/**/
static int
compile_pattern(struct pgrep_request *r, char *text, regex_t *storage)
{
    char *plain = dupstring(text), message[256];
    int rc;

    unmetafy(plain, NULL);
    rc = regcomp(storage, plain, REG_EXTENDED | (r->icase ? REG_ICASE : 0));
    if (rc) {
	regerror(rc, storage, message, sizeof(message));
	zwarnnam(r->nam, "regex error: %s", message);
	return -1;
    }
    r->pattern = storage;
    return 0;
}

/* pkill -9 や pkill -TERM のシグナル指定を取り除き、番号を r に入れる */
/**/
static char **
take_signal_option(struct pgrep_request *r, char **argv)
{
    char **rest = (char **)zhalloc((arrlen(argv) + 1) * sizeof(char *)), **out = rest;
    int found = 0, sig;

    for (; *argv && strcmp(*argv, "--"); argv++) {
	if (!found && **argv == '-' && (sig = tool_parse_signal(*argv + 1)) >= 0) {
	    r->sig = sig;
	    found = 1;
	} else
	    *out++ = *argv;
    }
    while (*argv)
	*out++ = *argv++;
    *out = NULL;
    return rest;
}

/* オプションを読む。続けられるなら PGREP_GO、終わるなら終了コードを返す */
/**/
static int
pgrep_parse(struct tool_args *a, struct pgrep_request *r)
{
    int opt;

    while ((opt = tool_next_option(a)) != TOOL_END) {
	switch (opt) {
	case 'x': r->exact = 1; break;
	case 'f': r->full = 1; break;
	case 'i': r->icase = 1; break;
	case 'n': r->newest = 1; break;
	case 'o': r->oldest = 1; break;
	case 'c': r->count = 1; break;
	case 'l': case 'a': r->show = opt; break;
	case 'v': r->inverse = 1; break;
	case 'e': r->echo = 1; break;
	case 'd': r->delimiter = a->optarg; break;
	case 'q': r->quiet = 1; break;
	case 'u': case 'U':
	    if (parse_users(r, a->optarg) < 0)
		return PGREP_USAGE;
	    break;
	case 'P':
	    if (parse_parents(r, a->optarg) < 0)
		return PGREP_USAGE;
	    break;
	case TOOL_LONG:
	    if ((r->sig = tool_parse_signal(a->optarg)) < 0) {
		zwarnnam(a->nam, "unknown signal: %s", a->optarg);
		return PGREP_USAGE;
	    }
	    break;
	case TOOL_HELP:
	    puts(r->kill ?
		 "usage: pkill [-signal] [-cefinox] [-P ppid,...] [-u user,...] [pattern]" :
		 "usage: pgrep [-acfilnovx] [-d delimiter] [-P ppid,...] [-u user,...] [pattern]");
	    return 0;
	case TOOL_MISUSE:
	    return tool_misuse(a, PGREP_USAGE);
	default:
	    return tool_fallback(a, PGREP_USAGE);
	}
    }
    return PGREP_GO;
}

/* 条件の過不足を確かめる。条件が無いまま全プロセスを対象にすることは認めない */
/**/
static const char *
pgrep_problem(const struct pgrep_request *r, int npatterns)
{
    if (npatterns > 1)
	return "only one pattern can be provided";
    if (!npatterns && !r->nparents && !r->by_owner)
	return "no matching criteria specified";
    if (r->newest + r->oldest + r->inverse > 1)
	return "-v, -n, -o options cannot be combined";
    return NULL;
}

/**/
int
bin_pgrep(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    static const struct tool_long longs[] = {
	{ "exact", 0, 'x' }, { "full", 0, 'f' }, { "ignore-case", 0, 'i' },
	{ "newest", 0, 'n' }, { "oldest", 0, 'o' }, { "count", 0, 'c' },
	{ "list-name", 0, 'l' }, { "list-full", 0, 'a' }, { "inverse", 0, 'v' },
	{ "delimiter", 1, 'd' }, { "quiet", 0, 'q' }, { "euid", 1, 'u' },
	{ "uid", 1, 'U' }, { "parent", 1, 'P' }, { "signal", 1, TOOL_LONG },
	{ "echo", 0, 'e' }, { NULL, 0, 0 }
    };
    struct pgrep_request r;
    struct tool_args a;
    regex_t storage;
    const char *problem;
    char **args = argv;
    int rc;

    memset(&r, 0, sizeof(r));
    r.nam = nam;
    r.kill = !strcmp(nam, "pkill");
    r.sig = SIGTERM;
    r.delimiter = "\n";
    if (r.kill)
	args = take_signal_option(&r, argv);
    tool_args_init(&a, nam, args, r.kill ? "xfinoceu:U:P:" : "xfinoclavd:u:U:P:", longs, 1);
    a.argv = argv;
    if ((rc = pgrep_parse(&a, &r)) != PGREP_GO)
	return rc;
    if ((problem = pgrep_problem(&r, a.nrest))) {
	zwarnnam(nam, "%s", problem);
	return PGREP_USAGE;
    }
    if (a.nrest && compile_pattern(&r, a.rest[0], &storage) < 0)
	return PGREP_USAGE;
    rc = pgrep_run(&r);
    if (r.pattern)
	regfree(r.pattern);
    return rc;
}

/* --- pidof --- */

/* 名前が一致するか。名前は .exe の有無とフォルダの有無を問わない */
/**/
static int
is_named(const wzsh_process_t *p, char **names)
{
    char *own = strip_exe(p->name);

    for (; *names; names++) {
	char *slash = strrchr(*names, '/');
	if (!strcasecmp(own, strip_exe(unmeta(slash ? slash + 1 : *names))))
	    return 1;
    }
    return 0;
}

/**/
int
bin_pidof(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    struct tool_args a;
    wzsh_process_t *list;
    int opt, single = 0, total, i, n = 0;

    tool_args_init(&a, nam, argv, "s", NULL, 1);
    while ((opt = tool_next_option(&a)) != TOOL_END) {
	if (opt == 's')
	    single = 1;
	else if (opt == TOOL_HELP) {
	    puts("usage: pidof [-s] name ...");
	    return 0;
	} else
	    return tool_fallback(&a, 1);
    }
    if ((total = wzsh_list_processes(0, &list)) < 0) {
	zwarnnam(nam, "cannot list processes: %e", errno);
	return 1;
    }
    for (i = total - 1; i >= 0 && !(single && n); i--)
	if (list[i].pid != (int)getpid() && is_named(&list[i], a.rest))
	    printf(n++ ? " %d" : "%d", list[i].pid);
    if (n)
	putchar('\n');
    wzsh_free_processes(list, total);
    return n ? 0 : 1;
}
