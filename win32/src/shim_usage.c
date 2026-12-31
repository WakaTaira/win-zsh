/*
 * shim_usage.c - 資源の使用量 (CPU 時間・最大メモリ・ページフォールト) の集計と、getrusage() / times()
 */
#include "winzsh_internal.h"
#include <psapi.h>

wzsh_usage_t g_children_usage;      /* 待ち終えた子孫の合計 (最大メモリは最大値) */

static uint64_t filetime_ticks(FILETIME ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

/* part を total へ加える。最大メモリは、Linux と同じく合計ではなく、最も多く使ったプロセスの値とする */
void wzsh_usage_add(wzsh_usage_t *total, const wzsh_usage_t *part) {
    total->utime_100ns += part->utime_100ns;
    total->stime_100ns += part->stime_100ns;
    total->page_faults += part->page_faults;
    if (part->peak_memory > total->peak_memory) total->peak_memory = part->peak_memory;
}

/* プロセス 1 つの使用量を読む。終わったプロセスのハンドルでもよい。読めない項目は 0 とする */
void wzsh_usage_of_process(HANDLE process, wzsh_usage_t *out) {
    FILETIME created, exited, kernel, user;
    PROCESS_MEMORY_COUNTERS memory;
    ZeroMemory(out, sizeof(*out));
    if (GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        out->utime_100ns = filetime_ticks(user);
        out->stime_100ns = filetime_ticks(kernel);
    }
    if (K32GetProcessMemoryInfo(process, &memory, sizeof(memory))) {
        out->peak_memory = memory.PeakWorkingSetSize;
        out->page_faults = memory.PageFaultCount;
    }
}

/*
 * 外部プログラムの使用量を読む。make や venv の python のように、処理を子に任せるプログラムもある。
 * Linux と同じく子の分も数えるため、Job に属したことのある全プロセスの値を使う。
 * 子の最大メモリは、終わった後には確保量 (コミット) しか読めない。子を持つときだけ、近い値として使う。
 */
void wzsh_usage_of_program(HANDLE process, HANDLE job, wzsh_usage_t *out) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION all;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION peak;
    wzsh_usage_of_process(process, out);
    if (!job || !QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &all, sizeof(all), NULL)) return;
    out->utime_100ns = (uint64_t)all.TotalUserTime.QuadPart;
    out->stime_100ns = (uint64_t)all.TotalKernelTime.QuadPart;
    out->page_faults = all.TotalPageFaultCount;
    if (all.TotalProcesses < 2) return;
    if (QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &peak, sizeof(peak), NULL) &&
        peak.PeakProcessMemoryUsed > out->peak_memory) {
        out->peak_memory = peak.PeakProcessMemoryUsed;
    }
}

static struct timeval ticks_to_timeval(uint64_t ticks) {
    struct timeval tv;
    tv.tv_sec = (long)(ticks / 10000000ULL);
    tv.tv_usec = (long)((ticks % 10000000ULL) / 10ULL);
    return tv;
}

/* rusage へ写す。Windows では、ディスクからの読み込みを伴うページフォールトを区別できないため、すべて ru_minflt に入れる */
void wzsh_usage_to_rusage(const wzsh_usage_t *usage, struct rusage *out) {
    ZeroMemory(out, sizeof(*out));
    out->ru_utime = ticks_to_timeval(usage->utime_100ns);
    out->ru_stime = ticks_to_timeval(usage->stime_100ns);
    out->ru_maxrss = (long)(usage->peak_memory / 1024);
    out->ru_minflt = (long)usage->page_faults;
}

int wzsh_getrusage(int who, struct rusage *usage) {
    wzsh_usage_t self;
    if (!usage) { errno = EFAULT; return -1; }
    if (who == RUSAGE_CHILDREN) {
        wzsh_usage_to_rusage(&g_children_usage, usage);
        return 0;
    }
    wzsh_usage_of_process(GetCurrentProcess(), &self);
    wzsh_usage_to_rusage(&self, usage);
    return 0;
}

/* CPU 時間を、sysconf(_SC_CLK_TCK) に合わせてミリ秒で返す */
static clock_t ticks_to_clock(uint64_t ticks) {
    return (clock_t)(ticks / 10000ULL);
}

clock_t wzsh_times(struct tms *buf) {
    wzsh_usage_t self;
    if (buf) {
        wzsh_usage_of_process(GetCurrentProcess(), &self);
        buf->tms_utime = ticks_to_clock(self.utime_100ns);
        buf->tms_stime = ticks_to_clock(self.stime_100ns);
        buf->tms_cutime = ticks_to_clock(g_children_usage.utime_100ns);
        buf->tms_cstime = ticks_to_clock(g_children_usage.stime_100ns);
    }
    return (clock_t)GetTickCount();
}
