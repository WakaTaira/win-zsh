/*
 * mkfifo: 名前付きの FIFO を作る。使い方は GNU coreutils に合わせる
 *
 * MSYS 製の mkfifo.exe が作る FIFO は、zsh からも Windows 製のプログラムからも開けない。
 */
#include "wintools.mdh"
#include "winmkfifo.pro"

/**/
int
bin_mkfifo(char *nam, char **argv, UNUSED(Options ops), UNUSED(int func))
{
    static const struct tool_long longs[] = {
	{ "mode", 1, 'm' }, { NULL, 0, 0 }
    };
    struct tool_args a;
    int i, opt, failed = 0;

    tool_args_init(&a, nam, argv, "m:", longs, 1);
    while ((opt = tool_next_option(&a)) != TOOL_END) {
	switch (opt) {
	case 'm':
	    /* 権限のビットを置く場所が無いため、受け取るだけで使わない */
	    break;
	case TOOL_HELP:
	    puts("usage: mkfifo [-m mode] name ...");
	    return 0;
	case TOOL_MISUSE:
	    return tool_misuse(&a, 1);
	default:
	    zwarnnam(nam, "%s", a.problem);
	    return 1;
	}
    }
    if (!a.nrest) {
	zwarnnam(nam, "missing operand");
	return 1;
    }
    for (i = 0; i < a.nrest; i++) {
	if (mkfifo(unmeta(a.rest[i]), 0666) < 0) {
	    zwarnnam(nam, "cannot create fifo '%s': %e", a.rest[i], errno);
	    failed = 1;
	}
    }
    return failed;
}
