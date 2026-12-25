/*
 * termios.h - POSIX 端末属性・行規律制御シャドウヘッダ
 */
#ifndef WINZSH_TERMIOS_H
#define WINZSH_TERMIOS_H

#include "winzsh_types.h"

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;

#define NCCS 32

#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VTIME    5
#define VMIN     6
#define VSWTC    7
#define VSTART   8
#define VSTOP    9
#define VSUSP    10
#define VEOL     11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE  14
#define VLNEXT   15
#define VEOL2    16

#define _POSIX_VDISABLE 0

/* c_iflag */
#define IGNBRK  0x00001
#define BRKINT  0x00002
#define IGNPAR  0x00004
#define PARMRK  0x00008
#define INPCK   0x00010
#define ISTRIP  0x00020
#define INLCR   0x00040
#define IGNCR   0x00080
#define ICRNL   0x00100
#define IUCLC   0x00200
#define IXON    0x00400
#define IXANY   0x00800
#define IXOFF   0x01000
#define IMAXBEL 0x02000
#define IUTF8   0x04000

/* c_oflag */
#define OPOST   0x00001
#define OLCUC   0x00002
#define ONLCR   0x00004
#define OCRNL   0x00008
#define ONOCR   0x00010
#define ONLRET  0x00020
#define OFILL   0x00040
#define OFDEL   0x00080
#define TABDLY  0x00C00
#define TAB0    0x00000
#define TAB3    0x00C00
#define XTABS   0x00C00

/* c_cflag */
#define CSIZE   0x00030
#define CS5     0x00000
#define CS6     0x00010
#define CS7     0x00020
#define CS8     0x00030
#define CSTOPB  0x00040
#define CREAD   0x00080
#define PARENB  0x00100
#define PARODD  0x00200
#define HUPCL   0x00400
#define CLOCAL  0x00800

/* c_lflag */
#define ISIG    0x00001
#define ICANON  0x00002
#define ECHO    0x00008
#define ECHOE   0x00010
#define ECHOK   0x00020
#define ECHONL  0x00040
#define NOFLSH  0x00080
#define TOSTOP  0x00100
#define ECHOCTL 0x00200
#define ECHOPRT 0x00400
#define ECHOKE  0x00800
#define FLUSHO  0x01000
#define PENDIN  0x04000
#define IEXTEN  0x08000
/* 利用者が stty で ICANON を外したことの印 (独自)。read -k が一時的に外した場合と区別する */
#define WZSH_EXPLICIT_RAW 0x10000

/* ボーレート定数 */
#define B0       0
#define B50      1
#define B75      2
#define B110     3
#define B134     4
#define B150     5
#define B200     6
#define B300     7
#define B600     8
#define B1200    9
#define B1800    10
#define B2400    11
#define B4800    12
#define B9600    13
#define B19200   14
#define B38400   15
#define EXTA     B19200
#define EXTB     B38400
#define B57600   16
#define B115200  17
#define B230400  18

#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2

#define TCOOFF    0
#define TCOON     1
#define TCIOFF    2
#define TCION     3

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_line;
    cc_t c_cc[NCCS];
    speed_t c_ispeed;
    speed_t c_ospeed;
};

speed_t cfgetispeed(const struct termios *termios_p);
speed_t cfgetospeed(const struct termios *termios_p);
int cfsetispeed(struct termios *termios_p, speed_t speed);
int cfsetospeed(struct termios *termios_p, speed_t speed);

int wzsh_tcgetattr(int fd, struct termios *termios_p);
int wzsh_tcsetattr(int fd, int optional_actions, const struct termios *termios_p);
int wzsh_tcdrain(int fd);
int wzsh_tcflow(int fd, int action);
int wzsh_tcflush(int fd, int queue_selector);
int wzsh_tcsendbreak(int fd, int duration);

#ifndef WINZSH_SHIM_IMPL
#define tcgetattr   wzsh_tcgetattr
#define tcsetattr   wzsh_tcsetattr
#define tcdrain     wzsh_tcdrain
#define tcflow      wzsh_tcflow
#define tcflush     wzsh_tcflush
#define tcsendbreak wzsh_tcsendbreak
#endif

#endif /* WINZSH_TERMIOS_H */
