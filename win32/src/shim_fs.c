/*
 * shim_fs.c - UTF-8 パス仮想マウント変換・NTFS 64bit st_ino 対応 stat・Symlink/Junction 制御
 */
#include "winzsh_internal.h"
#include <utmpx.h>


/* REPARSE_DATA_BUFFER 構造体定義 (NTFS Symlink / Junction 解決用) */
typedef struct _WZSH_REPARSE_DATA_BUFFER {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    union {
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            ULONG  Flags;
            WCHAR  PathBuffer[1];
        } SymbolicLinkReparseBuffer;
        struct {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR  PathBuffer[1];
        } MountPointReparseBuffer;
        struct {
            UCHAR DataBuffer[1];
        } GenericReparseBuffer;
    };
} WZSH_REPARSE_DATA_BUFFER;

/* Windows 10 RS1+ POSIX ファイル削除セマンティクス定義 */
#ifndef FILE_DISPOSITION_DELETE
#define FILE_DISPOSITION_DELETE          0x00000001
#define FILE_DISPOSITION_POSIX_SEMANTICS 0x00000002
#endif

typedef struct _WZSH_FILE_DISPOSITION_INFO_EX {
    DWORD Flags;
} WZSH_FILE_DISPOSITION_INFO_EX;

int wzsh_utf8_to_wide(const char *utf8, wchar_t *wbuf, int wbuf_cap) {
    if (!utf8 || !wbuf || wbuf_cap <= 0) return 0;
    if (utf8[0] == '\0') {
        wbuf[0] = L'\0';
        return 1;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wbuf, wbuf_cap);
    if (n == 0) {
        n = MultiByteToWideChar(CP_ACP, 0, utf8, -1, wbuf, wbuf_cap);
    }
    /* 入りきらない名前を途中で切ると、別のファイルを指しうる。どこも指さない空の名前にする */
    if (n == 0) wbuf[0] = L'\0';
    return n;
}

int wzsh_wide_to_utf8(const wchar_t *wide, char *ubuf, int ubuf_cap) {
    if (!wide || !ubuf || ubuf_cap <= 0) return 0;
    if (wide[0] == L'\0') {
        ubuf[0] = '\0';
        return 1;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, ubuf, ubuf_cap, NULL, NULL);
    if (n == 0) ubuf[0] = '\0';
    return n;
}

/* 長さ制限なしの UTF-8 -> UTF-16 変換。戻り値は free() で解放する */
wchar_t *wzsh_utf8_dup_wide(const char *utf8) {
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (n == 0) {
        cp = CP_ACP;
        n = MultiByteToWideChar(cp, 0, utf8, -1, NULL, 0);
    }
    wchar_t *out = (wchar_t *)malloc((size_t)(n > 0 ? n : 1) * sizeof(wchar_t));
    if (!out) return NULL;
    if (n > 0) MultiByteToWideChar(cp, 0, utf8, -1, out, n);
    else out[0] = L'\0';
    return out;
}

/* 長さ制限なしの UTF-16 -> UTF-8 変換。戻り値は free() で解放する */
char *wzsh_wide_dup_utf8(const wchar_t *wide) {
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    char *out = (char *)malloc((size_t)(n > 0 ? n : 1));
    if (!out) return NULL;
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, n, NULL, NULL);
    else out[0] = '\0';
    return out;
}

void wzsh_slashes_to_posix(char *p) {
    if (!p) return;
    for (; *p; p++) {
        if (*p == '\\') *p = '/';
    }
}

/* '/' で区切られた ".." の要素があれば 1 を返す。本家が打ち消すのは、この形の ".." だけである */
int wzsh_has_parent_component(const char *path) {
    for (const char *p = path; (p = strstr(p, "..")) != NULL; p++) {
        if ((p == path || p[-1] == '/') && (!p[2] || p[2] == '/')) return 1;
    }
    return 0;
}

static int is_separator(char c) {
    return c == '/' || c == '\\';
}

/* p が指す要素の終わり (次の区切りか、文字列の終端) を返す */
static const char *skip_component(const char *p) {
    while (*p && !is_separator(*p)) p++;
    return p;
}

/* ".." で越えられない部分 ("C:" か "//server/share") の長さを返す。無ければ 0 を返す */
size_t wzsh_root_length(const char *path) {
    if (isalpha((unsigned char)path[0]) && path[1] == ':' && is_separator(path[2])) return 2;
    if (!is_separator(path[0]) || !is_separator(path[1]) || !path[2] || is_separator(path[2])) return 0;
    const char *end = skip_component(path + 2);
    if (*end) end = skip_component(end + 1);
    return (size_t)(end - path);
}

/* CR LF を LF に詰め、新しい長さを返す。終端の文字は書かない */
size_t wzsh_crlf_to_lf(char *text, size_t len) {
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\r' && i + 1 < len && text[i + 1] == '\n') continue;
        text[out++] = text[i];
    }
    return out;
}

/* 区切りだけを直し、保存用の文字 (shim_names.c) は残す。他のプログラムにも開ける名前になる */
void wzsh_win32_to_posix_as_is(const wchar_t *wpath, char *out, int out_cap) {
    if (!wpath || !out || out_cap <= 0) return;
    const wchar_t *src = wpath;
    if (wcsncmp(src, L"\\\\?\\", 4) == 0 && iswalpha(src[4]) && src[5] == L':') {
        src += 4;
    } else if (wcsncmp(src, L"\\??\\", 4) == 0 && iswalpha(src[4]) && src[5] == L':') {
        src += 4;
    } else if (_wcsnicmp(src, L"\\\\?\\UNC\\", 8) == 0 && out_cap > 1) {
        /* ネットワーク上のパス: "\\\\?\\UNC\\server\\share" を "//server/share" へ直す */
        *out++ = '/';
        out_cap--;
        src += 7;
    }
    wzsh_wide_to_utf8(src, out, out_cap);
    wzsh_slashes_to_posix(out);
}

/* Windows のパスを、zsh に見せる形へ直す */
void wzsh_win32_to_posix(const wchar_t *wpath, char *out, int out_cap) {
    if (!wpath || !out || out_cap <= 0) return;
    wchar_t *shown = _wcsdup(wpath);
    if (!shown) {
        out[0] = '\0';
        return;
    }
    wzsh_restore_names(shown);
    wzsh_win32_to_posix_as_is(shown, out, out_cap);
    free(shown);
}

#ifndef ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION     /* MinGW-w64 のヘッダに無い */
#define ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION 4551L
#endif

