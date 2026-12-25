/*
 * wintools.h - 組み込みの小道具に共通する、引数の解釈の型定義
 */

/* 長いオプション 1 個。val は対応する短いオプションの文字、または TOOL_LONG 以上の番号 */
struct tool_long {
    const char *name;
    int arg;			/* 0: 値なし、1: 値が必要、2: 値は省略可 (--name=値) */
    int val;
};

#define TOOL_LONG 256		/* 短い形の無いオプションの番号の始まり */
#define TOOL_HELP 1000		/* --help */

/* 引数の解釈の途中経過 */
struct tool_args {
    char *nam;			/* コマンド名 */
    char **argv;		/* 受け取った引数すべて */
    const char *shorts;		/* 短いオプション。値を取るものは直後に ':' を置く */
    const struct tool_long *longs;
    int permute;		/* オプションでない引数の後ろにあるオプションも解釈する */
    char **next;		/* 次に見る引数 */
    char *cluster;		/* "-abc" のように並んだ文字のうち、次に見る位置 */
    char *optarg;		/* 直前のオプションの値 */
    char **rest;		/* オプションでない引数 */
    int nrest;
    const char *problem;	/* 解釈できなかった理由 */
};

/* tool_next_option() の特別な戻り値 */
#define TOOL_END	(-1)	/* オプションはもう無い */
#define TOOL_UNKNOWN	(-2)	/* 知らないオプション。外部コマンドへの引き継ぎの対象になる */
#define TOOL_MISUSE	(-3)	/* 知っているオプションの使い方の誤り */
