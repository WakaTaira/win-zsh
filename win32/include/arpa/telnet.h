/*
 * arpa/telnet.h - TELNET の制御符号。zsh/zftp だけが読み込む
 */
#ifndef WINZSH_ARPA_TELNET_H
#define WINZSH_ARPA_TELNET_H

#include <winzsh_socket.h>

#define IAC   255
#define DONT  254
#define DO    253
#define WONT  252
#define WILL  251
#define IP    244
#define SYNCH 242

/* 制御接続の応答待ちを、シグナルと alarm() で中断できるようにする */
#define fgetc(fp) wzsh_socket_fgetc(fp)

#endif /* WINZSH_ARPA_TELNET_H */