/* Win32 エラーコードを POSIX errno へ正確に変換する */
void wzsh_win32_err_to_errno(DWORD err) {
    switch (err) {
    case ERROR_SUCCESS:             errno = 0; break;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:        /* \\server に、その名前の共有が無い */
    case ERROR_BAD_PATHNAME:        /* \\server だけで、共有の名前が無い */
    case ERROR_INVALID_NAME:        errno = ENOENT; break;
    case ERROR_TOO_MANY_OPEN_FILES: errno = EMFILE; break;
    case ERROR_ACCESS_DENIED:
    case ERROR_ELEVATION_REQUIRED:  /* 管理者権限を要求する exe を、昇格せずに起動した */
    case ERROR_VIRUS_INFECTED:
    case ERROR_VIRUS_DELETED:
    case ERROR_ACCESS_DISABLED_BY_POLICY:
    case ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION:   /* スマート アプリ コントロールが起動を止めた */
    case ERROR_CLOUD_FILE_ACCESS_DENIED:
    case ERROR_DELETE_PENDING:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:      errno = EACCES; break;
    case ERROR_INVALID_HANDLE:      errno = EBADF; break;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_COMMITMENT_LIMIT:
    case ERROR_NO_SYSTEM_RESOURCES:
    case ERROR_OUTOFMEMORY:         errno = ENOMEM; break;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:         errno = EEXIST; break;
    case ERROR_NOT_SAME_DEVICE:     errno = EXDEV; break;
    case ERROR_DIR_NOT_EMPTY:       errno = ENOTEMPTY; break;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:             errno = EPIPE; break;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:    errno = ENOSPC; break;
    case ERROR_DIRECTORY:           errno = ENOTDIR; break;
    case ERROR_CANT_RESOLVE_FILENAME: errno = ELOOP; break;
    case ERROR_PRIVILEGE_NOT_HELD:  errno = EPERM; break;
    case ERROR_BAD_EXE_FORMAT:
    case ERROR_EXE_MACHINE_TYPE_MISMATCH: errno = ENOEXEC; break;   /* CPU の種類が違うか、中身が exe でない */
    case ERROR_USER_MAPPED_FILE:    errno = ETXTBSY; break; /* ほかのプログラムがメモリに割り付けている */
    case ERROR_WRITE_PROTECT:       errno = EROFS; break;
    case ERROR_NOT_READY:           /* ディスクの入っていないドライブ */
    case ERROR_CRC:
    case ERROR_IO_DEVICE:
    case ERROR_UNEXP_NET_ERR:
    case ERROR_NETNAME_DELETED:
    case ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING:     /* OneDrive などから中身を取り寄せられない */
    case ERROR_CLOUD_FILE_PROVIDER_TERMINATED:
    case ERROR_CLOUD_FILE_NETWORK_UNAVAILABLE:
    case ERROR_CLOUD_FILE_UNSUCCESSFUL:
    case ERROR_CLOUD_FILE_REQUEST_ABORTED:
    case ERROR_CLOUD_FILE_REQUEST_CANCELED:
    case ERROR_CLOUD_FILE_REQUEST_TIMEOUT: errno = EIO; break;
    case ERROR_FILENAME_EXCED_RANGE: errno = ENAMETOOLONG; break;
    default:                        errno = EINVAL; break;
    }
}

/*
 * "C:/work/C:/plugin/x" のように絶対パスの途中へ別の絶対パスが連結されていれば、後ろ側を返す。
 * zsh プラグインの標準的な書き方 0=${${(M)0:#/<アスタリスク>}:-$PWD/$0} は、先頭が '/' でないパスを相対とみなして
 * $PWD を前置するため、ドライブ付きの絶対パスではこの形になる。「英字 1 文字とコロン」だけの名前の
 * フォルダは、この形と区別できない。"./c:/x" も C ドライブの直下を指す。
 */
static const char *skip_to_embedded_drive(const char *path) {
    const char *found = path;
    for (const char *p = strchr(path, '/'); p; p = strchr(p + 1, '/')) {
        if (isalpha((unsigned char)p[1]) && p[2] == ':' && (p[3] == '/' || p[3] == '\0')) found = p + 1;
    }
    return found;
}

/*
 * 全利用者共通の起動ファイル (/etc/zshenv など) を <設置先>/etc/ へ写像する。
 * そのまま変換すると現在のドライブの直下を指す。C:\ 直下には一般ユーザーもフォルダを作れるため、
 * 他人が置いたファイルを、管理者の zsh にまで実行させることができてしまう。
 */
static int map_global_startup_file(const char *path, wchar_t *wout, int wout_cap) {
    static const char *const names[] = { "zshenv", "zprofile", "zshrc", "zlogin", "zlogout" };
    if (strncmp(path, "/etc/", 5) != 0) return 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        size_t n = strlen(names[i]);
        const char *rest = path + 5 + n;
        if (strncmp(path + 5, names[i], n) != 0 || (*rest && strcmp(rest, ".zwc") != 0)) continue;
        wchar_t wname[32];
        wzsh_utf8_to_wide(path + 5, wname, 32);
        _snwprintf(wout, wout_cap - 1, L"%ls\\%ls", g_sysconf_dir_w, wname);
        wout[wout_cap - 1] = L'\0';
        return 1;
    }
    return 0;
}

/* 「前半\後半」を作る。入りきらないときは、途中で切らずに空にする */
static void join_mapped(wchar_t *wout, int wout_cap, const wchar_t *head, const char *rest) {
    wchar_t *tail = wzsh_utf8_dup_wide(rest);
    size_t need = tail ? wcslen(head) + wcslen(tail) + 2 : 0;
    if (tail && need <= (size_t)wout_cap) _snwprintf(wout, (size_t)wout_cap, L"%ls\\%ls", head, tail);
    else wout[0] = L'\0';
    free(tail);
    for (int i = 0; wout[i]; i++) if (wout[i] == L'/') wout[i] = L'\\';
}

/* 付属のファイルを指す /usr/local/share/zsh/functions/... などのパスなら、/usr/local/share/zsh より後ろを返す */
static const char *bundled_file(const char *path) {
    static const char base[] = "/usr/local/share/zsh";
    static const char *const folders[] = { "/functions", "/scripts", "/help" };
    if (strncmp(path, base, sizeof(base) - 1) != 0) return NULL;
    const char *rest = path + sizeof(base) - 1;
    for (size_t i = 0; i < sizeof(folders) / sizeof(*folders); i++) {
        size_t len = strlen(folders[i]);
        if (strncmp(rest, folders[i], len) == 0 && (rest[len] == '\0' || rest[len] == '/')) return rest;
    }
    return NULL;
}

/* /c または /c/... の形で、そのドライブが実在するか */
int wzsh_is_drive_mount(const char *path) {
    if (path[0] != '/' || !isalpha((unsigned char)path[1]) || (path[2] != '/' && path[2] != '\0')) return 0;
    char root[] = { path[1], ':', '\\', '\0' };
    return GetDriveTypeA(root) != DRIVE_NO_ROOT_DIR;
}

/*
 * POSIX / Windows 混在パスを Win32 の UTF-16 パスまたは特殊デバイス種別へ変換する。使えない文字は置き換えない。
 * ワイルドカードや区切りとしての記号を含みうる文字列 (外部プログラムへの引数、PATH の要素) に使う。
 */
