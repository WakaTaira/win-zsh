/*
 * shim_strptime.c - 日時の文字列を読み取る strptime (zsh/datetime の strftime -r 用)
 *
 * MSVCRT には strptime が無い。受け付ける書式と結果は、C ロケールの glibc に合わせる。
 * tm_wday と tm_yday は返さない。zsh は続けて mktime を呼び、mktime が年月日から計算し直すためである。
 */
#include "winzsh_internal.h"

#define UNSET (-1)

/* 読み取った値。順序に頼らず組み合わせるもの (午後と時、世紀と年など) は、最後にまとめて tm へ入れる */
typedef struct {
    struct tm *tm;
    int is_12hour, is_pm;
    int century, has_short_year;            /* %C と %y */
    int has_date, has_month, has_mday;      /* has_date は、年・月・日・世紀のどれかを読んだこと */
    int yday, wday, week, week_start;       /* week_start は、%U なら日曜 (0)、%W なら月曜 (1) */
} fields_t;

static const struct {
    char spec;
    short min, max;
    char digits;
} s_numbers[] = {
    { 'Y', 0, 9999, 4 }, { 'C', 0, 99, 2 }, { 'y', 0, 99, 2 }, { 'g', 0, 99, 2 },
    { 'm', 1, 12, 2 },   { 'd', 1, 31, 2 }, { 'e', 1, 31, 2 }, { 'j', 1, 366, 3 },
    { 'H', 0, 23, 2 },   { 'k', 0, 23, 2 }, { 'I', 1, 12, 2 }, { 'l', 1, 12, 2 },
    { 'M', 0, 59, 2 },   { 'S', 0, 61, 2 }, { 'u', 1, 7, 1 },  { 'w', 0, 6, 1 },
    { 'U', 0, 53, 2 },   { 'W', 0, 53, 2 }, { 'V', 0, 53, 2 },
};

static const char *skip_spaces(const char *s) {
    while (isspace((unsigned char)*s)) s++;
    return s;
}

static const char *skip_digits(const char *s) {
    while (isdigit((unsigned char)*s)) s++;
    return s;
}

/* 続けて読むと max を超える数字は、次の指定の分として残す ("%H%M" で "930" を 9 時 30 分と読む) */
static const char *read_number(const char *s, int min, int max, int digits, int *out) {
    int value = 0;
    s = skip_spaces(s);
    if (!isdigit((unsigned char)*s)) return NULL;
    do {
        value = value * 10 + (*s++ - '0');
    } while (--digits > 0 && value * 10 <= max && isdigit((unsigned char)*s));
    *out = value;
    return value >= min && value <= max ? s : NULL;
}

/* s が text で始まれば、その後ろを返す。大文字と小文字は区別しない */
static const char *skip_text(const char *s, const char *text) {
    size_t len = strlen(text);
    return _strnicmp(s, text, len) == 0 ? s + len : NULL;
}

/* 曜日や月の名前を読み、何番目かを out に入れる。長い名前を先に試す */
static const char *read_name(const char *s, nl_item full, nl_item abbreviated, int count, int *out) {
    for (int i = 0; i < count; i++) {
        const char *end = skip_text(s, wzsh_nl_langinfo(full + i));
        if (!end) end = skip_text(s, wzsh_nl_langinfo(abbreviated + i));
        if (end) {
            *out = i;
            return end;
        }
    }
    return NULL;
}

static const char *read_am_pm(const char *s, int *is_pm) {
    const char *end = skip_text(s, wzsh_nl_langinfo(AM_STR));
    *is_pm = !end;
    return end ? end : skip_text(s, wzsh_nl_langinfo(PM_STR));
}

/* 時差 (Z、+09、+0900、+09:00)。glibc でも時刻の計算には使われないため、形だけを確かめる */
static const char *skip_offset(const char *s) {
    int digits = 0;
    char minute_tens = '0';
    s = skip_spaces(s);
    if (*s == 'Z') return s + 1;
    if (*s != '+' && *s != '-') return NULL;
    for (s++; digits < 4 && isdigit((unsigned char)*s); s++) {
        if (++digits == 3) minute_tens = *s;
        if (digits == 2 && s[1] == ':' && isdigit((unsigned char)s[2])) s++;
    }
    return (digits == 2 || digits == 4) && minute_tens < '6' ? s : NULL;
}

static const char *read_epoch(const char *s, struct tm *tm) {
    char *end;
    if (!isdigit((unsigned char)*s)) return NULL;
    time_t seconds = strtoll(s, &end, 10);  /* 桁あふれは最大値になり、localtime が拒む */
    const struct tm *local = wzsh_localtime(&seconds);
    if (!local) return NULL;
    *tm = *local;
    return end;
}

