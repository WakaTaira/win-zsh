/*
 * shim_limit.c - 資源制限 (getrlimit / setrlimit) と優先度 (nice)
 *
 * 確実に効かせられる資源だけを受け付け、それ以外へ有限の値を設定する要求は失敗させる。
 *   CPU 時間          : zsh は実行ループの安全点で、外部プログラムは exec ラッパと Job Object で監視する
 *   メモリ (-v, -d)   : Job Object でプロセスごとのコミット量を制限する
 *   core              : Windows では core ファイルを作らないため、どの上限も常に満たされる
 */
#include "winzsh_internal.h"

#define TICKS_PER_SEC 10000000ULL
#define DEFAULT_STACK_LIMIT (8 * 1024 * 1024ULL)
/* zsh 自身が上限を検知できない長い処理の中にいる場合に、OS が終了させるまでの猶予 */
#define CPU_BACKSTOP_SLACK 1

#define UNLIMITED_PAIR { RLIM_INFINITY, RLIM_INFINITY }
static struct rlimit s_limits[RLIM_NLIMITS] = {
    [RLIMIT_CPU]     = UNLIMITED_PAIR,
    [RLIMIT_FSIZE]   = UNLIMITED_PAIR,
    [RLIMIT_DATA]    = UNLIMITED_PAIR,
    [RLIMIT_STACK]   = { DEFAULT_STACK_LIMIT, RLIM_INFINITY },
    [RLIMIT_CORE]    = UNLIMITED_PAIR,
    [RLIMIT_RSS]     = UNLIMITED_PAIR,
    [RLIMIT_NPROC]   = UNLIMITED_PAIR,
    [RLIMIT_NOFILE]  = { WZSH_MAX_FDS, WZSH_MAX_FDS },
    [RLIMIT_MEMLOCK] = UNLIMITED_PAIR,
    [RLIMIT_AS]      = UNLIMITED_PAIR,
};

/* 自プロセスだけを入れる Job。子は SILENT_BREAKAWAY で外れ、自分の Job を作り直す */
static HANDLE s_self_job;
static ULONGLONG s_last_poll_tick;
static uint64_t s_next_xcpu;        /* 次に SIGXCPU を送る CPU 時間 (100ns 単位)。0 なら監視しない */

static rlim_t min_limit(rlim_t a, rlim_t b) {
    return a < b ? a : b;
}

/* 秒の上限を 100ns 単位へ直す。0 秒は Linux と同じく 1 秒として扱い、無制限は 0 で表す */
static uint64_t cpu_limit_ticks(rlim_t seconds) {
    if (seconds > INT64_MAX / TICKS_PER_SEC) return 0;
    return (seconds ? seconds : 1) * TICKS_PER_SEC;
}

static uint64_t process_cpu_ticks(HANDLE process) {
    FILETIME created, ended, kernel, user;
    if (!GetProcessTimes(process, &created, &ended, &kernel, &user)) return 0;
    return (((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) +
           (((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime);
}

/* Job に属したことのある全プロセスが使った時間 */
static uint64_t job_cpu_ticks(HANDLE job) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info;
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), NULL)) return 0;
    return (uint64_t)(info.TotalUserTime.QuadPart + info.TotalKernelTime.QuadPart);
}

/* --- Job Object --- */

/* Job へ CPU 時間とメモリの上限を設定する。0 は無制限を表す。keep_flags は併せて残す制限の種類である */
int wzsh_job_set_limits(HANDLE job, DWORD keep_flags, uint64_t cpu_ticks, uint64_t memory) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    info.BasicLimitInformation.LimitFlags = keep_flags;
    if (cpu_ticks) {
        info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_TIME;
        info.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = (LONGLONG)cpu_ticks;
    }
    if (memory) {
        info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        info.ProcessMemoryLimit = (SIZE_T)memory;
    }
    return SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) ? 0 : -1;
}