wzsh_special_path_t wzsh_path_to_win32_as_is(const char *posix_path, wchar_t *wout, int wout_cap, int *out_dev_fd) {
    if (out_dev_fd) *out_dev_fd = -1;
    if (!posix_path || !wout || wout_cap <= 0) return WZSH_PATH_NORMAL;
    posix_path = skip_to_embedded_drive(posix_path);
    wout[0] = L'\0';

    if (strcmp(posix_path, "/dev/null") == 0 || _stricmp(posix_path, "NUL") == 0 ||
        wzsh_device_type(posix_path) != WZSH_FD_NONE || wzsh_is_clipboard_path(posix_path)) {
        wcsncpy(wout, L"NUL", wout_cap - 1);
        return WZSH_PATH_DEV_NULL;
    }
    if (strcmp(posix_path, "/dev/tty") == 0) {
        wcsncpy(wout, L"CONIN$", wout_cap - 1);
        return WZSH_PATH_DEV_TTY;
    }
    if (strcmp(posix_path, "/dev/stdin") == 0) {
        if (out_dev_fd) *out_dev_fd = 0;
        return WZSH_PATH_DEV_FD;
    }
    if (strcmp(posix_path, "/dev/stdout") == 0) {
        if (out_dev_fd) *out_dev_fd = 1;
        return WZSH_PATH_DEV_FD;
    }
    if (strcmp(posix_path, "/dev/stderr") == 0) {
        if (out_dev_fd) *out_dev_fd = 2;
        return WZSH_PATH_DEV_FD;
    }
    if (strncmp(posix_path, "/dev/fd/", 8) == 0 && isdigit((unsigned char)posix_path[8])) {
        if (out_dev_fd) *out_dev_fd = atoi(posix_path + 8);
        return WZSH_PATH_DEV_FD;
    }

    if (map_global_startup_file(posix_path, wout, wout_cap)) return WZSH_PATH_NORMAL;

    /* Named Pipe パス (//./pipe/... または \\.\pipe\...) */
    if (strncmp(posix_path, "//./pipe/", 9) == 0 || strncmp(posix_path, "\\\\.\\pipe\\", 9) == 0) {
        wchar_t wtail[256];
        /* 名前を空にして前半だけを残すと、パイプの一覧そのものを開いてしまう */
        if (wzsh_utf8_to_wide(posix_path + 9, wtail, 256) == 0) return WZSH_PATH_NORMAL;
        _snwprintf(wout, wout_cap, L"\\\\.\\pipe\\%ls", wtail);
        return WZSH_PATH_NORMAL;
    }

    /* /bin/zsh, /usr/bin/zsh, /bin/sh -> 自プロセス zsh.exe */
    if (strcmp(posix_path, "/bin/zsh") == 0 ||
        strcmp(posix_path, "/usr/bin/zsh") == 0 ||
        strcmp(posix_path, "/usr/local/bin/zsh") == 0 ||
        strcmp(posix_path, "/bin/sh") == 0 ||
        strcmp(posix_path, "/usr/bin/sh") == 0) {
        wcsncpy(wout, g_self_exe_w, wout_cap - 1);
        return WZSH_PATH_NORMAL;
    }

    const char *bundled = bundled_file(posix_path);
    if (bundled) {
        char mapped[WZSH_PATH_BYTES];
        snprintf(mapped, sizeof(mapped), "%s%s", g_share_zsh_posix, bundled);
        wzsh_utf8_to_wide(mapped, wout, wout_cap);
        for (int i = 0; wout[i]; i++) if (wout[i] == L'/') wout[i] = L'\\';
        return WZSH_PATH_NORMAL;
    }

    /* /tmp または /tmp/... -> Windows %TEMP% */
    if (strcmp(posix_path, "/tmp") == 0 || strncmp(posix_path, "/tmp/", 5) == 0) {
        wchar_t wtmp[MAX_PATH + 1];
        wcscpy(wtmp, g_temp_dir_w);
        size_t tlen = wcslen(wtmp);
        if (tlen > 0 && wtmp[tlen - 1] == L'\\') wtmp[tlen - 1] = L'\0';
        if (posix_path[4] == '\0') {
            wcsncpy(wout, wtmp, wout_cap - 1);
        } else {
            join_mapped(wout, wout_cap, wtmp, posix_path + 5);
        }
        return WZSH_PATH_NORMAL;
    }

    /* /c/... 〜 /z/... 仮想ドライブマウント (実在ドライブの場合のみ) */
    if (wzsh_is_drive_mount(posix_path)) {
        wchar_t drv_root[4] = { (wchar_t)toupper((unsigned char)posix_path[1]), L':', L'\\', L'\0' };
        if (posix_path[2] == '\0') {
            wcsncpy(wout, drv_root, wout_cap - 1);
        } else {
            drv_root[2] = L'\0';
            join_mapped(wout, wout_cap, drv_root, posix_path + 3);
        }
        return WZSH_PATH_NORMAL;
    }

    /* 通常の Windows パス / 相対パス / UNC パス */
    wzsh_utf8_to_wide(posix_path, wout, wout_cap);
    for (int i = 0; wout[i]; i++) {
        if (wout[i] == L'/') wout[i] = L'\\';
    }
    /* "C:" 単体はカレント相対になるのを避けるため "C:\" に補完 (明示 C:/ の場合のみは既に変換済) */
    if (wzsh_is_drive_letter(wout[0]) && wout[1] == L':' && wout[2] == L'\0') {
        wout[2] = L'\\';
        wout[3] = L'\0';
    }
    return WZSH_PATH_NORMAL;
}

/* ファイルを指すパスを、Windows の API へ渡せる形に変換する */
wzsh_special_path_t wzsh_path_to_win32(const char *posix_path, wchar_t *wout, int wout_cap, int *out_dev_fd) {
    wzsh_special_path_t kind = wzsh_path_to_win32_as_is(posix_path, wout, wout_cap, out_dev_fd);
    if (kind == WZSH_PATH_NORMAL && posix_path && wout && wout_cap > 0) wzsh_store_names(wout);
    return kind;
}

/* Win32 FILETIME (1601年起点 100ns 単位) を POSIX struct timespec へ変換する */
static struct timespec filetime_to_timespec(FILETIME ft) {
    struct timespec ts = {0, 0};
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    const uint64_t EPOCH_DIFF = 116444736000000000ULL;
    if (ticks < EPOCH_DIFF) return ts;
    ticks -= EPOCH_DIFF;
    ts.tv_sec = (time_t)(ticks / 10000000ULL);
    ts.tv_nsec = (long)((ticks % 10000000ULL) * 100ULL);
    return ts;
}

/* パスの拡張子が、NULL で終わる一覧にあるか */
static int has_extension_in(const wchar_t *path, const wchar_t *const list[]) {
    const wchar_t *dot = wcsrchr(path, L'.');
    for (int i = 0; dot && list[i]; i++) {
        if (_wcsicmp(dot, list[i]) == 0) return 1;
    }
    return 0;
}

/* 先頭を読まなくても、実行できないと決めてよい拡張子 */
static const wchar_t *const s_unread_exts[] = {
    L".txt", L".md", L".c", L".h", L".o", L".json", L".log", L".zwc", NULL
};

/* 文書やデータの拡張子を持つか。#! が無ければ、台本として実行しない */
int wzsh_is_document(const wchar_t *path) {
    static const wchar_t *const others[] = {
        L".markdown", L".rst", L".csv", L".tsv", L".jsonl", L".yaml", L".yml", L".toml", L".ini", L".xml",
        L".html", L".htm", L".css", L".svg", L".diff", L".patch", NULL
    };
    return has_extension_in(path, s_unread_exts) || has_extension_in(path, others);
}

