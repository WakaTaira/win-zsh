/*
 * sys/times.h - プロセス CPU 時間取得
 */
#ifndef WINZSH_SYS_TIMES_H
#define WINZSH_SYS_TIMES_H

#include <time.h>

struct tms {
    clock_t tms_utime;
    clock_t tms_stime;
    clock_t tms_cutime;
    clock_t tms_cstime;
};

clock_t wzsh_times(struct tms *buf);

#ifndef WINZSH_SHIM_IMPL
#define times wzsh_times
#endif

#endif /* WINZSH_SYS_TIMES_H */
