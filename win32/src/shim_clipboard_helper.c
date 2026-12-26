/*
 * shim_clipboard_helper.c - クリップボードを読み書きする補助プロセス (zsh.exe --winzsh-clipboard ...)
 *
 * 他のプログラムの応答待ちで固まっても zsh を巻き込まないよう、1 回の読み書きごとに独立したプロセスで行う。
 * 画像の変換に使う gdiplus.dll と ole32.dll は、必要になったときだけ読み込む。
 * user32.dll も、リンクせずにここで読み込む。これを読み込んだプロセスは GUI アプリとみなされ、
 * ログオフとシャットダウンの通知 (CTRL_LOGOFF_EVENT、CTRL_SHUTDOWN_EVENT) が届かなくなるためである。
 */
#include "winzsh_internal.h"
#include "winzsh_clipboard.h"
#include <objidl.h>

/* --- user32.dll の関数 --- */
#define USER32_FUNCTIONS(X) \
    X(CloseClipboard) X(CreateWindowExW) X(EmptyClipboard) X(EnumClipboardFormats) X(GetClipboardData) \
    X(GetClipboardFormatNameW) X(IsClipboardFormatAvailable) X(OpenClipboard) X(RegisterClipboardFormatW) \
    X(SetClipboardData)

#define DECLARE_FUNCTION(name) __typeof__(&name) name;
static struct { USER32_FUNCTIONS(DECLARE_FUNCTION) } s_user32;

