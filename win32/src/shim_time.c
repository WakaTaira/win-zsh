/*
 * shim_time.c - localtime / mktime / strftime
 *
 * msvcrt の時刻関数は初回に _tzset() を呼び、その中で NLS のデータ領域を参照する。この領域は
 * RtlCloneUserProcess の子に引き継がれないため、fork した子で最初に呼ぶとアクセス違反で落ちる。
 * そこでシステムのタイムゾーンを起動時に一度だけ読み取り、以後の計算はすべて自前で行う。
 *
 * 制約: 過去の規則変更は持たず、常に現在の規則で計算する (msvcrt と同じ)。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"

/* 「month 月の week 番目 (5 = 最終) の wday 曜日、0 時から seconds 秒後」 */
typedef struct {
    int month, week, wday;
    long seconds;
} transition_t;

typedef struct {
    char std_name[16], dst_name[16];
    long std_offset, dst_offset; /* UTC からの秒数 (東が正) */
    int has_dst;
    transition_t dst_start, dst_end;
} zone_t;

static zone_t s_system_zone = { "UTC", "", 0, 0, 0, {0}, {0} };

/* IANA 名と Windows のタイムゾーン名を POSIX TZ 文字列へ対応付ける */
static const struct {
    const char *iana;
    const wchar_t *windows;
    const char *posix;
} s_known_zones[] = {
    { "Asia/Tokyo", L"Tokyo Standard Time", "JST-9" },
    { "Asia/Seoul", L"Korea Standard Time", "KST-9" },
    { "Asia/Shanghai", L"China Standard Time", "CST-8" },
    { "Asia/Taipei", L"Taipei Standard Time", "CST-8" },
    { "Asia/Hong_Kong", NULL, "HKT-8" },
    { "Asia/Singapore", L"Singapore Standard Time", "<+08>-8" },
    { "Asia/Bangkok", L"SE Asia Standard Time", "<+07>-7" },
    { "Asia/Jakarta", NULL, "WIB-7" },
    { "Asia/Kolkata", L"India Standard Time", "IST-5:30" },
    { "Asia/Dubai", L"Arabian Standard Time", "<+04>-4" },
    { "Europe/Moscow", L"Russian Standard Time", "MSK-3" },
    { "Europe/Istanbul", L"Turkey Standard Time", "<+03>-3" },
    { "Europe/Athens", L"GTB Standard Time", "EET-2EEST,M3.5.0/3,M10.5.0/4" },
    { "Europe/Helsinki", L"FLE Standard Time", "EET-2EEST,M3.5.0/3,M10.5.0/4" },
    { "Europe/Kiev", NULL, "EET-2EEST,M3.5.0/3,M10.5.0/4" },
    { "Europe/Berlin", L"W. Europe Standard Time", "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Paris", L"Romance Standard Time", "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Warsaw", L"Central European Standard Time", "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Budapest", L"Central Europe Standard Time", "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Rome", NULL, "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Madrid", NULL, "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Amsterdam", NULL, "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Zurich", NULL, "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/Stockholm", NULL, "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Europe/London", L"GMT Standard Time", "GMT0BST,M3.5.0/1,M10.5.0" },
    { "Europe/Dublin", NULL, "GMT0IST,M3.5.0/1,M10.5.0" },
    { "Europe/Lisbon", NULL, "WET0WEST,M3.5.0/1,M10.5.0" },
    { "America/New_York", L"Eastern Standard Time", "EST5EDT,M3.2.0,M11.1.0" },
    { "America/Toronto", NULL, "EST5EDT,M3.2.0,M11.1.0" },
    { "America/Chicago", L"Central Standard Time", "CST6CDT,M3.2.0,M11.1.0" },
    { "America/Denver", L"Mountain Standard Time", "MST7MDT,M3.2.0,M11.1.0" },
    { "America/Phoenix", L"US Mountain Standard Time", "MST7" },
    { "America/Los_Angeles", L"Pacific Standard Time", "PST8PDT,M3.2.0,M11.1.0" },
    { "America/Vancouver", NULL, "PST8PDT,M3.2.0,M11.1.0" },
    { "America/Anchorage", L"Alaskan Standard Time", "AKST9AKDT,M3.2.0,M11.1.0" },
    { "Pacific/Honolulu", L"Hawaiian Standard Time", "HST10" },
    { "America/Sao_Paulo", L"E. South America Standard Time", "<-03>3" },
    { "Australia/Sydney", L"AUS Eastern Standard Time", "AEST-10AEDT,M10.1.0,M4.1.0/3" },
    { "Australia/Melbourne", NULL, "AEST-10AEDT,M10.1.0,M4.1.0/3" },
    { "Australia/Brisbane", L"E. Australia Standard Time", "AEST-10" },
    { "Australia/Perth", L"W. Australia Standard Time", "AWST-8" },
    { "Pacific/Auckland", L"New Zealand Standard Time", "NZST-12NZDT,M9.5.0,M4.1.0/3" },
    { "UTC", L"UTC", "UTC0" },
    { "Etc/UTC", NULL, "UTC0" },
    { "GMT", NULL, "GMT0" },
    { "Japan", NULL, "JST-9" },
};

