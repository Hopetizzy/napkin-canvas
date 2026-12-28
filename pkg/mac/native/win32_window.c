// Windows (Win32) implementation of the `nkw_*` and `nkd_dark` interface shared with `pkg/mac/linux.blood`.
// Opens optional desktop/DWM helpers cleanly and falls back to GDI StretchDIBits when Vulkan is unavailable.
#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <imm.h>
#include <objbase.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "linux.h"

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif

// Must match `Wanted` in pkg/mac/linux.blood
typedef struct {
    double width, height, min_width, min_height, x, y;
    uint32_t placed, resizable, activate, accessory, ignore_mouse, behind, transparent, spare;
} Wanted;

// Return codes matching pkg/mac/linux.blood
enum { NKW_OK = 0, NKW_NO_LIBRARIES = 1, NKW_NO_DISPLAY = 2, NKW_OPEN_ALREADY = 3, NKW_NOT_BUILT = 4 };

// Clipboard item kinds matching pkg/mac/linux.blood
enum { CLIP_TEXT = 0, CLIP_CARDS = 1, CLIP_FILES = 2, CLIP_PNG = 3 };

// Modifier bits matching pkg/mac/keyboard.blood
enum { MOD_SHIFT = 1, MOD_CONTROL = 2, MOD_ALT = 4, MOD_META = 8 };

#define WM_NKW_WAKE (WM_APP + 1)

typedef struct {
    Said said;
    char* text;
} Queued;

static struct {
    bool open;
    bool tracking;
    bool dark;
    bool full;
    bool ime_allowed;
    bool use_vulkan;
    bool cursor_set;
    uint32_t cursor_id;
    int min_w, min_h;
    int client_w, client_h;
    double scale;
    double rate;
    HWND hwnd;
    HINSTANCE hinst;
    WINDOWPLACEMENT saved_placement;
    DWORD saved_style;
    uint64_t device;
    uint64_t queue;
    uint64_t frame_tex;
    uint32_t frame_w, frame_h;
    uint64_t next_dialog_token;
    UINT fmt_cards;
    UINT fmt_png;
    char* last_text;
    uint8_t* paste_buf;
    size_t paste_len;
    // Event ring
    CRITICAL_SECTION q_lock;
    bool q_lock_init;
    Queued* queue_items;
    size_t q_head, q_tail, q_cap;
    // DWM dynamic helper
    HRESULT (WINAPI* dwm_set_attr)(HWND, DWORD, LPCVOID, DWORD);
    // Win32 Vulkan bridge
    bool (*vk_attach_win32)(uint64_t device, void* hinstance, void* hwnd);
} st;

static uint64_t qpc_freq = 0;

uint64_t nkw_now(void) {
    LARGE_INTEGER now, freq;
    if (!qpc_freq) {
        QueryPerformanceFrequency(&freq);
        qpc_freq = (uint64_t)(freq.QuadPart > 0 ? freq.QuadPart : 1);
    }
    QueryPerformanceCounter(&now);
    return (uint64_t)(((__int128)now.QuadPart * 1000000000) / (__int128)qpc_freq);
}

static char* wide_to_utf8(const wchar_t* w, int wlen, size_t* out_len) {
    if (!w) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, w, wlen, NULL, 0, NULL, NULL);
    if (need <= 0) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    char* buf = (char*)malloc((size_t)need + 1);
    if (!buf) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    int got = WideCharToMultiByte(CP_UTF8, 0, w, wlen, buf, need, NULL, NULL);
    buf[got > 0 ? got : 0] = '\0';
    if (out_len) *out_len = (size_t)(got > 0 ? got : 0);
    return buf;
}

static wchar_t* utf8_to_wide(const char* s, size_t len, int* out_wlen) {
    if (!s || len == 0) {
        wchar_t* empty = (wchar_t*)calloc(1, sizeof(wchar_t));
        if (out_wlen) *out_wlen = 0;
        return empty;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, NULL, 0);
    if (need <= 0) {
        wchar_t* empty = (wchar_t*)calloc(1, sizeof(wchar_t));
        if (out_wlen) *out_wlen = 0;
        return empty;
    }
    wchar_t* buf = (wchar_t*)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!buf) {
        if (out_wlen) *out_wlen = 0;
        return NULL;
    }
    int got = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, buf, need);
    buf[got > 0 ? got : 0] = L'\0';
    if (out_wlen) *out_wlen = got > 0 ? got : 0;
    return buf;
}

static void ensure_lock(void) {
    if (!st.q_lock_init) {
        InitializeCriticalSection(&st.q_lock);
        st.q_lock_init = true;
    }
}

