#if defined(_WIN32)
#include <io.h>
#include <stdio.h>
#include "win32_internal.h"

NkWinState g_nk_win;
void nk_win_handle_dialog_done(LPARAM lParam);

static const WCHAR *NK_CLASS_NAME = L"NapkinCanvasWindowClass";
static bool g_class_registered = false;

static void free_event_queue(void) {
    if (g_nk_win.queue) {
        while (g_nk_win.q_head != g_nk_win.q_tail) {
            free(g_nk_win.queue_text[g_nk_win.q_head]);
            g_nk_win.q_head = (g_nk_win.q_head + 1) % g_nk_win.q_cap;
        }
        free(g_nk_win.queue);
        free(g_nk_win.queue_text);
        g_nk_win.queue = NULL;
        g_nk_win.queue_text = NULL;
        g_nk_win.q_head = 0;
        g_nk_win.q_tail = 0;
        g_nk_win.q_cap = 0;
    }
    free(g_nk_win.last_text);
    g_nk_win.last_text = NULL;
    g_nk_win.last_text_len = 0;
}

void nk_win_push_event(const NkWinEvent *ev, const char *text, size_t text_len) {
    if (g_nk_win.q_cap == 0) {
        g_nk_win.q_cap = 64;
        g_nk_win.queue = (NkWinEvent *)calloc(g_nk_win.q_cap, sizeof(NkWinEvent));
        g_nk_win.queue_text = (char **)calloc(g_nk_win.q_cap, sizeof(char *));
        if (!g_nk_win.queue || !g_nk_win.queue_text) {
            free_event_queue();
            return;
        }
    }
    size_t next_tail = (g_nk_win.q_tail + 1) % g_nk_win.q_cap;
    if (next_tail == g_nk_win.q_head) {
        size_t new_cap = g_nk_win.q_cap * 2;
        NkWinEvent *nq = (NkWinEvent *)calloc(new_cap, sizeof(NkWinEvent));
        char **nt = (char **)calloc(new_cap, sizeof(char *));
        if (!nq || !nt) {
            free(nq);
            free(nt);
            return;
        }
        size_t count = 0;
        while (g_nk_win.q_head != g_nk_win.q_tail) {
            nq[count] = g_nk_win.queue[g_nk_win.q_head];
            nt[count] = g_nk_win.queue_text[g_nk_win.q_head];
            g_nk_win.q_head = (g_nk_win.q_head + 1) % g_nk_win.q_cap;
            count++;
        }
        free(g_nk_win.queue);
        free(g_nk_win.queue_text);
        g_nk_win.queue = nq;
        g_nk_win.queue_text = nt;
        g_nk_win.q_head = 0;
        g_nk_win.q_tail = count;
        g_nk_win.q_cap = new_cap;
        next_tail = (g_nk_win.q_tail + 1) % g_nk_win.q_cap;
    }

    NkWinEvent copy = *ev;
    char *tcopy = NULL;
    if (text && text_len > 0) {
        tcopy = (char *)malloc(text_len);
        if (tcopy) {
            memcpy(tcopy, text, text_len);
            copy.text_len = (uint32_t)text_len;
        } else {
            copy.text_len = 0;
        }
    } else {
        copy.text_len = 0;
    }
    g_nk_win.queue[g_nk_win.q_tail] = copy;
    g_nk_win.queue_text[g_nk_win.q_tail] = tcopy;
    g_nk_win.q_tail = next_tail;
}

static uint32_t read_modifiers(void) {
    uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) m |= NK_MOD_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= NK_MOD_CONTROL;
    if (GetKeyState(VK_MENU) & 0x8000) m |= NK_MOD_ALT;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) m |= NK_MOD_META;
    return m;
}

static void sync_modifiers(void) {
    uint32_t now = read_modifiers();
    if (now != g_nk_win.modifiers) {
        g_nk_win.modifiers = now;
        NkWinEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = NK_EV_MODIFIERS;
        ev.u0 = now;
        nk_win_push_event(&ev, NULL, 0);
    }
}

static HCURSOR hcursor_for(int32_t id) {
    LPCWSTR res = IDC_ARROW;
    switch (id) {
        case 1: res = IDC_HAND; break;       // Pointer
        case 2: res = IDC_HAND; break;       // Grab
        case 3: res = IDC_SIZEALL; break;    // Grabbing
        case 4: res = IDC_CROSS; break;      // Crosshair
        case 5: res = IDC_IBEAM; break;      // Text
        case 6: res = IDC_SIZEALL; break;    // Move
        case 7: res = IDC_SIZENWSE; break;   // NwseResize
        case 8: res = IDC_SIZENESW; break;   // NeswResize
        case 9: res = IDC_SIZENS; break;     // NsResize
        case 10: res = IDC_SIZEWE; break;    // EwResize
        default: res = IDC_ARROW; break;
    }
    return LoadCursorW(NULL, res);
}

