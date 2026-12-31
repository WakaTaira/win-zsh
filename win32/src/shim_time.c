/*
 * shim_time.c - localtime / mktime / strftime / nl_langinfo
 *
 * msvcrt の時刻関数は初回に _tzset() を呼び、その中で NLS のデータ領域を参照する。この領域は
 * RtlCloneUserProcess の子に引き継がれないため、fork した子で最初に呼ぶとアクセス違反で落ちる。
 * そこでシステムのタイムゾーンを起動時に一度だけ読み取り、以後の計算はすべて自前で行う。
 *
 * 制約: 過去の規則変更は持たず、常に現在の規則で計算する (msvcrt と同じ)。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"
#include "timezone_table.h"

/* 切り替えの日の指定方法。値は POSIX TZ 文字列の書式に対応する */
typedef enum {
    DAY_OF_MONTH_WEEK, /* Mm.w.d: month 月の week 番目 (5 = 最終) の day 曜日 */
    DAY_OF_YEAR,       /* n: 1 月 1 日を 0 とする通日 */
    DAY_WITHOUT_LEAP   /* Jn: 1 月 1 日を 1 とし、2 月 29 日を数えない通日 */
} day_rule_t;

/* その日の 0 時から seconds 秒後に切り替える。seconds は、負にも 24 時間以上にもなる */
typedef struct {
    day_rule_t rule;
    int month, week, day;
    long seconds;
} transition_t;

typedef struct {
    char std_name[16], dst_name[16];
    long std_offset, dst_offset; /* UTC からの秒数 (東が正) */
    int has_dst;
    transition_t dst_start, dst_end;
} zone_t;

static zone_t s_system_zone = { .std_name = "UTC" };