void nkw_push(const Said* said, const char* text, uint64_t len) {
    if (!said) return;
    ensure_lock();
    char* copy = NULL;
    if (text && len > 0) {
        copy = (char*)malloc((size_t)len);
        if (copy) memcpy(copy, text, (size_t)len);
    }
    EnterCriticalSection(&st.q_lock);
    size_t count = st.q_tail - st.q_head;
    if (count == st.q_cap) {
        size_t ncap = st.q_cap ? st.q_cap * 2 : 64;
        Queued* nbuf = (Queued*)malloc(ncap * sizeof(Queued));
        if (!nbuf) {
            LeaveCriticalSection(&st.q_lock);
            free(copy);
            return;
        }
        for (size_t i = 0; i < count; i++) nbuf[i] = st.queue_items[(st.q_head + i) % st.q_cap];
        free(st.queue_items);
        st.queue_items = nbuf;
        st.q_head = 0;
        st.q_tail = count;
        st.q_cap = ncap;
    }
    Queued q;
    q.said = *said;
    q.said.len = copy ? len : 0;
    q.text = copy;
    st.queue_items[st.q_tail % st.q_cap] = q;
    st.q_tail++;
    LeaveCriticalSection(&st.q_lock);
}

static bool pop_event(Said* out) {
    ensure_lock();
    EnterCriticalSection(&st.q_lock);
    if (st.q_head == st.q_tail) {
        LeaveCriticalSection(&st.q_lock);
        return false;
    }
    Queued q = st.queue_items[st.q_head % st.q_cap];
    st.q_head++;
    if (st.q_head == st.q_tail) st.q_head = st.q_tail = 0;
    LeaveCriticalSection(&st.q_lock);
    free(st.last_text);
    st.last_text = q.text;
    *out = q.said;
    return true;
}

static uint32_t current_mods(void) {
    uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) m |= MOD_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= MOD_META; // Matches Linux convention: Ctrl acts as primary command key
    if (GetKeyState(VK_MENU) & 0x8000) m |= MOD_ALT;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) m |= MOD_CONTROL;
    return m;
}

// Convert Windows scan code + extended bit to macOS virtual key code (passed with flag 4).
static uint32_t vk_to_mac_scancode(WPARAM vk, LPARAM lp) {
    bool ext = (lp & (1L << 24)) != 0;
    switch (vk) {
        case 'A': return 0x00; case 'S': return 0x01; case 'D': return 0x02; case 'F': return 0x03;
        case 'H': return 0x04; case 'G': return 0x05; case 'Z': return 0x06; case 'X': return 0x07;
        case 'C': return 0x08; case 'V': return 0x09; case 'B': return 0x0b; case 'Q': return 0x0c;
        case 'W': return 0x0d; case 'E': return 0x0e; case 'R': return 0x0f; case 'Y': return 0x10;
        case 'T': return 0x11; case '1': return 0x12; case '2': return 0x13; case '3': return 0x14;
        case '4': return 0x15; case '6': return 0x16; case '5': return 0x17; case VK_OEM_PLUS: return 0x18;
        case '9': return 0x19; case '7': return 0x1a; case VK_OEM_MINUS: return 0x1b; case '8': return 0x1c;
        case '0': return 0x1d; case VK_OEM_6: return 0x1e; case 'O': return 0x1f; case 'U': return 0x20;
        case VK_OEM_4: return 0x21; case 'I': return 0x22; case 'P': return 0x23; case VK_RETURN: return ext ? 0x4c : 0x24;
        case 'L': return 0x25; case 'J': return 0x26; case VK_OEM_7: return 0x27; case 'K': return 0x28;
        case VK_OEM_1: return 0x29; case VK_OEM_5: return 0x2a; case VK_OEM_COMMA: return 0x2b; case VK_OEM_2: return 0x2c;
        case 'N': return 0x2d; case 'M': return 0x2e; case VK_OEM_PERIOD: return 0x2f; case VK_TAB: return 0x30;
        case VK_SPACE: return 0x31; case VK_OEM_3: return 0x32; case VK_BACK: return 0x33; case VK_ESCAPE: return 0x35;
        case VK_LWIN: return 0x37; case VK_RWIN: return 0x36; case VK_SHIFT: case VK_LSHIFT: return 0x38;
        case VK_RSHIFT: return 0x3c; case VK_CAPITAL: return 0x39; case VK_MENU: case VK_LMENU: return 0x3a;
        case VK_RMENU: return 0x3d; case VK_CONTROL: case VK_LCONTROL: return 0x3b; case VK_RCONTROL: return 0x3e;
        case VK_DELETE: return 0x75; case VK_INSERT: return 0x72; case VK_HOME: return 0x73; case VK_END: return 0x77;
        case VK_PRIOR: return 0x74; case VK_NEXT: return 0x79;
        case VK_LEFT: return 0x7b; case VK_RIGHT: return 0x7c; case VK_DOWN: return 0x7d; case VK_UP: return 0x7e;
        case VK_F1: return 0x7a; case VK_F2: return 0x78; case VK_F3: return 0x63; case VK_F4: return 0x76;
        case VK_F5: return 0x60; case VK_F6: return 0x61; case VK_F7: return 0x62; case VK_F8: return 0x64;
        case VK_F9: return 0x65; case VK_F10: return 0x6d; case VK_F11: return 0x67; case VK_F12: return 0x6f;
        default: return 0x1000u + (uint32_t)vk;
    }
}

