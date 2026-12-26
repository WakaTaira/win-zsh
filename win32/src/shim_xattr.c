/*
 * shim_xattr.c - 拡張属性 (getxattr など)
 *
 * 属性 name を、NTFS の代替データストリーム「ファイル名:name」で表す。user. などの接頭辞は求めない。
 * Windows が付ける Zone.Identifier なども、そのまま属性として見える。
 */
#define WINZSH_SHIM_IMPL 1
#include "winzsh_internal.h"
#include <sys/xattr.h>

#define XATTR_PATH_MAX (WZSH_PATH_CHARS)
#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

static int fail(int err) {
    errno = err;
    return -1;
}

/*
 * 絶対パスの先頭に「\\?\」を付ける。付けないと、属性名の末尾の「.」と空白が取り除かれて別の属性を指し、
 * 属性名を含めた長さも 260 文字までに限られる。
 */
static int to_verbatim(const wchar_t *full, wchar_t *out) {
    const wchar_t *prefix = L"\\\\?\\";
    if (wcsncmp(full, L"\\\\?\\", 4) == 0 || wcsncmp(full, L"\\\\.\\", 4) == 0) {
        prefix = L"";
    } else if (wcsncmp(full, L"\\\\", 2) == 0) {
        prefix = L"\\\\?\\UNC\\";
        full += 2;
    }
    if (wcslen(prefix) + wcslen(full) >= XATTR_PATH_MAX) return fail(ENAMETOOLONG);
    wcscpy(out, prefix);
    wcscat(out, full);
    return 0;
}

/* 末尾が / のリンクは、リンク自体ではなく指す先のフォルダを表す */
static int ends_with_slash(const char *path) {
    size_t len = strlen(path);
    return len > 0 && (path[len - 1] == '/' || path[len - 1] == '\\');
}

/*
 * 実在するファイルの絶対パスを求める。1 文字のファイル名に「:属性名」を付けるとドライブ名と読まれるため、
 * 相対パスのままでは扱えない。
 */
static int locate_file(const char *path, int follow, wchar_t *out) {
    wchar_t wide[XATTR_PATH_MAX], full[XATTR_PATH_MAX];
    int fd = -1;
    if (wzsh_path_to_win32(path, wide, XATTR_PATH_MAX, &fd) != WZSH_PATH_NORMAL) return fail(EOPNOTSUPP);
    if (follow || ends_with_slash(path)) {
        char *real = wzsh_realpath(path, NULL);
        if (!real) return -1;
        wzsh_path_to_win32(real, wide, XATTR_PATH_MAX, &fd);
        free(real);
    }
    DWORD n = GetFullPathNameW(wide, XATTR_PATH_MAX, full, NULL);
    if (n == 0 || n >= XATTR_PATH_MAX) return fail(ENAMETOOLONG);
    if (to_verbatim(full, out) != 0) return -1;
    if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return 0;
    wzsh_win32_err_to_errno(GetLastError());
    return -1;
}

/* 「ファイルの絶対パス:属性名」を作る */
static int locate_stream(const char *path, const char *name, int follow, wchar_t *out) {
    wchar_t wname[256];
    if (!name[0] || strpbrk(name, ":/\\")) return fail(EINVAL);
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wname, 256) == 0) {
        return fail(GetLastError() == ERROR_NO_UNICODE_TRANSLATION ? EILSEQ : ERANGE);
    }
    if (locate_file(path, follow, out) != 0) return -1;
    size_t len = wcslen(out);
    if (len + wcslen(wname) + 2 > XATTR_PATH_MAX) return fail(ENAMETOOLONG);
    out[len] = L':';
    wcscpy(out + len + 1, wname);
    return 0;
}

/* ファイル自体は実在を確かめてあるため、「見つからない」は属性が無いことを表す */
static int fail_stream(DWORD err) {
    if (err == ERROR_FILE_NOT_FOUND) return fail(ENODATA);
    /* FAT など、ストリームの無いファイルシステム */
    if (err == ERROR_INVALID_NAME || err == ERROR_INVALID_PARAMETER) return fail(EOPNOTSUPP);
    wzsh_win32_err_to_errno(err);
    return -1;
}

