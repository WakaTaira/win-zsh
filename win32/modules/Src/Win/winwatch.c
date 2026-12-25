/*
 * zsh/win/watch: ファイルとフォルダの変更を監視する組み込みコマンド
 *
 *   zfswatch [-r] [-e 種別,...] [-p パターン] [-i パターン] [-w 秒] [-v 変数] フォルダ ...
 *   zfswatch [-r] [-e ...] [-p ...] [-i ...] [-w 秒] [-a 配列] -x コマンド フォルダ ...
 *   zfswatch -u FD [-t 秒] [-a 配列]
 *   zfswatch -c FD
 *
 * 監視の本体は互換層 (win32/src/shim_watch.c) にあり、ここでは引数の解釈・名前の絞り込み・結果の配列化を行う。
 */
#include "winwatch.mdh"
#include "winzsh_watch.h"
#include "winwatch.pro"
#include <poll.h>

#define DEFAULT_SETTLE_MS 100

/* zfswatch -u と -x の結果 */
enum { WATCH_EVENTS = 0, WATCH_TIMEOUT = 1, WATCH_ENDED = 2 };

/* 監視プロセスの中で使う、名前の絞り込み */
static Patprog only_pat, ignore_pat;
static int only_whole, ignore_whole;	/* パターンが / を含むため、相対パス全体と比べる */

/* 監視 FD から読み取り中の内容 */
struct inbox {
    char *buf;
    size_t len, cap, fields, scanned;
    int complete;		/* ひとまとまりの終わりまで読めている */
};

/**/
static int
match_text(Patprog prog, const char *text)
{
    int hit;

    pushheap();
    hit = pattry(prog, metafy((char *)text, -1, META_HEAPDUP));
    popheap();
    return hit;
}

/* パスの構成要素のいずれかがパターンに一致するか調べる */
/**/
static int
match_any_component(Patprog prog, const char *path)
{
    char *copy = ztrdup(path), *part = copy, *slash;
    int hit = 0;

    while (part && !hit) {
	if ((slash = strchr(part, '/')))
	    *slash++ = '\0';
	hit = match_text(prog, part);
	part = slash;
    }
    zsfree(copy);
    return hit;
}

/* -i に一致せず -p に一致する名前だけを通す。監視プロセスから呼ばれる */
/**/
static int
accept_name(const char *path)
{
    const char *leaf = strrchr(path, '/');

    if (ignore_pat && (ignore_whole ? match_text(ignore_pat, path) :
		       match_any_component(ignore_pat, path)))
	return 0;
    if (!only_pat)
	return 1;
    return match_text(only_pat, only_whole || !leaf ? path : leaf + 1);
}

/**/
static int
compile_pattern(char *nam, char *text, Patprog *prog, int *whole)
{
    char *pat = dupstring(text);

    *whole = strchr(text, '/') != NULL;
    tokenize(pat);
    remnulargs(pat);
    if ((*prog = patcompile(pat, PAT_HEAPDUP, NULL)))
	return 0;
    zwarnnam(nam, "bad pattern: %s", text);
    return 1;
}

/**/
static int
parse_kinds(char *nam, char *list, unsigned *kinds)
{
    static const struct { const char *name; unsigned bit; } known[] = {
	{ "create", WZSH_WATCH_CREATE }, { "delete", WZSH_WATCH_DELETE },
	{ "modify", WZSH_WATCH_MODIFY }, { "rename", WZSH_WATCH_RENAME }
    };
    char *word = dupstring(list), *next;
    size_t i;

    for (*kinds = 0; word; word = next) {
	if ((next = strchr(word, ',')))
	    *next++ = '\0';
	for (i = 0; i < 4 && strcmp(word, known[i].name); i++) {}
	if (i == 4) {
	    zwarnnam(nam, "unknown event: %s", word);
	    return 1;
	}
	*kinds |= known[i].bit;
    }
    return 0;
}

/* 秒 (小数可) をミリ秒へ変える */
/**/
static int
parse_seconds(char *nam, char *text, int *msec)
{
    char *end;
    double sec = strtod(text, &end);

    if (end == text || *end || !(sec >= 0 && sec <= 86400)) {
	zwarnnam(nam, "bad number of seconds: %s", text);
	return 1;
    }
    *msec = (int)(sec * 1000 + 0.5);
    return 0;
}

/**/
static int
parse_watch_fd(char *nam, char *text, int *fd)
{
    char *end;
    zlong n = zstrtol(text, &end, 10);

    if (end == text || *end || n < 0 || n > INT_MAX || !wzsh_is_watch_fd((int)n)) {
	zwarnnam(nam, "not a watch file descriptor: %s", text);
	return 1;
    }
    *fd = (int)n;
    return 0;
}

/* --- 変更の読み取り --- */

