/*
 * shim_msys.c - 起動先が MSYS / Cygwin 製のプログラムであるかの判定
 *
 * MSYS / Cygwin 製はコマンドラインの引用規則も FD の受け取り方もネイティブ製と異なる。
 * 見分けには、実行時 DLL (msys-2.0.dll または cygwin1.dll) が PE のインポート表にあるかを用いる。
 * 判定は 1 回 0.1 ミリ秒未満であり、結果は記憶しない (fork した子で記憶しても親へは残らない)。
 */
#include "winzsh_internal.h"

#define PE_WINDOW_SIZE 65536
#define PE_MAX_IMPORTS 256
#define PE_MAX_SECTIONS 96

/* 実行ファイルの一部を読み置く窓。インポート表と DLL 名は近くに並ぶため、ほぼ 2 回の読み取りで足りる */
typedef struct {
    HANDLE file;
    DWORD start;
    DWORD len;
    BYTE data[PE_WINDOW_SIZE];
} pe_window_t;

typedef struct {
    IMAGE_SECTION_HEADER items[PE_MAX_SECTIONS];
    int count;
} pe_sections_t;

/* ファイル上の off から size バイトを返す。範囲外なら NULL */
static const BYTE *pe_bytes(pe_window_t *w, DWORD off, DWORD size) {
    if (size > PE_WINDOW_SIZE) return NULL;
    if (off < w->start || (uint64_t)off + size > (uint64_t)w->start + w->len) {
        OVERLAPPED at;
        ZeroMemory(&at, sizeof(at));
        at.Offset = off;
        w->start = off;
        w->len = 0;
        if (!ReadFile(w->file, w->data, PE_WINDOW_SIZE, &w->len, &at) || w->len < size) return NULL;
    }
    return w->data + (off - w->start);
}

/* メモリ上の相対位置 (RVA) を、ファイル上の位置へ直す。どの節にも無ければ 0 */
static DWORD rva_to_offset(const pe_sections_t *s, DWORD rva) {
    for (int i = 0; i < s->count; i++) {
        DWORD base = s->items[i].VirtualAddress;
        if (rva >= base && rva - base < s->items[i].SizeOfRawData) {
            return s->items[i].PointerToRawData + (rva - base);
        }
    }
    return 0;
}

/* PE の見出しを読み、節の一覧とインポート表の RVA を得る。64bit の PE でなければ 0 を返す */
static DWORD read_pe_headers(pe_window_t *w, pe_sections_t *sections) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)(const void *)pe_bytes(w, 0, sizeof(*dos));
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return 0;
    DWORD nt_off = (DWORD)dos->e_lfanew;
    IMAGE_NT_HEADERS64 nt;
    const BYTE *p = pe_bytes(w, nt_off, sizeof(nt));
    if (!p) return 0;
    memcpy(&nt, p, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    if (nt.FileHeader.NumberOfSections > PE_MAX_SECTIONS) return 0;

    DWORD table = nt_off + (DWORD)offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    DWORD bytes = nt.FileHeader.NumberOfSections * (DWORD)sizeof(IMAGE_SECTION_HEADER);
    p = pe_bytes(w, table, bytes);
    if (!p) return 0;
    memcpy(sections->items, p, bytes);
    sections->count = nt.FileHeader.NumberOfSections;
    return nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
}

static int is_msys_runtime(const char *dll) {
    return _stricmp(dll, "msys-2.0.dll") == 0 || _stricmp(dll, "cygwin1.dll") == 0;
}