static void apply_cursor(void) {
    LPCWSTR name = IDC_ARROW;
    switch (st.cursor_id) {
        case 1: name = IDC_HAND; break;
        case 2: name = IDC_HAND; break;
        case 3: name = IDC_SIZEALL; break;
        case 4: name = IDC_CROSS; break;
        case 5: name = IDC_IBEAM; break;
        case 6: name = IDC_SIZEALL; break;
        case 7: name = IDC_SIZENWSE; break;
        case 8: name = IDC_SIZENESW; break;
        case 9: name = IDC_SIZENS; break;
        case 10: name = IDC_SIZEWE; break;
        default: name = IDC_ARROW; break;
    }
    SetCursor(LoadCursorW(NULL, name));
}

static void apply_dark_titlebar(void) {
    if (!st.hwnd) return;
    if (!st.dwm_set_attr) {
        HMODULE dwm = LoadLibraryA("dwmapi.dll");
        if (dwm) st.dwm_set_attr = (HRESULT (WINAPI*)(HWND, DWORD, LPCVOID, DWORD))GetProcAddress(dwm, "DwmSetWindowAttribute");
    }
    if (st.dwm_set_attr) {
        BOOL val = st.dark ? TRUE : FALSE;
        st.dwm_set_attr(st.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &val, sizeof(val));
    }
}

static double query_scale(HWND hwnd) {
    UINT dpi = 96;
    HMODULE user = GetModuleHandleA("user32.dll");
    if (user) {
        UINT (WINAPI* get_dpi)(HWND) = (UINT (WINAPI*)(HWND))GetProcAddress(user, "GetDpiForWindow");
        if (get_dpi) dpi = get_dpi(hwnd);
    }
    if (dpi == 0) dpi = 96;
    return (double)dpi / 96.0;
}

static double query_refresh_rate(void) {
    DEVMODEW dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 24) {
        return (double)dm.dmDisplayFrequency;
    }
    return 60.0;
}

