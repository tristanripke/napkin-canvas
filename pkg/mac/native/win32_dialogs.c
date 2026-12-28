#if defined(_WIN32)
#include "win32_internal.h"
#include <stdio.h>

static const GUID NK_CLSID_FileOpenDialog = {
    0xDC1C5A9C, 0xE88A, 0x4DDE, { 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7 }
};
static const GUID NK_IID_IFileOpenDialog = {
    0xD57C7288, 0xD4AD, 0x4768, { 0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60 }
};
static const GUID NK_CLSID_FileSaveDialog = {
    0xC0B4E2F3, 0xBA21, 0x4773, { 0x8D, 0xBA, 0x33, 0x5E, 0xC9, 0x46, 0xEB, 0x8B }
};
static const GUID NK_IID_IFileSaveDialog = {
    0x84BCCD23, 0x5FDE, 0x4CDB, { 0xAE, 0xA4, 0xAF, 0x64, 0xB8, 0x3D, 0x78, 0xAB }
};
static const GUID NK_IID_IShellItem = {
    0x43826D1E, 0xE718, 0x42EE, { 0xBC, 0x55, 0xA1, 0xE2, 0x61, 0xC3, 0x7B, 0xFE }
};

WCHAR *nk_utf8_to_wide(const uint8_t *src, size_t len) {
    if (!src || len == 0) {
        WCHAR *empty = (WCHAR *)calloc(1, sizeof(WCHAR));
        return empty;
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    if (needed <= 0) return NULL;
    WCHAR *out = (WCHAR *)malloc((size_t)(needed + 1) * sizeof(WCHAR));
    if (!out) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, out, needed);
    out[needed] = 0;
    return out;
}

char *nk_wide_to_utf8(const WCHAR *src, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!src || !src[0]) {
        char *empty = (char *)calloc(1, 1);
        return empty;
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, src, -1, NULL, 0, NULL, NULL);
    if (needed <= 1) return NULL;
    char *out = (char *)malloc((size_t)needed);
    if (!out) return NULL;
    int wrote = WideCharToMultiByte(CP_UTF8, 0, src, -1, out, needed, NULL, NULL);
    if (wrote <= 0) {
        free(out);
        return NULL;
    }
    if (out_len) *out_len = (size_t)(wrote - 1);
    return out;
}

// 1 for dark, 0 for light.
int32_t nk_win_system_theme(void) {
    DWORD val = 1;
    DWORD size = sizeof(val);
    LONG rc = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        NULL,
        &val,
        &size
    );
    if (rc != ERROR_SUCCESS) return 0;
    return val == 0 ? 1 : 0;
}

// -- clipboard --

int32_t nk_win_set_clipboard(const uint8_t *bytes, size_t len) {
    WCHAR *wide = nk_utf8_to_wide(bytes, len);
    if (!wide) return 0;
    size_t wchars = wcslen(wide) + 1;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, wchars * sizeof(WCHAR));
    if (!mem) {
        free(wide);
        return 0;
    }
    void *dst = GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        free(wide);
        return 0;
    }
    memcpy(dst, wide, wchars * sizeof(WCHAR));
    GlobalUnlock(mem);
    free(wide);

    if (!OpenClipboard(g_nk_win.hwnd)) {
        GlobalFree(mem);
        return 0;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, mem)) {
        GlobalFree(mem);
        CloseClipboard();
        return 0;
    }
    CloseClipboard();
    return 1;
}

static char *g_clip_buf = NULL;
static size_t g_clip_len = 0;

int32_t nk_win_clipboard_read(void) {
    free(g_clip_buf);
    g_clip_buf = NULL;
    g_clip_len = 0;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return -1;
    if (!OpenClipboard(g_nk_win.hwnd)) return -1;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) {
        CloseClipboard();
        return -1;
    }
    const WCHAR *wide = (const WCHAR *)GlobalLock(data);
    if (!wide) {
        CloseClipboard();
        return -1;
    }
    g_clip_buf = nk_wide_to_utf8(wide, &g_clip_len);
    GlobalUnlock(data);
    CloseClipboard();
    return g_clip_buf ? (int32_t)g_clip_len : -1;
}

uint32_t nk_win_clipboard_copy(uint8_t *out, size_t cap) {
    if (!g_clip_buf || g_clip_len == 0) return 0;
    size_t n = g_clip_len < cap ? g_clip_len : cap;
    memcpy(out, g_clip_buf, n);
    free(g_clip_buf);
    g_clip_buf = NULL;
    g_clip_len = 0;
    return (uint32_t)n;
}