static uint64_t memory_limit(rlim_t as, rlim_t data) {
    rlim_t limit = min_limit(as, data);
    if (limit == RLIM_INFINITY) return 0;
    return limit ? limit : 1;
}

/*
 * 自プロセスを終了させる CPU 時間。通常は安全点の検査が先に働くため、猶予を足した値を使う。
 * SIGXCPU を捕捉または無視している間は、ハード側の上限だけを適用する。
 */
static uint64_t self_backstop_ticks(void) {
    rlim_t limit = s_limits[RLIMIT_CPU].rlim_max;
    if (!wzsh_signal_is_overridden(SIGXCPU)) limit = min_limit(limit, s_limits[RLIMIT_CPU].rlim_cur);
    return limit == RLIM_INFINITY ? 0 : cpu_limit_ticks(limit + CPU_BACKSTOP_SLACK);
}

/* 現在の上限を自プロセスの Job へ反映する。上限が無く Job も未作成なら何もしない */
static int apply_self_job(void) {
    uint64_t cpu = self_backstop_ticks();
    uint64_t memory = memory_limit(s_limits[RLIMIT_AS].rlim_cur, s_limits[RLIMIT_DATA].rlim_cur);
    if (!s_self_job && !cpu && !memory) return 0;
    if (s_self_job) return wzsh_job_set_limits(s_self_job, JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK, cpu, memory);

    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) return -1;
    if (wzsh_job_set_limits(job, JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK, cpu, memory) != 0 ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) {
        CloseHandle(job);
        return -1;
    }
    s_self_job = job;
    return 0;
}

/* --- getrlimit / setrlimit --- */

int wzsh_getrlimit(int resource, struct rlimit *rlim) {
    if (!rlim) { errno = EFAULT; return -1; }
    if (resource < 0 || resource >= RLIM_NLIMITS) { errno = EINVAL; return -1; }
    *rlim = s_limits[resource];
    return 0;
}

static int is_enforceable(int resource) {
    return resource == RLIMIT_CPU || resource == RLIMIT_AS || resource == RLIMIT_DATA || resource == RLIMIT_CORE;
}

/* 強制できない資源への要求が、制限を課さないもの (現在の値、無制限、実際のスタックの大きさ) であるか */
static int is_harmless(int resource, rlim_t requested, rlim_t current) {
    if (resource == RLIMIT_STACK && requested == DEFAULT_STACK_LIMIT) return 1;
    return requested == current || (requested == RLIM_INFINITY && resource != RLIMIT_NOFILE);
}

/* 要求どおりに制限できるか調べる。できなければ errno を設定して -1 を返す */
int wzsh_check_rlimit(int resource, const struct rlimit *rlim) {
    if (!rlim) { errno = EFAULT; return -1; }
    if (resource < 0 || resource >= RLIM_NLIMITS || rlim->rlim_cur > rlim->rlim_max) {
        errno = EINVAL;
        return -1;
    }
    const struct rlimit *now = &s_limits[resource];
    if (rlim->rlim_max > now->rlim_max) {
        errno = EPERM;
        return -1;
    }
    if (!is_enforceable(resource) && (!is_harmless(resource, rlim->rlim_cur, now->rlim_cur) ||
                                      !is_harmless(resource, rlim->rlim_max, now->rlim_max))) {
        errno = ENOSYS;
        return -1;
    }
    return 0;
}

static void reset_cpu_watch(void) {
    rlim_t cur = s_limits[RLIMIT_CPU].rlim_cur;
    s_next_xcpu = cur == RLIM_INFINITY ? 0 : cpu_limit_ticks(cur);
    s_last_poll_tick = 0;
}

int wzsh_setrlimit(int resource, const struct rlimit *rlim) {
    if (wzsh_check_rlimit(resource, rlim) != 0) return -1;
    struct rlimit old = s_limits[resource];
    s_limits[resource] = *rlim;
    if (apply_self_job() != 0) {
        s_limits[resource] = old;
        errno = EPERM;
        return -1;
    }
    if (resource == RLIMIT_CPU) reset_cpu_watch();
    return 0;
}