static void push_key(WPARAM vk, LPARAM lp, bool pressed) {
    bool repeat = pressed && ((lp & (1L << 30)) != 0);
    uint32_t mods = current_mods();
    BYTE ks[256];
    memset(ks, 0, sizeof(ks));
    GetKeyboardState(ks);
    wchar_t wch[8] = {0};
    int n = ToUnicode((UINT)vk, (UINT)((lp >> 16) & 0xFF), ks, wch, 8, 0);
    char utf8[64] = {0};
    size_t ulen = 0;
    if (n > 0) {
        char* tmp = wide_to_utf8(wch, n, &ulen);
        if (tmp) {
            if (ulen > 20) ulen = 20;
            memcpy(utf8, tmp, ulen);
            free(tmp);
        }
    }
    // Unmodified character (clear Shift/Ctrl/Alt)
    BYTE ks_plain[256];
    memcpy(ks_plain, ks, sizeof(ks_plain));
    ks_plain[VK_SHIFT] = ks_plain[VK_LSHIFT] = ks_plain[VK_RSHIFT] = 0;
    ks_plain[VK_CONTROL] = ks_plain[VK_LCONTROL] = ks_plain[VK_RCONTROL] = 0;
    ks_plain[VK_MENU] = ks_plain[VK_LMENU] = ks_plain[VK_RMENU] = 0;
    wchar_t wplain[8] = {0};
    int np = ToUnicode((UINT)vk, (UINT)((lp >> 16) & 0xFF), ks_plain, wplain, 8, 0);
    char plain[64] = {0};
    size_t plen = 0;
    if (np > 0) {
        char* tmp = wide_to_utf8(wplain, np, &plen);
        if (tmp) {
            if (plen > 20) plen = 20;
            memcpy(plain, tmp, plen);
            free(tmp);
        }
    }
    // Pack as: characters\0ignoring\0unmodified\0
    char packed[196];
    size_t off = 0;
    if (ulen > 0) { memcpy(packed + off, utf8, ulen); off += ulen; }
    packed[off++] = '\0';
    if (ulen > 0) { memcpy(packed + off, utf8, ulen); off += ulen; }
    packed[off++] = '\0';
    if (plen > 0) { memcpy(packed + off, plain, plen); off += plen; }
    packed[off++] = '\0';

    Said s;
    memset(&s, 0, sizeof(s));
    s.kind = SAID_KEY;
    s.a = vk_to_mac_scancode(vk, lp);
    s.b = mods;
    s.c = (pressed ? 1u : 0u) | (repeat ? 2u : 0u) | 4u; // 4 = already macOS scancode
    nkw_push(&s, packed, (uint64_t)off);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Said s;
    switch (msg) {
        case WM_CLOSE:
            memset(&s, 0, sizeof(s));
            s.kind = SAID_CLOSE;
            nkw_push(&s, NULL, 0);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            memset(&s, 0, sizeof(s));
            s.kind = SAID_REDRAW;
            nkw_push(&s, NULL, 0);
            return 0;
        }
        case WM_SIZE: {
            st.client_w = LOWORD(lp);
            st.client_h = HIWORD(lp);
            memset(&s, 0, sizeof(s));
            s.kind = SAID_SIZE;
            s.a = (uint32_t)(st.client_w > 0 ? st.client_w : 1);
            s.b = (uint32_t)(st.client_h > 0 ? st.client_h : 1);
            s.x = st.scale;
            nkw_push(&s, NULL, 0);
            return 0;
        }
        case WM_DPICHANGED: {
            UINT dpi = HIWORD(wp);
            st.scale = dpi > 0 ? (double)dpi / 96.0 : 1.0;
            RECT* r = (RECT*)lp;
            if (r) SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            RECT cr;
            GetClientRect(hwnd, &cr);
            st.client_w = cr.right - cr.left;
            st.client_h = cr.bottom - cr.top;
            memset(&s, 0, sizeof(s));
            s.kind = SAID_SCALE;
            s.a = (uint32_t)(st.client_w > 0 ? st.client_w : 1);
            s.b = (uint32_t)(st.client_h > 0 ? st.client_h : 1);
            s.x = st.scale;
            nkw_push(&s, NULL, 0);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            MINMAXINFO* mm = (MINMAXINFO*)lp;
            if (st.min_w > 0) mm->ptMinTrackSize.x = (LONG)(st.min_w * st.scale);
            if (st.min_h > 0) mm->ptMinTrackSize.y = (LONG)(st.min_h * st.scale);
            return 0;
        }
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            memset(&s, 0, sizeof(s));
            s.kind = SAID_FOCUS;
            s.a = (msg == WM_SETFOCUS) ? 1 : 0;
            nkw_push(&s, NULL, 0);
            return 0;
        case WM_SETTINGCHANGE:
            memset(&s, 0, sizeof(s));
            s.kind = SAID_THEME;
            s.a = nkd_dark() ? 1 : 0;
            nkw_push(&s, NULL, 0);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                apply_cursor();
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            if (!st.tracking) {
                TRACKMOUSEEVENT tme;
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                tme.dwHoverTime = 0;
                TrackMouseEvent(&tme);
                st.tracking = true;
                memset(&s, 0, sizeof(s));
                s.kind = SAID_ENTERED;
                s.x = (double)GET_X_LPARAM(lp) / st.scale;
                s.y = (double)GET_Y_LPARAM(lp) / st.scale;
                nkw_push(&s, NULL, 0);
            }
            memset(&s, 0, sizeof(s));
            s.kind = SAID_MOVED;
            s.x = (double)GET_X_LPARAM(lp) / st.scale;
            s.y = (double)GET_Y_LPARAM(lp) / st.scale;
            nkw_push(&s, NULL, 0);
            return 0;
        }
        case WM_MOUSELEAVE:
            st.tracking = false;
            memset(&s, 0, sizeof(s));
            s.kind = SAID_LEFT;
            nkw_push(&s, NULL, 0);
            return 0;
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: {
            bool down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN);
            if (down) SetCapture(hwnd); else ReleaseCapture();
            uint32_t btn = 0;
            if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) btn = 1;
            else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) btn = 2;
            else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) btn = (HIWORD(wp) == XBUTTON1) ? 3 : 4;
            memset(&s, 0, sizeof(s));
            s.kind = SAID_BUTTON;
            s.a = btn;
            s.c = down ? 1 : 0;
            s.x = (double)GET_X_LPARAM(lp) / st.scale;
            s.y = (double)GET_Y_LPARAM(lp) / st.scale;
            nkw_push(&s, NULL, 0);
            return (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) ? TRUE : 0;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(hwnd, &pt);
            double delta = (double)GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA;
            memset(&s, 0, sizeof(s));
            s.kind = SAID_WHEEL;
            s.a = 0; // Line delta
            s.dx = (msg == WM_MOUSEHWHEEL) ? -delta : 0.0;
            s.dy = (msg == WM_MOUSEWHEEL) ? delta : 0.0;
            s.x = (double)pt.x / st.scale;
            s.y = (double)pt.y / st.scale;
            nkw_push(&s, NULL, 0);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            push_key(wp, lp, true);
            memset(&s, 0, sizeof(s));
            s.kind = SAID_HELD;
            s.a = current_mods();
            nkw_push(&s, NULL, 0);
            return 0;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            push_key(wp, lp, false);
            memset(&s, 0, sizeof(s));
            s.kind = SAID_HELD;
            s.a = current_mods();
            nkw_push(&s, NULL, 0);
            return 0;
        case WM_DROPFILES: {
            HDROP drop = (HDROP)wp;
            UINT count = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0);
            POINT pt;
            DragQueryPoint(drop, &pt);
            size_t cap = 256, len = 0;
            char* buf = (char*)malloc(cap);
            if (buf) {
                for (UINT i = 0; i < count; i++) {
                    UINT wlen = DragQueryFileW(drop, i, NULL, 0);
                    wchar_t* wp_buf = (wchar_t*)malloc((wlen + 1) * sizeof(wchar_t));
                    if (!wp_buf) continue;
                    DragQueryFileW(drop, i, wp_buf, wlen + 1);
                    size_t ulen = 0;
                    char* u = wide_to_utf8(wp_buf, (int)wlen, &ulen);
                    free(wp_buf);
                    if (!u) continue;
                    while (len + ulen + 1 > cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                    if (buf) {
                        memcpy(buf + len, u, ulen);
                        len += ulen;
                        buf[len++] = '\0';
                    }
                    free(u);
                }
                memset(&s, 0, sizeof(s));
                s.kind = SAID_DROPPED;
                s.a = count;
                s.x = (double)pt.x / st.scale;
                s.y = (double)pt.y / st.scale;
                nkw_push(&s, buf, (uint64_t)len);
                free(buf);
            }
            DragFinish(drop);
            return 0;
        }
        case WM_NKW_WAKE:
            memset(&s, 0, sizeof(s));
            s.kind = SAID_WOKEN;
            nkw_push(&s, NULL, 0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- Public nkw_* API

uint32_t nkw_can_open(void) { return NKW_OK; }

uint32_t nkw_open(const Wanted* wanted, const char* title, uint64_t len) {
    if (!wanted) return NKW_NO_DISPLAY;
    if (st.open) return NKW_OPEN_ALREADY;
    ensure_lock();
    st.hinst = GetModuleHandleW(NULL);

    // Enable Per-Monitor V2 DPI awareness when available
    HMODULE user = GetModuleHandleA("user32.dll");
    if (user) {
        BOOL (WINAPI* set_dpi_ctx)(HANDLE) = (BOOL (WINAPI*)(HANDLE))GetProcAddress(user, "SetProcessDpiAwarenessContext");
        if (set_dpi_ctx) set_dpi_ctx((HANDLE)-4); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    }

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = st.hinst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"NapkinCanvasWindow";
    RegisterClassExW(&wc);

    int twlen = 0;
    wchar_t* wtitle = utf8_to_wide(title, (size_t)len, &twlen);
    DWORD style = WS_OVERLAPPEDWINDOW;
    if (!wanted->resizable) style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);

    RECT wr = { 0, 0, (LONG)(wanted->width > 0 ? wanted->width : 1280), (LONG)(wanted->height > 0 ? wanted->height : 800) };
    AdjustWindowRect(&wr, style, FALSE);
    int win_x = wanted->placed ? (int)wanted->x : CW_USEDEFAULT;
    int win_y = wanted->placed ? (int)wanted->y : CW_USEDEFAULT;

    st.hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES, L"NapkinCanvasWindow", wtitle ? wtitle : L"Napkin Canvas", style,
        win_x, win_y, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, st.hinst, NULL
    );
    free(wtitle);
    if (!st.hwnd) return NKW_NO_DISPLAY;

    st.open = true;
    st.min_w = (int)wanted->min_width;
    st.min_h = (int)wanted->min_height;
    st.scale = query_scale(st.hwnd);
    st.rate = query_refresh_rate();
    st.dark = nkd_dark();
    st.fmt_cards = RegisterClipboardFormatW(L"application/x-napkin-canvas-cards");
    st.fmt_png = RegisterClipboardFormatW(L"PNG");
    DragAcceptFiles(st.hwnd, TRUE);
    apply_dark_titlebar();

    RECT cr;
    GetClientRect(st.hwnd, &cr);
    st.client_w = cr.right - cr.left;
    st.client_h = cr.bottom - cr.top;

    // Try Vulkan first, fall back to plain CPU device (GDI StretchDIBits)
    st.device = nkv_new_device();
    if (st.device && nkv_attach(st.device, st.hinst, (unsigned long)(uintptr_t)st.hwnd)) {
        st.use_vulkan = true;
        st.queue = nkv_new_queue(st.device);
    } else {
        if (st.device) nkv_free(st.device);
        st.device = nkv_new_plain_device();
        st.queue = nkv_new_queue(st.device);
        st.use_vulkan = false;
    }

    ShowWindow(st.hwnd, wanted->activate ? SW_SHOW : SW_SHOWNOACTIVATE);
    UpdateWindow(st.hwnd);
    return NKW_OK;
}