/* 読めた範囲で項目を数え、末尾がひとまとまりの終わりかどうかを調べる */
static void
scan_inbox(struct inbox *in)
{
    size_t start = in->scanned, i;

    for (i = start; i < in->len; i++) {
	if (in->buf[i])
	    continue;
	if (in->fields++ % 3 == 0)
	    in->complete = !strcmp(in->buf + start, WZSH_WATCH_BATCH_END);
	start = i + 1;
    }
    in->scanned = start;
}

/* 1 回分を読み足す。戻り値は read() と同じ */
static ssize_t
fill_inbox(struct inbox *in, int fd)
{
    ssize_t got;

    if (in->cap - in->len < 65536) {
	in->cap = in->cap * 2 + 65536;
	in->buf = zrealloc(in->buf, in->cap);
    }
    got = read(fd, in->buf + in->len, in->cap - in->len);
    if (got > 0) {
	in->len += got;
	scan_inbox(in);
    }
    return got;
}

/* 終わりまで揃っていて、続きの項目も途中でないか */
static int
inbox_is_whole(struct inbox *in)
{
    return in->complete && in->fields % 3 == 0 && in->scanned == in->len;
}

/* FD が読めるようになるまで待つ。msec が負なら無期限。1: 読める、0: 時間切れ、-1: 中断か失敗 */
/**/
static int
wait_readable(int fd, int msec)
{
    struct pollfd pfd = { fd, POLLIN, 0 };
    zlong deadline = 0;
    struct timespec now;
    int n;

    if (msec > 0) {
	zgettime_monotonic_if_available(&now);
	deadline = (zlong)now.tv_sec * 1000 + now.tv_nsec / 1000000 + msec;
    }
    while ((n = poll(&pfd, 1, msec)) < 0 && errno == EINTR) {
	if (errflag || retflag || breaks)
	    return -1;
	if (msec > 0) {
	    zgettime_monotonic_if_available(&now);
	    msec = (int)(deadline - ((zlong)now.tv_sec * 1000 + now.tv_nsec / 1000000));
	    if (msec < 0)
		msec = 0;
	}
    }
    return n;
}

/* 読めた内容から、終わりの印を除いた配列を作って変数へ入れる */
static int
store_events(struct inbox *in, char *name)
{
    char **arr = zshcalloc((in->fields + 1) * sizeof(char *)), *p = in->buf;
    size_t i, n = 0;

    for (i = 0; i < in->fields; i += 3) {
	int j, is_end = !strcmp(p, WZSH_WATCH_BATCH_END);

	for (j = 0; j < 3; j++, p += strlen(p) + 1)
	    if (!is_end)
		arr[n++] = metafy(p, -1, META_DUP);
    }
    return setaparam(name, arr) ? 0 : 1;
}

/* 届いている変更をまとめて読み、配列へ入れる */
/**/
static int
read_events(char *nam, int fd, int msec, char *name)
{
    struct inbox in = { NULL, 0, 0, 0, 0, 0 };
    int status = WATCH_EVENTS, ready;
    ssize_t got;

    for (;;) {
	ready = wait_readable(fd, inbox_is_whole(&in) ? 0 : in.len ? -1 : msec);
	if (ready <= 0)
	    break;
	got = fill_inbox(&in, fd);
	/* 終端 (0) のときの errno は古い値であるため、見てはならない */
	if (got == 0 || (got < 0 && errno != EINTR) || errflag)
	    break;
    }
    if (!inbox_is_whole(&in)) {
	if (in.len && !errflag)
	    zwarnnam(nam, "incomplete event from file descriptor %d", fd);
	status = ready == 0 ? WATCH_TIMEOUT : WATCH_ENDED;
    } else if (store_events(&in, name))
	status = WATCH_ENDED;
    zfree(in.buf, in.cap);
    return status;
}

/* --- 監視の開始 --- */

/* フォルダの一覧から監視を始め、FD を返す */
/**/
static int
start_watch(char *nam, char **dirs, wzsh_watch_spec_t *spec)
{
    int i, fd, failed;

    spec->count = arrlen(dirs);
    if (spec->count > WZSH_WATCH_MAX_DIRS) {
	zwarnnam(nam, "too many directories (maximum %d)", WZSH_WATCH_MAX_DIRS);
	return -1;
    }
    spec->dirs = zhalloc((spec->count + 1) * sizeof(char *));
    for (i = 0; i < spec->count; i++)
	spec->dirs[i] = unmetafy(dupstring(dirs[i]), NULL);
    queue_signals();
    fd = wzsh_watch_start(spec, &failed);
    unqueue_signals();
    if (fd < 0) {
	if (failed >= 0)
	    zwarnnam(nam, "can't watch %s: %e", dirs[failed], errno);
	else
	    zwarnnam(nam, "can't start watching: %e", errno);
	return -1;
    }
    if ((fd = movefd(fd)) < 0) {
	zwarnnam(nam, "can't start watching: %e", errno);
	return -1;
    }
    /* 外部プログラムへは渡さない。残ると、zsh が閉じた後も監視が続く */
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    addmodulefd(fd, FDT_EXTERNAL);
    return fd;
}

