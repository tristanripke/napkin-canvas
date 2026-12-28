#ifndef NK_WIN32_INTERNAL_H
#define NK_WIN32_INTERNAL_H

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>
#include <shobjidl.h>

enum {
    NK_EV_NONE = 0,
    NK_EV_WOKEN = 1,
    NK_EV_REDRAW = 2,
    NK_EV_CLOSE = 3,
    NK_EV_QUIT = 4,
    NK_EV_RESIZED = 5,
    NK_EV_SCALE_CHANGED = 6,
    NK_EV_FOCUSED = 7,
    NK_EV_THEME = 8,
    NK_EV_POINTER_MOVED = 9,
    NK_EV_POINTER_ENTERED = 10,
    NK_EV_POINTER_LEFT = 11,
    NK_EV_POINTER_BUTTON = 12,
    NK_EV_WHEEL = 13,
    NK_EV_KEY = 14,
    NK_EV_MODIFIERS = 15,
    NK_EV_IME_PREEDIT = 16,
    NK_EV_IME_COMMIT = 17,
    NK_EV_OPEN_FILES = 18,
    NK_EV_DIALOG_CLOSED = 19,
    NK_EV_FILES_DROPPED = 20,
};

enum {
    NK_MOD_SHIFT = 1,
    NK_MOD_CONTROL = 2,
    NK_MOD_ALT = 4,
    NK_MOD_META = 8,
};

enum {
    NK_WM_WAKE = WM_APP + 1,
    NK_WM_REDRAW = WM_APP + 2,
    NK_WM_DIALOG_DONE = WM_APP + 3,
};

typedef struct NkWinEvent {
    uint32_t kind;
    uint32_t flags;
    uint32_t u0;
    uint32_t u1;
    uint64_t u64_0;
    double f0;
    double f1;
    double f2;
    uint32_t text_len;
    uint32_t _pad;
} NkWinEvent;

typedef struct NkWinMetrics {
    uint32_t width;
    uint32_t height;
    double scale;
} NkWinMetrics;

typedef struct NkWinTitleBar {
    double middle;
    double buttons_end;
    double left;
    double width;
    int32_t drawn;
    int32_t hot;
    int32_t pressed;
    int32_t maximized;
    int32_t active;
    int32_t edge;
    int32_t has_accent;
    uint32_t accent;
} NkWinTitleBar;

typedef void (*NkWinLiveFn)(uint64_t ctx);

typedef struct NkWinState {
    HWND hwnd;
    DWORD main_thread;
    double scale;
    uint32_t width;
    uint32_t height;
    uint32_t modifiers;
    int32_t cursor_id;
    int32_t dark_theme;
    int32_t fullscreen;
    int32_t ime_allowed;
    int32_t pointer_inside;
    int32_t suppress_next_char;
    int32_t in_size_move;
    int32_t dialog_active;
    uint64_t dialog_token;
    int32_t own_bar;
    double min_w;
    double min_h;
    double bar_h;
    double *taken;
    size_t taken_n;
    int32_t cap_hot;
    int32_t cap_pressed;
    int32_t nc_tracking;
    int32_t active;
    int32_t is_win10;
    int32_t has_accent;
    uint32_t accent;
    int32_t cloaked;
    WINDOWPLACEMENT saved_placement;
    DWORD saved_style;

    HDC mem_dc;
    HBITMAP dib;
    void *dib_bits;
    int32_t dib_w;
    int32_t dib_h;

    NkWinLiveFn live_fn;
    uint64_t live_ctx;

    _Atomic int wake_posted;
    _Atomic int redraw_pending;

    NkWinEvent *queue;
    char **queue_text;
    size_t q_head;
    size_t q_tail;
    size_t q_cap;

    char *last_text;
    size_t last_text_len;
} NkWinState;

extern NkWinState g_nk_win;

void nk_win_push_event(const NkWinEvent *ev, const char *text, size_t text_len);
void nk_win_request_redraw(void);
WCHAR *nk_utf8_to_wide(const uint8_t *src, size_t len);
char *nk_wide_to_utf8(const WCHAR *src, size_t *out_len);
int32_t nk_win_system_theme(void);
void nk_frame_init(HWND hwnd);
void nk_frame_reset_cap(void);
void nk_frame_free(void);
bool nk_frame_message(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT *out);
void nk_win_uncloak(void);
int32_t nk_d3d_swapchain_active(void);
void nk_d3d_window_shutdown(void);

#endif
#endif