static int load_user32(void) {
    HMODULE dll = LoadLibraryExW(L"user32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return -1;
#define RESOLVE_FUNCTION(name) \
    if (!(s_user32.name = (__typeof__(&name))(void *)GetProcAddress(dll, #name))) return -1;
    USER32_FUNCTIONS(RESOLVE_FUNCTION)
    return 0;
}

#define CloseClipboard             s_user32.CloseClipboard
#define CreateWindowExW            s_user32.CreateWindowExW
#define EmptyClipboard             s_user32.EmptyClipboard
#define EnumClipboardFormats       s_user32.EnumClipboardFormats
#define GetClipboardData           s_user32.GetClipboardData
#define GetClipboardFormatNameW    s_user32.GetClipboardFormatNameW
#define IsClipboardFormatAvailable s_user32.IsClipboardFormatAvailable
#define OpenClipboard              s_user32.OpenClipboard
#define RegisterClipboardFormatW   s_user32.RegisterClipboardFormatW
#define SetClipboardData           s_user32.SetClipboardData

#define OPEN_RETRY_MS 3000
#define DIB_BYTES_MAX 0x7fffff00u

typedef struct {
    BYTE *data;
    size_t len;
} blob_t;

static int fail(wzsh_clip_status_t status) { return (int)status; }

/* --- 共通の入出力 --- */

/* 標準入力を最後まで読む */
static int read_input(blob_t *in) {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    size_t cap = 65536;
    in->len = 0;
    in->data = (BYTE *)malloc(cap + 1);
    while (in->data) {
        DWORD got = 0;
        size_t room = cap - in->len;
        if (!ReadFile(h, in->data + in->len, room > 0x10000000 ? 0x10000000 : (DWORD)room, &got, NULL) && got == 0) {
            DWORD err = GetLastError();
            return err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF ? 0 : -1;
        }
        if (got == 0) return 0;
        in->len += got;
        if (in->len < cap) continue;
        cap *= 2;
        BYTE *bigger = (BYTE *)realloc(in->data, cap + 1);
        if (!bigger) break;
        in->data = bigger;
    }
    return -1;
}

static int write_output(const void *data, size_t len) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    const BYTE *p = (const BYTE *)data;
    while (len > 0) {
        DWORD done = 0;
        if (!WriteFile(h, p, len > 0x10000000 ? 0x10000000 : (DWORD)len, &done, NULL)) {
            /* 読み手が途中で閉じた場合は、失敗として扱わない */
            DWORD err = GetLastError();
            return err == ERROR_NO_DATA || err == ERROR_BROKEN_PIPE ? WZSH_CLIP_OK : WZSH_CLIP_FAILED;
        }
        p += done;
        len -= done;
    }
    return WZSH_CLIP_OK;
}

/* クリップボードを開く。他のプログラムが使っている間は、短い間隔で試し直す */
static int open_clipboard(HWND owner) {
    ULONGLONG deadline = GetTickCount64() + OPEN_RETRY_MS;
    while (!OpenClipboard(owner)) {
        if (GetTickCount64() > deadline) return 0;
        Sleep(10);
    }
    return 1;
}

/* 今の内容の写しを取る。形式が無ければ len = 0 と data = NULL になる */
static blob_t copy_format(UINT format) {
    blob_t out = { NULL, 0 };
    HANDLE h = GetClipboardData(format);
    const void *p = h ? GlobalLock(h) : NULL;
    if (!p) return out;
    out.len = GlobalSize(h);
    out.data = (BYTE *)calloc(1, out.len + 4);
    if (out.data) memcpy(out.data, p, out.len);
    GlobalUnlock(h);
    return out;
}

/* --- 書き込む内容の一覧 --- */

typedef struct {
    UINT format;
    blob_t body;
} clip_item_t;

static HGLOBAL to_global(const blob_t *body) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, body->len ? body->len : 1);
    void *p = h ? GlobalLock(h) : NULL;
    if (!p) return NULL;
    memcpy(p, body->data, body->len);
    GlobalUnlock(h);
    return h;
}

static int put_items(const clip_item_t *items, int n) {
    for (int i = 0; i < n; i++) {
        HGLOBAL h = to_global(&items[i].body);
        if (!h || !SetClipboardData(items[i].format, h)) return WZSH_CLIP_FAILED;
    }
    return WZSH_CLIP_OK;
}

/* クリップボードの所有者にするための、表示されないウィンドウ */
static HWND create_owner_window(void) {
    return CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
}

/* 用意した内容で置き換える。内容の用意は、必ず開く前に済ませておく */
static int replace_clipboard(const clip_item_t *items, int n) {
    if (!open_clipboard(create_owner_window())) return fail(WZSH_CLIP_BUSY);
    int status = EmptyClipboard() ? put_items(items, n) : WZSH_CLIP_FAILED;
    CloseClipboard();
    return status;
}

/* --- テキスト --- */

/* UTF-16 の CRLF を LF にし、UTF-8 で書き出す */
static int write_wide_text(wchar_t *text, size_t len) {
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == L'\r' && i + 1 < len && text[i + 1] == L'\n') continue;
        text[n++] = text[i];
    }
    if (n == 0) return WZSH_CLIP_OK;
    if (n > 0x20000000) return fail(WZSH_CLIP_FAILED);
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, (int)n, NULL, 0, NULL, NULL);
    char *out = (char *)malloc((size_t)bytes);
    if (!out || !WideCharToMultiByte(CP_UTF8, 0, text, (int)n, out, bytes, NULL, NULL)) return fail(WZSH_CLIP_FAILED);
    return write_output(out, (size_t)bytes);
}

static int get_text(void) {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return fail(WZSH_CLIP_NO_FORMAT);
    blob_t raw = copy_format(CF_UNICODETEXT);
    CloseClipboard();
    if (!raw.data) return fail(WZSH_CLIP_FAILED);
    wchar_t *text = (wchar_t *)raw.data;
    return write_wide_text(text, wcsnlen(text, raw.len / sizeof(wchar_t)));
}

