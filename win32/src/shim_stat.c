/*
 * shim_stat.c - ファイルを開かずに属性を得る stat の近道
 *
 * GetFileInformationByName (Windows 11 24H2 以降) は、開いて閉じる手間なしに 1 回の呼び出しで属性を返す。
 * 結果は保存せず毎回 OS へ尋ねるため、直前の変更も必ず反映される。
 * 古い Windows では関数が無く、常に WZSH_NAME_UNKNOWN を返して、開いて調べる従来の方法に任せる。
 */
#include "winzsh_internal.h"

/* FileStatBasicByNameInfo が返す構造体。SDK の版によって宣言が無いため、ここで定義する */
typedef struct {
    LARGE_INTEGER file_id;
    LARGE_INTEGER creation_time;
    LARGE_INTEGER last_access_time;
    LARGE_INTEGER last_write_time;
    LARGE_INTEGER change_time;
    LARGE_INTEGER allocation_size;
    LARGE_INTEGER end_of_file;
    ULONG attributes;
    ULONG reparse_tag;
    ULONG number_of_links;
    ULONG device_type;
    ULONG device_characteristics;
    ULONG reserved;
    LARGE_INTEGER volume_serial;
    BYTE file_id_128[16];
} name_info_t;

#define INFO_CLASS_STAT_BASIC 3
#define DEVICE_TYPE_DISK      7

typedef BOOL (WINAPI *PFN_GetFileInformationByName)(PCWSTR name, int info_class, PVOID buffer, ULONG size);

static PFN_GetFileInformationByName s_query = NULL;

/* fork の前に 1 度だけ呼ぶ。環境変数 WINZSH_NO_STAT_BY_NAME は、古い Windows での経路を試験するためのもの */
void wzsh_stat_init(void) {
    if (GetEnvironmentVariableW(L"WINZSH_NO_STAT_BY_NAME", NULL, 0)) return;
    s_query = (PFN_GetFileInformationByName)(void *)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"),
                                                                   "GetFileInformationByName");
}

static FILETIME to_filetime(LARGE_INTEGER t) {
    FILETIME ft = { t.LowPart, (DWORD)t.HighPart };
    return ft;
}

/* ハンドルから得る情報と同じ形へ揃え、stat への変換を 1 か所にまとめる */
static void to_handle_info(const name_info_t *src, BY_HANDLE_FILE_INFORMATION *out) {
    out->dwFileAttributes = src->attributes;
    out->ftCreationTime = to_filetime(src->creation_time);
    out->ftLastAccessTime = to_filetime(src->last_access_time);
    out->ftLastWriteTime = to_filetime(src->last_write_time);
    out->dwVolumeSerialNumber = src->volume_serial.LowPart;
    out->nFileSizeHigh = (DWORD)src->end_of_file.HighPart;
    out->nFileSizeLow = src->end_of_file.LowPart;
    out->nNumberOfLinks = src->number_of_links;
    out->nFileIndexHigh = (DWORD)src->file_id.HighPart;
    out->nFileIndexLow = src->file_id.LowPart;
}

/*
 * パス自身の情報を得る (末尾のリンクは辿らない)。
 * リンクなどの再解析ポイント、ディスク以外、判断できない失敗は WZSH_NAME_UNKNOWN とする。
 * WZSH_NAME_MISSING のときは GetLastError() で理由を区別できる。
 * changed には、中身、属性、名前のどれかを最後に変えた時刻が入る。out の形には、この欄が無い。
 */
wzsh_name_result_t wzsh_query_by_name(const wchar_t *wpath, BY_HANDLE_FILE_INFORMATION *out, FILETIME *changed) {
    name_info_t info;
    if (!s_query) return WZSH_NAME_UNKNOWN;
    if (!s_query(wpath, INFO_CLASS_STAT_BASIC, &info, sizeof(info))) {
        DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND ? WZSH_NAME_MISSING : WZSH_NAME_UNKNOWN;
    }
    if (info.device_type != DEVICE_TYPE_DISK || (info.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return WZSH_NAME_UNKNOWN;
    }
    to_handle_info(&info, out);
    *changed = to_filetime(info.change_time);
    return WZSH_NAME_FOUND;
}

/* GetFileAttributesW と同じ結果を、可能なら開かずに得る */
DWORD wzsh_get_attributes(const wchar_t *wpath) {
    BY_HANDLE_FILE_INFORMATION info;
    FILETIME changed;
    switch (wzsh_query_by_name(wpath, &info, &changed)) {
    case WZSH_NAME_FOUND:   return info.dwFileAttributes;
    case WZSH_NAME_MISSING: return INVALID_FILE_ATTRIBUTES;
    default:                return GetFileAttributesW(wpath);
    }
}
