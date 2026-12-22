/*
 * shim_dir_user.c - UTF-8 ディレクトリ走査・ユーザー/グループ・ロケール/マルチバイト変換・乱数・システム情報
 */
#include "winzsh_internal.h"
#include <winsock2.h>
#include <ws2tcpip.h>

/* --- UTF-8 opendir / readdir / closedir --- */
struct wzsh_dir {
    HANDLE hFind;
    WIN32_FIND_DATAW fdata;
    int first_pending;
    int finished;
    wchar_t pattern[MAX_PATH * 2];
    struct wzsh_dirent ent;
};

WZSH_DIR *wzsh_opendir(const char *name) {
    if (!name || !*name) {
        errno = ENOENT;
        return NULL;
    }
    wchar_t wdir[MAX_PATH * 2];
    int dfd = -1;
    wzsh_path_to_win32(name, wdir, MAX_PATH * 2, &dfd);

    DWORD attr = GetFileAttributesW(wdir);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        wzsh_win32_err_to_errno(GetLastError());
        return NULL;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        errno = ENOTDIR;
        return NULL;
    }

    WZSH_DIR *d = (WZSH_DIR *)calloc(1, sizeof(WZSH_DIR));
    if (!d) { errno = ENOMEM; return NULL; }

    size_t len = wcslen(wdir);
    if (len > 0 && (wdir[len - 1] == L'\\' || wdir[len - 1] == L'/')) {
        _snwprintf(d->pattern, MAX_PATH * 2, L"%ls*", wdir);
    } else {
        _snwprintf(d->pattern, MAX_PATH * 2, L"%ls\\*", wdir);
    }

    d->hFind = FindFirstFileW(d->pattern, &d->fdata);
    if (d->hFind == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
            d->finished = 1;
            return d;
        }
        free(d);
        wzsh_win32_err_to_errno(err);
        return NULL;
    }
    d->first_pending = 1;
    return d;
}

struct wzsh_dirent *wzsh_readdir(WZSH_DIR *dirp) {
    if (!dirp) { errno = EBADF; return NULL; }
    if (dirp->finished) return NULL;

    if (dirp->first_pending) {
        dirp->first_pending = 0;
    } else {
        if (!FindNextFileW(dirp->hFind, &dirp->fdata)) {
            dirp->finished = 1;
            return NULL;
        }
    }

    wzsh_wide_to_utf8(dirp->fdata.cFileName, dirp->ent.d_name, sizeof(dirp->ent.d_name));
    /* FNV-1a ハッシュによる簡易非ゼロ d_ino (厳密比較は stat の NTFS FileIndex が担う) */
    uint64_t h = 14695981039346656037ULL;
    for (const char *p = dirp->ent.d_name; *p; p++) {
        h ^= (uint8_t)*p;
        h *= 1099511628211ULL;
    }
    dirp->ent.d_ino = h ? h : 1;

    if (dirp->fdata.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        dirp->ent.d_type = DT_LNK;
    } else if (dirp->fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        dirp->ent.d_type = DT_DIR;
    } else {
        dirp->ent.d_type = DT_REG;
    }
    return &dirp->ent;
}

int wzsh_closedir(WZSH_DIR *dirp) {
    if (!dirp) { errno = EBADF; return -1; }
    if (dirp->hFind && dirp->hFind != INVALID_HANDLE_VALUE) {
        FindClose(dirp->hFind);
    }
    free(dirp);
    return 0;
}

void wzsh_rewinddir(WZSH_DIR *dirp) {
    if (!dirp) return;
    if (dirp->hFind && dirp->hFind != INVALID_HANDLE_VALUE) {
        FindClose(dirp->hFind);
    }
    dirp->hFind = FindFirstFileW(dirp->pattern, &dirp->fdata);
    dirp->finished = (dirp->hFind == INVALID_HANDLE_VALUE);
    dirp->first_pending = !dirp->finished;
}

/* --- ユーザー / グループ情報 (pwd.h / grp.h) --- */
static struct passwd s_pw;
static char s_pw_name[128];
static char s_pw_dir[MAX_PATH * 3];
static char s_pw_passwd[] = "x";
static int s_pw_iter = 0;

static struct passwd *fill_current_passwd(void) {
    const char *u = getenv("USER");
    if (!u || !*u) u = getenv("USERNAME");
    if (!u || !*u) u = "user";
    strncpy(s_pw_name, u, sizeof(s_pw_name) - 1);