/* UTF-8 を、改行を CRLF にした UTF-16 (終端付き) へ変える。別の文字に化ける入力は受け付けない */
static int text_to_wide(const blob_t *in, blob_t *out) {
    if (in->len > 0x20000000) return fail(WZSH_CLIP_FAILED);
    if (memchr(in->data, 0, in->len)) return fail(WZSH_CLIP_BAD_TEXT);
    int n = in->len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (char *)in->data, (int)in->len, NULL, 0) : 0;
    if (in->len && n == 0) return fail(WZSH_CLIP_BAD_TEXT);
    wchar_t *wide = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t));
    wchar_t *text = (wchar_t *)malloc(((size_t)n * 2 + 1) * sizeof(wchar_t));
    if (!wide || !text) return fail(WZSH_CLIP_FAILED);
    if (n) MultiByteToWideChar(CP_UTF8, 0, (char *)in->data, (int)in->len, wide, n);
    size_t len = 0;
    for (int i = 0; i < n; i++) {
        if (wide[i] == L'\n' && (i == 0 || wide[i - 1] != L'\r')) text[len++] = L'\r';
        text[len++] = wide[i];
    }
    text[len++] = L'\0';
    free(wide);
    out->data = (BYTE *)text;
    out->len = len * sizeof(wchar_t);
    return WZSH_CLIP_OK;
}

static int set_text(const blob_t *in) {
    clip_item_t item = { CF_UNICODETEXT, { NULL, 0 } };
    int status = text_to_wide(in, &item.body);
    if (status != WZSH_CLIP_OK) return status;
    /* 何も書かずに閉じた場合は、ファイルの切り詰めと同じく空にする */
    return replace_clipboard(&item, in->len ? 1 : 0);
}

/* 今のテキストの後ろへ足す。読み取りと書き込みの間に他のプログラムを割り込ませない */
static int append_text(const blob_t *in) {
    blob_t tail;
    int status = text_to_wide(in, &tail);
    if (status != WZSH_CLIP_OK || in->len == 0) return status;
    if (!open_clipboard(create_owner_window())) return fail(WZSH_CLIP_BUSY);
    blob_t old = copy_format(CF_UNICODETEXT);
    if (!old.data && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        CloseClipboard();
        return fail(WZSH_CLIP_FAILED);
    }
    size_t keep = old.data ? wcsnlen((wchar_t *)old.data, old.len / sizeof(wchar_t)) * sizeof(wchar_t) : 0;
    clip_item_t item = { CF_UNICODETEXT, { (BYTE *)malloc(keep + tail.len), keep + tail.len } };
    status = WZSH_CLIP_FAILED;
    if (item.body.data) {
        memcpy(item.body.data, old.data ? old.data : tail.data, keep);
        memcpy(item.body.data + keep, tail.data, tail.len);
        if (EmptyClipboard()) status = put_items(&item, 1);
    }
    CloseClipboard();
    return status;
}

/* --- HTML ("HTML Format" は、位置を記した見出しの後に UTF-8 の本文が続く) --- */

static const char HTML_OPEN[] = "<html><body>\r\n<!--StartFragment-->";
static const char HTML_CLOSE[] = "<!--EndFragment-->\r\n</body></html>";

static long header_offset(const char *text, const char *name) {
    const char *p = strstr(text, name);
    return p ? strtol(p + strlen(name), NULL, 10) : -1;
}

static int get_html(void) {
    UINT format = RegisterClipboardFormatW(L"HTML Format");
    if (!IsClipboardFormatAvailable(format)) return fail(WZSH_CLIP_NO_FORMAT);
    blob_t raw = copy_format(format);
    CloseClipboard();
    if (!raw.data) return fail(WZSH_CLIP_FAILED);
    const char *text = (const char *)raw.data;
    long start = header_offset(text, "StartFragment:"), end = header_offset(text, "EndFragment:");
    if (start < 0 || end < start || (size_t)end > raw.len) return fail(WZSH_CLIP_FAILED);
    return write_output(text + start, (size_t)(end - start));
}

static int set_html(const blob_t *in) {
    static const char header[] = "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\n"
                                 "StartFragment:%010zu\r\nEndFragment:%010zu\r\n";
    int hlen = snprintf(NULL, 0, header, (size_t)0, (size_t)0, (size_t)0, (size_t)0);
    size_t start = (size_t)hlen + strlen(HTML_OPEN), end = start + in->len, total = end + strlen(HTML_CLOSE);
    if (total > 0x7fffffff) return fail(WZSH_CLIP_FAILED);
    char *out = (char *)malloc(total + 1);
    if (!out) return fail(WZSH_CLIP_FAILED);
    snprintf(out, total + 1, header, (size_t)hlen, total, start, end);
    memcpy(out + hlen, HTML_OPEN, strlen(HTML_OPEN));
    memcpy(out + start, in->data, in->len);
    memcpy(out + end, HTML_CLOSE, sizeof(HTML_CLOSE));
    clip_item_t item = { RegisterClipboardFormatW(L"HTML Format"), { (BYTE *)out, total + 1 } };
    return replace_clipboard(&item, 1);
}