static void apply_dwm_theme(HWND hwnd, int32_t dark) {
    BOOL val = dark ? TRUE : FALSE;
    // Attribute 20 on Windows 10 20H1+/11; fallback 19 on older Windows 10.
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &val, sizeof(val)))) {
        DwmSetWindowAttribute(hwnd, 19, &val, sizeof(val));
    }
}

static void free_dib(void) {
    if (g_nk_win.dib) {
        DeleteObject(g_nk_win.dib);
        g_nk_win.dib = NULL;
        g_nk_win.dib_bits = NULL;
    }
    if (g_nk_win.mem_dc) {
        DeleteDC(g_nk_win.mem_dc);
        g_nk_win.mem_dc = NULL;
    }
    g_nk_win.dib_w = 0;
    g_nk_win.dib_h = 0;
}

static void fill_bg(HDC hdc, const RECT *rc) {
    // Match `Theme.DARK.canvas_bg` (#1e1f22) and `Theme.LIGHT.canvas_bg` (#f5f5f3).
    COLORREF bg = g_nk_win.dark_theme ? RGB(30, 31, 34) : RGB(245, 245, 243);
    HBRUSH br = CreateSolidBrush(bg);
    FillRect(hdc, rc, br);
    DeleteObject(br);
}

static void paint_surface(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    if (!nk_d3d_swapchain_active()) {
        RECT client;
        GetClientRect(hwnd, &client);
        if (g_nk_win.mem_dc && g_nk_win.dib && g_nk_win.dib_w > 0 && g_nk_win.dib_h > 0) {
            BitBlt(hdc, 0, 0, g_nk_win.dib_w, g_nk_win.dib_h, g_nk_win.mem_dc, 0, 0, SRCCOPY);
            if (client.right > g_nk_win.dib_w) {
                RECT r = { g_nk_win.dib_w, 0, client.right, client.bottom };
                fill_bg(hdc, &r);
            }
            if (client.bottom > g_nk_win.dib_h) {
                RECT r = { 0, g_nk_win.dib_h, client.right, client.bottom };
                fill_bg(hdc, &r);
            }
        } else {
            fill_bg(hdc, &client);
        }
    }
    EndPaint(hwnd, &ps);
}

static uint32_t scancode_from_lparam(WPARAM wParam, LPARAM lParam) {
    uint32_t sc = ((uint32_t)lParam >> 16) & 0xFFu;
    if (lParam & (1L << 24)) sc |= 0xE000u;
    if (wParam == VK_PAUSE) return 0xE11Du;
    return sc;
}

static void handle_key_msg(HWND hwnd, WPARAM wParam, LPARAM lParam, bool pressed) {
    sync_modifiers();
    uint32_t vk = (uint32_t)wParam;
    uint32_t sc = scancode_from_lparam(wParam, lParam);
    bool repeat = pressed && ((lParam & (1L << 30)) != 0);

    char utf8[32];
    size_t utf8_len = 0;
    uint32_t key_flags = (pressed ? 1u : 0u) | (repeat ? 2u : 0u);

    bool ctrl = (g_nk_win.modifiers & NK_MOD_CONTROL) != 0;
    bool alt = (g_nk_win.modifiers & NK_MOD_ALT) != 0;
    bool meta = (g_nk_win.modifiers & NK_MOD_META) != 0;
    bool altgr = ctrl && alt;

    if (pressed && !meta && (!ctrl || altgr)) {
        BYTE kbd[256];
        if (GetKeyboardState(kbd)) {
            WCHAR wbuf[8];
            HKL hkl = GetKeyboardLayout(0);
            // Flag 4 (Windows 10 1607+) queries the layout without modifying dead-key state.
            int rc = ToUnicodeEx(vk, sc & 0xFFu, kbd, wbuf, 8, 4, hkl);
            if (rc > 0) {
                if (wbuf[0] >= 32 && wbuf[0] != 127) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, rc, utf8, (int)sizeof(utf8), NULL, NULL);
                    if (n > 0) {
                        utf8_len = (size_t)n;
                        key_flags |= 4u; // has typed text
                        g_nk_win.suppress_next_char = 1;
                    }
                }
            } else if (rc < 0) {
                key_flags |= 8u; // dead key
            }
        }
    }

    NkWinEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = NK_EV_KEY;
    ev.flags = key_flags;
    ev.u0 = sc;
    ev.u1 = vk;
    nk_win_push_event(&ev, utf8_len > 0 ? utf8 : NULL, utf8_len);
    (void)hwnd;
}