/* --- CPU 時間の監視 --- */

/* CPU 時間の上限が設定されているか。実行ループの安全点から頻繁に呼ばれる */
int wzsh_limits_watching_cpu(void) {
    return s_next_xcpu != 0;
}

/* 自プロセスの CPU 時間を調べ、上限を超えていればシグナルを送る。以後は Linux と同じく 1 秒ごとに送り直す */
void wzsh_limits_poll_cpu(void) {
    ULONGLONG now = GetTickCount64();
    if (!s_next_xcpu || now == s_last_poll_tick) return;
    s_last_poll_tick = now;
    uint64_t used = process_cpu_ticks(GetCurrentProcess());
    uint64_t hard = cpu_limit_ticks(s_limits[RLIMIT_CPU].rlim_max);
    if (hard && used >= hard) wzsh_kill((pid_t)g_my_pid, SIGKILL);
    if (used < s_next_xcpu) return;
    s_next_xcpu = used + TICKS_PER_SEC;
    wzsh_post_signal_to_self(SIGXCPU);
}

/* SIGXCPU の扱いが変わったときに、OS 側の上限を合わせ直す */
void wzsh_limits_on_xcpu_action(void) {
    if (s_next_xcpu) apply_self_job();
}

/* --- 子プロセスへの継承 --- */

/* fork した子の初期化。親の Job からは外れているため、上限があれば作り直す */
void wzsh_limits_init_forked_child(void) {
    s_self_job = NULL;
    reset_cpu_watch();
    if (apply_self_job() != 0) {
        /* 制限の無いまま走らせると、利用者の指定が黙って無効になる */
        g_NtTerminateProcess(GetCurrentProcess(), 128 + SIGKILL);
    }
}

/*
 * 外部プログラムの Job へ適用する上限を、Broker への要求に書き込む。
 * 相手が win-zsh 自身ならソフト側の上限は相手が自分で適用するため、緩められないハード側だけを渡す。
 */
void wzsh_limits_fill_spawn(wzsh_broker_req_hdr_t *hdr, int is_self) {
    const struct rlimit *cpu = &s_limits[RLIMIT_CPU], *as = &s_limits[RLIMIT_AS], *data = &s_limits[RLIMIT_DATA];
    rlim_t cpu_limit = is_self ? cpu->rlim_max : cpu->rlim_cur;
    if (cpu_limit != RLIM_INFINITY) hdr->cpu_limit_100ns = cpu_limit_ticks(cpu_limit);
    hdr->memory_limit = is_self ? memory_limit(as->rlim_max, data->rlim_max)
                                : memory_limit(as->rlim_cur, data->rlim_cur);
    DWORD priority = GetPriorityClass(GetCurrentProcess());
    if (priority == IDLE_PRIORITY_CLASS || priority == BELOW_NORMAL_PRIORITY_CLASS) hdr->priority_class = priority;
}

/* exec 先の win-zsh が引き継げるよう、現在の上限をスロットへ書き出す (ロック保持前提) */
void wzsh_limits_export(wzsh_proc_slot_t *slot) {
    memcpy(slot->rlimits, s_limits, sizeof(s_limits));
}

/* 自分から起動するプロセスが、起動時に課された Job の上限から抜け出せないか (wzsh_limits_fill_spawn を参照) */
int wzsh_limits_are_inescapable(void) {
    return s_limits[RLIMIT_CPU].rlim_max != RLIM_INFINITY || s_limits[RLIMIT_AS].rlim_max != RLIM_INFINITY ||
           s_limits[RLIMIT_DATA].rlim_max != RLIM_INFINITY;
}