/* --- ファイルの一覧 (CF_HDROP) --- */

typedef struct {
    DWORD offset;
    POINT pt;
    BOOL non_client;
    BOOL wide;
} dropfiles_t;

static int get_files(void) {
    if (!IsClipboardFormatAvailable(CF_HDROP)) return fail(WZSH_CLIP_NO_FORMAT);
    blob_t raw = copy_format(CF_HDROP);
    CloseClipboard();
    const dropfiles_t *head = (const dropfiles_t *)raw.data;
    if (!raw.data || raw.len < sizeof(*head) || head->offset > raw.len || !head->wide) return fail(WZSH_CLIP_FAILED);
    wchar_t *p = (wchar_t *)(raw.data + head->offset);
    const wchar_t *limit = (const wchar_t *)(raw.data + raw.len);
    int status = WZSH_CLIP_OK;
    while (status == WZSH_CLIP_OK && p < limit && *p) {
        wzsh_restore_names(p);
        char *path = wzsh_wide_dup_utf8(p);
        if (!path) return fail(WZSH_CLIP_FAILED);
        wzsh_slashes_to_posix(path);
        size_t n = strlen(path);
        path[n] = '\n';
        status = write_output(path, n + 1);
        free(path);
        p += wcslen(p) + 1;
    }
    return status;
}

/* 1 行のパスを、実在する絶対パスへ直して足す */
static int add_file(wchar_t **p, const wchar_t *limit, const char *line) {
    wchar_t wide[WZSH_PATH_CHARS], full[WZSH_PATH_CHARS];
    if (wzsh_path_to_win32(line, wide, WZSH_PATH_CHARS, NULL) != WZSH_PATH_NORMAL) return 0;
    DWORD n = GetFullPathNameW(wide, WZSH_PATH_CHARS, full, NULL);
    if (n == 0 || n >= WZSH_PATH_CHARS || *p + n + 2 > limit) return 0;
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return 0;
    memcpy(*p, full, (n + 1) * sizeof(wchar_t));
    *p += n + 1;
    return 1;
}