void nkw_close(void) {
    if (!st.open) return;
    if (st.use_vulkan) nkv_detach();
    if (st.queue) { nkv_free(st.queue); st.queue = 0; }
    if (st.device) { nkv_free(st.device); st.device = 0; }
    if (st.hwnd) { DestroyWindow(st.hwnd); st.hwnd = NULL; }
    st.open = false;
}

void nkw_wake(void) {
    if (st.hwnd) PostMessageW(st.hwnd, WM_NKW_WAKE, 0, 0);
}

uint32_t nkw_next(uint64_t timeout_ns, Said* out) {
    if (!out) return 0;
    if (pop_event(out)) return 1;

    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            memset(out, 0, sizeof(*out));
            out->kind = SAID_QUIT;
            return 1;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (pop_event(out)) return 1;
    }

    if (timeout_ns > 0) {
        DWORD ms = (DWORD)(timeout_ns / 1000000ULL);
        if (ms == 0) ms = 1;
        MsgWaitForMultipleObjects(0, NULL, FALSE, ms, QS_ALLINPUT);
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                memset(out, 0, sizeof(*out));
                out->kind = SAID_QUIT;
                return 1;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return pop_event(out) ? 1 : 0;
}

void nkw_text(uint8_t* out, uint64_t len) {
    if (out && st.last_text && len > 0) memcpy(out, st.last_text, (size_t)len);
}

