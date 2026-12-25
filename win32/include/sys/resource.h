/*
 * sys/resource.h - リソース制限・プロセス使用時間構造体
 */
#ifndef WINZSH_SYS_RESOURCE_H
#define WINZSH_SYS_RESOURCE_H

#include "../winzsh_types.h"
#include <sys/time.h>

#define RLIMIT_CPU      0
#define RLIMIT_FSIZE    1
#define RLIMIT_DATA     2
#define RLIMIT_STACK    3
#define RLIMIT_CORE     4
#define RLIMIT_RSS      5
#define RLIMIT_NPROC    6
#define RLIMIT_NOFILE   7
#define RLIMIT_MEMLOCK  8
#define RLIMIT_AS       9
#define RLIM_NLIMITS    10

#define RLIM_INFINITY   ((rlim_t)-1ULL)

struct rlimit {
    rlim_t rlim_cur;
    rlim_t rlim_max;
};

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)

struct rusage {
    struct timeval ru_utime;
    struct timeval ru_stime;
    long ru_maxrss;
    long ru_ixrss;
    long ru_idrss;
    long ru_isrss;
    long ru_minflt;
    long ru_majflt;
    long ru_nswap;
    long ru_inblock;
    long ru_oublock;
    long ru_msgsnd;
    long ru_msgrcv;
    long ru_nsignals;
    long ru_nvcsw;
    long ru_nivcsw;
};

int wzsh_getrlimit(int resource, struct rlimit *rlim);
int wzsh_setrlimit(int resource, const struct rlimit *rlim);
/* setrlimit() が受け付ける要求か、設定せずに調べる。受け付けなければ errno を設定して -1 を返す */
int wzsh_check_rlimit(int resource, const struct rlimit *rlim);
int wzsh_getrusage(int who, struct rusage *usage);

#ifndef WINZSH_SHIM_IMPL
#define getrlimit wzsh_getrlimit
#define setrlimit wzsh_setrlimit
#define getrusage wzsh_getrusage
#endif

#endif /* WINZSH_SYS_RESOURCE_H */