static int set_files(blob_t *in) {
    if (in->len == 0 || memchr(in->data, 0, in->len)) return fail(WZSH_CLIP_BAD_FILE);
    size_t lines = 1;
    in->data[in->len] = '\0';
    for (size_t i = 0; i < in->len; i++) lines += in->data[i] == '\n';
    size_t bytes = sizeof(dropfiles_t) + (lines * WZSH_PATH_CHARS + 1) * sizeof(wchar_t);
    dropfiles_t *head = (dropfiles_t *)calloc(1, bytes);
    if (!head) return fail(WZSH_CLIP_FAILED);
    head->offset = sizeof(*head);
    head->wide = TRUE;
    wchar_t *p = (wchar_t *)(head + 1), *limit = (wchar_t *)((BYTE *)head + bytes);
    for (char *line = strtok((char *)in->data, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        if (!add_file(&p, limit, line)) return fail(WZSH_CLIP_BAD_FILE);
    }
    if (p == (wchar_t *)(head + 1)) return fail(WZSH_CLIP_BAD_FILE);
    *p++ = L'\0';
    /* 貼り付けたときに、移動ではなく複写になるよう明示する */
    static DWORD effect_copy = 1;
    clip_item_t items[2] = {
        { CF_HDROP, { (BYTE *)head, (size_t)((BYTE *)p - (BYTE *)head) } },
        { RegisterClipboardFormatW(L"Preferred DropEffect"), { (BYTE *)&effect_copy, sizeof(effect_copy) } },
    };
    return replace_clipboard(items, 2);
}

/* --- 形式の一覧 --- */

static const struct { UINT id; const char *name; } s_standard[] = {
    { CF_TEXT, "CF_TEXT" }, { CF_BITMAP, "CF_BITMAP" }, { CF_METAFILEPICT, "CF_METAFILEPICT" },
    { CF_SYLK, "CF_SYLK" }, { CF_DIF, "CF_DIF" }, { CF_TIFF, "CF_TIFF" }, { CF_OEMTEXT, "CF_OEMTEXT" },
    { CF_DIB, "CF_DIB" }, { CF_PALETTE, "CF_PALETTE" }, { CF_PENDATA, "CF_PENDATA" }, { CF_RIFF, "CF_RIFF" },
    { CF_WAVE, "CF_WAVE" }, { CF_UNICODETEXT, "CF_UNICODETEXT" }, { CF_ENHMETAFILE, "CF_ENHMETAFILE" },
    { CF_HDROP, "CF_HDROP" }, { CF_LOCALE, "CF_LOCALE" }, { CF_DIBV5, "CF_DIBV5" },
};

static void format_name(UINT id, char *out, int cap) {
    wchar_t wide[256];
    for (size_t i = 0; i < sizeof(s_standard) / sizeof(s_standard[0]); i++) {
        if (s_standard[i].id == id) {
            snprintf(out, (size_t)cap, "%s", s_standard[i].name);
            return;
        }
    }
    if (GetClipboardFormatNameW(id, wide, 256)) {
        wzsh_wide_to_utf8(wide, out, cap);
    } else {
        snprintf(out, (size_t)cap, "#%u", id);
    }
}

/* 1 行に 1 つずつ、Windows での名前を並べる */
static int get_formats(void) {
    char out[16384];
    size_t n = 0;
    for (UINT id = EnumClipboardFormats(0); id && n + 1024 < sizeof(out); id = EnumClipboardFormats(id)) {
        format_name(id, out + n, 1000);
        n += strlen(out + n);
        out[n++] = '\n';
    }
    CloseClipboard();
    return write_output(out, n);
}

/* --- 画像 (GDI+) --- */

typedef struct {
    UINT32 version;
    void *debug_callback;
    BOOL no_thread;
    BOOL no_codecs;
} gdip_input_t;

typedef struct {
    UINT width, height;
    INT stride;
    INT pixel_format;
    void *scan0;
    ULONG_PTR reserved;
} gdip_bits_t;

#define PIXEL_32ARGB 0x26200A
#define PIXEL_32RGB  0x022009
#define LOCK_READ_WRITE_TO_USER_BUF 5   /* ImageLockModeRead | ImageLockModeUserInputBuf */

static const CLSID PNG_ENCODER = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };

typedef void GpImage;
static struct {
    int (WINAPI *Startup)(ULONG_PTR *, const gdip_input_t *, void *);
    int (WINAPI *FromStream)(IStream *, GpImage **);
    int (WINAPI *FromScan0)(INT, INT, INT, INT, BYTE *, GpImage **);
    int (WINAPI *FromDib)(const BITMAPINFO *, void *, GpImage **);
    int (WINAPI *Save)(GpImage *, IStream *, const CLSID *, const void *);
    int (WINAPI *Width)(GpImage *, UINT *);
    int (WINAPI *Height)(GpImage *, UINT *);
    int (WINAPI *LockBits)(GpImage *, const RECT *, UINT, INT, gdip_bits_t *);
    int (WINAPI *UnlockBits)(GpImage *, gdip_bits_t *);
    HRESULT (WINAPI *CreateStream)(HGLOBAL, BOOL, IStream **);
    HRESULT (WINAPI *StreamMemory)(IStream *, HGLOBAL *);
} gdip;