    const char *h = getenv("HOME");
    if (h && *h) {
        strncpy(s_pw_dir, h, sizeof(s_pw_dir) - 1);
        wzsh_slashes_to_posix(s_pw_dir);
    } else {
        strcpy(s_pw_dir, "/tmp");
    }

    s_pw.pw_name = s_pw_name;
    s_pw.pw_passwd = s_pw_passwd;
    s_pw.pw_uid = 1000;
    s_pw.pw_gid = 1000;
    s_pw.pw_gecos = s_pw_name;
    s_pw.pw_dir = s_pw_dir;
    s_pw.pw_shell = g_self_exe_posix;
    return &s_pw;
}

struct passwd *wzsh_getpwuid(uid_t uid) {
    struct passwd *pw = fill_current_passwd();
    if (uid == 1000 || uid == 0) return pw;
    return NULL;
}

struct passwd *wzsh_getpwnam(const char *name) {
    if (!name) return NULL;
    struct passwd *pw = fill_current_passwd();
    if (_stricmp(name, pw->pw_name) == 0 || strcmp(name, "root") == 0) {
        return pw;
    }
    return NULL;
}

struct passwd *wzsh_getpwent(void) {
    if (s_pw_iter == 0) {
        s_pw_iter = 1;
        return fill_current_passwd();
    }
    return NULL;
}
void wzsh_setpwent(void) { s_pw_iter = 0; }
void wzsh_endpwent(void) { s_pw_iter = 0; }

static struct group s_gr;
static char s_gr_name[] = "users";
static char *s_gr_mem[2] = { NULL, NULL };
static int s_gr_iter = 0;

static struct group *fill_current_group(void) {
    fill_current_passwd();
    s_gr_mem[0] = s_pw_name;
    s_gr_mem[1] = NULL;
    s_gr.gr_name = s_gr_name;
    s_gr.gr_passwd = s_pw_passwd;
    s_gr.gr_gid = 1000;
    s_gr.gr_mem = s_gr_mem;
    return &s_gr;
}

struct group *wzsh_getgrgid(gid_t gid) {
    if (gid == 1000 || gid == 0) return fill_current_group();
    return NULL;
}

struct group *wzsh_getgrnam(const char *name) {
    if (!name) return NULL;
    if (_stricmp(name, "users") == 0 || _stricmp(name, s_pw_name) == 0) {
        return fill_current_group();
    }
    return NULL;
}

struct group *wzsh_getgrent(void) {
    if (s_gr_iter == 0) { s_gr_iter = 1; return fill_current_group(); }
    return NULL;
}
void wzsh_setgrent(void) { s_gr_iter = 0; }
void wzsh_endgrent(void) { s_gr_iter = 0; }
int wzsh_initgroups(const char *user, gid_t group) { (void)user; (void)group; return 0; }
int wzsh_getgroups(int size, gid_t list[]) {
    if (size > 0 && list) list[0] = 1000;
    return 1;
}

uid_t wzsh_getuid(void)  { return 1000; }
uid_t wzsh_geteuid(void) { return 1000; }
gid_t wzsh_getgid(void)  { return 1000; }
gid_t wzsh_getegid(void) { return 1000; }
int wzsh_setuid(uid_t u)  { return (u == 1000) ? 0 : (errno = EPERM, -1); }
int wzsh_seteuid(uid_t u) { return (u == 1000) ? 0 : (errno = EPERM, -1); }
int wzsh_setreuid(uid_t r, uid_t e) { (void)r; (void)e; return 0; }
int wzsh_setresuid(uid_t r, uid_t e, uid_t s) { (void)r; (void)e; (void)s; return 0; }
int wzsh_setgid(gid_t g)  { return (g == 1000) ? 0 : (errno = EPERM, -1); }
int wzsh_setegid(gid_t g) { return (g == 1000) ? 0 : (errno = EPERM, -1); }
int wzsh_setregid(gid_t r, gid_t e) { (void)r; (void)e; return 0; }
int wzsh_setresgid(gid_t r, gid_t e, gid_t s) { (void)r; (void)e; (void)s; return 0; }

char *wzsh_getlogin(void) {
    fill_current_passwd();
    return s_pw_name;
}