/* exec 元の win-zsh がスロットへ書いた上限を引き継ぐ */
void wzsh_limits_adopt(const wzsh_proc_slot_t *slot) {
    memcpy(s_limits, slot->rlimits, sizeof(s_limits));
    reset_cpu_watch();
    if (apply_self_job() != 0) {
        fprintf(stderr, "win-zsh: failed to apply inherited resource limits\n");
        ExitProcess(1);
    }
}

/*
 * 外部プログラムの終了を待つ。CPU 時間の上限があれば、使った時間 (ユーザー + カーネル) を調べながら待ち、
 * 超えたら終了させる。job があれば、その中の全プロセスの合計で判定する (`env` を挟んだ起動。shim_long_cwd.c)。
 * 上限を超えて終わった場合は対応するシグナル番号を、それ以外は 0 を返す。
 */
int wzsh_limits_wait_child(HANDLE child, HANDLE job, uint64_t limit) {
    if (!limit) {
        wzsh_broker_wait_child(child);
        return 0;
    }
    int sig = s_limits[RLIMIT_CPU].rlim_cur >= s_limits[RLIMIT_CPU].rlim_max ? SIGKILL : SIGXCPU;
    DWORD cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    for (;;) {
        uint64_t used = job ? job_cpu_ticks(job) : process_cpu_ticks(child);
        if (used >= limit) break;
        if (g_shm->broker_wanted) wzsh_broker_answer_request();
        /* 全ての CPU を使い続けても上限を大きく超えない間隔で調べる */
        uint64_t wait_ms = (limit - used) / 10000 / (cpus ? cpus : 1);
        if (WaitForSingleObject(child, wait_ms < 10 ? 10 : wait_ms > 1000 ? 1000 : (DWORD)wait_ms) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(child, &code);
            return code == STATUS_QUOTA_EXCEEDED_CODE || (job && job_cpu_ticks(job) >= limit) ? sig : 0;
        }
    }
    BOOL ended = job ? TerminateJobObject(job, STATUS_QUOTA_EXCEEDED_CODE)
                     : TerminateProcess(child, STATUS_QUOTA_EXCEEDED_CODE);
    if (!ended) return 0;
    WaitForSingleObject(child, INFINITE);
    return sig;
}

/* --- 優先度 --- */

int g_priority_lowered;
static int s_nice;

/* nice 値に対応する優先度クラス。境界は Cygwin に合わせ、1〜4 も下げる指定として扱う */
static DWORD priority_class_of(int nice_value) {
    if (nice_value <= 0) return NORMAL_PRIORITY_CLASS;
    return nice_value < 10 ? BELOW_NORMAL_PRIORITY_CLASS : IDLE_PRIORITY_CLASS;
}

/* 起動元から受け継いだ優先度クラスを nice 値へ読み替える */
void wzsh_priority_init(void) {
    DWORD priority = GetPriorityClass(GetCurrentProcess());
    s_nice = priority == IDLE_PRIORITY_CLASS ? 10 : priority == BELOW_NORMAL_PRIORITY_CLASS ? 5 : 0;
    g_priority_lowered = s_nice > 0;
}

int wzsh_nice(int inc) {
    if (inc < 0) {
        errno = EPERM;
        return -1;
    }
    int wanted = inc > 19 - s_nice ? 19 : s_nice + inc;
    if (wanted != s_nice && !SetPriorityClass(GetCurrentProcess(), priority_class_of(wanted))) {
        errno = EPERM;
        return -1;
    }
    s_nice = wanted;
    g_priority_lowered = s_nice > 0;
    return s_nice;
}

/*
 * 共有ロックの保持中だけスレッドの優先度を上げ下げする。
 * 優先度を下げたプロセスがロックを握ったまま後回しにされると、セッション全体が待たされるためである。
 */
void wzsh_priority_boost(int on) {
    if (g_priority_lowered) {
        SetThreadPriority(GetCurrentThread(), on ? THREAD_PRIORITY_TIME_CRITICAL : THREAD_PRIORITY_NORMAL);
    }
}