static int load_gdiplus(void) {
    HMODULE g = LoadLibraryExW(L"gdiplus.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE o = LoadLibraryExW(L"ole32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g || !o) return 0;
#define LOAD(field, dll, name) if (!(gdip.field = (__typeof__(gdip.field))(void *)GetProcAddress(dll, name))) return 0
    LOAD(Startup, g, "GdiplusStartup");
    LOAD(FromStream, g, "GdipCreateBitmapFromStream");
    LOAD(FromScan0, g, "GdipCreateBitmapFromScan0");
    LOAD(FromDib, g, "GdipCreateBitmapFromGdiDib");
    LOAD(Save, g, "GdipSaveImageToStream");
    LOAD(Width, g, "GdipGetImageWidth");
    LOAD(Height, g, "GdipGetImageHeight");
    LOAD(LockBits, g, "GdipBitmapLockBits");
    LOAD(UnlockBits, g, "GdipBitmapUnlockBits");
    LOAD(CreateStream, o, "CreateStreamOnHGlobal");
    LOAD(StreamMemory, o, "GetHGlobalFromStream");
#undef LOAD
    ULONG_PTR token;
    gdip_input_t input = { 1, NULL, FALSE, FALSE };
    return gdip.Startup(&token, &input, NULL) == 0;
}

/* DIB の見出しから、画素の並びと位置を読み取ったもの */
typedef struct {
    const BITMAPINFO *info;
    BYTE *bits;
    LONG width, height;         /* height は絶対値 */
    int top_down;
    size_t stride;
} dib_view_t;

/* 見出しの後ろに続く、マスクと色表の大きさを返す */
static size_t dib_color_bytes(const BITMAPINFOHEADER *h) {
    if (h->biBitCount <= 8) return (h->biClrUsed ? h->biClrUsed : 1u << h->biBitCount) * sizeof(RGBQUAD);
    size_t used = h->biClrUsed <= 256 ? h->biClrUsed * sizeof(RGBQUAD) : 0;
    return used + (h->biSize == sizeof(BITMAPINFOHEADER) && h->biCompression == BI_BITFIELDS ? 12 : 0);
}

/* 内容の大きさと矛盾しない DIB であることを確かめる */
static int parse_dib(const blob_t *raw, dib_view_t *v) {
    const BITMAPINFOHEADER *h = (const BITMAPINFOHEADER *)raw->data;
    if (raw->len < sizeof(*h) || h->biSize < sizeof(*h) || h->biSize > raw->len) return 0;
    if (h->biCompression != BI_RGB && h->biCompression != BI_BITFIELDS) return 0;
    if (h->biWidth <= 0 || h->biHeight == 0 || h->biHeight == LONG_MIN || h->biBitCount == 0 || h->biBitCount > 32) return 0;
    v->info = (const BITMAPINFO *)h;
    v->width = h->biWidth;
    v->top_down = h->biHeight < 0;
    v->height = v->top_down ? -h->biHeight : h->biHeight;
    v->stride = (((size_t)v->width * h->biBitCount + 31) / 32) * 4;
    size_t offset = h->biSize + dib_color_bytes(h);
    if (offset > raw->len || (raw->len - offset) / v->stride < (size_t)v->height) return 0;
    /* 新しい見出しにはマスクが含まれるが、その後ろへ重ねて書くプログラムもある */
    size_t slack = raw->len - offset - v->stride * (size_t)v->height;
    if (h->biSize >= sizeof(BITMAPV4HEADER) && h->biCompression == BI_BITFIELDS && slack >= 12 &&
        memcmp(raw->data + offset, &((const BITMAPV4HEADER *)h)->bV4RedMask, 12) == 0) offset += 12;
    v->bits = raw->data + offset;
    return 1;
}

/* 新しい見出しを持ち、1 画素が青・緑・赤・その他の順に 1 バイトずつ並ぶ画像か調べる */
static int is_bgrx_v4(const dib_view_t *v) {
    const BITMAPV4HEADER *h = (const BITMAPV4HEADER *)v->info;
    if (h->bV4Size < sizeof(*h) || h->bV4BitCount != 32) return 0;
    return h->bV4V4Compression == BI_RGB ||
           (h->bV4RedMask == 0xFF0000 && h->bV4GreenMask == 0xFF00 && h->bV4BlueMask == 0xFF);
}