static void handle_ime_composition(HWND hwnd, LPARAM lParam) {
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;
    if (lParam & GCS_RESULTSTR) {
        LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, NULL, 0);
        if (bytes > 0) {
            WCHAR *buf = (WCHAR *)calloc((size_t)(bytes / 2) + 1, sizeof(WCHAR));
            if (buf) {
                ImmGetCompositionStringW(himc, GCS_RESULTSTR, buf, (DWORD)bytes);
                size_t len = 0;
                char *utf8 = nk_wide_to_utf8(buf, &len);
                if (utf8 && len > 0) {
                    NkWinEvent ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.kind = NK_EV_IME_COMMIT;
                    nk_win_push_event(&ev, utf8, len);
                }
                free(utf8);
                free(buf);
            }
        }
    }
    if (lParam & GCS_COMPSTR) {
        LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, NULL, 0);
        if (bytes > 0) {
            WCHAR *buf = (WCHAR *)calloc((size_t)(bytes / 2) + 1, sizeof(WCHAR));
            if (buf) {
                ImmGetCompositionStringW(himc, GCS_COMPSTR, buf, (DWORD)bytes);
                size_t len = 0;
                char *utf8 = nk_wide_to_utf8(buf, &len);
                NkWinEvent ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = NK_EV_IME_PREEDIT;
                nk_win_push_event(&ev, utf8, len);
                free(utf8);
                free(buf);
            }
        } else {
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_IME_PREEDIT;
            nk_win_push_event(&ev, "", 0);
        }
    }
    ImmReleaseContext(hwnd, himc);
}

static void handle_drop_files(HDROP hdrop) {
    UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, NULL, 0);
    if (count == 0) {
        DragFinish(hdrop);
        return;
    }
    size_t total = 0;
    char **items = (char **)calloc(count, sizeof(char *));
    size_t *lens = (size_t *)calloc(count, sizeof(size_t));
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
            char *packed = (char *)malloc(total);
            if (packed) {
                size_t at = 0;
                for (UINT i = 0; i < count; i++) {
                    if (items[i]) {
                        memcpy(packed + at, items[i], lens[i]);
                        at += lens[i];
                        packed[at++] = '\0';
                    }
                }
                NkWinEvent ev;
                memset(&ev, 0, sizeof(ev));
                POINT pt = { 0, 0 };
                DragQueryPoint(hdrop, &pt);
                double scale = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
                ev.kind = NK_EV_FILES_DROPPED;
                ev.f0 = (double)pt.x / scale;
                ev.f1 = (double)pt.y / scale;
                nk_win_push_event(&ev, packed, at);
                free(packed);
            }
        }
        for (UINT i = 0; i < count; i++) free(items[i]);
    }
    free(items);
    free(lens);
    DragFinish(hdrop);
}

static void push_button(uint32_t btn, bool pressed, uint32_t clicks, LPARAM lParam) {
    sync_modifiers();
    double scale = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
    NkWinEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = NK_EV_POINTER_BUTTON;
    ev.flags = pressed ? 1u : 0u;
    ev.u0 = btn;
    ev.u1 = clicks;
    ev.f0 = (double)GET_X_LPARAM(lParam) / scale;
    ev.f1 = (double)GET_Y_LPARAM(lParam) / scale;
    nk_win_push_event(&ev, NULL, 0);
}