int wzsh_gethostname(char *name, size_t len) {
    if (!name || len == 0) { errno = EINVAL; return -1; }
    wchar_t wname[256];
    DWORD sz = 256;
    if (GetComputerNameW(wname, &sz)) {
        wzsh_wide_to_utf8(wname, name, (int)len);
        return 0;
    }
    strncpy(name, "windows", len - 1);
    name[len - 1] = '\0';
    return 0;
}

/* --- uname / resource / times --- */
int wzsh_uname(struct utsname *buf) {
    if (!buf) { errno = EFAULT; return -1; }
    ZeroMemory(buf, sizeof(*buf));
    strcpy(buf->sysname, "Windows_NT");
    wzsh_gethostname(buf->nodename, sizeof(buf->nodename));
    OSVERSIONINFOW osvi;
    ZeroMemory(&osvi, sizeof(osvi));
    osvi.dwOSVersionInfoSize = sizeof(osvi);
    typedef NTSTATUS (NTAPI *PFN_RtlGetVersion)(PRTL_OSVERSIONINFOW);
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    PFN_RtlGetVersion pVer = hNtdll ? (PFN_RtlGetVersion)(void *)GetProcAddress(hNtdll, "RtlGetVersion") : NULL;
    if (pVer && pVer((PRTL_OSVERSIONINFOW)&osvi) == 0) {
        snprintf(buf->release, sizeof(buf->release), "%lu.%lu.%lu",
                 (unsigned long)osvi.dwMajorVersion,
                 (unsigned long)osvi.dwMinorVersion,
                 (unsigned long)osvi.dwBuildNumber);
    } else {
        strcpy(buf->release, "10.0");
    }
    strcpy(buf->version, "Win32-Native-NT");
    strcpy(buf->machine, "x86_64");
    return 0;
}

int wzsh_getrlimit(int resource, struct rlimit *rlim) {
    if (!rlim) { errno = EFAULT; return -1; }
    if (resource == RLIMIT_NOFILE) {
        rlim->rlim_cur = WZSH_MAX_FDS;
        rlim->rlim_max = WZSH_MAX_FDS;
    } else if (resource == RLIMIT_STACK) {
        rlim->rlim_cur = 8 * 1024 * 1024ULL;
        rlim->rlim_max = 64 * 1024 * 1024ULL;
    } else {
        rlim->rlim_cur = RLIM_INFINITY;
        rlim->rlim_max = RLIM_INFINITY;
    }
    return 0;
}

int wzsh_setrlimit(int resource, const struct rlimit *rlim) {
    (void)resource; (void)rlim;
    return 0;
}

static void filetime_delta_to_timeval(FILETIME ft, struct timeval *tv) {
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    uint64_t usec = ticks / 10ULL;
    tv->tv_sec = (long)(usec / 1000000ULL);
    tv->tv_usec = (long)(usec % 1000000ULL);
}

int wzsh_getrusage(int who, struct rusage *usage) {
    if (!usage) { errno = EFAULT; return -1; }
    ZeroMemory(usage, sizeof(*usage));
    if (who == RUSAGE_SELF) {
        FILETIME ct, et, kt, ut;
        if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
            filetime_delta_to_timeval(ut, &usage->ru_utime);
            filetime_delta_to_timeval(kt, &usage->ru_stime);
        }
    } else if (who == RUSAGE_CHILDREN) {
        wzsh_children_cpu_times(&usage->ru_utime, &usage->ru_stime);
    }
    return 0;
}

clock_t wzsh_times(struct tms *buf) {
    if (buf) {
        ZeroMemory(buf, sizeof(*buf));
        FILETIME ct, et, kt, ut;
        if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
            uint64_t u = (((uint64_t)ut.dwHighDateTime << 32) | ut.dwLowDateTime) / 10000ULL;
            uint64_t k = (((uint64_t)kt.dwHighDateTime << 32) | kt.dwLowDateTime) / 10000ULL;
            buf->tms_utime = (clock_t)u;
            buf->tms_stime = (clock_t)k;
        }
    }
    return (clock_t)GetTickCount();
}