/* 透過を持つか調べる。透過の欄がすべて 0 なら、使われていないものとみなす */
static int has_alpha(const dib_view_t *v) {
    if (((const BITMAPV4HEADER *)v->info)->bV4AlphaMask != 0xFF000000) return 0;
    for (size_t i = 3; i < v->stride * (size_t)v->height; i += 4) {
        if (v->bits[i]) return 1;
    }
    return 0;
}

static GpImage *image_from_dib(const dib_view_t *v) {
    GpImage *image = NULL;
    /* FromDib は、透過の欄が使われていない画像も透明として扱うことがある */
    if (!is_bgrx_v4(v)) return gdip.FromDib(v->info, v->bits, &image) == 0 ? image : NULL;
    INT stride = v->top_down ? (INT)v->stride : -(INT)v->stride;
    BYTE *first = v->top_down ? v->bits : v->bits + v->stride * (size_t)(v->height - 1);
    return gdip.FromScan0(v->width, v->height, stride, has_alpha(v) ? PIXEL_32ARGB : PIXEL_32RGB, first, &image) == 0 ? image : NULL;
}

static int write_image_as_png(GpImage *image) {
    IStream *stream = NULL;
    HGLOBAL memory = NULL;
    STATSTG stat;
    if (FAILED(gdip.CreateStream(NULL, TRUE, &stream)) || gdip.Save(image, stream, &PNG_ENCODER, NULL) != 0 ||
        FAILED(stream->lpVtbl->Stat(stream, &stat, STATFLAG_NONAME)) || FAILED(gdip.StreamMemory(stream, &memory))) {
        return fail(WZSH_CLIP_FAILED);
    }
    return write_output(GlobalLock(memory), (size_t)stat.cbSize.QuadPart);
}