static LRESULT CALLBACK nk_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    LRESULT frame_res = 0;
    if (nk_frame_message(hwnd, msg, wParam, lParam, &frame_res)) return frame_res;
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint_surface(hwnd);
            return 0;
        case WM_CLOSE: {
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_CLOSE;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_ENTERSIZEMOVE:
            g_nk_win.in_size_move = 1;
            return 0;
        case WM_EXITSIZEMOVE:
            g_nk_win.in_size_move = 0;
            return 0;
        case WM_SIZE: {
            nk_frame_reset_cap();
            uint32_t w = (uint32_t)LOWORD(lParam);
            uint32_t h = (uint32_t)HIWORD(lParam);
            if (w > 0 && h > 0 && (w != g_nk_win.width || h != g_nk_win.height)) {
                g_nk_win.width = w;
                g_nk_win.height = h;
                NkWinEvent ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = NK_EV_RESIZED;
                ev.u0 = w;
                ev.u1 = h;
                ev.f0 = g_nk_win.scale;
                nk_win_push_event(&ev, NULL, 0);
                if (g_nk_win.in_size_move && g_nk_win.live_fn) {
                    g_nk_win.live_fn(g_nk_win.live_ctx);
                }
            }
            return 0;
        }
        case WM_DPICHANGED: {
            UINT dpi = HIWORD(wParam);
            if (dpi > 0) g_nk_win.scale = (double)dpi / 96.0;
            const RECT *suggested = (const RECT *)lParam;
            if (suggested) {
                SetWindowPos(
                    hwnd, NULL,
                    suggested->left, suggested->top,
                    suggested->right - suggested->left, suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE
                );
            }
            RECT rc;
            GetClientRect(hwnd, &rc);
            g_nk_win.width = (uint32_t)(rc.right > 0 ? rc.right : 1);
            g_nk_win.height = (uint32_t)(rc.bottom > 0 ? rc.bottom : 1);
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_SCALE_CHANGED;
            ev.u0 = g_nk_win.width;
            ev.u1 = g_nk_win.height;
            ev.f0 = g_nk_win.scale;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_SETFOCUS: {
            sync_modifiers();
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_FOCUSED;
            ev.flags = 1;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_KILLFOCUS: {
            g_nk_win.modifiers = 0;
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_FOCUSED;
            ev.flags = 0;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_SETTINGCHANGE: {
            if (lParam && wcscmp((const WCHAR *)lParam, L"ImmersiveColorSet") == 0) {
                NkWinEvent ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = NK_EV_THEME;
                ev.u0 = (uint32_t)nk_win_system_theme();
                nk_win_push_event(&ev, NULL, 0);
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(hcursor_for(g_nk_win.cursor_id));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            double scale = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
            double x = (double)GET_X_LPARAM(lParam) / scale;
            double y = (double)GET_Y_LPARAM(lParam) / scale;
            if (!g_nk_win.pointer_inside) {
                g_nk_win.pointer_inside = 1;
                TRACKMOUSEEVENT tme;
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                tme.dwHoverTime = 0;
                TrackMouseEvent(&tme);
                NkWinEvent ent;
                memset(&ent, 0, sizeof(ent));
                ent.kind = NK_EV_POINTER_ENTERED;
                ent.f0 = x;
                ent.f1 = y;
                nk_win_push_event(&ent, NULL, 0);
            }
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_POINTER_MOVED;
            ev.f0 = x;
            ev.f1 = y;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_MOUSELEAVE: {
            g_nk_win.pointer_inside = 0;
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_POINTER_LEFT;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_LBUTTONDOWN:
            SetCapture(hwnd);
            push_button(0, true, 1, lParam);
            return 0;
        case WM_LBUTTONDBLCLK:
            SetCapture(hwnd);
            push_button(0, true, 2, lParam);
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() == hwnd) ReleaseCapture();
            push_button(0, false, 1, lParam);
            return 0;
        case WM_RBUTTONDOWN:
            push_button(1, true, 1, lParam);
            return 0;
        case WM_RBUTTONUP:
            push_button(1, false, 1, lParam);
            return 0;
        case WM_MBUTTONDOWN:
            SetCapture(hwnd);
            push_button(2, true, 1, lParam);
            return 0;
        case WM_MBUTTONUP:
            if (GetCapture() == hwnd) ReleaseCapture();
            push_button(2, false, 1, lParam);
            return 0;
        case WM_XBUTTONDOWN:
            push_button(GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 3 : 4, true, 1, lParam);
            return TRUE;
        case WM_XBUTTONUP:
            push_button(GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 3 : 4, false, 1, lParam);
            return TRUE;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            sync_modifiers();
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            double scale = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
            double delta = (double)GET_WHEEL_DELTA_WPARAM(wParam) / 120.0;
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_WHEEL;
            if (msg == WM_MOUSEWHEEL) {
                ev.f0 = 0.0;
                ev.f1 = delta;
            } else {
                ev.f0 = -delta;
                ev.f1 = 0.0;
            }
            ev.f2 = (double)pt.x / scale;
            ev.u64_0 = (uint64_t)(int64_t)pt.y; // packed client y; scale applied in win.blood
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (msg == WM_SYSKEYDOWN && (wParam == VK_F4 || wParam == VK_SPACE)) break;
            handle_key_msg(hwnd, wParam, lParam, true);
            return 0;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            handle_key_msg(hwnd, wParam, lParam, false);
            return 0;
        case WM_CHAR: {
            if (g_nk_win.suppress_next_char) {
                g_nk_win.suppress_next_char = 0;
                return 0;
            }
            WCHAR wc = (WCHAR)wParam;
            if (wc >= 32 && wc != 127) {
                WCHAR pair[2] = { wc, 0 };
                size_t len = 0;
                char *utf8 = nk_wide_to_utf8(pair, &len);
                if (utf8 && len > 0) {
                    NkWinEvent ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.kind = NK_EV_IME_COMMIT;
                    nk_win_push_event(&ev, utf8, len);
                }
                free(utf8);
            }
            return 0;
        }
        case WM_IME_COMPOSITION:
            if (g_nk_win.ime_allowed) {
                handle_ime_composition(hwnd, lParam);
                return 0;
            }
            break;
        case WM_IME_ENDCOMPOSITION:
            if (g_nk_win.ime_allowed) {
                NkWinEvent ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = NK_EV_IME_PREEDIT;
                nk_win_push_event(&ev, "", 0);
            }
            break;
        case WM_DROPFILES:
            handle_drop_files((HDROP)wParam);
            return 0;
        case NK_WM_WAKE: {
            atomic_store_explicit(&g_nk_win.wake_posted, 0, memory_order_release);
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_WOKEN;
            nk_win_push_event(&ev, NULL, 0);
            return 0;
        }
        case NK_WM_REDRAW:
            return 0;
        case NK_WM_DIALOG_DONE:
            nk_win_handle_dialog_done(lParam);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int32_t nk_win_open(
    const uint8_t *title, size_t title_len,
    double width, double height,
    double min_w, double min_h,
    int32_t resizable, int32_t activate, int32_t behind, int32_t transparent, int32_t own_bar
) {
    if (g_nk_win.hwnd) return -1;
    memset(&g_nk_win, 0, sizeof(g_nk_win));
    g_nk_win.main_thread = GetCurrentThreadId();
    g_nk_win.own_bar = own_bar ? 1 : 0;
    g_nk_win.min_w = min_w;
    g_nk_win.min_h = min_h;
    g_nk_win.active = activate ? 1 : 0;
    atomic_init(&g_nk_win.wake_posted, 0);
    atomic_init(&g_nk_win.redraw_pending, 1);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HINSTANCE hinst = GetModuleHandleW(NULL);
    if (!g_class_registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = nk_wndproc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        HICON big_icon = (HICON)LoadImageW(
            hinst, MAKEINTRESOURCEW(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR
        );
        HICON sm_icon = (HICON)LoadImageW(
            hinst, MAKEINTRESOURCEW(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR
        );
        wc.hIcon = big_icon ? big_icon : LoadIconW(NULL, IDI_APPLICATION);
        wc.hIconSm = sm_icon ? sm_icon : wc.hIcon;
        wc.lpszClassName = NK_CLASS_NAME;
        if (!RegisterClassExW(&wc)) return -2;
        g_class_registered = true;
    }

    WCHAR *wtitle = nk_utf8_to_wide(title, title_len);
    DWORD style = WS_OVERLAPPEDWINDOW;
    if (!resizable) style &= ~(DWORD)(WS_THICKFRAME | WS_MAXIMIZEBOX);
    DWORD ex_style = WS_EX_APPWINDOW;
    if (!activate) ex_style |= WS_EX_NOACTIVATE;
    if (transparent) ex_style |= WS_EX_LAYERED;

    UINT dpi = GetDpiForSystem();
    double scale = dpi > 0 ? (double)dpi / 96.0 : 1.0;
    int px_w = (int)(width * scale + 0.5);
    int px_h = (int)(height * scale + 0.5);
    RECT wr = { 0, 0, px_w, px_h };
    AdjustWindowRectExForDpi(&wr, style, FALSE, ex_style, dpi > 0 ? dpi : 96);
    int win_w = wr.right - wr.left;
    int win_h = g_nk_win.own_bar ? wr.bottom : (wr.bottom - wr.top);

    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = 0;
        work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    int avail_w = work.right - work.left;
    int avail_h = work.bottom - work.top;
    if (avail_w > 100 && win_w > avail_w - 40) win_w = avail_w - 40;
    if (avail_h > 100 && win_h > avail_h - 40) win_h = avail_h - 40;
    int pos_x = work.left + (avail_w - win_w) / 2;
    int pos_y = work.top + (avail_h - win_h) / 2;
    if (pos_x < work.left) pos_x = work.left;
    if (pos_y < work.top) pos_y = work.top;

    HWND hwnd = CreateWindowExW(
        ex_style, NK_CLASS_NAME, wtitle ? wtitle : L"Napkin Canvas",
        style, pos_x, pos_y, win_w, win_h, NULL, NULL, hinst, NULL
    );
    free(wtitle);
    if (!hwnd) return -3;

    g_nk_win.hwnd = hwnd;
    UINT wdpi = GetDpiForWindow(hwnd);
    g_nk_win.scale = wdpi > 0 ? (double)wdpi / 96.0 : scale;
    g_nk_win.dark_theme = nk_win_system_theme();
    apply_dwm_theme(hwnd, g_nk_win.dark_theme);
    nk_frame_init(hwnd);
    DragAcceptFiles(hwnd, TRUE);
    if (transparent) SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);

    RECT client;
    GetClientRect(hwnd, &client);
    g_nk_win.width = (uint32_t)(client.right > 0 ? client.right : 1);
    g_nk_win.height = (uint32_t)(client.bottom > 0 ? client.bottom : 1);

    if (!transparent) {
        BOOL cloak = TRUE;
        if (SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)))) {
            g_nk_win.cloaked = 1;
        }
    }
    ShowWindow(hwnd, activate ? SW_SHOWNORMAL : SW_SHOWNOACTIVATE);
    if (behind) {
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (activate) {
        SetForegroundWindow(hwnd);
    }
    UpdateWindow(hwnd);
    return 0;
}

void nk_win_uncloak(void) {
    if (g_nk_win.cloaked && g_nk_win.hwnd) {
        BOOL cloak = FALSE;
        DwmSetWindowAttribute(g_nk_win.hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
        g_nk_win.cloaked = 0;
    }
}

void nk_win_close(void) {
    nk_d3d_window_shutdown();
    free_dib();
    nk_frame_free();
    if (g_nk_win.hwnd) {
        DestroyWindow(g_nk_win.hwnd);
        g_nk_win.hwnd = NULL;
    }
    free_event_queue();
    g_nk_win.live_fn = NULL;
    g_nk_win.live_ctx = 0;
}

static bool pop_event(NkWinEvent *out) {
    if (g_nk_win.q_head == g_nk_win.q_tail) return false;
    *out = g_nk_win.queue[g_nk_win.q_head];
    free(g_nk_win.last_text);
    g_nk_win.last_text = g_nk_win.queue_text[g_nk_win.q_head];
    g_nk_win.last_text_len = out->text_len;
    g_nk_win.queue_text[g_nk_win.q_head] = NULL;
    g_nk_win.q_head = (g_nk_win.q_head + 1) % g_nk_win.q_cap;
    return true;
}

static void drain_messages(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            NkWinEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = NK_EV_QUIT;
            nk_win_push_event(&ev, NULL, 0);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

int32_t nk_win_next_event(uint64_t timeout_ns, NkWinEvent *out) {
    memset(out, 0, sizeof(*out));
    if (!g_nk_win.hwnd) return 0;

    drain_messages();
    if (pop_event(out)) return 1;

    if (atomic_exchange_explicit(&g_nk_win.redraw_pending, 0, memory_order_acq_rel)) {
        out->kind = NK_EV_REDRAW;
        return 1;
    }

    if (timeout_ns == 0) return 0;

    DWORD wait_ms;
    if (timeout_ns >= 0xFFFFFFFF00000000ULL) {
        wait_ms = INFINITE;
    } else {
        uint64_t ms = (timeout_ns + 999999ULL) / 1000000ULL;
        wait_ms = ms > 0xFFFFFFFEULL ? 0xFFFFFFFEu : (DWORD)ms;
    }
    MsgWaitForMultipleObjectsEx(0, NULL, wait_ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

    drain_messages();
    if (pop_event(out)) return 1;
    if (atomic_exchange_explicit(&g_nk_win.redraw_pending, 0, memory_order_acq_rel)) {
        out->kind = NK_EV_REDRAW;
        return 1;
    }
    return 0;
}

uint32_t nk_win_event_text(uint8_t *out, size_t cap) {
    if (!g_nk_win.last_text || g_nk_win.last_text_len == 0) return 0;
    size_t n = g_nk_win.last_text_len < cap ? g_nk_win.last_text_len : cap;
    memcpy(out, g_nk_win.last_text, n);
    return (uint32_t)n;
}

void nk_win_wake(void) {
    if (!g_nk_win.hwnd) return;
    if (atomic_exchange_explicit(&g_nk_win.wake_posted, 1, memory_order_acq_rel) == 0) {
        PostMessageW(g_nk_win.hwnd, NK_WM_WAKE, 0, 0);
    }
}

void nk_win_request_redraw(void) {
    if (!g_nk_win.hwnd) return;
    if (atomic_exchange_explicit(&g_nk_win.redraw_pending, 1, memory_order_acq_rel) == 0) {
        PostMessageW(g_nk_win.hwnd, NK_WM_REDRAW, 0, 0);
    }
}

void nk_win_set_live_handler(NkWinLiveFn fn, uint64_t ctx) {
    g_nk_win.live_fn = fn;
    g_nk_win.live_ctx = ctx;
}

void nk_win_surface_size(NkWinMetrics *out) {
    if (!out) return;
    out->width = g_nk_win.width;
    out->height = g_nk_win.height;
    out->scale = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
}

uint64_t nk_win_window_id(void) {
    return (uint64_t)(uintptr_t)g_nk_win.hwnd;
}

void nk_win_set_title(const uint8_t *title, size_t len) {
    if (!g_nk_win.hwnd) return;
    WCHAR *w = nk_utf8_to_wide(title, len);
    if (w) {
        SetWindowTextW(g_nk_win.hwnd, w);
        free(w);
    }
}

void nk_win_set_theme(int32_t dark) {
    g_nk_win.dark_theme = dark ? 1 : 0;
    if (g_nk_win.hwnd) apply_dwm_theme(g_nk_win.hwnd, g_nk_win.dark_theme);
}

void nk_win_set_cursor(int32_t cursor_id) {
    g_nk_win.cursor_id = cursor_id;
    if (g_nk_win.hwnd && g_nk_win.pointer_inside) {
        SetCursor(hcursor_for(cursor_id));
    }
}

void nk_win_focus(void) {
    if (!g_nk_win.hwnd) return;
    if (IsIconic(g_nk_win.hwnd)) ShowWindow(g_nk_win.hwnd, SW_RESTORE);
    SetForegroundWindow(g_nk_win.hwnd);
}

int32_t nk_win_is_fullscreen(void) {
    return g_nk_win.fullscreen;
}

void nk_win_set_fullscreen(int32_t on) {
    if (!g_nk_win.hwnd || (on ? 1 : 0) == g_nk_win.fullscreen) return;
    if (on) {
        g_nk_win.saved_style = (DWORD)GetWindowLongPtrW(g_nk_win.hwnd, GWL_STYLE);
        g_nk_win.saved_placement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(g_nk_win.hwnd, &g_nk_win.saved_placement);
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromWindow(g_nk_win.hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            g_nk_win.fullscreen = 1;
            SetWindowLongPtrW(g_nk_win.hwnd, GWL_STYLE, g_nk_win.saved_style & ~(DWORD)WS_OVERLAPPEDWINDOW);
            SetWindowPos(
                g_nk_win.hwnd, HWND_TOP,
                mi.rcMonitor.left, mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left,
                mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED
            );
        }
    } else {
        g_nk_win.fullscreen = 0;
        SetWindowLongPtrW(g_nk_win.hwnd, GWL_STYLE, g_nk_win.saved_style);
        SetWindowPlacement(g_nk_win.hwnd, &g_nk_win.saved_placement);
        SetWindowPos(g_nk_win.hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

void nk_win_set_ime_allowed(int32_t allowed) {
    g_nk_win.ime_allowed = allowed ? 1 : 0;
    if (!g_nk_win.hwnd) return;
    if (!allowed) {
        HIMC himc = ImmGetContext(g_nk_win.hwnd);
        if (himc) {
            ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(g_nk_win.hwnd, himc);
        }
    }
}

void nk_win_set_ime_cursor_area(double x, double y, double w, double h) {
    if (!g_nk_win.hwnd) return;
    HIMC himc = ImmGetContext(g_nk_win.hwnd);
    if (!himc) return;
    double s = g_nk_win.scale > 0.0 ? g_nk_win.scale : 1.0;
    CANDIDATEFORM cf;
    memset(&cf, 0, sizeof(cf));
    cf.dwIndex = 0;
    cf.dwStyle = CFS_EXCLUDE;
    cf.ptCurrentPos.x = (LONG)(x * s);
    cf.ptCurrentPos.y = (LONG)((y + h) * s);
    cf.rcArea.left = (LONG)(x * s);
    cf.rcArea.top = (LONG)(y * s);
    cf.rcArea.right = (LONG)((x + w) * s);
    cf.rcArea.bottom = (LONG)((y + h) * s);
    ImmSetCandidateWindow(himc, &cf);
    COMPOSITIONFORM comp;
    memset(&comp, 0, sizeof(comp));
    comp.dwStyle = CFS_POINT;
    comp.ptCurrentPos.x = (LONG)(x * s);
    comp.ptCurrentPos.y = (LONG)(y * s);
    ImmSetCompositionWindow(himc, &comp);
    ImmReleaseContext(g_nk_win.hwnd, himc);
}

int32_t nk_win_present_bgra(const uint8_t *bgra, size_t len, int32_t w, int32_t h) {
    if (!g_nk_win.hwnd || !bgra || w <= 0 || h <= 0) return 0;
    if (nk_d3d_swapchain_active()) nk_d3d_window_shutdown();
    size_t needed = (size_t)w * (size_t)h * 4;
    if (len < needed) return 0;

    if (!g_nk_win.mem_dc || !g_nk_win.dib || g_nk_win.dib_w != w || g_nk_win.dib_h != h) {
        free_dib();
        HDC screen = GetDC(g_nk_win.hwnd);
        if (!screen) return 0;
        g_nk_win.mem_dc = CreateCompatibleDC(screen);
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h; // top-down BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        g_nk_win.dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &g_nk_win.dib_bits, NULL, 0);
        ReleaseDC(g_nk_win.hwnd, screen);
        if (!g_nk_win.mem_dc || !g_nk_win.dib || !g_nk_win.dib_bits) {
            free_dib();
            return 0;
        }
        SelectObject(g_nk_win.mem_dc, g_nk_win.dib);
        g_nk_win.dib_w = w;
        g_nk_win.dib_h = h;
    }

    memcpy(g_nk_win.dib_bits, bgra, needed);

    HDC hdc = GetDC(g_nk_win.hwnd);
    if (!hdc) return 0;
    BitBlt(hdc, 0, 0, w, h, g_nk_win.mem_dc, 0, 0, SRCCOPY);
    ReleaseDC(g_nk_win.hwnd, hdc);
    ValidateRect(g_nk_win.hwnd, NULL);
    nk_win_uncloak();
    return 1;
}

static int nk_type_redirected(DWORD t) {
    return t == FILE_TYPE_PIPE || t == FILE_TYPE_DISK;
}

static void nk_bind_console_stream(DWORD std_id, const char *dev, const char *mode, FILE *stream) {
    FILE *opened = NULL;
    if (freopen_s(&opened, dev, mode, stream) == 0 && opened) {
        intptr_t osf = _get_osfhandle(_fileno(stream));
        if (osf != -1) SetStdHandle(std_id, (HANDLE)osf);
    }
}

/* Attaches to a parent console when launched from the CLI shim or with CLI arguments,
 * and reports whether this process was started standalone (Explorer double-click, Start Menu,
 * or Start-Process without redirected stdio or NAPKIN_CLI). */
int32_t nk_win_prepare_stdio(int32_t has_args) {
    HANDLE orig_in  = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE orig_out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE orig_err = GetStdHandle(STD_ERROR_HANDLE);
    DWORD in_type  = (orig_in  && orig_in  != INVALID_HANDLE_VALUE) ? GetFileType(orig_in)  : FILE_TYPE_UNKNOWN;
    DWORD out_type = (orig_out && orig_out != INVALID_HANDLE_VALUE) ? GetFileType(orig_out) : FILE_TYPE_UNKNOWN;
    DWORD err_type = (orig_err && orig_err != INVALID_HANDLE_VALUE) ? GetFileType(orig_err) : FILE_TYPE_UNKNOWN;

    int in_redir  = nk_type_redirected(in_type);
    int out_redir = nk_type_redirected(out_type);
    int err_redir = nk_type_redirected(err_type);
    int redirected = in_redir || out_redir || err_redir;

    WCHAR cli_flag[8];
    int from_cli = (GetEnvironmentVariableW(L"NAPKIN_CLI", cli_flag, 8) > 0 && cli_flag[0] != L'0');

    int has_console = (GetConsoleWindow() != NULL);
    if (!has_console && (from_cli || has_args) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        has_console = 1;
        /* AttachConsole overwrites the PEB's standard handles with console handles;
         * restore any pipe/file handles first, and only bind unredirected streams to CON*. */
        if (out_redir) SetStdHandle(STD_OUTPUT_HANDLE, orig_out);
        else nk_bind_console_stream(STD_OUTPUT_HANDLE, "CONOUT$", "w", stdout);

        if (err_redir) SetStdHandle(STD_ERROR_HANDLE, orig_err);
        else nk_bind_console_stream(STD_ERROR_HANDLE, "CONOUT$", "w", stderr);

        if (in_redir) SetStdHandle(STD_INPUT_HANDLE, orig_in);
        else nk_bind_console_stream(STD_INPUT_HANDLE, "CONIN$", "r", stdin);
    }

    int own_console = 0;
    if (has_console) {
        DWORD pids[4];
        DWORD n = GetConsoleProcessList(pids, 4);
        if (n == 1) own_console = 1;
    }

    if (!from_cli && !redirected) {
        if (own_console) FreeConsole();
        return 1;
    }
    return 0;
}
#endif