/* --- POSIX TZ 文字列の解釈 --- */

static const char *parse_zone_name(const char *p, char *out, size_t cap) {
    size_t n = 0;
    int quoted = *p == '<';
    if (quoted) p++;
    while (*p && (quoted ? *p != '>' : isalpha((unsigned char)*p))) {
        if (n + 1 < cap) out[n++] = *p;
        p++;
    }
    out[n] = '\0';
    if (quoted && *p == '>') p++;
    return n >= 3 ? p : NULL;
}

/* [+-]hh[:mm[:ss]] を秒にする */
static const char *parse_hms(const char *p, long *seconds) {
    long unit = 3600, total = 0;
    int sign = *p == '-' ? -1 : 1;
    if (*p == '-' || *p == '+') p++;
    if (!isdigit((unsigned char)*p)) return NULL;
    for (; unit >= 1; unit /= 60) {
        char *end;
        total += strtol(p, &end, 10) * unit;
        p = end;
        if (*p != ':') break;
        p++;
    }
    *seconds = sign * total;
    return p;
}

static const char *parse_transition(const char *p, transition_t *t) {
    int used = 0;
    if (sscanf(p, ",M%d.%d.%d%n", &t->month, &t->week, &t->wday, &used) != 3) return NULL;
    p += used;
    t->seconds = 2 * 3600;
    return *p == '/' ? parse_hms(p + 1, &t->seconds) : p;
}

static int parse_posix_zone(const char *p, zone_t *z) {
    long west;
    ZeroMemory(z, sizeof(*z));
    if (!(p = parse_zone_name(p, z->std_name, sizeof(z->std_name)))) return 0;
    if (!(p = parse_hms(p, &west))) return 0;
    z->std_offset = -west;
    if (!*p) return 1;

    if (!(p = parse_zone_name(p, z->dst_name, sizeof(z->dst_name)))) return 0;
    z->has_dst = 1;
    z->dst_offset = z->std_offset + 3600;
    if (*p && *p != ',') {
        if (!(p = parse_hms(p, &west))) return 0;
        z->dst_offset = -west;
    }
    if (!*p) p = ",M3.2.0,M11.1.0";
    return (p = parse_transition(p, &z->dst_start)) && parse_transition(p, &z->dst_end);
}

/* --- システムのタイムゾーン --- */

static void name_from_offset(long offset, char *out, size_t cap) {
    long a = labs(offset) / 60;
    snprintf(out, cap, a % 60 ? "%c%02ld%02ld" : "%c%02ld", offset < 0 ? '-' : '+', a / 60, a % 60);
}

static transition_t transition_from_systemtime(const SYSTEMTIME *st) {
    transition_t t = { st->wMonth, st->wDay, st->wDayOfWeek, st->wHour * 3600L + st->wMinute * 60L };
    return t;
}

void wzsh_time_init(void) {
    DYNAMIC_TIME_ZONE_INFORMATION info;
    if (GetDynamicTimeZoneInformation(&info) == TIME_ZONE_ID_INVALID) return;
    for (size_t i = 0; i < sizeof(s_known_zones) / sizeof(s_known_zones[0]); i++) {
        if (s_known_zones[i].windows && wcscmp(s_known_zones[i].windows, info.TimeZoneKeyName) == 0) {
            parse_posix_zone(s_known_zones[i].posix, &s_system_zone);
            /* 利用者が夏時間の自動調整を切っている場合は、それに従う */
            if (info.DynamicDaylightTimeDisabled) s_system_zone.has_dst = 0;
            return;
        }
    }
    zone_t *z = &s_system_zone;
    z->std_offset = -(info.Bias + info.StandardBias) * 60;
    z->dst_offset = -(info.Bias + info.DaylightBias) * 60;
    z->has_dst = info.StandardDate.wMonth != 0 && !info.DynamicDaylightTimeDisabled;
    z->dst_start = transition_from_systemtime(&info.DaylightDate);
    z->dst_end = transition_from_systemtime(&info.StandardDate);
    name_from_offset(z->std_offset, z->std_name, sizeof(z->std_name));
    name_from_offset(z->dst_offset, z->dst_name, sizeof(z->dst_name));
}