// -- native folder / save dialogs (run on a worker thread so the event loop never stalls) --

typedef struct NkDialogJob {
    HWND owner;
    uint64_t token;
    int is_save;
    WCHAR *title;
    WCHAR *start_dir;
    WCHAR *default_name;
} NkDialogJob;

typedef struct NkDialogResult {
    uint64_t token;
    char *path;
    size_t path_len;
} NkDialogResult;

static void set_dialog_folder(IFileDialog *dlg, const WCHAR *dir) {
    if (!dir || !dir[0]) return;
    // Normalize forward slashes to backslashes for SHCreateItemFromParsingName.
    size_t len = wcslen(dir);
    WCHAR *norm = (WCHAR *)malloc((len + 1) * sizeof(WCHAR));
    if (!norm) return;
    for (size_t i = 0; i <= len; i++) {
        norm[i] = dir[i] == L'/' ? L'\\' : dir[i];
    }
    IShellItem *folder = NULL;
    if (SUCCEEDED(SHCreateItemFromParsingName(norm, NULL, &NK_IID_IShellItem, (void **)&folder)) && folder) {
        IFileDialog_SetFolder(dlg, folder);
        IShellItem_Release(folder);
    }
    free(norm);
}

static DWORD WINAPI dialog_thread(LPVOID arg) {
    NkDialogJob *job = (NkDialogJob *)arg;
    char *chosen = NULL;
    size_t chosen_len = 0;

    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool com_inited = SUCCEEDED(hr);

    IFileDialog *dlg = NULL;
    if (job->is_save) {
        hr = CoCreateInstance(&NK_CLSID_FileSaveDialog, NULL, CLSCTX_INPROC_SERVER, &NK_IID_IFileSaveDialog, (void **)&dlg);
    } else {
        hr = CoCreateInstance(&NK_CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &NK_IID_IFileOpenDialog, (void **)&dlg);
    }

    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(IFileDialog_GetOptions(dlg, &opts))) {
            opts |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR;
            if (job->is_save) {
                opts |= FOS_OVERWRITEPROMPT;
            } else {
                opts |= FOS_PICKFOLDERS | FOS_PATHMUSTEXIST;
            }
            IFileDialog_SetOptions(dlg, opts);
        }
        if (job->title && job->title[0]) IFileDialog_SetTitle(dlg, job->title);
        set_dialog_folder(dlg, job->start_dir);
        if (job->is_save && job->default_name && job->default_name[0]) {
            size_t nlen = wcslen(job->default_name);
            if (nlen >= 4 && _wcsicmp(job->default_name + nlen - 4, L".pdf") == 0) {
                static const COMDLG_FILTERSPEC pdf_filters[] = {
                    { L"PDF Document (*.pdf)", L"*.pdf" },
                    { L"All Files (*.*)", L"*.*" },
                };
                IFileDialog_SetFileTypes(dlg, 2, pdf_filters);
                IFileDialog_SetFileTypeIndex(dlg, 1);
                IFileDialog_SetDefaultExtension(dlg, L"pdf");
            }
            IFileDialog_SetFileName(dlg, job->default_name);
        }
        if (SUCCEEDED(IFileDialog_Show(dlg, NULL))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(IFileDialog_GetResult(dlg, &item)) && item) {
                PWSTR wpath = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &wpath)) && wpath) {
                    chosen = nk_wide_to_utf8(wpath, &chosen_len);
                    CoTaskMemFree(wpath);
                }
                IShellItem_Release(item);
            }
        }
        IFileDialog_Release(dlg);
    }

    if (com_inited) CoUninitialize();

    NkDialogResult *res = (NkDialogResult *)calloc(1, sizeof(*res));
    if (res) {
        res->token = job->token;
        res->path = chosen;
        res->path_len = chosen_len;
        if (!PostMessageW(job->owner, NK_WM_DIALOG_DONE, 0, (LPARAM)res)) {
            free(res->path);
            free(res);
        }
    } else {
        free(chosen);
    }

    free(job->title);
    free(job->start_dir);
    free(job->default_name);
    free(job);
    return 0;
}

