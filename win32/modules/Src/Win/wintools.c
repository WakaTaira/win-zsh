/*
 * zsh/win/tools: Windows に無い、または Windows では働かない小道具の組み込みコマンド
 *
 * このファイルには、モジュールの登録と、小道具に共通する処理 (引数の解釈、外部コマンドへの引き継ぎ、
 * 引数で受け取ったコマンドの実行) を置く。小道具の本体は win<名前>.c にある。
 */
#include "wintools.mdh"
#include "wintools.pro"
#include <math.h>

/* 引数は小道具が自分で解釈する。zsh に任せると、知らないオプションを外部コマンドへ引き継げない */
#define TOOL(name, func) BUILTIN(name, BINF_HANDLES_OPTS, func, 0, -1, 0, NULL, NULL)

static struct builtin bintab[] = {
    TOOL("flock", bin_flock),
    TOOL("mkfifo", bin_mkfifo),
    TOOL("pgrep", bin_pgrep),
    TOOL("pidof", bin_pidof),
    TOOL("pkill", bin_pgrep),
    TOOL("setsid", bin_setsid),
    TOOL("stty", bin_stty),
    TOOL("tee", bin_tee),
    TOOL("timeout", bin_timeout),
};

static struct features module_features = {
    bintab, sizeof(bintab)/sizeof(*bintab),
    NULL, 0,
    NULL, 0,
    NULL, 0,
    0
};

/* --- 引数の解釈 (getopt_long 相当) --- */

/**/
void
tool_args_init(struct tool_args *a, char *nam, char **argv, const char *shorts,
	       const struct tool_long *longs, int permute)
{
    memset(a, 0, sizeof(*a));
    a->nam = nam;
    a->argv = a->next = argv;
    a->shorts = shorts;
    a->longs = longs;
    a->permute = permute;
    a->rest = (char **)zhalloc((arrlen(argv) + 1) * sizeof(char *));
    a->rest[0] = NULL;
}

/**/
static void
keep_operand(struct tool_args *a, char *arg)
{
    a->rest[a->nrest++] = arg;
    a->rest[a->nrest] = NULL;
}

/* 残りをすべてオプションでない引数とみなす */
/**/
static int
end_of_options(struct tool_args *a)
{
    while (*a->next)
	keep_operand(a, *a->next++);
    return TOOL_END;
}

/* 名前の一致する長いオプションを探す。GNU と同じく、一意に決まる省略形も認める */
/**/
static const struct tool_long *
find_long(const struct tool_long *longs, const char *name, size_t len, int *ambiguous)
{
    const struct tool_long *l, *found = NULL;

    *ambiguous = 0;
    for (l = longs; l && l->name; l++) {
	if (strncmp(l->name, name, len))
	    continue;
	if (strlen(l->name) == len)
	    return l;
	if (found && found->val != l->val)
	    *ambiguous = 1;
	found = l;
    }
    return *ambiguous ? NULL : found;
}

/**/
static int
next_long(struct tool_args *a, char *arg)
{
    char *eq = strchr(arg, '=');
    size_t len = eq ? (size_t)(eq - arg) : strlen(arg);
    int ambiguous;
    const struct tool_long *l = find_long(a->longs, arg, len, &ambiguous);

    if (!l) {
	if (!strcmp(arg, "help"))
	    return TOOL_HELP;
	a->problem = zhtricat("unrecognized option '--", arg, "'");
	return TOOL_UNKNOWN;
    }
    a->optarg = eq ? eq + 1 : NULL;
    if (eq && !l->arg) {
	a->problem = zhtricat("option '--", l->name, "' doesn't allow an argument");
	return TOOL_MISUSE;
    }
    if (l->arg == 1 && !eq && !(a->optarg = *a->next ? *a->next++ : NULL)) {
	a->problem = zhtricat("option '--", l->name, "' requires an argument");
	return TOOL_MISUSE;
    }
    return l->val;
}

/**/
static int
next_short(struct tool_args *a)
{
    char c = *a->cluster++, text[2] = { c, '\0' };
    const char *spec = c == ':' ? NULL : strchr(a->shorts, c);

    a->optarg = NULL;
    if (!spec) {
	a->problem = zhtricat("invalid option -- '", text, "'");
	return TOOL_UNKNOWN;
    }
    if (spec[1] == ':') {
	a->optarg = *a->cluster ? a->cluster : *a->next ? *a->next++ : NULL;
	a->cluster = "";
	if (!a->optarg) {
	    a->problem = zhtricat("option requires an argument -- '", text, "'");
	    return TOOL_MISUSE;
	}
    }
    return (unsigned char)c;
}

/* 次のオプションの文字か番号、または TOOL_END などを返す。オプションでない引数は rest に溜める */
/**/
int
tool_next_option(struct tool_args *a)
{
    if (a->cluster && *a->cluster)
	return next_short(a);
    while (*a->next) {
	char *arg = *a->next;
	if (arg[0] == '-' && arg[1]) {
	    a->next++;
	    if (arg[1] != '-') {
		a->cluster = arg + 1;
		return next_short(a);
	    }
	    return arg[2] ? next_long(a, arg + 2) : end_of_options(a);
	}
	if (!a->permute)
	    break;
	keep_operand(a, arg);
	a->next++;
    }
    return end_of_options(a);
}