/* ファイル拡張子または先頭バイトから実行権ビット (S_IXUGO) を付与すべきか判定する */
static int has_windows_exec_permission(const wchar_t *wpath, uint64_t size) {
    static const wchar_t *const programs[] = { L".exe", L".com", L".cmd", L".bat", L".ps1", NULL };
    if (has_extension_in(wpath, programs)) return 1;
    if (size < 2 || has_extension_in(wpath, s_unread_exts)) return 0;

    /* 先頭 2 バイト (#! または MZ) を確認 */
    if (g_trace_enabled) wzsh_trace_read_head(wpath);
    HANDLE h = CreateFileW(wpath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char magic[2] = {0, 0};
    DWORD got = 0;
    BOOL ok = ReadFile(h, magic, 2, &got, NULL);
    CloseHandle(h);

    if (ok && got == 2) {
        if ((magic[0] == '#' && magic[1] == '!') || (magic[0] == 'M' && magic[1] == 'Z')) {
            return 1;
        }
    }
    return 0;
}

/* ファイル情報から struct wzsh_stat を構築する。wpath_hint が NULL なら実行ビットを求めない */
static void fill_stat_from_info(const BY_HANDLE_FILE_INFORMATION *info, const wchar_t *wpath_hint, int is_symlink,
                                struct wzsh_stat *buf) {
    ZeroMemory(buf, sizeof(*buf));
    buf->st_dev = (uint64_t)info->dwVolumeSerialNumber;
    buf->st_ino = ((uint64_t)info->nFileIndexHigh << 32) | (uint64_t)info->nFileIndexLow;
    buf->st_nlink = (nlink_t)(info->nNumberOfLinks ? info->nNumberOfLinks : 1);
    buf->st_uid = 1000;
    buf->st_gid = 1000;
    buf->st_size = (int64_t)(((uint64_t)info->nFileSizeHigh << 32) | (uint64_t)info->nFileSizeLow);
    buf->st_blksize = 4096;
    buf->st_blocks = (blkcnt_t)((buf->st_size + 511) / 512);
    buf->st_atim = filetime_to_timespec(info->ftLastAccessTime);
    buf->st_mtim = filetime_to_timespec(info->ftLastWriteTime);
    buf->st_ctim = filetime_to_timespec(info->ftCreationTime);

    unsigned int perm = 0444;
    /* ディレクトリの読み取り専用属性は、配下への書き込みを禁止する意味を持たない */
    if (!(info->dwFileAttributes & FILE_ATTRIBUTE_READONLY) ||
        (info->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        perm |= S_IWUSR;
    }

    if (is_symlink) {
        buf->st_mode = S_IFLNK | 0777;
    } else if (info->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        buf->st_mode = S_IFDIR | perm | 0111;
    } else {
        if (wpath_hint && has_windows_exec_permission(wpath_hint, (uint64_t)buf->st_size)) {
            perm |= 0111;
        }
        buf->st_mode = S_IFREG | perm;
    }
}

/* Win32 ハンドル情報から struct wzsh_stat を構築する */
static int fill_stat_from_handle(HANDLE h, const wchar_t *wpath_hint, int is_symlink, struct wzsh_stat *buf) {
    ZeroMemory(buf, sizeof(*buf));
    DWORD ftype = GetFileType(h);
    if (ftype == FILE_TYPE_CHAR) {
        buf->st_mode = S_IFCHR | 0666;
        buf->st_nlink = 1;
        buf->st_uid = 1000;
        buf->st_gid = 1000;
        return 0;
    }
    if (ftype == FILE_TYPE_PIPE) {
        buf->st_mode = S_IFIFO | 0600;
        buf->st_nlink = 1;
        buf->st_uid = 1000;
        buf->st_gid = 1000;
        return 0;
    }

    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }

    fill_stat_from_info(&info, wpath_hint, is_symlink, buf);
    return 0;
}

/* stat / lstat 共通コア */
/* 同名の .exe / .com が実在すれば、パスへ付け足して 1 を返す。無ければパスを変えない */
static int append_exe_suffix(wchar_t *wpath, size_t cap) {
    size_t len = wcslen(wpath);
    if (len == 0 || len + 5 > cap) return 0;
    for (size_t i = len; i > 0 && wpath[i - 1] != L'\\' && wpath[i - 1] != L'/' && wpath[i - 1] != L':'; i--) {
        if (wpath[i - 1] == L'.') return 0;
        if (i == 1) break;
    }
    if (wcschr(L"\\/:", wpath[len - 1])) return 0;
    static const wchar_t *const suffixes[] = { L".exe", L".com" };
    for (size_t i = 0; i < 2; i++) {
        wcscpy(wpath + len, suffixes[i]);
        DWORD attr = wzsh_get_attributes(wpath);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return 1;
    }
    wpath[len] = L'\0';
    return 0;
}

/*
 * 拡張子なしの名前が存在せず、同名の .exe / .com があればパスへ付け足す (Cygwin と同じ規則)。
 * zsh は PATH 検索の結果を拡張子なしで扱うため、=cmd や $commands[cmd] を実在のファイルへ結び付ける。
 */
static void resolve_exe_suffix(wchar_t *wpath, size_t cap) {
    if (wzsh_get_attributes(wpath) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND) return;
    append_exe_suffix(wpath, cap);
}

/* パス自身がリパースポイントであれば種別 (IO_REPARSE_TAG_*) を返す。そうでなければ 0 を返す */
static DWORD reparse_tag_of(const wchar_t *wpath) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpath, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FindClose(h);
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? fd.dwReserved0 : 0;
}

/* UNIX ソケットの種別 (再解析ポイント) を st_mode に反映する */
static void mark_unix_socket(const wchar_t *wpath, struct wzsh_stat *buf) {
    enum { TAG_AF_UNIX = (int)0x80000023 };
    if ((int)reparse_tag_of(wpath) == TAG_AF_UNIX) buf->st_mode = S_IFSOCK | (buf->st_mode & 0777);
}

/* mkfifo で作った FIFO の目印であれば、st_mode と大きさに反映する */
static void mark_fifo(const wchar_t *wpath, struct wzsh_stat *buf) {
    if (!S_ISREG(buf->st_mode) || !wzsh_may_be_fifo_size((uint64_t)buf->st_size) || !wzsh_is_fifo_file(wpath)) return;
    buf->st_mode = S_IFIFO | (buf->st_mode & 0666);
    buf->st_size = 0;
}

/* リンク先が無い、またはたどれないことを表すエラーか */
static int is_broken_link_error(DWORD err) {
    return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_CANT_RESOLVE_FILENAME ||
           err == ERROR_CANT_ACCESS_FILE || err == ERROR_INVALID_NAME || err == ERROR_BAD_NETPATH ||
           err == ERROR_BAD_NET_NAME || err == ERROR_NOT_READY;
}

/* ストアアプリの別名 (WindowsApps の winget.exe など) であるか。開けないが起動はできる */
int wzsh_is_app_exec_link(const wchar_t *wpath) {
    return reparse_tag_of(wpath) == IO_REPARSE_TAG_APPEXECLINK;
}

/*
 * ファイルを開かずに stat を済ませる。結果が確定したら 1 を返し、戻り値を rc に入れる。
 * リンクなど、開いて調べる必要があるものは 0 を返す。
 */
static int stat_without_open(wchar_t *wpath, size_t cap, int want_exec, struct wzsh_stat *buf, int *rc) {
    BY_HANDLE_FILE_INFORMATION info;
    wzsh_name_result_t found = wzsh_query_by_name(wpath, &info);
    if (found == WZSH_NAME_MISSING) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND && append_exe_suffix(wpath, cap)) {
            found = wzsh_query_by_name(wpath, &info);
        }
        errno = ENOENT;
        *rc = -1;
    }
    if (found == WZSH_NAME_FOUND) {
        fill_stat_from_info(&info, want_exec ? wpath : NULL, 0, buf);
        mark_fifo(wpath, buf);
        *rc = 0;
    }
    return found != WZSH_NAME_UNKNOWN;
}

/* do_stat_path の動作 */
enum { STAT_FOLLOW = 1, STAT_NO_EXEC = 2 };