/* --- スリープ・時刻・乱数・システム設定 --- */
int wzsh_nanosleep(const struct timespec *req, struct timespec *rem) {
    if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    uint64_t total_ms = (uint64_t)req->tv_sec * 1000ULL + ((uint64_t)req->tv_nsec + 999999ULL) / 1000000ULL;
    uint64_t start = GetTickCount64();

    while (1) {
        if (wzsh_check_signals() > 0) {
            uint64_t elapsed = GetTickCount64() - start;
            if (rem) {
                uint64_t left = (elapsed < total_ms) ? (total_ms - elapsed) : 0;
                rem->tv_sec = (time_t)(left / 1000ULL);
                rem->tv_nsec = (long)((left % 1000ULL) * 1000000ULL);
            }
            errno = EINTR;
            return -1;
        }
        uint64_t elapsed = GetTickCount64() - start;
        if (elapsed >= total_ms) break;
        uint64_t left = total_ms - elapsed;
        DWORD chunk = (left > 25) ? 25 : (DWORD)left;
        if (g_my_sig_event) {
            WaitForSingleObject(g_my_sig_event, chunk);
        } else {
            Sleep(chunk);
        }
    }
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    return 0;
}

unsigned int wzsh_sleep(unsigned int seconds) {
    struct timespec req = { (time_t)seconds, 0 }, rem = { 0, 0 };
    if (wzsh_nanosleep(&req, &rem) < 0) {
        return (unsigned int)rem.tv_sec;
    }
    return 0;
}

/* strptime 簡易実装 (zsh/datetime の strftime -r 用) */
static int parse_int_n(const char **sp, int max_digits, int *out) {
    const char *s = *sp;
    while (*s == ' ') s++;
    if (!isdigit((unsigned char)*s)) return 0;
    int val = 0, cnt = 0;
    while (cnt < max_digits && isdigit((unsigned char)*s)) {
        val = val * 10 + (*s - '0');
        s++;
        cnt++;
    }
    *sp = s;
    *out = val;
    return 1;
}

char *wzsh_strptime(const char *s, const char *format, struct tm *tm) {
    if (!s || !format || !tm) return NULL;
    while (*format) {
        if (isspace((unsigned char)*format)) {
            while (isspace((unsigned char)*s)) s++;
            format++;
            continue;
        }
        if (*format != '%') {
            if (*s != *format) return NULL;
            s++;
            format++;
            continue;
        }
        format++;
        int v = 0;
        switch (*format++) {
        case '%':
            if (*s != '%') return NULL;
            s++;
            break;
        case 'Y':
            if (!parse_int_n(&s, 4, &v)) return NULL;
            tm->tm_year = v - 1900;
            break;
        case 'y':
            if (!parse_int_n(&s, 2, &v)) return NULL;
            tm->tm_year = (v < 69) ? (v + 100) : v;
            break;
        case 'm':
            if (!parse_int_n(&s, 2, &v) || v < 1 || v > 12) return NULL;
            tm->tm_mon = v - 1;
            break;
        case 'd':
        case 'e':
            if (!parse_int_n(&s, 2, &v) || v < 1 || v > 31) return NULL;
            tm->tm_mday = v;
            break;
        case 'H':
            if (!parse_int_n(&s, 2, &v) || v < 0 || v > 23) return NULL;
            tm->tm_hour = v;
            break;
        case 'M':
            if (!parse_int_n(&s, 2, &v) || v < 0 || v > 59) return NULL;
            tm->tm_min = v;
            break;
        case 'S':
            if (!parse_int_n(&s, 2, &v) || v < 0 || v > 60) return NULL;
            tm->tm_sec = v;
            break;
        default:
            return NULL;
        }
    }
    return (char *)s;
}


static unsigned short s_seed48_state[3] = { 0x330E, 0xABCD, 0x1234 };

unsigned short *wzsh_seed48(unsigned short seed16v[3]) {
    static unsigned short prev[3];
    memcpy(prev, s_seed48_state, sizeof(prev));
    if (seed16v) memcpy(s_seed48_state, seed16v, sizeof(s_seed48_state));
    return prev;
}

double wzsh_erand48(unsigned short xsubi[3]) {
    uint64_t x = ((uint64_t)xsubi[2] << 32) | ((uint64_t)xsubi[1] << 16) | (uint64_t)xsubi[0];
    x = (x * 0x5DEECE66DULL + 0xBULL) & ((1ULL << 48) - 1);
    xsubi[0] = (unsigned short)(x & 0xFFFF);
    xsubi[1] = (unsigned short)((x >> 16) & 0xFFFF);
    xsubi[2] = (unsigned short)((x >> 32) & 0xFFFF);
    return (double)x / (double)(1ULL << 48);
}

