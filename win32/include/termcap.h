/*
 * termcap.h - 内蔵 xterm-256color Termcap / Terminfo インターフェース
 */
#ifndef WINZSH_TERMCAP_H
#define WINZSH_TERMCAP_H

extern char PC;
extern char *BC;
extern char *UP;
extern short ospeed;

extern char *boolnames[];
extern char *boolcodes[];
extern char *numnames[];
extern char *numcodes[];
extern char *strnames[];
extern char *strcodes[];

int tgetent(char *bp, char *name);
int tgetflag(char *id);
int tgetnum(char *id);
char *tgetstr(char *id, char **area);
char *tgoto(const char *cap, int col, int row);
int tputs(char *str, int affcnt, int (*putc_fn)(int));
int putp(const char *str);

typedef struct wzsh_terminal TERMINAL;
extern TERMINAL *cur_term;
int del_curterm(TERMINAL *oterm);

int setupterm(char *term, int filedes, int *errret);
int tigetflag(char *capname);
int tigetnum(char *capname);
char *tigetstr(char *capname);
char *tiparm(const char *str, ...);
char *tparm(const char *str, ...);

#endif /* WINZSH_TERMCAP_H */