/* 使い方の誤りを報告し、status を返す */
/**/
int
tool_misuse(struct tool_args *a, int status)
{
    zwarnnam(a->nam, "%s", a->problem);
    return status;
}

/* --- 引数で受け取ったコマンドの実行 --- */

/* 引数の並びを、そのままの値で読み戻せる zsh の文にする */
/**/
char *
tool_quote_words(char **words)
{
    char *text, *out;
    size_t len = 1;
    char **w, *s;

    for (w = words; *w; w++)
	len += strlen(*w) * 4 + 3;
    text = out = (char *)zhalloc(len);
    for (w = words; *w; w++) {
	if (w != words)
	    *out++ = ' ';
	*out++ = '\'';
	for (s = *w; *s; s++) {
	    if (*s == '\'') {
		memcpy(out, "'\\''", 4);
		out += 4;
	    } else
		*out++ = *s;
	}
	*out++ = '\'';
    }
    *out = '\0';
    return text;
}

/* このモジュールの小道具で、無効にされていないものか */
/**/
int
tool_is_own(const char *name)
{
    Builtin bn = (Builtin)builtintab->getnode(builtintab, name);
    size_t i;

    for (i = 0; bn && i < sizeof(bintab)/sizeof(*bintab); i++)
	if (!strcmp(bintab[i].node.nam, name))
	    return 1;
    return 0;
}

/*
 * 受け取ったコマンドを実行する文を作る。flock や timeout は本来外部コマンドを起動するものであるため、
 * 関数と別名は対象にせず、外部コマンドを優先する。外部に無ければ組み込みコマンドを使う。
 * 見つからなければ NULL を返し、errno に理由を入れる。
 */
/**/
char *
tool_command_text(char **words)
{
    char *path, **copy = arrdup(words);

    if (!tool_is_own(*words) && (path = findcmd(*words, 1, 0))) {
	copy[0] = path;
	return tool_quote_words(copy);
    }
    if (builtintab->getnode(builtintab, *words))
	return dyncat("\\builtin ", tool_quote_words(copy));
    errno = strchr(*words, '/') && !access(unmeta(*words), F_OK) ? EACCES : ENOENT;
    return NULL;
}

/* 文を実行し、終了コードを返す。exiting が真なら、終わり次第このプロセスを終えてよい */
/**/
int
tool_run_text(char *text, int exiting, char *context)
{
    execstring(text, 1, exiting, context);
    return lastval;
}

/* 次に実行する小道具を、fork せずにこのプロセスで動かす。小道具の終わりが、このプロセスの終わりになる場合に限り立てる */
/**/
int tool_runs_in_place;

/*
 * 自分のプロセスで、受け取ったコマンドを実行する。外部コマンドには exec で置き換わり、戻らない。
 * 戻るのは組み込みコマンドを実行したときだけで、その終了コードを返す。
 */
/**/
int
tool_become(char **words, char *text, char *context)
{
    /* 小道具をもう一度 fork すると、自分に届くシグナルが、間に残る zsh で止まる */
    if ((tool_runs_in_place = tool_is_own(*words))) {
	struct sigaction now;
	/* 受け継いだハンドラを外し、小道具が登録するものを自分のものにする。Ctrl-C で終わったことが親に伝わる */
	sigaction(SIGINT, NULL, &now);
	if (now.sa_handler != SIG_IGN)
	    signal_default(SIGINT);
    }
    return tool_run_text(text, 1, context);
}

/* 自分がまだ fork されていない、起動されたままの zsh であるか */
/**/
int
tool_in_main_shell(void)
{
    return getpid() == mypid;
}

/* --- 小道具専用のプロセス --- */

/* このモジュールの組み込みコマンドか。変数の前置 (名前=値 timeout ...) を環境変数として渡す対象になる */
/**/
mod_export int
wzsh_tool_is_builtin(void *builtin)
{
    size_t i;

    for (i = 0; i < sizeof(bintab)/sizeof(*bintab); i++)
	if (((Builtin)builtin)->handlerfunc == bintab[i].handlerfunc)
	    return 1;
    return 0;
}

/*
 * 外部コマンドと同じく、fork した専用のプロセスで動かすか。シェル自身の状態を変えるもの (stty と、
 * FD を指定する flock) と、すぐに終わるもの (pgrep など) はシェルの中で動かす。
 */