/* インポート表に MSYS / Cygwin の実行時 DLL があるか。あればその名前を dll へ写す */
static int find_msys_import(pe_window_t *w, char *dll, size_t cap) {
    static pe_sections_t sections;
    DWORD table = rva_to_offset(&sections, read_pe_headers(w, &sections));
    for (DWORD i = 0; table && i < PE_MAX_IMPORTS; i++) {
        const BYTE *p = pe_bytes(w, table + i * (DWORD)sizeof(IMAGE_IMPORT_DESCRIPTOR), sizeof(IMAGE_IMPORT_DESCRIPTOR));
        if (!p) return 0;
        IMAGE_IMPORT_DESCRIPTOR entry;
        memcpy(&entry, p, sizeof(entry));
        if (!entry.Name) return 0;
        char name[16] = {0};
        p = pe_bytes(w, rva_to_offset(&sections, entry.Name), sizeof(name) - 1);
        if (!p) continue;
        memcpy(name, p, sizeof(name) - 1);
        if (!is_msys_runtime(name)) continue;
        snprintf(dll, cap, "%s", name);
        return 1;
    }
    return 0;
}

/* path 自身が MSYS / Cygwin 製であるか。dll には実行時 DLL の名前を返す */
int wzsh_msys_runtime_of(const wchar_t *path, char *dll, size_t cap) {
    static pe_window_t window;
    window.file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, 0, NULL);
    if (window.file == INVALID_HANDLE_VALUE) return 0;
    window.start = window.len = 0;
    int found = find_msys_import(&window, dll, cap);
    CloseHandle(window.file);
    return found;
}

static int is_msys_image(const wchar_t *path) {
    char dll[16];
    return wzsh_msys_runtime_of(path, dll, sizeof(dll));
}

/*
 * Git for Windows の bin\bash.exe と bin\sh.exe はネイティブ製の起動役であり、受け取ったコマンドラインを
 * そのまま ..\usr\bin にある同名の MSYS 製プログラムへ渡す。その実体のパスを返す。起動役でなければ 0
 */
static int find_git_shell(const wchar_t *path, wchar_t *real, size_t cap) {
    const wchar_t *leaf = wcsrchr(path, L'\\');
    if (!leaf || leaf - path < 4 || _wcsnicmp(leaf - 4, L"\\bin", 4) != 0) return 0;
    if (_wcsicmp(leaf, L"\\bash.exe") != 0 && _wcsicmp(leaf, L"\\sh.exe") != 0) return 0;
    int n = _snwprintf(real, cap, L"%.*ls\\usr\\bin%ls", (int)(leaf - 4 - path), path, leaf);
    return n > 0 && (size_t)n < cap && is_msys_image(real);
}

/* scoop の shim は、残りの引数をコマンドラインの綴りのまま実体へ渡す。実体のパスを返す。shim でなければ 0、固定の引数を足す shim なら 2 */
int wzsh_find_scoop_target(const wchar_t *path, wchar_t *target, int cap) {
    char posix[WZSH_PATH_BYTES];
    wzsh_win32_to_posix(path, posix, sizeof(posix));
    int found = wzsh_follow_scoop_shim(posix, sizeof(posix));
    int dfd = -1;
    return found && wzsh_path_to_win32(posix, target, cap, &dfd) == WZSH_PATH_NORMAL ? found : 0;
}

/* path を起動したときに動く MSYS / Cygwin 製のプログラムを返す。MSYS 製でなければ 0、Git の起動役を経由するなら 2 */
int wzsh_find_msys_program(const wchar_t *path, wchar_t *real, size_t cap) {
    wchar_t target[WZSH_PATH_CHARS];
    if (!is_msys_image(path) && wzsh_find_scoop_target(path, target, WZSH_PATH_CHARS)) path = target;
    if (!is_msys_image(path)) return find_git_shell(path, real, cap) ? 2 : 0;
    if (wcslen(path) >= cap) return 0;
    wcscpy(real, path);
    return 1;
}

/* 起動先が、引数を MSYS / Cygwin の規則で読むか、FD を直接渡せるかを判定する */
wzsh_exe_kind_t wzsh_classify_executable(const wchar_t *path) {
    if (is_msys_image(path)) return WZSH_EXE_MSYS;
    wchar_t real[WZSH_PATH_CHARS];
    return wzsh_find_msys_program(path, real, WZSH_PATH_CHARS) ? WZSH_EXE_MSYS_LAUNCHER : WZSH_EXE_NATIVE;
}