void nkw_request_redraw(void) {
    if (st.hwnd) InvalidateRect(st.hwnd, NULL, FALSE);
}

double nkw_refresh_rate(void) { return st.rate > 0.0 ? st.rate : 60.0; }

double nkw_metrics(uint32_t* width, uint32_t* height) {
    if (width) *width = (uint32_t)(st.client_w > 0 ? st.client_w : 1);
    if (height) *height = (uint32_t)(st.client_h > 0 ? st.client_h : 1);
    return st.scale > 0.0 ? st.scale : 1.0;
}

uint64_t nkw_window_id(void) { return (uint64_t)(uintptr_t)st.hwnd; }
uint64_t nkw_device(void) { return st.device; }
uint64_t nkw_queue(void) { return st.queue; }

void nkw_set_title(const uint8_t* title, uint64_t len) {
    if (!st.hwnd) return;
    int wlen = 0;
    wchar_t* w = utf8_to_wide((const char*)title, (size_t)len, &wlen);
    if (w) { SetWindowTextW(st.hwnd, w); free(w); }
}

void nkw_set_theme(uint32_t dark) {
    st.dark = dark != 0;
    apply_dark_titlebar();
}

uint32_t nkw_is_full(void) { return st.full ? 1 : 0; }

void nkw_set_full(uint32_t on) {
    if (!st.hwnd || (on != 0) == st.full) return;
    if (on) {
        st.saved_style = (DWORD)GetWindowLongPtrW(st.hwnd, GWL_STYLE);
        st.saved_placement.length = sizeof(st.saved_placement);
        GetWindowPlacement(st.hwnd, &st.saved_placement);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromWindow(st.hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLongPtrW(st.hwnd, GWL_STYLE, st.saved_style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(st.hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        st.full = true;
    } else {
        SetWindowLongPtrW(st.hwnd, GWL_STYLE, st.saved_style);
        SetWindowPlacement(st.hwnd, &st.saved_placement);
        SetWindowPos(st.hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        st.full = false;
    }
}

void nkw_focus(void) {
    if (!st.hwnd) return;
    ShowWindow(st.hwnd, SW_RESTORE);
    SetForegroundWindow(st.hwnd);
}

void nkw_set_ime(uint32_t on) { st.ime_allowed = on != 0; }

void nkw_set_ime_spot(double left, double bottom) {
    if (!st.hwnd) return;
    HIMC imc = ImmGetContext(st.hwnd);
    if (!imc) return;
    COMPOSITIONFORM cf;
    memset(&cf, 0, sizeof(cf));
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = (LONG)(left * st.scale);
    cf.ptCurrentPos.y = (LONG)(bottom * st.scale);
    ImmSetCompositionWindow(imc, &cf);
    ImmReleaseContext(st.hwnd, imc);
}

void nkw_set_cursor(uint32_t icon) {
    st.cursor_id = icon;
    apply_cursor();
}

void nkw_use_clipboard(const char* name) { (void)name; }

uint32_t nkw_copy(uint32_t what, const uint8_t* bytes, uint64_t len, const uint8_t* text, uint64_t text_len) {
    if (!OpenClipboard(st.hwnd)) return 0;
    EmptyClipboard();
    bool ok = false;
    if (what == CLIP_TEXT || what == CLIP_CARDS) {
        if (what == CLIP_CARDS && st.fmt_cards && len > 0) {
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len);
            if (h) {
                void* p = GlobalLock(h);
                if (p) { memcpy(p, bytes, (SIZE_T)len); GlobalUnlock(h); SetClipboardData(st.fmt_cards, h); ok = true; }
            }
        }
        const uint8_t* t = (what == CLIP_CARDS && text && text_len > 0) ? text : bytes;
        uint64_t tlen = (what == CLIP_CARDS && text && text_len > 0) ? text_len : len;
        int wlen = 0;
        wchar_t* w = utf8_to_wide((const char*)t, (size_t)tlen, &wlen);
        if (w) {
            SIZE_T sz = ((SIZE_T)wlen + 1) * sizeof(wchar_t);
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sz);
            if (h) {
                void* p = GlobalLock(h);
                if (p) { memcpy(p, w, sz); GlobalUnlock(h); SetClipboardData(CF_UNICODETEXT, h); ok = true; }
            }
            free(w);
        }
    } else if (what == CLIP_PNG && st.fmt_png && len > 0) {
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len);
        if (h) {
            void* p = GlobalLock(h);
            if (p) { memcpy(p, bytes, (SIZE_T)len); GlobalUnlock(h); SetClipboardData(st.fmt_png, h); ok = true; }
        }
    }
    CloseClipboard();
    return ok ? 1 : 0;
}

const uint8_t* nkw_paste(uint32_t what, uint64_t most, uint64_t* out_len) {
    if (out_len) *out_len = 0;
    free(st.paste_buf);
    st.paste_buf = NULL;
    st.paste_len = 0;
    if (!OpenClipboard(st.hwnd)) return NULL;

    if (what == CLIP_TEXT || what == CLIP_CARDS) {
        UINT fmt = (what == CLIP_CARDS && st.fmt_cards && IsClipboardFormatAvailable(st.fmt_cards)) ? st.fmt_cards : CF_UNICODETEXT;
        HANDLE h = GetClipboardData(fmt);
        if (h) {
            void* p = GlobalLock(h);
            if (p) {
                if (fmt == CF_UNICODETEXT) {
                    size_t ulen = 0;
                    char* u = wide_to_utf8((const wchar_t*)p, -1, &ulen);
                    if (u && ulen > 0) ulen--; // strip trailing NUL
                    GlobalUnlock(h);
                    CloseClipboard();
                    if (!u) return NULL;
                    if (most > 0 && ulen > most) { free(u); if (out_len) *out_len = UINT64_MAX; return NULL; }
                    st.paste_buf = (uint8_t*)u;
                    st.paste_len = ulen;
                    if (out_len) *out_len = (uint64_t)ulen;
                    return st.paste_buf;
                } else {
                    SIZE_T sz = GlobalSize(h);
                    if (most > 0 && sz > most) { GlobalUnlock(h); CloseClipboard(); if (out_len) *out_len = UINT64_MAX; return NULL; }
                    st.paste_buf = (uint8_t*)malloc(sz);
                    if (st.paste_buf) memcpy(st.paste_buf, p, sz);
                    GlobalUnlock(h);
                    CloseClipboard();
                    st.paste_len = sz;
                    if (out_len) *out_len = (uint64_t)sz;
                    return st.paste_buf;
                }
            }
        }
    } else if (what == CLIP_PNG && st.fmt_png && IsClipboardFormatAvailable(st.fmt_png)) {
        HANDLE h = GetClipboardData(st.fmt_png);
        if (h) {
            SIZE_T sz = GlobalSize(h);
            if (most > 0 && sz > most) { CloseClipboard(); if (out_len) *out_len = UINT64_MAX; return NULL; }
            void* p = GlobalLock(h);
            if (p) {
                st.paste_buf = (uint8_t*)malloc(sz);
                if (st.paste_buf) memcpy(st.paste_buf, p, sz);
                GlobalUnlock(h);
                CloseClipboard();
                st.paste_len = sz;
                if (out_len) *out_len = (uint64_t)sz;
                return st.paste_buf;
            }
        }
    } else if (what == CLIP_FILES && IsClipboardFormatAvailable(CF_HDROP)) {
        HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
        if (drop) {
            UINT count = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0);
            size_t cap = 256, len = 0;
            char* buf = (char*)malloc(cap);
            if (buf) {
                for (UINT i = 0; i < count; i++) {
                    UINT wlen = DragQueryFileW(drop, i, NULL, 0);
                    wchar_t* wp = (wchar_t*)malloc((wlen + 1) * sizeof(wchar_t));
                    if (!wp) continue;
                    DragQueryFileW(drop, i, wp, wlen + 1);
                    size_t ulen = 0;
                    char* u = wide_to_utf8(wp, (int)wlen, &ulen);
                    free(wp);
                    if (!u) continue;
                    while (len + ulen + 1 > cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                    if (buf) { memcpy(buf + len, u, ulen); len += ulen; buf[len++] = '\0'; }
                    free(u);
                }
            }
            CloseClipboard();
            st.paste_buf = (uint8_t*)buf;
            st.paste_len = len;
            if (out_len) *out_len = (uint64_t)len;
            return st.paste_buf;
        }
    }
    CloseClipboard();
    return NULL;
}

uint64_t nkw_ask(uint32_t save, const char* title, const char* dir, const char* name) {
    uint64_t token = ++st.next_dialog_token;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = SUCCEEDED(hr);
    char* picked = NULL;
    size_t picked_len = 0;

    IFileDialog* dlg = NULL;
    CLSID clsid = save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog;
    if (SUCCEEDED(CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IFileDialog, (void**)&dlg)) && dlg) {
        DWORD opts = 0;
        IFileDialog_GetOptions(dlg, &opts);
        if (!save) opts |= FOS_PICKFOLDERS;
        opts |= FOS_FORCEFILESYSTEM;
        IFileDialog_SetOptions(dlg, opts);
        if (title && title[0]) {
            wchar_t* wt = utf8_to_wide(title, strlen(title), NULL);
            if (wt) { IFileDialog_SetTitle(dlg, wt); free(wt); }
        }
        if (name && name[0]) {
            wchar_t* wn = utf8_to_wide(name, strlen(name), NULL);
            if (wn) { IFileDialog_SetFileName(dlg, wn); free(wn); }
        }
        (void)dir;
        if (SUCCEEDED(IFileDialog_Show(dlg, st.hwnd))) {
            IShellItem* item = NULL;
            if (SUCCEEDED(IFileDialog_GetResult(dlg, &item)) && item) {
                wchar_t* path = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                    picked = wide_to_utf8(path, -1, &picked_len);
                    if (picked && picked_len > 0) picked_len--; // remove trailing NUL
                    CoTaskMemFree(path);
                }
                IShellItem_Release(item);
            }
        }
        IFileDialog_Release(dlg);
    }
    if (uninit) CoUninitialize();

    Said s;
    memset(&s, 0, sizeof(s));
    s.kind = SAID_DIALOG;
    s.n = token;
    s.a = picked ? 1 : 0;
    nkw_push(&s, picked, (uint64_t)picked_len);
    free(picked);
    return token;
}