/* 変更のたびにコマンドを実行する。監視できなくなるか、中断されるまで続ける */
/**/
static int
run_on_change(char *nam, int fd, char *command, char *name)
{
    int status;

    while ((status = read_events(nam, fd, -1, name)) == WATCH_EVENTS) {
	execstring(dupstring(command), 1, 0, "zfswatch");
	if (errflag || retflag || breaks || exit_pending) {
	    status = lastval;
	    break;
	}
    }
    zclose(fd);
    return status;
}

/**/
static int
parse_spec(char *nam, Options ops, wzsh_watch_spec_t *spec)
{
    only_pat = ignore_pat = NULL;
    spec->recursive = OPT_ISSET(ops, 'r');
    spec->settle_ms = DEFAULT_SETTLE_MS;
    spec->kinds = WZSH_WATCH_ALL;
    if (OPT_ISSET(ops, 'e') && parse_kinds(nam, OPT_ARG(ops, 'e'), &spec->kinds))
	return 1;
    if (OPT_ISSET(ops, 'w') && parse_seconds(nam, OPT_ARG(ops, 'w'), &spec->settle_ms))
	return 1;
    if (OPT_ISSET(ops, 'p') &&
	compile_pattern(nam, OPT_ARG(ops, 'p'), &only_pat, &only_whole))
	return 1;
    if (OPT_ISSET(ops, 'i') &&
	compile_pattern(nam, OPT_ARG(ops, 'i'), &ignore_pat, &ignore_whole))
	return 1;
    spec->accept = only_pat || ignore_pat ? accept_name : NULL;
    return 0;
}

/* 一緒に使えないオプションがあれば知らせる。allowed は使えるオプションの一覧 */
/**/
static int
check_options(char *nam, Options ops, const char *allowed)
{
    const char *all = "aceiprtuvwx", *c;
    int with_arg = 0;

    for (c = all; *c; c++) {
	if (!OPT_ISSET(ops, (unsigned char)*c))
	    continue;
	with_arg += OPT_HASARG(ops, (unsigned char)*c);
	if (!strchr(allowed, *c)) {
	    zwarnnam(nam, "option -%c can't be used here", *c);
	    return 1;
	}
    }
    if (with_arg != ops->argscount) {
	zwarnnam(nam, "option given more than once");
	return 1;
    }
    return 0;
}

/* 結果を入れる変数名を選ぶ */
/**/
static char *
variable_option(char *nam, Options ops, int c, char *fallback)
{
    char *name = OPT_ISSET(ops, c) ? OPT_ARG(ops, c) : fallback;

    if (isident(name))
	return name;
    zwarnnam(nam, "not an identifier: %s", name);
    return NULL;
}

/**/
static int
watch_dirs(char *nam, char **args, Options ops)
{
    int run = OPT_ISSET(ops, 'x'), fd;
    wzsh_watch_spec_t spec;
    char *name;

    if (check_options(nam, ops, run ? "aeiprwx" : "eiprvw"))
	return WATCH_ENDED;
    if (!*args) {
	zwarnnam(nam, "directory expected");
	return WATCH_ENDED;
    }
    name = run ? variable_option(nam, ops, 'a', "reply") : variable_option(nam, ops, 'v', "REPLY");
    if (!name || parse_spec(nam, ops, &spec) || (fd = start_watch(nam, args, &spec)) < 0)
	return WATCH_ENDED;
    if (run)
	return run_on_change(nam, fd, OPT_ARG(ops, 'x'), name);
    setiparam(name, fd);
    if (!errflag)
	return 0;
    zclose(fd);
    return WATCH_ENDED;
}

/**/
static int
bin_zfswatch(char *nam, char **args, Options ops, UNUSED(int func))
{
    int fd, msec = -1;
    char *name;

    if (!OPT_ISSET(ops, 'u') && !OPT_ISSET(ops, 'c'))
	return watch_dirs(nam, args, ops);
    if (*args) {
	zwarnnam(nam, "too many arguments");
	return WATCH_ENDED;
    }
    if (OPT_ISSET(ops, 'c')) {
	if (check_options(nam, ops, "c") || parse_watch_fd(nam, OPT_ARG(ops, 'c'), &fd))
	    return WATCH_ENDED;
	return zclose(fd) ? WATCH_ENDED : 0;
    }
    if (check_options(nam, ops, "atu") || parse_watch_fd(nam, OPT_ARG(ops, 'u'), &fd) ||
	!(name = variable_option(nam, ops, 'a', "reply")) ||
	(OPT_ISSET(ops, 't') && parse_seconds(nam, OPT_ARG(ops, 't'), &msec)))
	return WATCH_ENDED;
    return read_events(nam, fd, msec, name);
}

static struct builtin bintab[] = {
    BUILTIN("zfswatch", 0, bin_zfswatch, 0, -1, 0, "a:c:e:i:p:rt:u:v:w:x:", NULL),
};

static struct features module_features = {
    bintab, sizeof(bintab) / sizeof(*bintab),
    NULL, 0,
    NULL, 0,
    NULL, 0,
    0
};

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
