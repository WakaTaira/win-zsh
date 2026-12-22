/*
 * sys/ioctl.h - 端末ウィンドウサイズ・FIONREAD 制御
 */
#ifndef WINZSH_SYS_IOCTL_H
#define WINZSH_SYS_IOCTL_H

struct winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};

#define TIOCGWINSZ  0x5413
#define TIOCSWINSZ  0x5414
#define TIOCGPGRP   0x540F
#define TIOCSPGRP   0x5410
#define TIOCNOTTY   0x5422
#define TIOCSCTTY   0x540E
#ifndef FIONREAD
#define FIONREAD    0x541B
#endif

int wzsh_ioctl(int fd, unsigned long request, ...);

#ifndef WINZSH_SHIM_IMPL
#define ioctl wzsh_ioctl
#endif

#endif /* WINZSH_SYS_IOCTL_H */