static void store_number(char spec, int value, fields_t *f) {
    struct tm *tm = f->tm;
    if (strchr("YCymde", spec)) f->has_date = 1;
    switch (spec) {
    case 'Y': tm->tm_year = value - 1900; f->has_short_year = 0; break;
    case 'C': f->century = value; break;
    case 'y': tm->tm_year = value < 69 ? value + 100 : value; f->has_short_year = 1; break;
    case 'm': tm->tm_mon = value - 1; f->has_month = 1; break;
    case 'd':
    case 'e': tm->tm_mday = value; f->has_mday = 1; break;
    case 'j': f->yday = value - 1; break;
    case 'H':
    case 'k': tm->tm_hour = value; f->is_12hour = 0; break;
    case 'I':
    case 'l': tm->tm_hour = value % 12; f->is_12hour = 1; break;
    case 'M': tm->tm_min = value; break;
    case 'S': tm->tm_sec = value; break;
    case 'u':
    case 'w': f->wday = value % 7; break;
    case 'U':
    case 'W': f->week = value; f->week_start = spec == 'W'; break;
    default: break;                         /* ISO 8601 の週 (%g と %V) は、glibc も読むだけで使わない */
    }
}

/* 指定 1 つ分を読む。合わなければ NULL を返す */
static const char *read_field(const char *s, char spec, fields_t *f) {
    for (size_t i = 0; i < sizeof(s_numbers) / sizeof(s_numbers[0]); i++) {
        if (s_numbers[i].spec != spec) continue;
        int value;
        s = read_number(s, s_numbers[i].min, s_numbers[i].max, s_numbers[i].digits, &value);
        if (s) store_number(spec, value, f);
        return s;
    }
    switch (spec) {
    case '%': return *s == '%' ? s + 1 : NULL;
    case 'n':
    case 't': return skip_spaces(s);
    case 'a':
    case 'A': return read_name(s, DAY_1, ABDAY_1, 7, &f->wday);
    case 'b':
    case 'B':
    case 'h':
        f->has_date = f->has_month = 1;
        return read_name(s, MON_1, ABMON_1, 12, &f->tm->tm_mon);
    case 'p': return read_am_pm(s, &f->is_pm);
    case 's': return read_epoch(s, f->tm);
    case 'G': return isdigit((unsigned char)*s) ? skip_digits(s) : NULL;
    case 'z': return skip_offset(s);
    case 'Z':
        for (s = skip_spaces(s); *s && !isspace((unsigned char)*s);) s++;
        return s;
    default: return NULL;
    }
}

/* % の後ろの修飾を読み飛ばす。E と O は、組み合わせてよい指定にだけ付けられる */
static const char *skip_modifiers(const char *format) {
    format = skip_digits(format + strspn(format, "-_0^#"));
    if (*format != 'E' && *format != 'O') return format;
    const char *allowed = *format == 'E' ? "cCxXyY" : "bBhdeHImMSUVWwy";
    return format[1] && strchr(allowed, format[1]) ? format + 1 : format;
}

static const char *read_format(const char *s, const char *format, fields_t *f) {
    while (s && *format) {
        if (isspace((unsigned char)*format)) {
            s = skip_spaces(s);
            format++;
        } else if (*format != '%') {
            s = *s == *format++ ? s + 1 : NULL;
        } else {
            format = skip_modifiers(format + 1);
            if (!*format) return NULL;
            const char *composite = wzsh_composite_time_format(*format);
            s = composite ? read_format(s, composite, f) : read_field(s, *format, f);
            format++;
        }
    }
    return s;
}

/* week 週目の wday 曜日が、1 月 1 日から何日後かを返す */
static int yday_of_week(const fields_t *f) {
    int64_t days = wzsh_days_from_civil(f->tm->tm_year + 1900LL, 1, 1);
    int first_wday = (int)(((days + 4) % 7 + 7) % 7);
    int first_week = (7 + f->week_start - first_wday) % 7;
    return first_week + (f->week - 1) * 7 + (f->wday - f->week_start + 7) % 7;
}

static void combine_year(fields_t *f) {
    if (f->century == UNSET) return;
    f->tm->tm_year = (f->century - 19) * 100 + (f->has_short_year ? f->tm->tm_year % 100 : 0);
}

/* 月か日が無いときに、通日か週から日付を決める。どちらも足りなければ、glibc と同じく元の値のままにする */
static void date_from_yday(fields_t *f) {
    int yday = f->yday;
    if (f->has_month && f->has_mday) return;
    if (f->week != UNSET && f->wday != UNSET) {
        if (yday == UNSET) yday = yday_of_week(f);
    } else if (yday == UNSET || !f->has_date || f->wday != UNSET) {
        return;
    }
    /* 1 月の日数を超える日と、0 以下の日は、mktime が月と年へ繰り越す */
    f->tm->tm_mon = 0;
    f->tm->tm_mday = yday + 1;
}

char *wzsh_strptime(const char *s, const char *format, struct tm *tm) {
    fields_t f = { .tm = tm, .century = UNSET, .yday = UNSET, .wday = UNSET, .week = UNSET };
    if (!s || !format || !tm) return NULL;
    s = read_format(s, format, &f);
    if (!s) return NULL;
    if (f.is_12hour && f.is_pm) tm->tm_hour += 12;
    combine_year(&f);
    date_from_yday(&f);
    return (char *)s;
}
