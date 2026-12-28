#if defined(_WIN32)
#include "win32_internal.h"
#include <math.h>

#ifndef WM_DWMCOLORIZATIONCOLORCHANGED
#define WM_DWMCOLORIZATIONCOLORCHANGED 0x0320
#endif

static const double NK_WIN_BAR_H = 40.0;
static const double NK_WIN_BTN_W = 46.0;

static int frame_px(HWND h, int metric) {
    UINT dpi = GetDpiForWindow(h);
    if (dpi == 0) dpi = 96;
    return GetSystemMetricsForDpi(metric, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

static int detect_win10(void) {
    typedef LONG (WINAPI *RtlGetVersionFn)(OSVERSIONINFOW *);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return 0;
    RtlGetVersionFn fn = (RtlGetVersionFn)(void *)GetProcAddress(ntdll, "RtlGetVersion");
    if (!fn) return 0;
    OSVERSIONINFOW vi;
    memset(&vi, 0, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (fn(&vi) != 0) return 0;
    return vi.dwBuildNumber < 22000 ? 1 : 0;
}

static void refresh_accent(void) {
    g_nk_win.has_accent = 0;
    g_nk_win.accent = 0;
    DWORD prevalence = 0;
    DWORD size = sizeof(prevalence);
    LONG rc = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\DWM",
        L"ColorPrevalence",
        RRF_RT_REG_DWORD,
        NULL,
        &prevalence,
        &size
    );
    if (rc != ERROR_SUCCESS || prevalence == 0) return;

    DWORD abgr = 0;
    size = sizeof(abgr);
    rc = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\DWM",
        L"AccentColor",
        RRF_RT_REG_DWORD,
        NULL,
        &abgr,
        &size
    );
    if (rc != ERROR_SUCCESS) return;
    // Registry AccentColor is 0xAABBGGRR; convert to 0xRRGGBB.
    uint32_t r = abgr & 0xFFu;
    uint32_t g = (abgr >> 8) & 0xFFu;
    uint32_t b = (abgr >> 16) & 0xFFu;
    g_nk_win.accent = (r << 16) | (g << 8) | b;
    g_nk_win.has_accent = 1;
}

static void leave_room_for_autohide_taskbar(HWND hwnd, RECT *rc) {
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;
    UINT edges[4] = { ABE_LEFT, ABE_TOP, ABE_RIGHT, ABE_BOTTOM };
    for (int i = 0; i < 4; i++) {
        APPBARDATA abd;
        memset(&abd, 0, sizeof(abd));
        abd.cbSize = sizeof(abd);
        abd.uEdge = edges[i];
        abd.rc = mi.rcMonitor;
        HWND bar = (HWND)SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &abd);
        if (!bar) continue;
        if (edges[i] == ABE_LEFT) rc->left += 1;
        else if (edges[i] == ABE_TOP) rc->top += 1;
        else if (edges[i] == ABE_RIGHT) rc->right -= 1;
        else if (edges[i] == ABE_BOTTOM) rc->bottom -= 1;
    }
}

static int cap_of(WPARAM ht) {
    if (ht == HTMINBUTTON) return 1;
    if (ht == HTMAXBUTTON) return 2;
    if (ht == HTCLOSE) return 3;
    return 0;
}

static void set_cap(int32_t hot, int32_t pressed) {
    if (hot == g_nk_win.cap_hot && pressed == g_nk_win.cap_pressed) return;
    g_nk_win.cap_hot = hot;
    g_nk_win.cap_pressed = pressed;
    nk_win_request_redraw();
}

void nk_frame_reset_cap(void) {
    g_nk_win.nc_tracking = 0;
    set_cap(0, 0);
}

void nk_frame_free(void) {
    free(g_nk_win.taken);
    g_nk_win.taken = NULL;
    g_nk_win.taken_n = 0;
}