ssize_t wzsh_getrandom(void *buf, size_t buflen, unsigned int flags) {
    (void)flags;
    if (!buf) { errno = EFAULT; return -1; }
    typedef BOOLEAN (WINAPI *PFN_RtlGenRandom)(PVOID, ULONG);
    static PFN_RtlGenRandom pRng = NULL;
    if (!pRng) {
        HMODULE hAdv = LoadLibraryW(L"advapi32.dll");
        if (hAdv) pRng = (PFN_RtlGenRandom)(void *)GetProcAddress(hAdv, "SystemFunction036");
    }
    if (pRng && pRng(buf, (ULONG)buflen)) {
        return (ssize_t)buflen;
    }
    errno = ENOSYS;
    return -1;
}

long wzsh_pathconf(const char *path, int name) {
    (void)path;
    if (name == _PC_PATH_MAX) return 4096;
    if (name == _PC_NAME_MAX) return 255;
    return 4096;
}

long wzsh_sysconf(int name) {
    if (name == _SC_OPEN_MAX) return WZSH_MAX_FDS;
    if (name == _SC_CLK_TCK)  return 1000;
    if (name == _SC_PAGESIZE) return 4096;
    if (name == _SC_NGROUPS_MAX) return 16;
    return -1;
}

int wzsh_nice(int inc) { (void)inc; return 0; }

/* --- langinfo / dlfcn / network --- */
char *wzsh_nl_langinfo(nl_item item) {
    static const char *days[] = { "Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday" };
    static const char *abdays[] = { "Sun","Mon","Tue","Wed","Thu","Fri","Sat" };
    static const char *mons[] = {
        "January","February","March","April","May","June",
        "July","August","September","October","November","December"
    };
    static const char *abmons[] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    if (item == CODESET) return wzsh_mb_cur_max() > 1 ? "UTF-8" : "ANSI_X3.4-1968";
    if (item == RADIXCHAR) return ".";
    if (item == THOUSEP) return ",";
    if (item == AM_STR) return "AM";
    if (item == PM_STR) return "PM";
    if (item >= DAY_1 && item <= DAY_7) return (char *)days[item - DAY_1];
    if (item >= ABDAY_1 && item <= ABDAY_7) return (char *)abdays[item - ABDAY_1];
    if (item >= MON_1 && item <= MON_12) return (char *)mons[item - MON_1];
    if (item >= ABMON_1 && item <= ABMON_12) return (char *)abmons[item - ABMON_1];
    return "";
}

static char s_dl_err[256];

void *wzsh_dlopen(const char *filename, int flags) {
    (void)flags;
    if (!filename) return (void *)GetModuleHandleW(NULL);
    wchar_t wpath[MAX_PATH * 2];
    int dfd = -1;
    wzsh_path_to_win32(filename, wpath, MAX_PATH * 2, &dfd);
    HMODULE h = LoadLibraryW(wpath);
    if (!h) {
        snprintf(s_dl_err, sizeof(s_dl_err), "LoadLibrary failed (%lu)", (unsigned long)GetLastError());
    }
    return (void *)h;
}

void *wzsh_dlsym(void *handle, const char *symbol) {
    if (!handle || !symbol) return NULL;
    FARPROC p = GetProcAddress((HMODULE)handle, symbol);
    if (!p) {
        snprintf(s_dl_err, sizeof(s_dl_err), "GetProcAddress failed (%lu)", (unsigned long)GetLastError());
    }
    return (void *)(uintptr_t)p;
}

int wzsh_dlclose(void *handle) {
    if (handle && handle != GetModuleHandleW(NULL)) {
        FreeLibrary((HMODULE)handle);
    }
    return 0;
}

char *wzsh_dlerror(void) {
    return s_dl_err;
}

static void ensure_wsa(void) {
    static int inited = 0;
    if (!inited) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        inited = 1;
    }
}

uint16_t wzsh_htons(uint16_t h) { ensure_wsa(); return htons(h); }
uint16_t wzsh_ntohs(uint16_t n) { ensure_wsa(); return ntohs(n); }