/**/
mod_export int
wzsh_tool_needs_process(void *builtin, void *args)
{
    HandlerFunc func = ((Builtin)builtin)->handlerfunc;
    LinkList list = (LinkList)args;
    LinkNode node;
    char **argv, **out;

    if (tool_runs_in_place) {
	tool_runs_in_place = 0;
	return 0;
    }
    if (func == bin_tee || func == bin_timeout || func == bin_setsid)
	return 1;
    if (func != bin_flock || !list || !(node = firstnode(list)))
	return 0;
    argv = out = (char **)zhalloc((countlinknodes(list) + 1) * sizeof(char *));
    for (incnode(node); node; incnode(node)) {
	*out = dupstring((char *)getdata(node));
	untokenize(*out++);
    }
    *out = NULL;
    return flock_runs_command(argv);
}

/*
 * 専用のプロセスで動き始めるときに呼ぶ。親から写し取った trap は、外部コマンドには引き継がれないものであるため
 * 外す (無視の設定だけは残す)。文を組み立て直して実行する都合で変わる表示と構文のオプションも戻す。
 */
/**/
void
tool_begin_process(void)
{
    int sig;

    for (sig = 0; sig < TRAPCOUNT; sig++) {
	if (!sigtrapped[sig] || (sigtrapped[sig] & ZSIG_IGNORED))
	    continue;
	unsettrap(sig);
	if (sig > 0 && sig <= SIGCOUNT && SIGNUM(sig) != SIGCHLD)
	    signal_default(SIGNUM(sig));
    }
    /* 外部コマンドには渡らない FD。持ち続けると、coproc の相手が終わっても入力が EOF にならない */
    if (coprocin >= 0) {
	zclose(coprocin);
	zclose(coprocout);
	coprocin = coprocout = -1;
    }
    opts[XTRACE] = opts[VERBOSE] = opts[CSHJUNKIEQUOTES] = 0;
}

/* --- 外部コマンドへの引き継ぎ --- */

/* Windows 付属の timeout.exe は同名の別物であるため、引き継ぎ先にしない */
/**/
static int
is_foreign_namesake(const char *nam, const char *path)
{
    const char *dir = "/system32/";
    size_t len = strlen(dir);

    if (strcmp(nam, "timeout"))
	return 0;
    for (; *path; path++)
	if (!strncasecmp(path, dir, len))
	    return 1;
    return 0;
}

/*
 * 対応していない指定を受けたとき、同名の外部コマンドがあれば同じ引数で実行する。
 * 無ければ problem を報告して status を返す。
 */
/**/
int
tool_fallback(struct tool_args *a, int status)
{
    char *path = findcmd(a->nam, 1, 0), *words[2];

    if (!path || is_foreign_namesake(a->nam, path)) {
	zwarnnam(a->nam, "%s", a->problem);
	return status;
    }
    words[0] = path;
    words[1] = NULL;
    path = zhtricat(tool_quote_words(words), " ", tool_quote_words(a->argv));
    return tool_run_text(path, 0, a->nam);
}

/* 時間の指定を秒で返す。suffixes が真なら、末尾に s m h d を付けられ、infinity も使える。誤りなら -1 */
/**/
double
tool_parse_seconds(const char *s, int suffixes)
{
    char *end;
    double n;

    if (suffixes && (!strcasecmp(s, "inf") || !strcasecmp(s, "infinity")))
	return HUGE_VAL;
    if (!idigit(*s) && *s != '.')
	return -1;
    n = strtod(s, &end);
    if (end == s || !(n >= 0))
	return -1;
    if (suffixes && *end && !end[1]) {
	const char *unit = "smhd", *u = strchr(unit, *end);
	static const int scale[] = { 1, 60, 3600, 86400 };
	if (!u)
	    return -1;
	n *= scale[u - unit];
	end++;
    }
    return *end ? -1 : n;
}

/* シグナルの名前 (SIG は省略可。大文字と小文字を区別しない) か番号を番号で返す。誤りなら -1 */
/**/
int
tool_parse_signal(const char *s)
{
    char *end, *name, *p;
    int idx;

    if (idigit(*s)) {
	long n = strtol(s, &end, 10);
	return *end || n >= NSIG ? -1 : (int)n;
    }
    /* getsigidx() は EXIT などの擬似シグナルにも番号を返す */
    for (p = name = dupstring(s); *p; p++)
	*p = toupper((unsigned char)*p);
    idx = getsigidx(name);
    return idx > 0 && idx <= SIGCOUNT ? SIGNUM(idx) : -1;
}

/* 起動してからの経過秒。時計の変更に影響されない */
/**/
double
tool_now(void)
{
    struct timespec ts;

    zgettime_monotonic_if_available(&ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* --- モジュールの登録 --- */

/**/
int
setup_(UNUSED(Module m))
{
    return 0;
}

/**/
int
features_(Module m, char ***features)
{
    *features = featuresarray(m, &module_features);
    return 0;
}

/**/
int
enables_(Module m, int **enables)
{
    return handlefeatures(m, &module_features, enables);
}

/**/
int
boot_(UNUSED(Module m))
{
    return 0;
}

/**/
int
cleanup_(Module m)
{
    return setfeatureenables(m, &module_features, NULL);
}

/**/
int
finish_(UNUSED(Module m))
{
    return 0;
}