uint64_t nkw_next_frame(uint32_t* width, uint32_t* height) {
    uint32_t w = (uint32_t)(st.client_w > 0 ? st.client_w : 1);
    uint32_t h = (uint32_t)(st.client_h > 0 ? st.client_h : 1);
    if (st.use_vulkan) {
        uint32_t got_w = w, got_h = h;
        uint64_t tex = nkv_next(st.device, w, h, &got_w, &got_h);
        if (width) *width = got_w;
        if (height) *height = got_h;
        return tex;
    }
    if (!st.frame_tex || st.frame_w != w || st.frame_h != h) {
        if (st.frame_tex) nkv_free(st.frame_tex);
        st.frame_tex = nkv_new_texture(st.device, PX_COLOR, w, h, 1, 1);
        st.frame_w = w;
        st.frame_h = h;
    }
    if (width) *width = w;
    if (height) *height = h;
    return st.frame_tex;
}

void nkw_show_frame(void) {
    if (st.use_vulkan) {
        nkv_show();
        return;
    }
    if (!st.hwnd || !st.frame_tex) return;
    uint32_t w = 0, h = 0;
    const uint8_t* px = nkv_pixels(st.frame_tex, &w, &h);
    if (!px || w == 0 || h == 0) return;

    HDC dc = GetDC(st.hwnd);
    if (!dc) return;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)w;
    bi.bmiHeader.biHeight = -(LONG)h; // top-down BGRA
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    StretchDIBits(dc, 0, 0, (int)w, (int)h, 0, 0, (int)w, (int)h, px, &bi, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(st.hwnd, dc);
}

uint64_t nkw_local_time(uint8_t* out, uint64_t most) {
    SYSTEMTIME lt;
    GetLocalTime(&lt);
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                     lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond);
    if (n <= 0 || !out || most == 0) return 0;
    uint64_t copy = (uint64_t)n < most ? (uint64_t)n : most;
    memcpy(out, buf, (size_t)copy);
    return copy;
}

bool nkd_dark(void) {
    DWORD val = 1, sz = sizeof(val);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD, NULL, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return false;
}

#endif // _WIN32