const char *wzsh_inet_ntop(int af, const void *src, char *dst, size_t size) {
    ensure_wsa();
    return InetNtopA(af, (const void *)src, dst, size);
}

int wzsh_inet_pton(int af, const char *src, void *dst) {
    ensure_wsa();
    return InetPtonA(af, src, dst);
}

int wzsh_inet_aton(const char *cp, void *inp) {
    ensure_wsa();
    return InetPtonA(AF_INET, cp, inp) == 1 ? 1 : 0;
}

/* =========================================================================
 * フォーク安全な UTF-8 ロケール・マルチバイト変換実装
 * ========================================================================= */
static char s_loc_ctype[64]   = "C.UTF-8";
static char s_loc_numeric[64] = "C";
static char s_loc_time[64]    = "C";
static char s_loc_collate[64] = "C";
static char s_loc_msg[64]     = "C";
static int  s_utf8_active     = 1;

static int is_utf8_locale_name(const char *loc) {
    if (!loc) return 0;
    for (const char *p = loc; *p; p++) {
        if ((p[0] == 'U' || p[0] == 'u') &&
            (p[1] == 'T' || p[1] == 't') &&
            (p[2] == 'F' || p[2] == 'f') &&
            (p[3] == '8' || (p[3] == '-' && p[4] == '8'))) {
            return 1;
        }
    }
    return 0;
}

static int is_valid_posix_locale_name(const char *loc) {
    if (!loc || !*loc) return 1;
    if (strcmp(loc, "C") == 0 || strcmp(loc, "POSIX") == 0) return 1;
    if (is_utf8_locale_name(loc)) return 1;
    if (strncmp(loc, "en_", 3) == 0 || strncmp(loc, "ja_", 3) == 0 ||
        strcmp(loc, ".ACP") == 0 || strcmp(loc, "Japanese_Japan.932") == 0) {
        return 1;
    }
    return 0;
}

static const char *resolve_env_locale_for_cat(int category) {
    const char *v = getenv("LC_ALL");
    if (v && *v) return v;
    if (category == LC_CTYPE)   v = getenv("LC_CTYPE");
    if (category == LC_NUMERIC) v = getenv("LC_NUMERIC");
    if (category == LC_TIME)    v = getenv("LC_TIME");
    if (category == LC_COLLATE) v = getenv("LC_COLLATE");
    if (v && *v) return v;
    v = getenv("LANG");
    if (v && *v) return v;
    return "C.UTF-8";
}

char *wzsh_setlocale(int category, const char *locale) {
    char *slot = s_loc_ctype;
    if (category == LC_NUMERIC) slot = s_loc_numeric;
    else if (category == LC_TIME) slot = s_loc_time;
    else if (category == LC_COLLATE) slot = s_loc_collate;
    else if (category != LC_CTYPE && category != LC_ALL) slot = s_loc_msg;

    if (!locale) {
        return slot;
    }

    if (category == LC_ALL) {
        const char *eff_ctype = (*locale == '\0') ? resolve_env_locale_for_cat(LC_CTYPE) : locale;
        if (!is_valid_posix_locale_name(eff_ctype)) return NULL;
        strncpy(s_loc_ctype, eff_ctype, sizeof(s_loc_ctype) - 1);
        s_loc_ctype[sizeof(s_loc_ctype) - 1] = '\0';
        const char *eff_num = (*locale == '\0') ? resolve_env_locale_for_cat(LC_NUMERIC) : locale;
        strncpy(s_loc_numeric, eff_num, sizeof(s_loc_numeric) - 1);
        s_loc_numeric[sizeof(s_loc_numeric) - 1] = '\0';
        s_utf8_active = is_utf8_locale_name(s_loc_ctype);
        wzsh_setlocale(LC_TIME, locale);
        wzsh_setlocale(LC_COLLATE, locale);
        return s_loc_ctype;
    }

    const char *eff = (*locale == '\0') ? resolve_env_locale_for_cat(category) : locale;
    if (!is_valid_posix_locale_name(eff)) return NULL;
    strncpy(slot, eff, 63);
    slot[63] = '\0';
    if (category == LC_CTYPE) {
        s_utf8_active = is_utf8_locale_name(s_loc_ctype);
    }
    return slot;
}

int wzsh_mb_cur_max(void) {
    return s_utf8_active ? 4 : 1;
}