void nk_frame_init(HWND hwnd) {
    g_nk_win.bar_h = NK_WIN_BAR_H;
    g_nk_win.is_win10 = detect_win10();
    refresh_accent();
    if (g_nk_win.own_bar) {
        // DWMWA_WINDOW_CORNER_PREFERENCE (33) = DWMWCP_ROUND (2) on Windows 11; ignored on Windows 10.
        int pref = 2;
        DwmSetWindowAttribute(hwnd, 33, &pref, sizeof(pref));
        SetWindowPos(
            hwnd, NULL, 0, 0, 0, 0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
        );
    }
}

// Pure title-bar hit test for both WM_NCHITTEST and Blood unit tests.
int32_t nk_win_hit_test_title(
    int32_t client_w, int32_t x_px, int32_t y_px,
    double scale, double bar_h, int32_t band, int32_t side, int32_t maximized,
    const double *taken, size_t taken_doubles
) {
    double s = scale > 0.0 ? scale : 1.0;
    if (!maximized && y_px < band) {
        if (x_px < side) return HTTOPLEFT;
        if (x_px >= client_w - side) return HTTOPRIGHT;
        return HTTOP;
    }
    if (y_px >= (int32_t)lround(bar_h * s)) return HTCLIENT;
    int32_t cell = (int32_t)lround(NK_WIN_BTN_W * s);
    int32_t left = client_w - 3 * cell;
    if (x_px >= left) {
        int32_t i = (x_px - left) / (cell > 0 ? cell : 1);
        if (i <= 0) return HTMINBUTTON;
        if (i == 1) return HTMAXBUTTON;
        return HTCLOSE;
    }
    double x = (double)x_px / s;
    double y = (double)y_px / s;
    size_t count = taken_doubles / 4;
    for (size_t i = 0; i < count; i++) {
        const double *r = &taken[i * 4];
        if (x >= r[0] && x < r[0] + r[2] && y >= r[1] && y < r[1] + r[3]) return HTCLIENT;
    }
    return HTCAPTION;
}