static HANDLE open_stream(const wchar_t *stream, DWORD access, DWORD disposition) {
    return CreateFileW(stream, access, SHARE_ALL, NULL, disposition, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

static ssize_t read_stream(HANDLE h, void *value, size_t size) {
    LARGE_INTEGER length;
    if (!GetFileSizeEx(h, &length)) return fail_stream(GetLastError());
    if (length.QuadPart > INT_MAX) return fail(E2BIG);
    if (size == 0) return (ssize_t)length.QuadPart;
    if ((size_t)length.QuadPart > size) return fail(ERANGE);
    DWORD got = 0;
    if (!ReadFile(h, value, (DWORD)length.QuadPart, &got, NULL)) return fail_stream(GetLastError());
    return (ssize_t)got;
}

static ssize_t get_attribute(const char *path, const char *name, void *value, size_t size, int follow) {
    wchar_t stream[XATTR_PATH_MAX];
    if (locate_stream(path, name, follow, stream) != 0) return -1;
    HANDLE h = open_stream(stream, GENERIC_READ, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE) return fail_stream(GetLastError());
    ssize_t result = read_stream(h, value, size);
    CloseHandle(h);
    return result;
}

/* 書き込みによってファイル本体の更新時刻が変わらないようにする。Linux でも変わるのは状態変更時刻だけである */
static void keep_modification_time(HANDLE h) {
    FILETIME unchanged = { 0xFFFFFFFF, 0xFFFFFFFF };
    SetFileTime(h, NULL, NULL, &unchanged);
}

static int set_attribute(const char *path, const char *name, const void *value, size_t size, int follow) {
    wchar_t stream[XATTR_PATH_MAX];
    if (size > INT_MAX) return fail(E2BIG);
    if (locate_stream(path, name, follow, stream) != 0) return -1;
    HANDLE h = open_stream(stream, GENERIC_WRITE, OPEN_ALWAYS);
    if (h == INVALID_HANDLE_VALUE) return fail_stream(GetLastError());
    keep_modification_time(h);
    DWORD written = 0;
    int ok = WriteFile(h, value, (DWORD)size, &written, NULL) && SetEndOfFile(h);
    DWORD err = GetLastError();
    CloseHandle(h);
    return ok ? 0 : fail_stream(err);
}

static int remove_attribute(const char *path, const char *name, int follow) {
    wchar_t stream[XATTR_PATH_MAX];
    if (locate_stream(path, name, follow, stream) != 0) return -1;
    return DeleteFileW(stream) ? 0 : fail_stream(GetLastError());
}

/* 「:名前:$DATA」から名前を取り出し、終端を含めた長さを返す。ファイル本体を表す「::$DATA」なら 0 を返す */
static size_t attribute_name(wchar_t *stream, char *name, int cap) {
    wchar_t *end = wcschr(stream + 1, L':');
    if (end) *end = L'\0';
    if (!stream[1]) return 0;
    wzsh_wide_to_utf8(stream + 1, name, cap);
    return strlen(name) + 1;
}

static ssize_t list_attributes(const char *path, char *list, size_t size, int follow) {
    wchar_t file[XATTR_PATH_MAX];
    if (locate_file(path, follow, file) != 0) return -1;
    WIN32_FIND_STREAM_DATA data;
    HANDLE find = FindFirstStreamW(file, FindStreamInfoStandard, &data, 0);
    if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_HANDLE_EOF ? 0 : fail_stream(GetLastError());
    size_t total = 0;
    int fits = 1;
    do {
        char name[MAX_PATH * 3];
        size_t len = attribute_name(data.cStreamName, name, sizeof(name));
        fits = size == 0 || total + len <= size;
        if (size > 0 && fits) memcpy(list + total, name, len);
        total += len;
    } while (fits && FindNextStreamW(find, &data));
    FindClose(find);
    return fits ? (ssize_t)total : fail(ERANGE);
}

ssize_t wzsh_getxattr(const char *path, const char *name, void *value, size_t size) {
    return get_attribute(path, name, value, size, 1);
}

ssize_t wzsh_lgetxattr(const char *path, const char *name, void *value, size_t size) {
    return get_attribute(path, name, value, size, 0);
}

ssize_t wzsh_listxattr(const char *path, char *list, size_t size) {
    return list_attributes(path, list, size, 1);
}

ssize_t wzsh_llistxattr(const char *path, char *list, size_t size) {
    return list_attributes(path, list, size, 0);
}

int wzsh_setxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    (void)flags;
    return set_attribute(path, name, value, size, 1);
}

int wzsh_lsetxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    (void)flags;
    return set_attribute(path, name, value, size, 0);
}

int wzsh_removexattr(const char *path, const char *name) {
    return remove_attribute(path, name, 1);
}

int wzsh_lremovexattr(const char *path, const char *name) {
    return remove_attribute(path, name, 0);
}