/*
 * ストリーミング対応 UTF-8 -> wchar_t 変換 (1 バイトずつの逐次呼び出しと (size_t)-2 完全対応)
 * mbstate_t (32bit int 以上) のビット配置: [30:28]=seen, [26:24]=need, [20:0]=partial_cp
 */
size_t wzsh_mbrtowc(uint32_t *pwc, const char *s, size_t n, mbstate_t *ps) {
    static mbstate_t s_internal_ps = 0;
    uint32_t *st = (uint32_t *)(void *)(ps ? ps : &s_internal_ps);

    if (!s) {
        *st = 0;
        return 0;
    }
    if (n == 0) {
        return (size_t)-2;
    }

    if (!s_utf8_active) {
        unsigned char b = (unsigned char)s[0];
        *st = 0;
        if (b >= 0x80) {
            errno = EILSEQ;
            return (size_t)-1;
        }
        if (pwc) *pwc = b;
        return (b == 0) ? 0 : 1;
    }

    uint32_t cp   = (*st) & 0x1FFFFFU;
    uint32_t need = ((*st) >> 24) & 0x7U;
    uint32_t seen = ((*st) >> 28) & 0x7U;

    size_t consumed = 0;
    while (consumed < n) {
        unsigned char b = (unsigned char)s[consumed++];
        if (need == 0) {
            if (b < 0x80) {
                *st = 0;
                if (pwc) *pwc = b;
                return (b == 0) ? 0 : consumed;
            } else if ((b & 0xE0) == 0xC0) {
                cp = b & 0x1FU;
                if (cp < 2) { *st = 0; errno = EILSEQ; return (size_t)-1; }
                need = 2; seen = 1;
            } else if ((b & 0xF0) == 0xE0) {
                cp = b & 0x0FU;
                need = 3; seen = 1;
            } else if ((b & 0xF8) == 0xF0) {
                cp = b & 0x07U;
                need = 4; seen = 1;
            } else {
                *st = 0;
                errno = EILSEQ;
                return (size_t)-1;
            }
        } else {
            if ((b & 0xC0) != 0x80) {
                *st = 0;
                errno = EILSEQ;
                return (size_t)-1;
            }
            cp = (cp << 6) | (b & 0x3FU);
            seen++;
            if (seen == need) {
                if ((need == 3 && cp < 0x800) ||
                    (need == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                    (cp >= 0xD800 && cp <= 0xDFFF)) {
                    *st = 0;
                    errno = EILSEQ;
                    return (size_t)-1;
                }
                *st = 0;
                if (pwc) *pwc = cp;
                return (cp == 0) ? 0 : consumed;
            }
        }
    }

    *st = (cp & 0x1FFFFFU) | ((need & 0x7U) << 24) | ((seen & 0x7U) << 28);
    return (size_t)-2;
}

size_t wzsh_wcrtomb(char *s, uint32_t cp, mbstate_t *ps) {
    if (ps) *(uint32_t *)(void *)ps = 0;
    if (!s) return 1;
    if (!s_utf8_active) {
        if (cp >= 0x80) { errno = EILSEQ; return (size_t)-1; }
        s[0] = (char)(unsigned char)cp;
        return 1;
    }
    if (cp <= 0x7F) {
        s[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FF) {
        s[0] = (char)(0xC0 | (cp >> 6));
        s[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        errno = EILSEQ;
        return (size_t)-1;
    }
    if (cp <= 0xFFFF) {
        s[0] = (char)(0xE0 | (cp >> 12));
        s[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        s[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    s[0] = (char)(0xF0 | (cp >> 18));
    s[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    s[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    s[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

int wzsh_mbtowc(uint32_t *pwc, const char *s, size_t n) {
    if (!s) return 0;
    mbstate_t ps = 0;
    size_t r = wzsh_mbrtowc(pwc, s, n, &ps);
    if (r == (size_t)-1 || r == (size_t)-2) return -1;
    return (int)r;
}

int wzsh_wctomb(char *s, uint32_t wc) {
    if (!s) return 0;
    mbstate_t ps = 0;
    size_t r = wzsh_wcrtomb(s, wc, &ps);
    return (r == (size_t)-1) ? -1 : (int)r;
}

int wzsh_mblen(const char *s, size_t n) {
    return wzsh_mbtowc(NULL, s, n);
}