static int png_signature_ok(const blob_t *b) {
    static const BYTE magic[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    return b->len > sizeof(magic) && memcmp(b->data, magic, sizeof(magic)) == 0;
}

/* PNG の後ろに付くことのある余白を除いた長さを返す */
static size_t png_length(const blob_t *b) {
    size_t at = 8;
    while (at + 12 <= b->len) {
        const BYTE *p = b->data + at;
        size_t n = ((size_t)p[0] << 24 | (size_t)p[1] << 16 | (size_t)p[2] << 8 | p[3]) + 12;
        if (n > b->len - at) break;
        at += n;
        if (memcmp(p + 4, "IEND", 4) == 0) return at;
    }
    return b->len;
}

/* 変換元にする形式を選ぶ。先に列挙されるほうが元の内容で、もう一方は OS が作ったものである */
static UINT first_dib_format(void) {
    for (UINT id = EnumClipboardFormats(0); id; id = EnumClipboardFormats(id)) {
        if (id == CF_DIB || id == CF_DIBV5) return id;
    }
    return 0;
}

static int get_png(void) {
    blob_t raw = copy_format(RegisterClipboardFormatW(L"PNG"));
    if (!png_signature_ok(&raw)) raw = copy_format(RegisterClipboardFormatW(L"image/png"));
    if (png_signature_ok(&raw)) {
        CloseClipboard();
        return write_output(raw.data, png_length(&raw));
    }
    UINT format = first_dib_format();
    if (format) raw = copy_format(format);
    CloseClipboard();
    if (!format) return fail(WZSH_CLIP_NO_FORMAT);
    dib_view_t view;
    if (!raw.data || !parse_dib(&raw, &view) || !load_gdiplus()) return fail(WZSH_CLIP_FAILED);
    GpImage *image = image_from_dib(&view);
    return image ? write_image_as_png(image) : fail(WZSH_CLIP_FAILED);
}

static void fill_v5_header(BITMAPV5HEADER *h, UINT width, UINT height) {
    ZeroMemory(h, sizeof(*h));
    h->bV5Size = sizeof(*h);
    h->bV5Width = (LONG)width;
    h->bV5Height = (LONG)height;
    h->bV5Planes = 1;
    h->bV5BitCount = 32;
    h->bV5Compression = BI_BITFIELDS;
    h->bV5SizeImage = width * height * 4;
    h->bV5RedMask = 0x00FF0000;
    h->bV5GreenMask = 0x0000FF00;
    h->bV5BlueMask = 0x000000FF;
    h->bV5AlphaMask = 0xFF000000;
    h->bV5CSType = 0x73524742;     /* LCS_sRGB */
    h->bV5Intent = LCS_GM_IMAGES;
}

/* PNG を、普通のアプリが貼り付けられる CF_DIBV5 (下から上へ並ぶ 32bit) へ変える */
static int png_to_dib(const blob_t *png, blob_t *dib) {
    IStream *stream = NULL;
    GpImage *image = NULL;
    UINT width = 0, height = 0;
    HGLOBAL memory = to_global(png);
    if (!memory || !load_gdiplus() || FAILED(gdip.CreateStream(memory, TRUE, &stream))) return fail(WZSH_CLIP_FAILED);
    if (gdip.FromStream(stream, &image) != 0 || gdip.Width(image, &width) != 0 || gdip.Height(image, &height) != 0 ||
        !width || !height) return fail(WZSH_CLIP_BAD_PNG);
    if ((uint64_t)width * height * 4 > DIB_BYTES_MAX) return fail(WZSH_CLIP_FAILED);
    size_t stride = (size_t)width * 4;
    dib->len = sizeof(BITMAPV5HEADER) + stride * height;
    dib->data = (BYTE *)malloc(dib->len);
    if (!dib->data) return fail(WZSH_CLIP_FAILED);
    fill_v5_header((BITMAPV5HEADER *)dib->data, width, height);
    BYTE *bits = dib->data + sizeof(BITMAPV5HEADER);
    RECT area = { 0, 0, (LONG)width, (LONG)height };    /* GDI+ では「左・上・幅・高さ」の並びである */
    gdip_bits_t lock = { width, height, -(INT)stride, PIXEL_32ARGB, bits + stride * (height - 1), 0 };
    if (gdip.LockBits(image, &area, LOCK_READ_WRITE_TO_USER_BUF, PIXEL_32ARGB, &lock) != 0) return fail(WZSH_CLIP_BAD_PNG);
    gdip.UnlockBits(image, &lock);
    return WZSH_CLIP_OK;
}

static int set_png(const blob_t *in) {
    if (!png_signature_ok(in)) return fail(WZSH_CLIP_BAD_PNG);
    clip_item_t items[2] = { { RegisterClipboardFormatW(L"PNG"), *in }, { CF_DIBV5, { NULL, 0 } } };
    int status = png_to_dib(in, &items[1].body);
    return status == WZSH_CLIP_OK ? replace_clipboard(items, 2) : status;
}

/* --- 振り分け --- */

static int run_get(const char *format) {
    if (!open_clipboard(NULL)) return fail(WZSH_CLIP_BUSY);
    if (strcmp(format, "text") == 0) return get_text();
    if (strcmp(format, "png") == 0) return get_png();
    if (strcmp(format, "html") == 0) return get_html();
    if (strcmp(format, "files") == 0) return get_files();
    if (strcmp(format, "formats") == 0) return get_formats();
    return fail(WZSH_CLIP_FAILED);
}

static int run_set(const char *format) {
    blob_t in;
    if (read_input(&in) != 0) return fail(WZSH_CLIP_FAILED);
    if (strcmp(format, "text") == 0) return set_text(&in);
    if (strcmp(format, "png") == 0) return set_png(&in);
    if (strcmp(format, "html") == 0) return set_html(&in);
    if (strcmp(format, "files") == 0) return set_files(&in);
    return fail(WZSH_CLIP_FAILED);
}

static int run_append(void) {
    blob_t in;
    return read_input(&in) == 0 ? append_text(&in) : fail(WZSH_CLIP_FAILED);
}

int wzsh_clipboard_helper_main(const char *action, const char *format) {
    if (load_user32() != 0) return fail(WZSH_CLIP_FAILED);
    if (strcmp(action, "get") == 0) return run_get(format);
    if (strcmp(action, "set") == 0) return run_set(format);
    if (strcmp(action, "append") == 0 && strcmp(format, "text") == 0) return run_append();
    return fail(WZSH_CLIP_FAILED);
}