static int do_stat_path(const char *path, struct wzsh_stat *buf, int options) {
    int follow_links = options & STAT_FOLLOW;
    int want_exec = !(options & STAT_NO_EXEC);
    if (!path || !buf) {
        errno = EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        errno = ENOENT;
        return -1;
    }

    wchar_t wpath[WZSH_PATH_CHARS];
    int dev_fd = -1;
    wzsh_special_path_t sp = wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, &dev_fd);

    if (sp == WZSH_PATH_DEV_FD) {
        return wzsh_fstat_fn(dev_fd, buf);
    }
    if (sp == WZSH_PATH_DEV_NULL || sp == WZSH_PATH_DEV_TTY) {
        ZeroMemory(buf, sizeof(*buf));
        buf->st_mode = S_IFCHR | 0666;
        buf->st_nlink = 1;
        buf->st_uid = 1000;
        buf->st_gid = 1000;
        return 0;
    }
    if (wcsncmp(wpath, L"\\\\.\\pipe\\", 9) == 0) {
        ZeroMemory(buf, sizeof(*buf));
        buf->st_mode = S_IFIFO | 0600;
        buf->st_nlink = 1;
        buf->st_uid = 1000;
        buf->st_gid = 1000;
        return 0;
    }

    /* /bin/env や /usr/bin/env の仮想存在を保証 */
    if (strcmp(path, "/usr/bin/env") == 0 || strcmp(path, "/bin/env") == 0) {
        return do_stat_path(g_self_exe_posix, buf, 1);
    }

    if (strcmp(path, _PATH_UTMPX) == 0) {
        ZeroMemory(buf, sizeof(*buf));
        buf->st_mode = S_IFREG | 0444;
        buf->st_nlink = 1;
        buf->st_uid = 1000;
        buf->st_gid = 1000;
        buf->st_mtim.tv_sec = time(NULL);
        return 0;
    }

    int by_name_rc;
    if (stat_without_open(wpath, WZSH_PATH_CHARS, want_exec, buf, &by_name_rc)) return by_name_rc;
    resolve_exe_suffix(wpath, WZSH_PATH_CHARS);

    DWORD open_flags = FILE_FLAG_BACKUP_SEMANTICS;
    int is_symlink = 0;

    if (!follow_links) {
        DWORD raw_attr = GetFileAttributesW(wpath);
        if (raw_attr == INVALID_FILE_ATTRIBUTES) {
            wzsh_win32_err_to_errno(GetLastError());
            return -1;
        }
        if (raw_attr & FILE_ATTRIBUTE_REPARSE_POINT) {
            open_flags |= FILE_FLAG_OPEN_REPARSE_POINT;
            is_symlink = 1;
        }
    }

    /* FILE_READ_ATTRIBUTES のみでオープンすることで排他ロック中ファイル (pagefile 等) でも成功させる */
    HANDLE h = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, open_flags, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        int rc = fill_stat_from_handle(h, want_exec ? wpath : NULL, is_symlink, buf);
        CloseHandle(h);
        if (rc == 0 && is_symlink) {
            char target[WZSH_PATH_BYTES];
            ssize_t len = wzsh_readlink(path, target, sizeof(target));
            if (len > 0) buf->st_size = len;
            else mark_unix_socket(wpath, buf);
        }
        if (rc == 0) mark_fifo(wpath, buf);
        return rc;
    }

    /* ハンドルオープン不可時の GetFileAttributesExW フォールバック */
    DWORD open_err = GetLastError();
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    /*
     * リンクの場合、得られるのはリンク自身の属性である。先をたどれなかったときに「存在する」と答えない。
     * UNIX ソケットやストアアプリの別名も再解析ポイントだが、別の場所を指すリンクではないため対象外とする。
     */
    if (follow_links && (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        is_broken_link_error(open_err) && IsReparseTagNameSurrogate(reparse_tag_of(wpath))) {
        wzsh_win32_err_to_errno(open_err);
        return -1;
    }

    ZeroMemory(buf, sizeof(*buf));
    buf->st_nlink = 1;
    buf->st_uid = 1000;
    buf->st_gid = 1000;
    buf->st_size = (int64_t)(((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow);
    buf->st_blksize = 4096;
    buf->st_blocks = (blkcnt_t)((buf->st_size + 511) / 512);
    buf->st_atim = filetime_to_timespec(fad.ftLastAccessTime);
    buf->st_mtim = filetime_to_timespec(fad.ftLastWriteTime);
    buf->st_ctim = filetime_to_timespec(fad.ftCreationTime);

    unsigned int perm = (fad.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644;
    if (!follow_links && (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        buf->st_mode = S_IFLNK | 0777;
    } else if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        buf->st_mode = S_IFDIR | perm | 0111;
    } else {
        if (want_exec && has_windows_exec_permission(wpath, (uint64_t)buf->st_size)) perm |= 0111;
        buf->st_mode = S_IFREG | perm;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) mark_unix_socket(wpath, buf);
    return 0;
}

int wzsh_stat_fn(const char *path, struct wzsh_stat *buf) {
    return do_stat_path(path, buf, 1);
}

int wzsh_stat(const char *path, struct wzsh_stat *buf) {
    return do_stat_path(path, buf, 1);
}

int wzsh_lstat_fn(const char *path, struct wzsh_stat *buf) {
    return do_stat_path(path, buf, 0);
}

int wzsh_stat_noexec(const char *path, struct wzsh_stat *buf) {
    return do_stat_path(path, buf, STAT_FOLLOW | STAT_NO_EXEC);
}

int wzsh_lstat_noexec(const char *path, struct wzsh_stat *buf) {
    return do_stat_path(path, buf, STAT_NO_EXEC);
}

int wzsh_fstat_fn(int fd, struct wzsh_stat *buf) {
    if (!buf) { errno = EFAULT; return -1; }
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    int rc = fill_stat_from_handle(h, NULL, 0, buf);
    if (rc == 0 && g_fd_meta[fd].type == WZSH_FD_SOCKET) buf->st_mode = S_IFSOCK | 0777;
    if (rc == 0 && g_fd_meta[fd].type == WZSH_FD_CONSOLE_IN) buf->st_atim.tv_sec = wzsh_console_last_input();
    return rc;
}

int wzsh_access(const char *pathname, int mode) {
    struct wzsh_stat st;
    if (do_stat_path(pathname, &st, STAT_FOLLOW | (mode & X_OK ? 0 : STAT_NO_EXEC)) != 0) {
        return -1;
    }
    if ((mode & W_OK) && !(st.st_mode & S_IWUSR)) {
        errno = EACCES;
        return -1;
    }
    if ((mode & X_OK) && !(st.st_mode & S_IXUSR)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

/*
 * path で始まる名前が 1 つも無いと言い切れるか。PATH の検索はほとんどが「無い」で終わるため、
 * 拡張子ごとに調べる前に、1 回の問い合わせで済ませる。判断できないときは 0 を返す。
 */
static int no_name_starts_with(const char *path) {
    /* 実体が無くても存在するように見せている名前 */
    if (strcmp(path, "/usr/bin/env") == 0 || strcmp(path, "/bin/env") == 0) return 0;
    wchar_t pattern[WZSH_PATH_CHARS];
    if (wzsh_path_to_win32(path, pattern, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL) return 0;
    size_t len = wcslen(pattern);
    /* 260 文字以上のパスは、Windows の設定によっては検索だけが失敗する */
    if (len == 0 || len + 1 >= MAX_PATH || wzsh_is_verbatim_path(pattern)) return 0;
    /* 末尾の '.' と空白は、開くときには無視されるが、検索では文字として比べられる */
    if (wcschr(L". \\", pattern[len - 1])) return 0;
    wcscpy(pattern + len, L"*");
    WIN32_FIND_DATAW data;
    HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &data, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) {
        /* 一覧を禁止したフォルダでも、名前を指定すれば開ける。無いとは言い切れない */
        DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    FindClose(h);
    return 0;
}

/* コマンド探索 (iscom) 用: PATHEXT (.exe/.com/.cmd/.bat) を含めて実行可能ファイルが存在するか判定する */
int wzsh_has_win32_executable(const char *posix_path) {
    if (!posix_path || !*posix_path) return 0;
    if (no_name_starts_with(posix_path)) return 0;
    struct wzsh_stat st;
    if (do_stat_path(posix_path, &st, 1) == 0 && S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR)) {
        return 1;
    }
    static const char *exts[] = { ".exe", ".com", ".cmd", ".bat", NULL };
    for (int i = 0; exts[i]; i++) {
        char cand[WZSH_PATH_BYTES];
        snprintf(cand, sizeof(cand), "%s%s", posix_path, exts[i]);
        if (do_stat_path(cand, &st, 1) == 0 && S_ISREG(st.st_mode)) {
            return 1;
        }
    }
    return 0;
}

static int compare_suffix(const void *key, const void *entry) {
    return _stricmp((const char *)key, *(const char *const *)entry);
}

/*
 * 名前の拡張子から、決して実行できないファイルか判定する。PATH のフォルダからコマンドの表を作るときに使う。
 * System32 には DLL などが数千個ある。スクリプトは #! があればどの拡張子でも動くため、除くものだけを並べる。
 */
int wzsh_is_data_name(const char *name) {
    /* 二分探索のため、名前の順に並べる */
    static const char *const suffixes[] = {
        "acm", "ax", "cpl", "dat", "dll", "drv", "efi", "gif", "ico", "ini", "json", "log", "mfl", "mof",
        "msc", "mui", "nls", "ocx", "png", "ps1xml", "psd1", "psm1", "rdp", "shim", "sys", "tlb", "tsp", "uce", "xml",
    };
    const char *dot = strrchr(name, '.');
    return dot && bsearch(dot + 1, suffixes, sizeof(suffixes) / sizeof(*suffixes), sizeof(*suffixes), compare_suffix);
}

int wzsh_chmod(const char *path, mode_t mode) {
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    if (wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, &dfd) != WZSH_PATH_NORMAL) return 0;
    DWORD attr = GetFileAttributesW(wpath);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    if (mode & S_IWUSR) attr &= ~FILE_ATTRIBUTE_READONLY;
    else attr |= FILE_ATTRIBUTE_READONLY;
    if (!SetFileAttributesW(wpath, attr ? attr : FILE_ATTRIBUTE_NORMAL)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

int wzsh_fchmod(int fd, mode_t mode) {
    (void)fd;
    (void)mode;
    return 0;
}

void wzsh_sync(void) {
    fflush(NULL);
}

static mode_t s_umask_val = 0022;
mode_t wzsh_umask(mode_t mask) {
    mode_t old = s_umask_val;
    s_umask_val = mask & 0777;
    return old;
}

int wzsh_chown(const char *pathname, uid_t owner, gid_t group) {
    (void)owner; (void)group;
    struct wzsh_stat st;
    return do_stat_path(pathname, &st, 1);
}

int wzsh_fchown(int fd, uid_t owner, gid_t group) {
    (void)owner; (void)group;
    return (wzsh_fd_get_handle(fd) != INVALID_HANDLE_VALUE) ? 0 : (errno = EBADF, -1);
}

int wzsh_lchown(const char *pathname, uid_t owner, gid_t group) {
    (void)owner; (void)group;
    struct wzsh_stat st;
    return do_stat_path(pathname, &st, 0);
}

/*
 * cd の引数を、外部コマンドへそのまま渡せる "X:/..." 形式へ揃える。
 * 仮想パス (/c/..., /tmp, /) のまま $PWD に残すと、ネイティブのプログラムが解釈できない。
 * 戻り値は path そのものか、次の呼び出しまで有効な静的領域を指す。
 */
const char *wzsh_normalize_cd_path(const char *path) {
    static char buf[WZSH_PATH_BYTES];
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    path = skip_to_embedded_drive(path);
    /* "C:" に '/' を足す分も含めて入りきらない名前は、途中で切らずに返して cd を失敗させる */
    if (strlen(path) + 1 >= sizeof(buf)) return path;
    strcpy(buf, path);
    wzsh_slashes_to_posix(buf);

    int is_unc = buf[0] == '/' && buf[1] == '/' && buf[2] && buf[2] != '/';
    int is_bare_drive = isalpha((unsigned char)buf[0]) && buf[1] == ':' && buf[2] == '\0';
    if (is_bare_drive) strcat(buf, "/");
    if (isalpha((unsigned char)buf[0]) && buf[1] == ':') buf[0] = (char)toupper((unsigned char)buf[0]);
    if (buf[0] != '/' || is_unc) return buf;

    if (wzsh_path_to_win32(buf, wpath, WZSH_PATH_CHARS, &dfd) != WZSH_PATH_NORMAL) return buf;
    /* 長すぎて変換できない名前は、元のまま返して cd を失敗させる。空にすると、移動せずに成功してしまう */
    if (!wpath[0]) return buf;
    if (wpath[0] == L'\\') {
        /* ドライブ指定のない絶対パスは、現在のドライブのルートからのパスとみなす。
           ネットワーク上にいるときは現在のドライブが無いため、システムドライブを使う */
        wchar_t cwd[WZSH_PATH_CHARS];
        DWORD len = GetCurrentDirectoryW(WZSH_PATH_CHARS, cwd);
        if (len < 2 || len >= WZSH_PATH_CHARS) return buf;
        if (cwd[1] != L':' && !GetEnvironmentVariableW(L"SystemDrive", cwd, MAX_PATH)) return buf;
        size_t wlen = wcslen(wpath);
        if (wlen + 3 > WZSH_PATH_CHARS) return buf;
        memmove(wpath + 2, wpath, (wlen + 1) * sizeof(wchar_t));
        wpath[0] = cwd[0];
        wpath[1] = L':';
    }
    wzsh_win32_to_posix(wpath, buf, sizeof(buf));
    return buf;
}

int wzsh_chdir(const char *path) {
    if (!path || !*path) { errno = ENOENT; return -1; }
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, &dfd);
    if (!SetCurrentDirectoryW(wpath)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

int wzsh_fchdir(int fd) {
    HANDLE h = wzsh_fd_get_handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    wchar_t wpath[WZSH_PATH_CHARS];
    DWORD len = GetFinalPathNameByHandleW(h, wpath, WZSH_PATH_CHARS, FILE_NAME_NORMALIZED);
    if (len == 0 || len >= WZSH_PATH_CHARS) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    char posix[WZSH_PATH_BYTES];
    wzsh_win32_to_posix(wpath, posix, sizeof(posix));
    return wzsh_chdir(posix);
}

static int path_contains_reparse_point(const wchar_t *path) {
    wchar_t part[WZSH_PATH_CHARS];
    if (wcslen(path) >= WZSH_PATH_CHARS) return 0;
    wcscpy(part, path);
    for (;;) {
        DWORD attr = wzsh_get_attributes(part);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return 1;
        wchar_t *sep = wcsrchr(part, L'\\');
        if (!sep || sep - part < 3) return 0;
        *sep = L'\0';
    }
}

char *wzsh_getcwd(char *buf, size_t size) {
    wchar_t wcwd[WZSH_PATH_CHARS];
    DWORD len = GetCurrentDirectoryW(WZSH_PATH_CHARS, wcwd);
    if (len == 0) {
        wzsh_win32_err_to_errno(GetLastError());
        return NULL;
    }
    if (len >= WZSH_PATH_CHARS) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    char posix_cwd[WZSH_PATH_BYTES];
    wzsh_win32_to_posix(wcwd, posix_cwd, sizeof(posix_cwd));
    /* getcwd() は物理パスを返す規約だが、subst やネットワークドライブの表記まで変えないよう、
       途中にリンクがある場合だけ解決する */
    if (path_contains_reparse_point(wcwd)) {
        char *physical = wzsh_realpath(posix_cwd, NULL);
        if (physical) snprintf(posix_cwd, sizeof(posix_cwd), "%s", physical);
        free(physical);
    }
    size_t need = strlen(posix_cwd) + 1;
    if (!buf) {
        size_t alloc_sz = (size > need) ? size : need;
        char * dup = (char *)malloc(alloc_sz);
        if (!dup) { errno = ENOMEM; return NULL; }
        memcpy(dup, posix_cwd, need);
        return dup;
    }
    if (size < need) {
        errno = ERANGE;
        return NULL;
    }
    memcpy(buf, posix_cwd, need);
    return buf;
}

int wzsh_mkdir(const char *path, mode_t mode) {
    (void)mode;
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, &dfd);
    if (!CreateDirectoryW(wpath, NULL)) {
        wzsh_win32_err_to_errno(GetLastError());
        /* ドライブ直下は「アクセス拒否」で失敗する。POSIX と同じく「既に存在する」と報告する (zf_mkdir -p が依存する) */
        if (GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) errno = EEXIST;
        return -1;
    }
    return 0;
}

int wzsh_rmdir(const char *pathname) {
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    wzsh_path_to_win32(pathname, wpath, WZSH_PATH_CHARS, &dfd);
    if (!RemoveDirectoryW(wpath)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

/* unlink() 実装: Named Pipe クリーンアップ・ReadOnly 解除・開いたままの POSIX 削除対応 */
int wzsh_unlink(const char *pathname) {
    if (!pathname) { errno = EFAULT; return -1; }
    if (wzsh_unlink_fifo(pathname)) return 0;
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    wzsh_path_to_win32(pathname, wpath, WZSH_PATH_CHARS, &dfd);

    DWORD attr = GetFileAttributesW(wpath);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    /* ディレクトリ型シンボリックリンク / ジャンクションは RemoveDirectoryW で削除する */
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (RemoveDirectoryW(wpath)) return 0;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        errno = EISDIR;
        return -1;
    }
    if (attr & FILE_ATTRIBUTE_READONLY) {
        SetFileAttributesW(wpath, attr & ~FILE_ATTRIBUTE_READONLY);
    }

    /* Windows 10/11 POSIX 削除セマンティクス (オープン中ファイルでも即座に名前空間から除去) */
    HANDLE hDel = CreateFileW(wpath, DELETE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (hDel != INVALID_HANDLE_VALUE) {
        WZSH_FILE_DISPOSITION_INFO_EX disp = { FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS };
        /* FileDispositionInfoEx = 21 */
        BOOL ok_ex = SetFileInformationByHandle(hDel, (FILE_INFO_BY_HANDLE_CLASS)21, &disp, sizeof(disp));
        CloseHandle(hDel);
        if (ok_ex) return 0;
    }

    if (!DeleteFileW(wpath)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

/*
 * 置き換え先が開かれていても成功する、POSIX 方式の名前変更 (NTFS、Windows 10 1709 以降)。
 * MoveFileEx は開かれているファイルを置き換えられず、履歴ファイルをロックしたまま更新する zsh が失敗する。
 */
static int rename_posix(const wchar_t *from, const wchar_t *to) {
    struct {
        DWORD flags;
        HANDLE root;
        DWORD name_bytes;
        WCHAR name[WZSH_PATH_CHARS];
    } info;
    enum { RENAME_INFO_EX = 22, REPLACE_IF_EXISTS = 0x1, POSIX_SEMANTICS = 0x2 };
    info.root = NULL;
    DWORD len = GetFullPathNameW(to, WZSH_PATH_CHARS, info.name, NULL);
    if (len == 0 || len >= WZSH_PATH_CHARS) return 0;
    HANDLE h = CreateFileW(from, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    info.flags = REPLACE_IF_EXISTS | POSIX_SEMANTICS;
    info.name_bytes = len * sizeof(WCHAR);
    BOOL ok = SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)RENAME_INFO_EX, &info, sizeof(info));
    CloseHandle(h);
    return ok;
}

int wzsh_rename(const char *oldpath, const char *newpath) {
    wchar_t wold[WZSH_PATH_CHARS], wnew[WZSH_PATH_CHARS];
    int d1 = -1, d2 = -1;
    wzsh_path_to_win32(oldpath, wold, WZSH_PATH_CHARS, &d1);
    wzsh_path_to_win32(newpath, wnew, WZSH_PATH_CHARS, &d2);
    if (rename_posix(wold, wnew)) return 0;
    /* 別ボリュームへの移動や、POSIX 方式に対応しないファイルシステムでは従来の方式を使う */
    if (!MoveFileExW(wold, wnew, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

FILE *wzsh_fopen(const char *pathname, const char *mode) {
    if (!pathname || !mode) { errno = EINVAL; return NULL; }
    int flags = 0;
    int plus = (strchr(mode, '+') != NULL);
    if (mode[0] == 'r') flags = plus ? O_RDWR : O_RDONLY;
    else if (mode[0] == 'w') flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    else { errno = EINVAL; return NULL; }

    int fd = wzsh_open(pathname, flags, 0666);
    if (fd < 0) return NULL;
    FILE *fp = _fdopen(fd, mode);
    if (!fp) {
        wzsh_close(fd);
        return NULL;
    }
    return fp;
}

int wzsh_mkstemp(char *tmpl) {
    if (!tmpl) { errno = EINVAL; return -1; }
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }
    static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    uint64_t seed = ((uint64_t)GetTickCount64() << 16) ^ (uint64_t)g_my_pid;
    for (int attempt = 0; attempt < 256; attempt++) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL + (uint64_t)attempt;
        uint64_t v = seed;
        for (int i = 0; i < 6; i++) {
            tmpl[len - 6 + i] = chars[v % 62];
            v /= 62;
        }
        int fd = wzsh_open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
}

/* mktemp() 実装: 仮想パス (/tmp/...) を実パスへ解決して衝突検査を行うため、同一行の複数 =(...) でも衝突しない */
char *wzsh_mktemp(char *tmpl) {
    if (!tmpl) { errno = EINVAL; return NULL; }
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return tmpl;
    }
    static volatile LONG s_mktemp_seq = 0;
    static const char chars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 256; attempt++) {
        LONG seq = InterlockedIncrement(&s_mktemp_seq);
        uint64_t v = ((uint64_t)GetTickCount64() * 1315423911ULL) ^
                     ((uint64_t)g_my_pid << 16) ^
                     ((uint64_t)(uint32_t)seq * 2654435761ULL) ^
                     (uint64_t)attempt;
        for (int i = 0; i < 6; i++) {
            tmpl[len - 6 + i] = chars[v % 36];
            v /= 36;
        }
        wchar_t wpath[WZSH_PATH_CHARS];
        int dfd = -1;
        wzsh_path_to_win32(tmpl, wpath, WZSH_PATH_CHARS, &dfd);
        if (GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) {
            return tmpl;
        }
    }
    tmpl[0] = '\0';
    errno = EEXIST;
    return tmpl;
}

/* 変換済みの絶対パスを realpath() の戻り値の規約に合わせて返す */
static char *return_realpath(const char *path, char *resolved_path) {
    if (!resolved_path) return _strdup(path);
    if (strlen(path) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    strcpy(resolved_path, path);
    return resolved_path;
}

/* パス中の最初の ".." 要素の位置を返す。無ければ NULL。 */
static const char *find_dotdot(const char *path) {
    for (const char *p = strstr(path, "/.."); p; p = strstr(p + 1, "/..")) {
        if (p[3] == '/' || p[3] == '\0') return p;
    }
    return NULL;
}

/*
 * Win32 はリンクを辿る前に ".." を字面で打ち消すため、POSIX どおり
 * 「手前の部分を解決してから親へ上がる」処理を自前で行う。
 */
static char *realpath_through_dotdot(const char *path, const char *dotdot, char *resolved_path) {
    char *head = _strdup(path);
    if (!head) return NULL;
    head[dotdot - path] = '\0';
    char *base = wzsh_realpath(head[0] ? head : "/", NULL);
    free(head);
    if (!base) return NULL;
    char *sep = strrchr(base, '/');
    /* //server/share の親は、それ自身である */
    if (sep && (size_t)(sep - base) >= wzsh_root_length(base)) *sep = '\0';
    const char *rest = dotdot[3] ? dotdot + 3 : "/";
    size_t bytes = strlen(base) + strlen(rest) + 1;
    char *joined = (char *)malloc(bytes);
    if (joined) snprintf(joined, bytes, "%s%s", base, rest);
    free(base);
    char *result = joined ? wzsh_realpath(joined, resolved_path) : NULL;
    free(joined);
    return result;
}

/* ".." を含まないパスを解決する。".." の数だけ再帰する呼び出し元のスタックを増やさないよう、関数を分ける */
static __attribute__((noinline)) char *realpath_plain(const char *path, char *resolved_path) {
    wchar_t wpath[WZSH_PATH_CHARS], wfull[WZSH_PATH_CHARS];
    char full[WZSH_PATH_BYTES];
    int dfd = -1;
    wzsh_path_to_win32(path, wpath, WZSH_PATH_CHARS, &dfd);

    resolve_exe_suffix(wpath, WZSH_PATH_CHARS);

    HANDLE h = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD n;
    if (h != INVALID_HANDLE_VALUE) {
        n = GetFinalPathNameByHandleW(h, wfull, WZSH_PATH_CHARS, FILE_NAME_NORMALIZED);
        CloseHandle(h);
    } else if (GetLastError() == ERROR_ACCESS_DENIED || GetLastError() == ERROR_SHARING_VIOLATION) {
        /* 存在はするが開けない (pagefile.sys 等): リンクを解決せず正規化だけを行う */
        n = GetFullPathNameW(wpath, WZSH_PATH_CHARS, wfull, NULL);
    } else {
        wzsh_win32_err_to_errno(GetLastError());
        /* ネットワークの障害など、分類できない失敗。realpath() の EINVAL は「引数が NULL」だけを表し、
           zsh はそれを見ると、上の階層を試さずに諦める */
        if (errno == EINVAL) errno = EIO;
        return NULL;
    }
    if (n == 0 || n >= WZSH_PATH_CHARS) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    wzsh_win32_to_posix(wfull, full, sizeof(full));
    return return_realpath(full, resolved_path);
}

/* realpath() 実装。途中の構成要素が存在しない場合やリンクが循環している場合は POSIX と同じく失敗する */
char *wzsh_realpath(const char *path, char *resolved_path) {
    if (!path) { errno = EINVAL; return NULL; }
    if (!path[0]) { errno = ENOENT; return NULL; }
    /* zsh は末尾の要素を 1 つずつ削って再試行するため、ドライブ名だけの指定はルートとして受け入れる */
    if (isalpha((unsigned char)path[0]) && path[1] == ':' && path[2] == '\0') {
        return return_realpath(path, resolved_path);
    }
    const char *dotdot = find_dotdot(path);
    return dotdot ? realpath_through_dotdot(path, dotdot, resolved_path) : realpath_plain(path, resolved_path);
}

int wzsh_link(const char *oldpath, const char *newpath) {
    wchar_t wold[WZSH_PATH_CHARS], wnew[WZSH_PATH_CHARS];
    int d1 = -1, d2 = -1;
    wzsh_path_to_win32(oldpath, wold, WZSH_PATH_CHARS, &d1);
    wzsh_path_to_win32(newpath, wnew, WZSH_PATH_CHARS, &d2);
    if (!CreateHardLinkW(wnew, wold, NULL)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

/* リンク先の属性を調べる。相対リンクはカレントではなくリンク自身の場所を起点に解釈する */
static DWORD link_target_attributes(const wchar_t *wlnk, const wchar_t *wtgt) {
    const wchar_t *sep = wcsrchr(wlnk, L'\\');
    if (!sep || wtgt[0] == L'\\' || (wtgt[0] && wtgt[1] == L':')) return GetFileAttributesW(wtgt);
    wchar_t joined[WZSH_PATH_CHARS * 2];
    _snwprintf(joined, WZSH_PATH_CHARS * 2, L"%.*ls%ls", (int)(sep - wlnk + 1), wlnk, wtgt);
    return GetFileAttributesW(joined);
}

int wzsh_symlink(const char *target, const char *linkpath) {
    wchar_t wtgt[WZSH_PATH_CHARS], wlnk[WZSH_PATH_CHARS];
    int d1 = -1, d2 = -1;
    wzsh_path_to_win32(target, wtgt, WZSH_PATH_CHARS, &d1);
    wzsh_path_to_win32(linkpath, wlnk, WZSH_PATH_CHARS, &d2);

    if (!wtgt[0] && target[0]) {
        errno = ENAMETOOLONG;
        return -1;
    }

    DWORD flags = 0x2; /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */
    DWORD attr = link_target_attributes(wlnk, wtgt);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    }
    if (!CreateSymbolicLinkW(wlnk, wtgt, flags)) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }
    return 0;
}

/* readlink() 実装: NTFS シンボリックリンクおよびジャンクション (IO_REPARSE_TAG_MOUNT_POINT) を解決 */
ssize_t wzsh_readlink(const char *pathname, char *buf, size_t bufsiz) {
    if (!pathname || !buf || bufsiz == 0) { errno = EINVAL; return -1; }
    wchar_t wpath[WZSH_PATH_CHARS];
    int dfd = -1;
    wzsh_path_to_win32(pathname, wpath, WZSH_PATH_CHARS, &dfd);

    HANDLE h = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wzsh_win32_err_to_errno(GetLastError());
        return -1;
    }

    BYTE raw[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    DWORD ret_bytes = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0,
                              raw, sizeof(raw), &ret_bytes, NULL);
    CloseHandle(h);
    if (!ok) {
        errno = EINVAL;
        return -1;
    }

    WZSH_REPARSE_DATA_BUFFER *rdb = (WZSH_REPARSE_DATA_BUFFER *)(void *)raw;
    const wchar_t *wtarget = NULL;
    USHORT wlen = 0;

    if (rdb->ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        USHORT off = rdb->SymbolicLinkReparseBuffer.PrintNameOffset / sizeof(WCHAR);
        wlen = rdb->SymbolicLinkReparseBuffer.PrintNameLength / sizeof(WCHAR);
        if (wlen == 0) {
            off = rdb->SymbolicLinkReparseBuffer.SubstituteNameOffset / sizeof(WCHAR);
            wlen = rdb->SymbolicLinkReparseBuffer.SubstituteNameLength / sizeof(WCHAR);
        }
        wtarget = rdb->SymbolicLinkReparseBuffer.PathBuffer + off;
    } else if (rdb->ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) {
        USHORT off = rdb->MountPointReparseBuffer.PrintNameOffset / sizeof(WCHAR);
        wlen = rdb->MountPointReparseBuffer.PrintNameLength / sizeof(WCHAR);
        if (wlen == 0) {
            off = rdb->MountPointReparseBuffer.SubstituteNameOffset / sizeof(WCHAR);
            wlen = rdb->MountPointReparseBuffer.SubstituteNameLength / sizeof(WCHAR);
        }
        wtarget = rdb->MountPointReparseBuffer.PathBuffer + off;
    } else {
        errno = EINVAL;
        return -1;
    }

    wchar_t wcopy[WZSH_PATH_CHARS];
    if (wlen >= WZSH_PATH_CHARS) wlen = WZSH_PATH_CHARS - 1;
    memcpy(wcopy, wtarget, wlen * sizeof(wchar_t));
    wcopy[wlen] = L'\0';

    char posix_tgt[WZSH_PATH_BYTES];
    wzsh_win32_to_posix(wcopy, posix_tgt, sizeof(posix_tgt));
    size_t slen = strlen(posix_tgt);
    if (slen > bufsiz) slen = bufsiz;
    memcpy(buf, posix_tgt, slen);
    return (ssize_t)slen;
}