/* Windows のタイムゾーン名から、対応する代表の地域名を引く */
static const struct {
    const wchar_t *windows;
    const char *iana;
} s_windows_zones[] = {
    { L"Tokyo Standard Time", "Asia/Tokyo" },
    { L"Korea Standard Time", "Asia/Seoul" },
    { L"China Standard Time", "Asia/Shanghai" },
    { L"Taipei Standard Time", "Asia/Taipei" },
    { L"Singapore Standard Time", "Asia/Singapore" },
    { L"SE Asia Standard Time", "Asia/Bangkok" },
    { L"India Standard Time", "Asia/Kolkata" },
    { L"Arabian Standard Time", "Asia/Dubai" },
    { L"Russian Standard Time", "Europe/Moscow" },
    { L"Turkey Standard Time", "Europe/Istanbul" },
    { L"GTB Standard Time", "Europe/Athens" },
    { L"FLE Standard Time", "Europe/Helsinki" },
    { L"W. Europe Standard Time", "Europe/Berlin" },
    { L"Romance Standard Time", "Europe/Paris" },
    { L"Central European Standard Time", "Europe/Warsaw" },
    { L"Central Europe Standard Time", "Europe/Budapest" },
    { L"GMT Standard Time", "Europe/London" },
    { L"Eastern Standard Time", "America/New_York" },
    { L"Central Standard Time", "America/Chicago" },
    { L"Mountain Standard Time", "America/Denver" },
    { L"US Mountain Standard Time", "America/Phoenix" },
    { L"Pacific Standard Time", "America/Los_Angeles" },
    { L"Alaskan Standard Time", "America/Anchorage" },
    { L"Hawaiian Standard Time", "Pacific/Honolulu" },
    { L"E. South America Standard Time", "America/Sao_Paulo" },
    { L"AUS Eastern Standard Time", "Australia/Sydney" },
    { L"E. Australia Standard Time", "Australia/Brisbane" },
    { L"W. Australia Standard Time", "Australia/Perth" },
    { L"New Zealand Standard Time", "Pacific/Auckland" },
    { L"UTC", "UTC" },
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

static const char *parse_int(const char *p, int min, int max, int *out) {
    char *end;
    if (!isdigit((unsigned char)*p)) return NULL;
    long value = strtol(p, &end, 10);
    if (value < min || value > max) return NULL;
    *out = (int)value;
    return end;
}

static const char *parse_month_week_day(const char *p, transition_t *t) {
    if (!(p = parse_int(p, 1, 12, &t->month)) || *p++ != '.') return NULL;
    if (!(p = parse_int(p, 1, 5, &t->week)) || *p++ != '.') return NULL;
    return parse_int(p, 0, 6, &t->day);
}

static const char *parse_transition(const char *p, transition_t *t) {
    if (*p++ != ',') return NULL;
    if (*p == 'M') {
        t->rule = DAY_OF_MONTH_WEEK;
        p = parse_month_week_day(p + 1, t);
    } else if (*p == 'J') {
        t->rule = DAY_WITHOUT_LEAP;
        p = parse_int(p + 1, 1, 365, &t->day);
    } else {
        t->rule = DAY_OF_YEAR;
        p = parse_int(p, 0, 365, &t->day);
    }
    t->seconds = 2 * 3600;
    return p && *p == '/' ? parse_hms(p + 1, &t->seconds) : p;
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

/* --- 地域名と、システムのタイムゾーン --- */

/* 地域名の規則を返す。表に無ければ NULL */
static const char *find_zone_rule(const char *name) {
    size_t low = 0, high = sizeof(s_timezones) / sizeof(s_timezones[0]);
    while (low < high) {
        size_t mid = (low + high) / 2;
        int order = strcmp(name, s_timezones[mid].name);
        if (order == 0) return s_timezones[mid].rule;
        if (order < 0) high = mid;
        else low = mid + 1;
    }
    return NULL;
}

static const char *find_windows_zone_rule(const wchar_t *name) {
    for (size_t i = 0; i < sizeof(s_windows_zones) / sizeof(s_windows_zones[0]); i++) {
        if (wcscmp(s_windows_zones[i].windows, name) == 0) return find_zone_rule(s_windows_zones[i].iana);
    }
    return NULL;
}

static void name_from_offset(long offset, char *out, size_t cap) {
    long a = labs(offset) / 60;
    snprintf(out, cap, a % 60 ? "%c%02ld%02ld" : "%c%02ld", offset < 0 ? '-' : '+', a / 60, a % 60);
}

static transition_t transition_from_systemtime(const SYSTEMTIME *st) {
    transition_t t = { DAY_OF_MONTH_WEEK, st->wMonth, st->wDay, st->wDayOfWeek, st->wHour * 3600L + st->wMinute * 60L };
    return t;
}

void wzsh_time_init(void) {
    DYNAMIC_TIME_ZONE_INFORMATION info;
    if (GetDynamicTimeZoneInformation(&info) == TIME_ZONE_ID_INVALID) return;
    const char *rule = find_windows_zone_rule(info.TimeZoneKeyName);
    if (rule && parse_posix_zone(rule, &s_system_zone)) {
        /* 利用者が夏時間の自動調整を切っている場合は、それに従う */
        if (info.DynamicDaylightTimeDisabled) s_system_zone.has_dst = 0;
        return;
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
    if (!tz) return &s_system_zone;
    if (*tz == ':') tz++;
    if (!*tz) tz = "UTC"; /* 空の指定は、glibc と同じく UTC とする */
    if (strncmp(tz, cached_name, sizeof(cached_name) - 1) == 0) return &cached;

    snprintf(cached_name, sizeof(cached_name), "%s", tz);
    const char *rule = find_zone_rule(tz);
    /* 解釈できない指定は、POSIX の慣例どおり UTC とみなす */
    if (!parse_posix_zone(rule ? rule : tz, &cached)) parse_posix_zone("UTC0", &cached);
    return &cached;
}

/* --- 暦の計算 --- */

/* 1970-01-01 からの日数 (Howard Hinnant の days_from_civil) */
int64_t wzsh_days_from_civil(int64_t y, int month, int day) {
    y -= month <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static int64_t floor_div(int64_t a, int64_t b) {
    return a / b - (a % b < 0);
}

/* 年が tm_year に収まらなければ 0 を返す */
static int civil_from_seconds(int64_t t, struct tm *tm) {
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
    tm->tm_yday = (int)(days - wzsh_days_from_civil(year, 1, 1));
    return year - 1900 == tm->tm_year;
}

static int64_t day_in_month(int64_t year, const transition_t *t) {
    int64_t first = wzsh_days_from_civil(year, t->month, 1);
    int wday = (int)(((first + 4) % 7 + 7) % 7);
    int64_t day = first + (t->day - wday + 7) % 7 + (t->week - 1) * 7;
    int64_t next_month = t->month == 12 ? wzsh_days_from_civil(year + 1, 1, 1) : wzsh_days_from_civil(year, t->month + 1, 1);
    return day >= next_month ? day - 7 : day;
}

static int64_t transition_day(int64_t year, const transition_t *t) {
    int64_t new_year = wzsh_days_from_civil(year, 1, 1);
    int is_leap = wzsh_days_from_civil(year + 1, 1, 1) - new_year == 366;
    switch (t->rule) {
    case DAY_OF_YEAR: return new_year + t->day;
    case DAY_WITHOUT_LEAP: return new_year + t->day - 1 + (is_leap && t->day >= 60);
    default: return day_in_month(year, t);
    }
}

/* year 年の切り替わり時刻を、現地時刻のままの秒数で返す */
static int64_t transition_seconds(int64_t year, const transition_t *t) {
    return transition_day(year, t) * 86400 + t->seconds;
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
    const int64_t LIMIT = 100000000000000000LL; /* tm_year に収まる範囲 (約 6.8e16 秒) より広く、計算が桁あふれしない値 */
    if (*t <= LIMIT && *t >= -LIMIT) {
        const zone_t *z = current_zone();
        int dst = is_dst_at(z, *t);
        if (civil_from_seconds(*t + (dst ? z->dst_offset : z->std_offset), &result)) {
            result.tm_isdst = dst;
            return &result;
        }
    }
    errno = EOVERFLOW;
    return NULL;
}

/*
 * 夏時間かどうかの指定が無い現地時刻に使う時差を返す。戻す切り替えで 2 回ある時刻は、先の方とする。
 * 夏時間の時差が標準時より小さい地域 (Europe/Dublin) もあるため、時差の大きい方から試す。
 */
static long guess_offset(const zone_t *z, int64_t civil) {
    int larger_is_dst = z->dst_offset > z->std_offset;
    long larger = larger_is_dst ? z->dst_offset : z->std_offset;
    long smaller = larger_is_dst ? z->std_offset : z->dst_offset;
    return is_dst_at(z, civil - larger) == larger_is_dst ? larger : smaller;
}

/* C ライブラリの gmtime は、1970 年より前に対して NULL を返す */
struct tm *wzsh_gmtime(const time_t *t) {
    static struct tm result;
    civil_from_seconds(*t, &result);
    result.tm_isdst = 0;
    return &result;
}

time_t wzsh_mktime(struct tm *tm) {
    const zone_t *z = current_zone();
    int64_t months = tm->tm_year * 12LL + tm->tm_mon;
    int64_t year = floor_div(months, 12);
    int64_t civil = (wzsh_days_from_civil(year + 1900, (int)(months - year * 12) + 1, 1) + tm->tm_mday - 1) * 86400
                    + tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec;
    long offset = z->std_offset;
    if (z->has_dst && tm->tm_isdst != 0) offset = tm->tm_isdst > 0 ? z->dst_offset : guess_offset(z, civil);
    time_t t = civil - offset;
    const struct tm *normalized = wzsh_localtime(&t);
    if (!normalized) return -1;
    *tm = *normalized;
    return t;
}

time_t wzsh_timelocal(struct tm *tm) {
    return wzsh_mktime(tm);
}

/* --- strftime と nl_langinfo (C ロケール) --- */

static const char *const s_wdays[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const s_months[] = { "January", "February", "March", "April", "May", "June", "July",
                                        "August", "September", "October", "November", "December" };
static const char *const s_abbreviated_wdays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const s_abbreviated_months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

static const char *name_at(const char *const *names, int count, int i) {
    return i >= 0 && i < count ? names[i] : "?";
}

/* ISO 8601 の週番号。年をまたぐ場合に備え、週の属する年も返す */
static int iso_week(const struct tm *tm, int *iso_year) {
    int year = tm->tm_year + 1900;
    int wday = (tm->tm_wday + 6) % 7;
    int week = (tm->tm_yday - wday + 10) / 7;
    if (week < 1) {
        int64_t prev_days = wzsh_days_from_civil(year, 1, 1) - wzsh_days_from_civil(year - 1, 1, 1);
        year--;
        week = (int)((tm->tm_yday + prev_days - wday + 10) / 7);
    } else if (week == 53) {
        int64_t days = wzsh_days_from_civil(year + 1, 1, 1) - wzsh_days_from_civil(year, 1, 1);
        if (tm->tm_yday - wday + 3 >= days) {
            year++;
            week = 1;
        }
    }
    *iso_year = year;
    return week;
}

/* 複数の指定子の組み合わせで表せるもの */
const char *wzsh_composite_time_format(char spec) {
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

/* 書き込み先。入りきらなくなったら failed を立てる */
typedef struct {
    char *s;
    size_t pos, max;
    int failed;
} output_t;

/* % と指定子の間に書かれた修飾 (glibc の拡張) */
typedef struct {
    char pad; /* '_'、'-'、'0'。指定が無ければ 0 */
    int width;
    int upper, change_case;
} modifiers_t;

typedef enum { KEEP_CASE, UPPER_CASE, LOWER_CASE } letter_case_t;

typedef struct {
    int64_t value;
    int digits;
    char pad;
} number_t;

static void put(output_t *out, char fill, int width, const char *text, size_t len) {
    size_t padding = width > 0 && (size_t)width > len ? (size_t)width - len : 0;
    size_t room = out->max - out->pos; /* 終端の分を含む */
    if (out->failed || len >= room || padding >= room - len) {
        out->failed = 1;
        return;
    }
    memset(out->s + out->pos, fill, padding);
    memcpy(out->s + out->pos + padding, text, len);
    out->pos += padding + len;
}

static void put_text(output_t *out, const modifiers_t *m, const char *text, letter_case_t letter_case) {
    size_t start = out->pos, len = strlen(text);
    put(out, m->pad == '0' ? '0' : ' ', m->width, text, len);
    if (out->failed) return;
    for (char *p = out->s + start; p < out->s + out->pos; p++) {
        if (letter_case == UPPER_CASE) *p = (char)toupper((unsigned char)*p);
        if (letter_case == LOWER_CASE) *p = (char)tolower((unsigned char)*p);
    }
}

/* 桁数の既定より広い幅の指定があれば、その幅まで詰める。'-' は、既定の桁数への詰めだけを省く */
static void put_number(output_t *out, const modifiers_t *m, number_t n) {
    char text[32], pad = m->pad ? m->pad : n.pad;
    int len = snprintf(text, sizeof(text), "%lld", (long long)n.value);
    int width = pad == '-' || m->width > n.digits ? m->width : n.digits;
    int sign = pad == '0' && n.value < 0; /* 0 で詰めるときは、符号を先に書く */
    if (sign) put(out, ' ', 0, "-", 1);
    put(out, pad == '0' ? '0' : ' ', width - sign, text + sign, (size_t)(len - sign));
}

/* 数値の指定子なら、値・既定の桁数・既定の詰め文字を n に入れて 1 を返す */
static int number_field(char spec, const struct tm *tm, number_t *n) {
    int h12 = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12;
    int64_t year = tm->tm_year + 1900LL;
    int iso_year;

    switch (spec) {
    case 'C': *n = (number_t){ floor_div(year, 100), 2, '0' }; return 1;
    case 'd': *n = (number_t){ tm->tm_mday, 2, '0' }; return 1;
    case 'e': *n = (number_t){ tm->tm_mday, 2, '_' }; return 1;
    case 'g': iso_week(tm, &iso_year); *n = (number_t){ (iso_year % 100 + 100) % 100, 2, '0' }; return 1;
    case 'G': iso_week(tm, &iso_year); *n = (number_t){ iso_year, 1, '0' }; return 1;
    case 'H': *n = (number_t){ tm->tm_hour, 2, '0' }; return 1;
    case 'I': *n = (number_t){ h12, 2, '0' }; return 1;
    case 'j': *n = (number_t){ tm->tm_yday + 1, 3, '0' }; return 1;
    case 'k': *n = (number_t){ tm->tm_hour, 2, '_' }; return 1;
    case 'l': *n = (number_t){ h12, 2, '_' }; return 1;
    case 'm': *n = (number_t){ tm->tm_mon + 1, 2, '0' }; return 1;
    case 'M': *n = (number_t){ tm->tm_min, 2, '0' }; return 1;
    case 's': {
        struct tm copy = *tm;
        *n = (number_t){ wzsh_mktime(&copy), 1, '0' };
        return 1;
    }
    case 'S': *n = (number_t){ tm->tm_sec, 2, '0' }; return 1;
    case 'u': *n = (number_t){ tm->tm_wday ? tm->tm_wday : 7, 1, '0' }; return 1;
    case 'U': *n = (number_t){ (tm->tm_yday + 7 - tm->tm_wday) / 7, 2, '0' }; return 1;
    case 'V': *n = (number_t){ iso_week(tm, &iso_year), 2, '0' }; return 1;
    case 'w': *n = (number_t){ tm->tm_wday, 1, '0' }; return 1;
    case 'W': *n = (number_t){ (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7, 2, '0' }; return 1;
    case 'y': *n = (number_t){ (year % 100 + 100) % 100, 2, '0' }; return 1;
    case 'Y': *n = (number_t){ year, 1, '0' }; return 1;
    default: return 0;
    }
}

static const char *text_field(char spec, const struct tm *tm) {
    const zone_t *z = current_zone();
    switch (spec) {
    case '%': return "%";
    case 'n': return "\n";
    case 't': return "\t";
    case 'a': return name_at(s_abbreviated_wdays, 7, tm->tm_wday);
    case 'A': return name_at(s_wdays, 7, tm->tm_wday);
    case 'b':
    case 'h': return name_at(s_abbreviated_months, 12, tm->tm_mon);
    case 'B': return name_at(s_months, 12, tm->tm_mon);
    case 'p':
    case 'P': return tm->tm_hour >= 12 ? "PM" : "AM";
    case 'Z': return tm->tm_isdst > 0 ? z->dst_name : z->std_name;
    default: return NULL;
    }
}

/* '#' は、名前を大文字に、もともと大文字の %p と %Z を小文字にする */
static letter_case_t text_case(char spec, const modifiers_t *m) {
    if (spec == 'P' || (m->change_case && (spec == 'p' || spec == 'Z'))) return LOWER_CASE;
    return m->upper || m->change_case ? UPPER_CASE : KEEP_CASE;
}

static void put_zone_offset(output_t *out, const modifiers_t *m, const struct tm *tm) {
    const zone_t *z = current_zone();
    long offset = tm->tm_isdst > 0 ? z->dst_offset : z->std_offset;
    long minutes = labs(offset) / 60;
    put_text(out, m, offset < 0 ? "-" : "+", KEEP_CASE);
    put_number(out, m, (number_t){ minutes / 60 * 100 + minutes % 60, 4, '0' });
}

/* 修飾を読み、指定子の位置を返す。E と O は C ロケールでは意味を持たないため、読み飛ばす */
static const char *read_modifiers(const char *f, modifiers_t *m) {
    ZeroMemory(m, sizeof(*m));
    for (; *f && strchr("_-0^#", *f); f++) {
        if (*f == '^') m->upper = 1;
        else if (*f == '#') m->change_case = 1;
        else m->pad = *f;
    }
    for (; isdigit((unsigned char)*f); f++) {
        if (m->width < 100000000) m->width = m->width * 10 + (*f - '0');
    }
    return (*f == 'E' || *f == 'O') && f[1] ? f + 1 : f;
}

/* 1 つの指定子を書く。知らない指定子なら 0 を返す */
static int put_field(output_t *out, const modifiers_t *m, char spec, const struct tm *tm) {
    char composed[128];
    number_t number;
    const char *text = wzsh_composite_time_format(spec);
    if (text) {
        wzsh_strftime(composed, sizeof(composed), text, tm);
        put_text(out, m, composed, m->upper ? UPPER_CASE : KEEP_CASE);
    } else if ((text = text_field(spec, tm))) {
        put_text(out, m, text, text_case(spec, m));
    } else if (number_field(spec, tm, &number)) {
        put_number(out, m, number);
    } else if (spec == 'z') {
        put_zone_offset(out, m, tm);
    } else {
        return 0;
    }
    return 1;
}

size_t wzsh_strftime(char *s, size_t max, const char *format, const struct tm *tm) {
    if (!s || max == 0 || !format || !tm) return 0;
    output_t out = { s, 0, max, 0 };
    for (const char *f = format; *f && !out.failed; f++) {
        const char *start = f;
        modifiers_t m;
        if (*f == '%') {
            f = read_modifiers(f + 1, &m);
            if (*f && put_field(&out, &m, *f, tm)) continue;
            if (!*f) f--;
        }
        put(&out, ' ', 0, start, (size_t)(f - start) + 1); /* 知らない指定は、そのまま書く */
    }
    if (out.failed) return 0;
    s[out.pos] = '\0';
    return out.pos;
}

/* 値は glibc の C.UTF-8 に合わせる。元号 (ERA など) と桁区切りは、glibc でも空である */
static const char *langinfo_text(nl_item item) {
    if (item >= DAY_1 && item <= DAY_7) return s_wdays[item - DAY_1];
    if (item >= ABDAY_1 && item <= ABDAY_7) return s_abbreviated_wdays[item - ABDAY_1];
    if (item >= MON_1 && item <= MON_12) return s_months[item - MON_1];
    if (item >= ABMON_1 && item <= ABMON_12) return s_abbreviated_months[item - ABMON_1];
    switch (item) {
    case CODESET: return wzsh_mb_cur_max() > 1 ? "UTF-8" : "ANSI_X3.4-1968";
    case D_T_FMT: return wzsh_composite_time_format('c');
    case D_FMT: return wzsh_composite_time_format('x');
    case T_FMT: return wzsh_composite_time_format('X');
    case T_FMT_AMPM: return wzsh_composite_time_format('r');
    case AM_STR: return "AM";
    case PM_STR: return "PM";
    case RADIXCHAR: return ".";
    case YESEXPR: return "^[yY]";
    case NOEXPR: return "^[nN]";
    case CRNCYSTR: return "-";
    default: return "";
    }
}

char *wzsh_nl_langinfo(nl_item item) {
    return (char *)(uintptr_t)langinfo_text(item);
}

/* --- 時計 --- */

/*
 * 高分解能カウンタを 100ns 単位で返す。
 * QueryPerformanceCounter と GetSystemTimePreciseAsFileTime は、VBS / Hyper-V 環境では fork した子に
 * 写らないページ (HypervisorSharedUserVa) を参照して落ちるため、システムコールで取得する。
 */
uint64_t wzsh_monotonic_100ns(void) {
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
    uint64_t counter = wzsh_monotonic_100ns();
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
    uint64_t t = clk_id == CLOCK_MONOTONIC ? wzsh_monotonic_100ns() : realtime_100ns();
    tp->tv_sec = (time_t)(t / 10000000ULL);
    tp->tv_nsec = (long)((t % 10000000ULL) * 100ULL);
    return 0;
}