bool nk_frame_message(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT *out) {
    if (msg == WM_GETMINMAXINFO) {
        MINMAXINFO *mmi = (MINMAXINFO *)lParam;
        double s = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
        double mw = g_nk_win.min_w > 380.0 ? g_nk_win.min_w : 380.0;
        double mh = g_nk_win.min_h > 260.0 ? g_nk_win.min_h : 260.0;
        mmi->ptMinTrackSize.x = (LONG)lround(mw * s) + 2 * frame_px(hwnd, SM_CXFRAME);
        mmi->ptMinTrackSize.y = (LONG)lround(mh * s) + frame_px(hwnd, SM_CYFRAME);
        *out = 0;
        return true;
    }

    if (!g_nk_win.own_bar || g_nk_win.fullscreen) return false;

    switch (msg) {
        case WM_NCCALCSIZE:
            if (wParam) {
                NCCALCSIZE_PARAMS *p = (NCCALCSIZE_PARAMS *)lParam;
                LONG top = p->rgrc[0].top;
                LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
                if (r != 0) {
                    *out = r;
                    return true;
                }
                p->rgrc[0].top = top;
                if (IsZoomed(hwnd)) {
                    p->rgrc[0].top += frame_px(hwnd, SM_CYFRAME);
                    leave_room_for_autohide_taskbar(hwnd, &p->rgrc[0]);
                }
                *out = 0;
                return true;
            }
            return false;

        case WM_NCHITTEST: {
            LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
            if (r != HTCLIENT) {
                *out = r;
                return true;
            }
            RECT rc;
            GetClientRect(hwnd, &rc);
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            double bar_h = g_nk_win.bar_h > 0.0 ? g_nk_win.bar_h : NK_WIN_BAR_H;
            *out = (LRESULT)nk_win_hit_test_title(
                (int32_t)rc.right, (int32_t)pt.x, (int32_t)pt.y,
                g_nk_win.scale, bar_h,
                frame_px(hwnd, SM_CYFRAME), frame_px(hwnd, SM_CXFRAME),
                IsZoomed(hwnd) ? 1 : 0,
                g_nk_win.taken, g_nk_win.taken_n * 4
            );
            return true;
        }

        case WM_NCMOUSEMOVE: {
            if (!g_nk_win.nc_tracking) {
                TRACKMOUSEEVENT t;
                memset(&t, 0, sizeof(t));
                t.cbSize = sizeof(t);
                t.dwFlags = TME_LEAVE | TME_NONCLIENT;
                t.hwndTrack = hwnd;
                TrackMouseEvent(&t);
                g_nk_win.nc_tracking = 1;
            }
            int b = cap_of(wParam);
            set_cap(b, g_nk_win.cap_pressed);
            if (b) {
                *out = 0;
                return true;
            }
            return false;
        }

        case WM_NCMOUSELEAVE:
            g_nk_win.nc_tracking = 0;
            set_cap(0, 0);
            return false;

        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK: {
            int b = cap_of(wParam);
            if (b) {
                set_cap(b, b);
                *out = 0;
                return true;
            }
            return false;
        }

        case WM_NCLBUTTONUP: {
            int b = cap_of(wParam);
            if (!b) return false;
            int act = (b == g_nk_win.cap_pressed);
            set_cap(b, 0);
            if (act) {
                WPARAM sc = b == 1 ? SC_MINIMIZE
                    : (b == 3 ? SC_CLOSE : (IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE));
                PostMessageW(hwnd, WM_SYSCOMMAND, sc, 0);
            }
            *out = 0;
            return true;
        }

        case WM_NCRBUTTONDOWN:
        case WM_NCRBUTTONUP:
            if (cap_of(wParam)) {
                *out = 0;
                return true;
            }
            return false;

        case WM_NCACTIVATE:
            g_nk_win.active = wParam ? 1 : 0;
            nk_win_request_redraw();
            *out = DefWindowProcW(hwnd, msg, wParam, (LPARAM)-1);
            return true;

        case WM_DWMCOLORIZATIONCOLORCHANGED:
            refresh_accent();
            nk_win_request_redraw();
            return false;

        default:
            return false;
    }
}

void nk_win_set_title_bar(double height, const double *rects, size_t n_doubles) {
    g_nk_win.bar_h = height > 0.0 ? height : NK_WIN_BAR_H;
    size_t count = n_doubles / 4;
    free(g_nk_win.taken);
    g_nk_win.taken = NULL;
    g_nk_win.taken_n = 0;
    if (count > 0 && rects) {
        g_nk_win.taken = (double *)malloc(count * 4 * sizeof(double));
        if (g_nk_win.taken) {
            memcpy(g_nk_win.taken, rects, count * 4 * sizeof(double));
            g_nk_win.taken_n = count;
        }
    }
}

void nk_win_title_bar(NkWinTitleBar *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!g_nk_win.hwnd || !g_nk_win.own_bar) return;
    double bar_h = g_nk_win.bar_h > 0.0 ? g_nk_win.bar_h : NK_WIN_BAR_H;
    out->middle = bar_h / 2.0;
    out->buttons_end = 0.0;
    if (g_nk_win.fullscreen) return;
    double s = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
    RECT rc;
    GetClientRect(g_nk_win.hwnd, &rc);
    int32_t cell_px = (int32_t)lround(NK_WIN_BTN_W * s);
    int32_t left_px = (int32_t)rc.right - 3 * cell_px;
    if (left_px < 0) left_px = 0;
    out->left = (double)left_px / s;
    out->width = (double)cell_px / s;
    out->drawn = 1;
    out->hot = g_nk_win.cap_hot;
    out->pressed = g_nk_win.cap_pressed;
    out->maximized = IsZoomed(g_nk_win.hwnd) ? 1 : 0;
    out->active = g_nk_win.active;
    out->edge = g_nk_win.is_win10;
    out->has_accent = g_nk_win.has_accent;
    out->accent = g_nk_win.accent;
}
#endif