static uint64_t start_dialog(int is_save, const uint8_t *title, size_t tlen, const uint8_t *dir, size_t dlen, const uint8_t *name, size_t nlen) {
    if (!g_nk_win.hwnd || g_nk_win.dialog_active) return 0;
    NkDialogJob *job = (NkDialogJob *)calloc(1, sizeof(*job));
    if (!job) return 0;
    g_nk_win.dialog_token += 1;
    job->owner = g_nk_win.hwnd;
    job->token = g_nk_win.dialog_token;
    job->is_save = is_save;
    job->title = nk_utf8_to_wide(title, tlen);
    job->start_dir = nk_utf8_to_wide(dir, dlen);
    job->default_name = is_save ? nk_utf8_to_wide(name, nlen) : NULL;

    g_nk_win.dialog_active = 1;
    HANDLE th = CreateThread(NULL, 0, dialog_thread, job, 0, NULL);
    if (!th) {
        g_nk_win.dialog_active = 0;
        free(job->title);
        free(job->start_dir);
        free(job->default_name);
        free(job);
        return 0;
    }
    CloseHandle(th);
    return job->token;
}

uint64_t nk_win_pick_folder(const uint8_t *title, size_t tlen, const uint8_t *dir, size_t dlen) {
    return start_dialog(0, title, tlen, dir, dlen, NULL, 0);
}

uint64_t nk_win_save_file(const uint8_t *title, size_t tlen, const uint8_t *dir, size_t dlen, const uint8_t *name, size_t nlen) {
    return start_dialog(1, title, tlen, dir, dlen, name, nlen);
}

void nk_win_handle_dialog_done(LPARAM lParam) {
    NkDialogResult *res = (NkDialogResult *)lParam;
    g_nk_win.dialog_active = 0;
    if (g_nk_win.hwnd) SetForegroundWindow(g_nk_win.hwnd);
    if (!res) return;
    NkWinEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = NK_EV_DIALOG_CLOSED;
    ev.u64_0 = res->token;
    ev.flags = res->path ? 1u : 0u;
    nk_win_push_event(&ev, res->path, res->path_len);
    free(res->path);
    free(res);
}

static UINT clip_cards_fmt(void) {
    static UINT fmt = 0;
    if (!fmt) fmt = RegisterClipboardFormatW(L"io.github.rassul-red.napkin-canvas.cards");
    return fmt;
}

static UINT clip_png_fmt(void) {
    static UINT fmt = 0;
    if (!fmt) fmt = RegisterClipboardFormatW(L"PNG");
    return fmt;
}

static HGLOBAL alloc_bytes_global(const uint8_t *bytes, size_t len) {
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, len > 0 ? len : 1);
    if (!mem) return NULL;
    void *dst = GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        return NULL;
    }
    if (len > 0 && bytes) memcpy(dst, bytes, len);
    GlobalUnlock(mem);
    return mem;
}

int32_t nk_win_set_clipboard_napkin(const uint8_t *payload, size_t plen, const uint8_t *fallback, size_t flen) {
    UINT fmt = clip_cards_fmt();
    if (!fmt) return 0;
    HGLOBAL pmem = alloc_bytes_global(payload, plen);
    if (!pmem) return 0;
    HGLOBAL tmem = NULL;
    if (fallback && flen > 0) {
        WCHAR *wide = nk_utf8_to_wide(fallback, flen);
        if (wide) {
            size_t wchars = wcslen(wide) + 1;
            tmem = GlobalAlloc(GMEM_MOVEABLE, wchars * sizeof(WCHAR));
            if (tmem) {
                void *dst = GlobalLock(tmem);
                if (dst) {
                    memcpy(dst, wide, wchars * sizeof(WCHAR));
                    GlobalUnlock(tmem);
                } else {
                    GlobalFree(tmem);
                    tmem = NULL;
                }
            }
            free(wide);
        }
    }
    if (!OpenClipboard(g_nk_win.hwnd)) {
        GlobalFree(pmem);
        if (tmem) GlobalFree(tmem);
        return 0;
    }
    EmptyClipboard();
    if (!SetClipboardData(fmt, pmem)) {
        GlobalFree(pmem);
        if (tmem) GlobalFree(tmem);
        CloseClipboard();
        return 0;
    }
    if (tmem && !SetClipboardData(CF_UNICODETEXT, tmem)) {
        GlobalFree(tmem);
    }
    CloseClipboard();
    return 1;
}

int32_t nk_win_clipboard_napkin_read(void) {
    free(g_clip_buf);
    g_clip_buf = NULL;
    g_clip_len = 0;
    UINT fmt = clip_cards_fmt();
    if (!fmt || !IsClipboardFormatAvailable(fmt)) return -1;
    if (!OpenClipboard(g_nk_win.hwnd)) return -1;
    HANDLE data = GetClipboardData(fmt);
    if (!data) {
        CloseClipboard();
        return -1;
    }
    SIZE_T sz = GlobalSize(data);
    const void *src = GlobalLock(data);
    if (!src) {
        CloseClipboard();
        return -1;
    }
    g_clip_buf = (char *)malloc(sz > 0 ? sz : 1);
    if (g_clip_buf) {
        if (sz > 0) memcpy(g_clip_buf, src, sz);
        g_clip_len = (size_t)sz;
    }
    GlobalUnlock(data);
    CloseClipboard();
    return g_clip_buf ? (int32_t)g_clip_len : -1;
}