static const zone_t *current_zone(void) {
    static char cached_name[128];
    static zone_t cached;
    const char *tz = wzsh_getenv("TZ");
    if (!tz || !*tz) return &s_system_zone;
    if (*tz == ':') tz++;
    if (strncmp(tz, cached_name, sizeof(cached_name) - 1) == 0) return &cached;

    snprintf(cached_name, sizeof(cached_name), "%s", tz);
    for (size_t i = 0; i < sizeof(s_known_zones) / sizeof(s_known_zones[0]); i++) {
        if (strcmp(s_known_zones[i].iana, tz) == 0) tz = s_known_zones[i].posix;
    }
    /* 解釈できない指定は、POSIX の慣例どおり UTC とみなす */
    if (!parse_posix_zone(tz, &cached)) parse_posix_zone("UTC0", &cached);
    return &cached;
}

/* --- 暦の計算 --- */

/* 1970-01-01 からの日数 (Howard Hinnant の days_from_civil) */
static int64_t days_from_civil(int64_t y, int month, int day) {
    y -= month <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static int64_t floor_div(int64_t a, int64_t b) {
    return a / b - (a % b < 0);
}

static void civil_from_seconds(int64_t t, struct tm *tm) {
    int64_t days = floor_div(t, 86400), rest = t - days * 86400;
    int64_t z = days + 719468, era = floor_div(z, 146097), doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int month = (int)(mp < 10 ? mp + 3 : mp - 9);
    int64_t year = yoe + era * 400 + (month <= 2);

    tm->tm_sec = (int)(rest % 60);
    tm->tm_min = (int)(rest / 60 % 60);
    tm->tm_hour = (int)(rest / 3600);
    tm->tm_mday = (int)(doy - (153 * mp + 2) / 5 + 1);
    tm->tm_mon = month - 1;
    tm->tm_year = (int)(year - 1900);
    tm->tm_wday = (int)(((days + 4) % 7 + 7) % 7);
    tm->tm_yday = (int)(days - days_from_civil(year, 1, 1));
}

/* year 年の切り替わり時刻を、現地時刻のままの秒数で返す */
static int64_t transition_seconds(int64_t year, const transition_t *t) {
    int64_t first = days_from_civil(year, t->month, 1);
    int wday = (int)(((first + 4) % 7 + 7) % 7);
    int64_t day = first + (t->wday - wday + 7) % 7 + (t->week - 1) * 7;
    int64_t next_month = t->month == 12 ? days_from_civil(year + 1, 1, 1) : days_from_civil(year, t->month + 1, 1);
    if (day >= next_month) day -= 7;
    return day * 86400 + t->seconds;
}

static int is_dst_at(const zone_t *z, int64_t t) {
    if (!z->has_dst) return 0;
    struct tm local;
    civil_from_seconds(t + z->std_offset, &local);
    int64_t start = transition_seconds(local.tm_year + 1900LL, &z->dst_start) - z->std_offset;
    int64_t end = transition_seconds(local.tm_year + 1900LL, &z->dst_end) - z->dst_offset;
    return start < end ? (t >= start && t < end) : (t >= start || t < end);
}

struct tm *wzsh_localtime(const time_t *t) {
    static struct tm result;
    const zone_t *z = current_zone();
    int dst = is_dst_at(z, *t);
    civil_from_seconds(*t + (dst ? z->dst_offset : z->std_offset), &result);
    result.tm_isdst = dst;
    return &result;
}

time_t wzsh_mktime(struct tm *tm) {
    const zone_t *z = current_zone();
    int64_t months = tm->tm_year * 12LL + tm->tm_mon;
    int64_t year = floor_div(months, 12);
    int64_t civil = (days_from_civil(year + 1900, (int)(months - year * 12) + 1, 1) + tm->tm_mday - 1) * 86400
                    + tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec;
    time_t t = civil - z->std_offset;
    if (z->has_dst && (tm->tm_isdst > 0 || (tm->tm_isdst < 0 && is_dst_at(z, civil - z->dst_offset)))) {
        t = civil - z->dst_offset;
    }
    *tm = *wzsh_localtime(&t);
    return t;
}

time_t wzsh_timelocal(struct tm *tm) {
    return wzsh_mktime(tm);
}

/* --- strftime (C ロケール) --- */

static const char *const s_wdays[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const s_months[] = { "January", "February", "March", "April", "May", "June", "July",
                                        "August", "September", "October", "November", "December" };

static const char *name_at(const char *const *names, int count, int i) {
    return i >= 0 && i < count ? names[i] : "?";
}

/* ISO 8601 の週番号。年をまたぐ場合に備え、週の属する年も返す */
static int iso_week(const struct tm *tm, int *iso_year) {
    int year = tm->tm_year + 1900;
    int wday = (tm->tm_wday + 6) % 7;
    int week = (tm->tm_yday - wday + 10) / 7;
    if (week < 1) {
        int64_t prev_days = days_from_civil(year, 1, 1) - days_from_civil(year - 1, 1, 1);
        year--;
        week = (int)((tm->tm_yday + prev_days - wday + 10) / 7);
    } else if (week == 53) {
        int64_t days = days_from_civil(year + 1, 1, 1) - days_from_civil(year, 1, 1);
        if (tm->tm_yday - wday + 3 >= days) {
            year++;
            week = 1;
        }
    }
    *iso_year = year;
    return week;
}

/* 複数の指定子の組み合わせで表せるもの */
static const char *composite_format(char spec) {
    switch (spec) {
    case 'c': return "%a %b %e %H:%M:%S %Y";
    case 'D':
    case 'x': return "%m/%d/%y";
    case 'F': return "%Y-%m-%d";
    case 'r': return "%I:%M:%S %p";
    case 'R': return "%H:%M";
    case 'T':
    case 'X': return "%H:%M:%S";
    default: return NULL;
    }
}

static int format_piece(char *out, size_t cap, char spec, const struct tm *tm) {
    const zone_t *z = current_zone();
    int h12 = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12;
    int year = tm->tm_year + 1900, iso_year;
    long offset = tm->tm_isdst > 0 ? z->dst_offset : z->std_offset;

    switch (spec) {
    case '%': return snprintf(out, cap, "%%");
    case 'n': return snprintf(out, cap, "\n");
    case 't': return snprintf(out, cap, "\t");
    case 'a': return snprintf(out, cap, "%.3s", name_at(s_wdays, 7, tm->tm_wday));
    case 'A': return snprintf(out, cap, "%s", name_at(s_wdays, 7, tm->tm_wday));
    case 'b':
    case 'h': return snprintf(out, cap, "%.3s", name_at(s_months, 12, tm->tm_mon));
    case 'B': return snprintf(out, cap, "%s", name_at(s_months, 12, tm->tm_mon));
    case 'C': return snprintf(out, cap, "%02d", year / 100);
    case 'd': return snprintf(out, cap, "%02d", tm->tm_mday);
    case 'e': return snprintf(out, cap, "%2d", tm->tm_mday);
    case 'g': iso_week(tm, &iso_year); return snprintf(out, cap, "%02d", iso_year % 100);
    case 'G': iso_week(tm, &iso_year); return snprintf(out, cap, "%d", iso_year);
    case 'H': return snprintf(out, cap, "%02d", tm->tm_hour);
    case 'I': return snprintf(out, cap, "%02d", h12);
    case 'j': return snprintf(out, cap, "%03d", tm->tm_yday + 1);
    case 'k': return snprintf(out, cap, "%2d", tm->tm_hour);
    case 'l': return snprintf(out, cap, "%2d", h12);
    case 'm': return snprintf(out, cap, "%02d", tm->tm_mon + 1);
    case 'M': return snprintf(out, cap, "%02d", tm->tm_min);
    case 'p': return snprintf(out, cap, "%s", tm->tm_hour >= 12 ? "PM" : "AM");
    case 'P': return snprintf(out, cap, "%s", tm->tm_hour >= 12 ? "pm" : "am");
    case 's': {
        struct tm copy = *tm;
        return snprintf(out, cap, "%lld", (long long)wzsh_mktime(&copy));
    }
    case 'S': return snprintf(out, cap, "%02d", tm->tm_sec);
    case 'u': return snprintf(out, cap, "%d", tm->tm_wday ? tm->tm_wday : 7);
    case 'U': return snprintf(out, cap, "%02d", (tm->tm_yday + 7 - tm->tm_wday) / 7);
    case 'V': return snprintf(out, cap, "%02d", iso_week(tm, &iso_year));
    case 'w': return snprintf(out, cap, "%d", tm->tm_wday);
    case 'W': return snprintf(out, cap, "%02d", (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7);
    case 'y': return snprintf(out, cap, "%02d", ((year % 100) + 100) % 100);
    case 'Y': return snprintf(out, cap, "%d", year);
    case 'z': {
        long minutes = labs(offset) / 60;
        return snprintf(out, cap, "%c%02ld%02ld", offset < 0 ? '-' : '+', minutes / 60, minutes % 60);
    }
    case 'Z': return snprintf(out, cap, "%s", tm->tm_isdst > 0 ? z->dst_name : z->std_name);
    default: return snprintf(out, cap, "%%%c", spec);
    }
}

size_t wzsh_strftime(char *s, size_t max, const char *format, const struct tm *tm) {
    size_t pos = 0;
    if (!s || max == 0 || !format || !tm) return 0;
    for (const char *f = format; *f; f++) {
        char piece[128];
        int len = 1;
        piece[0] = *f;
        piece[1] = '\0';
        if (*f == '%' && f[1]) {
            f++;
            if ((*f == 'E' || *f == 'O') && f[1]) f++; /* POSIX の修飾子は C ロケールでは意味を持たない */
            const char *composite = composite_format(*f);
            len = composite ? (int)wzsh_strftime(piece, sizeof(piece), composite, tm)
                            : format_piece(piece, sizeof(piece), *f, tm);
        }
        if (len < 0 || pos + (size_t)len >= max) return 0;
        memcpy(s + pos, piece, (size_t)len);
        pos += (size_t)len;
    }
    s[pos] = '\0';
    return pos;
}

/* --- 時計 --- */

/*
 * 高分解能カウンタを 100ns 単位で返す。
 * QueryPerformanceCounter と GetSystemTimePreciseAsFileTime は、VBS / Hyper-V 環境では fork した子に
 * 写らないページ (HypervisorSharedUserVa) を参照して落ちるため、システムコールで取得する。
 */
static uint64_t monotonic_100ns(void) {
    LARGE_INTEGER count, freq;
    if (g_NtQueryPerformanceCounter(&count, &freq) < 0 || freq.QuadPart <= 0) return GetTickCount64() * 10000ULL;
    uint64_t c = (uint64_t)count.QuadPart, f = (uint64_t)freq.QuadPart;
    return c / f * 10000000ULL + c % f * 10000000ULL / f;
}

/*
 * 現在時刻を UNIX エポックからの 100ns 単位で返す。
 * fork した子でも安全な GetSystemTimeAsFileTime はタイマ割り込みごと (最大約 15.6ms) にしか進まないため、
 * その間を高分解能カウンタで補う。補った値が 1 刻みの範囲を外れたら (時刻合わせなど) 基準を取り直す。
 */
static uint64_t realtime_100ns(void) {
    const uint64_t EPOCH_DIFF = 116444736000000000ULL, MAX_TICK = 160000ULL;
    static uint64_t s_offset;       /* 時刻 - カウンタ */
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t coarse = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - EPOCH_DIFF;
    uint64_t counter = monotonic_100ns();
    uint64_t now = counter + s_offset;
    if (now < coarse || now - coarse > MAX_TICK) {
        s_offset = coarse - counter;
        now = coarse;
    }
    return now;
}

int wzsh_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (tv) {
        uint64_t us = realtime_100ns() / 10ULL;
        tv->tv_sec = (long)(us / 1000000ULL);
        tv->tv_usec = (long)(us % 1000000ULL);
    }
    return 0;
}

int wzsh_clock_gettime(int clk_id, struct timespec *tp) {
    if (!tp) { errno = EFAULT; return -1; }
    uint64_t t = clk_id == CLOCK_MONOTONIC ? monotonic_100ns() : realtime_100ns();
    tp->tv_sec = (time_t)(t / 10000000ULL);
    tp->tv_nsec = (long)((t % 10000000ULL) * 100ULL);
    return 0;
}