int32_t nk_win_clipboard_files_read(void) {
    free(g_clip_buf);
    g_clip_buf = NULL;
    g_clip_len = 0;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return -1;
    if (!OpenClipboard(g_nk_win.hwnd)) return -1;
    HANDLE data = GetClipboardData(CF_HDROP);
    if (!data) {
        CloseClipboard();
        return -1;
    }
    HDROP hdrop = (HDROP)GlobalLock(data);
    if (!hdrop) {
        CloseClipboard();
        return -1;
    }
    UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, NULL, 0);
    size_t total = 0;
    char **items = count > 0 ? (char **)calloc(count, sizeof(char *)) : NULL;
    size_t *lens = count > 0 ? (size_t *)calloc(count, sizeof(size_t)) : NULL;
    if (items && lens) {
        for (UINT i = 0; i < count; i++) {
            UINT wlen = DragQueryFileW(hdrop, i, NULL, 0);
            WCHAR *wpath = (WCHAR *)calloc(wlen + 1, sizeof(WCHAR));
            if (wpath) {
                DragQueryFileW(hdrop, i, wpath, wlen + 1);
                items[i] = nk_wide_to_utf8(wpath, &lens[i]);
                if (items[i]) total += lens[i] + 1;
                free(wpath);
            }
        }
        if (total > 0) {
            g_clip_buf = (char *)malloc(total);
            if (g_clip_buf) {
                size_t at = 0;
                for (UINT i = 0; i < count; i++) {
                    if (items[i]) {
                        memcpy(g_clip_buf + at, items[i], lens[i]);
                        at += lens[i];
                        g_clip_buf[at++] = '\0';
                    }
                }
                g_clip_len = at;
            }
        }
        for (UINT i = 0; i < count; i++) free(items[i]);
    }
    free(items);
    free(lens);
    GlobalUnlock(data);
    CloseClipboard();
    return g_clip_buf ? (int32_t)g_clip_len : -1;
}

int32_t nk_win_clipboard_png_read(uint64_t most) {
    free(g_clip_buf);
    g_clip_buf = NULL;
    g_clip_len = 0;
    UINT fmt = clip_png_fmt();
    if (!fmt || !IsClipboardFormatAvailable(fmt)) return -1;
    if (!OpenClipboard(g_nk_win.hwnd)) return -1;
    HANDLE data = GetClipboardData(fmt);
    if (!data) {
        CloseClipboard();
        return -1;
    }
    SIZE_T sz = GlobalSize(data);
    if (most > 0 && (uint64_t)sz > most) {
        CloseClipboard();
        return -2;
    }
    const void *src = GlobalLock(data);
    if (!src) {
        CloseClipboard();
        return -1;
    }
    g_clip_buf = (char *)malloc(sz > 0 ? sz : 1);
    if (g_clip_buf) {
        if (sz > 0) memcpy(g_clip_buf, src, sz);
        g_clip_len = (size_t)sz;
    }
    GlobalUnlock(data);
    CloseClipboard();
    return g_clip_buf ? (int32_t)g_clip_len : -1;
}

int32_t nk_win_set_clipboard_png(const uint8_t *bytes, size_t len) {
    UINT fmt = clip_png_fmt();
    if (!fmt || !bytes || len == 0) return 0;
    HGLOBAL mem = alloc_bytes_global(bytes, len);
    if (!mem) return 0;
    if (!OpenClipboard(g_nk_win.hwnd)) {
        GlobalFree(mem);
        return 0;
    }
    EmptyClipboard();
    if (!SetClipboardData(fmt, mem)) {
        GlobalFree(mem);
        CloseClipboard();
        return 0;
    }
    CloseClipboard();
    return 1;
}

uint32_t nk_win_local_time(uint8_t *out, size_t cap) {
    if (!out || cap < 18) return 0;
    SYSTEMTIME st;
    GetLocalTime(&st);
    int n = snprintf(
        (char *)out, cap, "%04u-%02u-%02u-%02u%02u%02u",
        (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
        (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond
    );
    return n > 0 ? (uint32_t)n : 0;
}

double nk_win_refresh_rate(void) {
    DEVMODEW dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 24 && dm.dmDisplayFrequency <= 1000) {
        return (double)dm.dmDisplayFrequency;
    }
    return 60.0;
}
#endif
