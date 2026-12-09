#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nex_display_ipc.h"
#include "encoder_win.h"

#ifndef NEX_DISPLAY_VERSION
#define NEX_DISPLAY_VERSION "0.1.0"
#endif

/* ============================================================================
 * Minimal safe JSON helpers
 * ========================================================================== */

static const char *find_json_key(const char *json, size_t len, const char *key) {
    if (!json || !key) return NULL;
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen + 2 < len; i++) {
        if (json[i] == '"' && memcmp(json + i + 1, key, klen) == 0 && json[i + 1 + klen] == '"') {
            size_t j = i + 2 + klen;
            while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) j++;
            if (j < len && json[j] == ':') {
                j++;
                while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) j++;
                return json + j;
            }
        }
    }
    return NULL;
}

static int json_get_string(const char *json, size_t len, const char *key, char *out, size_t out_sz) {
    const char *v = find_json_key(json, len, key);
    if (!v || (size_t)(v - json) >= len || *v != '"') return -1;
    v++;
    const char *end = json + len;
    size_t o = 0;
    while (v < end && *v != '"') {
        if (*v == '\\' && v + 1 < end) {
            v++;
            char c = *v;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            if (o + 1 < out_sz) out[o++] = c;
        } else {
            if (o + 1 < out_sz) out[o++] = *v;
        }
        v++;
    }
    if (out_sz > 0) out[o] = '\0';
    return 0;
}

static int json_get_int(const char *json, size_t len, const char *key, int64_t *out) {
    const char *v = find_json_key(json, len, key);
    if (!v || (size_t)(v - json) >= len) return -1;
    char buf[64];
    size_t n = 0;
    const char *end = json + len;
    while (v < end && n + 1 < sizeof(buf) &&
           ((*v >= '0' && *v <= '9') || *v == '-' || *v == '+')) {
        buf[n++] = *v++;
    }
    if (n == 0) return -1;
    buf[n] = '\0';
    *out = _strtoi64(buf, NULL, 10);
    return 0;
}

static int json_get_bool(const char *json, size_t len, const char *key, int *out) {
    const char *v = find_json_key(json, len, key);
    if (!v) return -1;
    size_t rem = len - (size_t)(v - json);
    if (rem >= 4 && memcmp(v, "true", 4) == 0) { *out = 1; return 0; }
    if (rem >= 5 && memcmp(v, "false", 5) == 0) { *out = 0; return 0; }
    return -1;
}

static void json_escape(const char *src, char *dst, size_t dst_sz) {
    size_t o = 0;
    for (size_t i = 0; src && src[i] && o + 6 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c == '\n') {
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c >= 0x20) {
            dst[o++] = (char)c;
        }
    }
    if (dst_sz > 0) dst[o] = '\0';
}

/* ============================================================================
 * Little-endian IPC helpers
 * ========================================================================== */

static void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
}

static uint16_t get_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float get_f32_le(const uint8_t *p) {
    uint32_t u = get_u32_le(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static void put_f32_le(uint8_t *p, float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    put_u32_le(p, u);
}

static int sock_write_exact(SOCKET s, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int w = send(s, (const char *)(buf + off), (int)(len - off), 0);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int sock_read_exact(SOCKET s, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int r = recv(s, (char *)(buf + off), (int)(len - off), 0);
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

/* ============================================================================
 * DPI awareness & monitor enumeration
 * ========================================================================== */

static void enable_dpi_awareness(void) {
    HMODULE u32 = GetModuleHandleA("user32.dll");
    if (u32) {
        typedef BOOL(WINAPI *set_ctx_fn)(HANDLE);
        set_ctx_fn fn = (set_ctx_fn)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (fn) {
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (HANDLE)-4 */
            if (fn((HANDLE)(intptr_t)-4)) return;
        }
    }
    SetProcessDPIAware();
}

typedef struct {
    char id[32];
    char name[64];
    int  x;
    int  y;
    int  w;
    int  h;
    int  primary;
} nex_monitor_t;

typedef struct {
    nex_monitor_t items[16];
    int count;
} nex_monitor_list_t;

static BOOL CALLBACK enum_mon_cb(HMONITOR hMon, HDC hdc, LPRECT rc, LPARAM lparam) {
    (void)hdc;
    nex_monitor_list_t *list = (nex_monitor_list_t *)lparam;
    if (list->count >= 16) return FALSE;
    MONITORINFOEXA mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    RECT r = rc ? *rc : (RECT){0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    int primary = 0;
    char devname[64] = "";
    if (GetMonitorInfoA(hMon, (MONITORINFO *)&mi)) {
        r = mi.rcMonitor;
        primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1 : 0;
        snprintf(devname, sizeof(devname), "%s", mi.szDevice);
    }
    nex_monitor_t *m = &list->items[list->count];
    snprintf(m->id, sizeof(m->id), "display-%d", list->count);
    snprintf(m->name, sizeof(m->name), "%s", devname[0] ? devname : m->id);
    m->x = r.left;
    m->y = r.top;
    m->w = r.right - r.left;
    m->h = r.bottom - r.top;
    m->primary = primary;
    list->count++;
    return TRUE;
}

static void collect_monitors(nex_monitor_list_t *list) {
    memset(list, 0, sizeof(*list));
    EnumDisplayMonitors(NULL, NULL, enum_mon_cb, (LPARAM)list);
    if (list->count == 0) {
        nex_monitor_t *m = &list->items[0];
        snprintf(m->id, sizeof(m->id), "display-0");
        snprintf(m->name, sizeof(m->name), "Main Display");
        m->x = 0;
        m->y = 0;
        m->w = GetSystemMetrics(SM_CXSCREEN);
        m->h = GetSystemMetrics(SM_CYSCREEN);
        if (m->w <= 0) m->w = 1280;
        if (m->h <= 0) m->h = 720;
        m->primary = 1;
        list->count = 1;
    }
}

static const nex_monitor_t *pick_monitor(const nex_monitor_list_t *list, const char *display_id) {
    if (display_id && display_id[0]) {
        for (int i = 0; i < list->count; i++) {
            if (strcmp(list->items[i].id, display_id) == 0 || strcmp(list->items[i].name, display_id) == 0) {
                return &list->items[i];
            }
        }
    }
    for (int i = 0; i < list->count; i++) {
        if (list->items[i].primary) return &list->items[i];
    }
    return &list->items[0];
}

static int format_displays_json(const nex_monitor_list_t *list, char *out, size_t out_sz) {
    size_t off = 0;
    off += (size_t)snprintf(out + off, out_sz - off, "[");
    for (int i = 0; i < list->count && off + 128 < out_sz; i++) {
        const nex_monitor_t *m = &list->items[i];
        char name_esc[128];
        json_escape(m->name, name_esc, sizeof(name_esc));
        off += (size_t)snprintf(out + off, out_sz - off,
                                "%s{\"id\":\"%s\",\"name\":\"%s\",\"width\":%d,\"height\":%d,"
                                "\"physical_width\":%d,\"physical_height\":%d,\"scale_factor\":1,\"primary\":%s}",
                                i > 0 ? "," : "",
                                m->id, name_esc, m->w, m->h, m->w, m->h,
                                m->primary ? "true" : "false");
    }
    off += (size_t)snprintf(out + off, out_sz - off, "]");
    return (int)off;
}

/* ============================================================================
 * Runtime state & GDI capture
 * ========================================================================== */

typedef struct {
    SOCKET sock;
    CRITICAL_SECTION write_cs;
    CRITICAL_SECTION state_cs;

    nex_monitor_list_t monitors;
    nex_monitor_t active_mon;

    nex_win_encoder_t *enc;
    int enc_w;
    int enc_h;
    int max_fps;
    uint32_t bitrate_bps;
    int paused;
    int force_idr;
    volatile LONG quit;
    HANDLE cap_thread;

    uint64_t qpc_freq;
} nex_win_app_t;

static void wake_display_win(void) {
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
}

static uint64_t qpc_us(uint64_t freq) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    if (freq == 0) return 0;
    return (uint64_t)((double)c.QuadPart * 1000000.0 / (double)freq);
}

static int ipc_send(nex_win_app_t *app, uint8_t msg_type, uint16_t flags,
                    const void *prefix, size_t prefix_len,
                    const void *payload, size_t payload_len) {
    size_t total = prefix_len + payload_len;
    if (total > NEX_DISPLAY_IPC_MAX_PAYLOAD_LEN) return -1;
    uint8_t hdr[8];
    put_u32_le(hdr + 0, (uint32_t)total);
    hdr[4] = NEX_DISPLAY_IPC_VERSION;
    hdr[5] = msg_type;
    put_u16_le(hdr + 6, flags);

    EnterCriticalSection(&app->write_cs);
    int rc = sock_write_exact(app->sock, hdr, sizeof(hdr));
    if (rc == 0 && prefix_len > 0) rc = sock_write_exact(app->sock, (const uint8_t *)prefix, prefix_len);
    if (rc == 0 && payload_len > 0) rc = sock_write_exact(app->sock, (const uint8_t *)payload, payload_len);
    LeaveCriticalSection(&app->write_cs);
    return rc;
}

static void ipc_send_error(nex_win_app_t *app, const char *code, const char *msg, int fatal) {
    char c_esc[128], m_esc[512], json[768];
    json_escape(code, c_esc, sizeof(c_esc));
    json_escape(msg, m_esc, sizeof(m_esc));
    int n = snprintf(json, sizeof(json),
                     "{\"code\":\"%s\",\"message\":\"%s\",\"fatal\":%s}",
                     c_esc, m_esc, fatal ? "true" : "false");
    if (n > 0) ipc_send(app, NEX_IPC_ERROR, 0, NULL, 0, json, (size_t)n);
}

static void draw_cursor_on_dc(HDC hdc_mem, const nex_monitor_t *mon) {
    CURSORINFO ci;
    memset(&ci, 0, sizeof(ci));
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;

    int cx = ci.ptScreenPos.x - mon->x;
    int cy = ci.ptScreenPos.y - mon->y;
    if (cx < -64 || cy < -64 || cx > mon->w + 64 || cy > mon->h + 64) return;

    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    if (GetIconInfo(ci.hCursor, &ii)) {
        cx -= (int)ii.xHotspot;
        cy -= (int)ii.yHotspot;
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }
    DrawIconEx(hdc_mem, cx, cy, ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
}

static int capture_gdi_bgra(const nex_monitor_t *mon, uint8_t **out_bgra, int *out_w, int *out_h) {
    int w = mon->w > 0 ? mon->w : 1280;
    int h = mon->h > 0 ? mon->h : 720;

    HDC hdc_screen = GetDC(NULL);
    if (!hdc_screen) return -1;
    HDC hdc_mem = CreateCompatibleDC(hdc_screen);
    if (!hdc_mem) {
        ReleaseDC(NULL, hdc_screen);
        return -1;
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* top-down BGRA */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *dib_bits = NULL;
    HBITMAP hbmp = CreateDIBSection(hdc_screen, &bmi, DIB_RGB_COLORS, &dib_bits, NULL, 0);
    if (!hbmp || !dib_bits) {
        if (hbmp) DeleteObject(hbmp);
        DeleteDC(hdc_mem);
        ReleaseDC(NULL, hdc_screen);
        return -1;
    }

    HGDIOBJ old = SelectObject(hdc_mem, hbmp);
    BOOL ok = BitBlt(hdc_mem, 0, 0, w, h, hdc_screen, mon->x, mon->y, SRCCOPY | CAPTUREBLT);
    if (!ok) {
        ok = BitBlt(hdc_mem, 0, 0, w, h, hdc_screen, mon->x, mon->y, SRCCOPY);
    }
    if (ok) {
        draw_cursor_on_dc(hdc_mem, mon);
    }

    uint8_t *copy = NULL;
    if (ok) {
        size_t sz = (size_t)w * (size_t)h * 4;
        copy = (uint8_t *)malloc(sz);
        if (copy) memcpy(copy, dib_bits, sz);
    }

    SelectObject(hdc_mem, old);
    DeleteObject(hbmp);
    DeleteDC(hdc_mem);
    ReleaseDC(NULL, hdc_screen);

    if (!copy) return -1;
    *out_bgra = copy;
    *out_w = w;
    *out_h = h;
    return 0;
}

static DWORD WINAPI capture_thread_proc(LPVOID arg) {
    nex_win_app_t *app = (nex_win_app_t *)arg;
    nex_win_au_t au = {0};

    HDC hdc_screen = NULL;
    HDC hdc_mem = NULL;
    HBITMAP hbmp = NULL;
    HGDIOBJ old_obj = NULL;
    void *dib_bits = NULL;
    int dib_w = 0;
    int dib_h = 0;

    while (!app->quit) {
        EnterCriticalSection(&app->state_cs);
        int paused = app->paused;
        int fps = app->max_fps > 0 ? app->max_fps : 30;
        nex_monitor_t mon = app->active_mon;
        int force_idr = app->force_idr;
        app->force_idr = 0;
        int has_enc = (app->enc != NULL);
        LeaveCriticalSection(&app->state_cs);

        if (paused || !has_enc) {
            Sleep(25);
            continue;
        }

        int w = mon.w > 0 ? mon.w : 1280;
        int h = mon.h > 0 ? mon.h : 720;
        if (!hdc_screen) hdc_screen = GetDC(NULL);
        if (hdc_screen && !hdc_mem) hdc_mem = CreateCompatibleDC(hdc_screen);
        if (hdc_screen && hdc_mem && (dib_w != w || dib_h != h || !hbmp || !dib_bits)) {
            if (old_obj && hbmp) {
                SelectObject(hdc_mem, old_obj);
                old_obj = NULL;
            }
            if (hbmp) {
                DeleteObject(hbmp);
                hbmp = NULL;
            }
            dib_bits = NULL;
            BITMAPINFO bmi;
            memset(&bmi, 0, sizeof(bmi));
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = w;
            bmi.bmiHeader.biHeight = -h;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            hbmp = CreateDIBSection(hdc_screen, &bmi, DIB_RGB_COLORS, &dib_bits, NULL, 0);
            if (hbmp && dib_bits) {
                old_obj = SelectObject(hdc_mem, hbmp);
                dib_w = w;
                dib_h = h;
            } else {
                if (hbmp) { DeleteObject(hbmp); hbmp = NULL; }
                dib_bits = NULL;
                dib_w = 0;
                dib_h = 0;
            }
        }

        uint64_t t0 = qpc_us(app->qpc_freq);
        if (hdc_screen && hdc_mem && hbmp && dib_bits) {
            BOOL ok = BitBlt(hdc_mem, 0, 0, w, h, hdc_screen, mon.x, mon.y, SRCCOPY | CAPTUREBLT);
            if (!ok) {
                ok = BitBlt(hdc_mem, 0, 0, w, h, hdc_screen, mon.x, mon.y, SRCCOPY);
            }
            if (ok) {
                draw_cursor_on_dc(hdc_mem, &mon);
                EnterCriticalSection(&app->state_cs);
                int got = 0;
                int out_w = app->enc_w > 0 ? app->enc_w : w;
                int out_h = app->enc_h > 0 ? app->enc_h : h;
                if (app->enc) {
                    got = nex_win_encoder_encode_bgra(app->enc, (const uint8_t *)dib_bits, w * 4, w, h, t0, force_idr, &au);
                }
                LeaveCriticalSection(&app->state_cs);

                if (got == 1 && au.len > 0) {
                    uint8_t vh[16];
                    put_u64_le(vh + 0, t0);
                    put_u32_le(vh + 8, (uint32_t)(1000000u / (uint32_t)fps));
                    put_u16_le(vh + 12, (uint16_t)out_w);
                    put_u16_le(vh + 14, (uint16_t)out_h);

                    uint16_t flags = NEX_VIDEO_CODEC_H264;
                    if (au.is_idr) flags |= NEX_VIDEO_FLAG_IDR;
                    ipc_send(app, NEX_IPC_VIDEO_AU, flags, vh, sizeof(vh), au.data, au.len);
                }
            }
        }

        uint64_t elapsed_ms = (qpc_us(app->qpc_freq) - t0) / 1000ULL;
        uint64_t target_ms = (uint64_t)(1000 / fps);
        if (target_ms > elapsed_ms) {
            Sleep((DWORD)(target_ms - elapsed_ms));
        }
    }

    if (hdc_mem && old_obj) SelectObject(hdc_mem, old_obj);
    if (hbmp) DeleteObject(hbmp);
    if (hdc_mem) DeleteDC(hdc_mem);
    if (hdc_screen) ReleaseDC(NULL, hdc_screen);
    nex_win_au_free(&au);
    return 0;
}

/* ============================================================================
 * Win32 SendInput & Clipboard
 * ========================================================================== */

static void inject_mouse_win(const nex_monitor_t *mon, uint8_t ev_type, uint8_t btn,
                             float xn, float yn, float dx, float dy) {
    if (xn < 0.0f) xn = 0.0f;
    if (xn > 1.0f) xn = 1.0f;
    if (yn < 0.0f) yn = 0.0f;
    if (yn > 1.0f) yn = 1.0f;

    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYSCREEN);
    int vvh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vvh > 0) vh = vvh;
    if (vw <= 1) vw = mon->w > 0 ? mon->w : 1280;
    if (vh <= 1) vh = mon->h > 0 ? mon->h : 720;

    int px = mon->x + (int)(xn * (float)(mon->w - 1));
    int py = mon->y + (int)(yn * (float)(mon->h - 1));

    LONG abs_x = (LONG)(((double)(px - vx) * 65535.0) / (double)(vw - 1));
    LONG abs_y = (LONG)(((double)(py - vy) * 65535.0) / (double)(vh - 1));

    INPUT inp;
    memset(&inp, 0, sizeof(inp));
    inp.type = INPUT_MOUSE;
    inp.mi.dx = abs_x;
    inp.mi.dy = abs_y;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;

    if (ev_type == NEX_MOUSE_DOWN || ev_type == NEX_MOUSE_UP) {
        int down = (ev_type == NEX_MOUSE_DOWN);
        switch (btn) {
            case NEX_MOUSE_BTN_LEFT:
                inp.mi.dwFlags |= down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                break;
            case NEX_MOUSE_BTN_RIGHT:
                inp.mi.dwFlags |= down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
                break;
            case NEX_MOUSE_BTN_MIDDLE:
                inp.mi.dwFlags |= down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
                break;
            case NEX_MOUSE_BTN_BACK:
                inp.mi.dwFlags |= down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                inp.mi.mouseData = XBUTTON1;
                break;
            case NEX_MOUSE_BTN_FORWARD:
                inp.mi.dwFlags |= down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                inp.mi.mouseData = XBUTTON2;
                break;
            default:
                inp.mi.dwFlags |= down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                break;
        }
    } else if (ev_type == NEX_MOUSE_WHEEL) {
        if (dy != 0.0f) {
            inp.mi.dwFlags |= MOUSEEVENTF_WHEEL;
            inp.mi.mouseData = (DWORD)(int)(-dy * 12.0f);
        } else if (dx != 0.0f) {
            inp.mi.dwFlags |= MOUSEEVENTF_HWHEEL;
            inp.mi.mouseData = (DWORD)(int)(dx * 12.0f);
        }
    }
    SendInput(1, &inp, sizeof(INPUT));
}

static WORD w3c_code_to_vk(const char *code) {
    if (!code || !code[0]) return 0;
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        return (WORD)code[3];
    }
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        return (WORD)code[5];
    }
    static const struct { const char *name; WORD vk; } tbl[] = {
        { "Backspace", VK_BACK }, { "Tab", VK_TAB }, { "Enter", VK_RETURN },
        { "NumpadEnter", VK_RETURN }, { "ShiftLeft", VK_LSHIFT }, { "ShiftRight", VK_RSHIFT },
        { "ControlLeft", VK_LCONTROL }, { "ControlRight", VK_RCONTROL },
        { "AltLeft", VK_LMENU }, { "AltRight", VK_RMENU },
        { "CapsLock", VK_CAPITAL }, { "Escape", VK_ESCAPE }, { "Space", VK_SPACE },
        { "PageUp", VK_PRIOR }, { "PageDown", VK_NEXT }, { "End", VK_END }, { "Home", VK_HOME },
        { "ArrowLeft", VK_LEFT }, { "ArrowUp", VK_UP }, { "ArrowRight", VK_RIGHT }, { "ArrowDown", VK_DOWN },
        { "Insert", VK_INSERT }, { "Delete", VK_DELETE },
        { "MetaLeft", VK_LWIN }, { "OSLeft", VK_LWIN }, { "MetaRight", VK_RWIN }, { "OSRight", VK_RWIN },
        { "F1", VK_F1 }, { "F2", VK_F2 }, { "F3", VK_F3 }, { "F4", VK_F4 },
        { "F5", VK_F5 }, { "F6", VK_F6 }, { "F7", VK_F7 }, { "F8", VK_F8 },
        { "F9", VK_F9 }, { "F10", VK_F10 }, { "F11", VK_F11 }, { "F12", VK_F12 },
        { "Semicolon", VK_OEM_1 }, { "Equal", VK_OEM_PLUS }, { "Comma", VK_OEM_COMMA },
        { "Minus", VK_OEM_MINUS }, { "Period", VK_OEM_PERIOD }, { "Slash", VK_OEM_2 },
        { "Backquote", VK_OEM_3 }, { "BracketLeft", VK_OEM_4 }, { "Backslash", VK_OEM_5 },
        { "BracketRight", VK_OEM_6 }, { "Quote", VK_OEM_7 },
        { NULL, 0 }
    };
    for (int i = 0; tbl[i].name; i++) {
        if (strcmp(code, tbl[i].name) == 0) return tbl[i].vk;
    }
    return 0;
}

static void inject_key_win(const char *code, int is_down) {
    WORD vk = w3c_code_to_vk(code);
    if (!vk) return;
    INPUT inp;
    memset(&inp, 0, sizeof(inp));
    inp.type = INPUT_KEYBOARD;
    inp.ki.wVk = vk;
    inp.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    inp.ki.dwFlags = is_down ? 0 : KEYEVENTF_KEYUP;
    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
        vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
        vk == VK_INSERT || vk == VK_DELETE || vk == VK_LWIN || vk == VK_RWIN ||
        vk == VK_RCONTROL || vk == VK_RMENU) {
        inp.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    SendInput(1, &inp, sizeof(INPUT));
}

static void inject_text_win(const char *utf8, size_t len) {
    if (!utf8 || len == 0) return;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, NULL, 0);
    if (wlen <= 0) return;
    wchar_t *wbuf = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!wbuf) return;
    MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, wbuf, wlen);
    for (int i = 0; i < wlen; i++) {
        INPUT inps[2];
        memset(inps, 0, sizeof(inps));
        inps[0].type = INPUT_KEYBOARD;
        inps[0].ki.wScan = (WORD)wbuf[i];
        inps[0].ki.dwFlags = KEYEVENTF_UNICODE;
        inps[1].type = INPUT_KEYBOARD;
        inps[1].ki.wScan = (WORD)wbuf[i];
        inps[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        SendInput(2, inps, sizeof(INPUT));
    }
    free(wbuf);
}

static void set_clipboard_win(const char *utf8, size_t len) {
    if (!OpenClipboard(NULL)) return;
    EmptyClipboard();
    if (utf8 && len > 0) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, NULL, 0);
        if (wlen > 0) {
            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (size_t)(wlen + 1) * sizeof(wchar_t));
            if (hg) {
                wchar_t *dst = (wchar_t *)GlobalLock(hg);
                if (dst) {
                    MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, dst, wlen);
                    dst[wlen] = L'\0';
                    GlobalUnlock(hg);
                    SetClipboardData(CF_UNICODETEXT, hg);
                } else {
                    GlobalFree(hg);
                }
            }
        }
    }
    CloseClipboard();
}

/* ============================================================================
 * --probe, TCP connect, and IPC dispatch
 * ========================================================================== */

static int run_probe(void) {
    nex_monitor_list_t mons;
    collect_monitors(&mons);
    char disp_json[2048];
    format_displays_json(&mons, disp_json, sizeof(disp_json));
    printf("{"
           "\"version\":\"%s\","
           "\"platform\":\"windows\","
           "\"arch\":\"amd64\","
           "\"backend\":\"windows_gdi\","
           "\"has_gpu\":false,"
           "\"codecs\":[{\"codec\":\"h264\",\"hardware\":false,\"software\":true,\"hw_driver\":\"openh264\"}],"
           "\"displays\":%s,"
           "\"permissions\":{\"screen_capture\":true,\"input_injection\":true,\"screen_recording\":true,\"accessibility\":true}"
           "}\n",
           NEX_DISPLAY_VERSION, disp_json);
    return 0;
}

static SOCKET connect_tcp_win(const char *hostport) {
    const char *colon = strrchr(hostport, ':');
    if (!colon || colon == hostport) return INVALID_SOCKET;
    char host[256];
    size_t hlen = (size_t)(colon - hostport);
    if (hlen >= sizeof(host)) return INVALID_SOCKET;
    memcpy(host, hostport, hlen);
    host[hlen] = '\0';
    const char *port = colon + 1;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return INVALID_SOCKET;
    SOCKET s = INVALID_SOCKET;
    for (struct addrinfo *it = res; it; it = it->ai_next) {
        s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (connect(s, it->ai_addr, (int)it->ai_addrlen) == 0) break;
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    return s;
}

static int handle_ipc_frame(nex_win_app_t *app, uint8_t msg_type, const uint8_t *payload, uint32_t len, int *should_stop) {
    const char *js = (const char *)payload;
    switch (msg_type) {
        case NEX_IPC_INIT: {
            wake_display_win();
            int64_t req_w = 0, req_h = 0, fps = 30, br = 4000000;
            char disp_id[64] = "";
            json_get_int(js, len, "width", &req_w);
            json_get_int(js, len, "height", &req_h);
            json_get_int(js, len, "max_fps", &fps);
            json_get_int(js, len, "bitrate_bps", &br);
            json_get_string(js, len, "display_id", disp_id, sizeof(disp_id));
            if (fps <= 0) fps = 30;
            if (br <= 0) br = 4000000;

            collect_monitors(&app->monitors);
            const nex_monitor_t *mon = pick_monitor(&app->monitors, disp_id);

            int ew = (req_w > 0) ? (int)req_w : mon->w;
            int eh = (req_h > 0) ? (int)req_h : mon->h;
            if (ew < 64) ew = 64;
            if (eh < 64) eh = 64;
            if (ew & 1) ew++;
            if (eh & 1) eh++;

            EnterCriticalSection(&app->state_cs);
            app->active_mon = *mon;
            app->enc_w = ew;
            app->enc_h = eh;
            app->max_fps = (int)fps;
            app->bitrate_bps = (uint32_t)br;
            app->force_idr = 1;
            if (app->enc) {
                nex_win_encoder_reconfigure(app->enc, ew, eh, (int)fps, (uint32_t)br);
            } else {
                app->enc = nex_win_encoder_create(ew, eh, (int)fps, (uint32_t)br);
            }
            int enc_ok = app->enc != NULL;
            if (enc_ok && !app->cap_thread) {
                app->quit = 0;
                app->cap_thread = CreateThread(NULL, 0, capture_thread_proc, app, 0, NULL);
            }
            LeaveCriticalSection(&app->state_cs);

            if (!enc_ok) {
                ipc_send_error(app, "encoder_init_failed", "Failed to initialize OpenH264 encoder", 1);
                return -1;
            }

            char disp_json[2048], ready_json[3072];
            format_displays_json(&app->monitors, disp_json, sizeof(disp_json));
            int rn = snprintf(ready_json, sizeof(ready_json),
                              "{"
                              "\"version\":\"%s\","
                              "\"backend\":\"windows_gdi\","
                              "\"has_gpu\":false,"
                              "\"codec\":\"h264\","
                              "\"codec_tier\":\"software\","
                              "\"encoder_name\":\"openh264\","
                              "\"logical_width\":%d,"
                              "\"logical_height\":%d,"
                              "\"physical_width\":%d,"
                              "\"physical_height\":%d,"
                              "\"scale_factor\":1,"
                              "\"displays\":%s,"
                              "\"permissions\":{\"screen_capture\":true,\"input_injection\":true,\"screen_recording\":true,\"accessibility\":true}"
                              "}",
                              NEX_DISPLAY_VERSION, mon->w, mon->h, mon->w, mon->h, disp_json);
            if (rn > 0) ipc_send(app, NEX_IPC_READY, 0, NULL, 0, ready_json, (size_t)rn);
            break;
        }

        case NEX_IPC_STOP:
            *should_stop = 1;
            break;

        case NEX_IPC_RESIZE: {
            int64_t rw = 0, rh = 0;
            json_get_int(js, len, "width", &rw);
            json_get_int(js, len, "height", &rh);
            if (rw > 0 && rh > 0) {
                if (rw < 64) rw = 64;
                if (rh < 64) rh = 64;
                if (rw & 1) rw++;
                if (rh & 1) rh++;
                EnterCriticalSection(&app->state_cs);
                app->enc_w = (int)rw;
                app->enc_h = (int)rh;
                app->force_idr = 1;
                if (app->enc) {
                    nex_win_encoder_reconfigure(app->enc, (int)rw, (int)rh, app->max_fps, app->bitrate_bps);
                }
                int lw = app->active_mon.w > 0 ? app->active_mon.w : (int)rw;
                int lh = app->active_mon.h > 0 ? app->active_mon.h : (int)rh;
                LeaveCriticalSection(&app->state_cs);

                char gjson[256];
                int gn = snprintf(gjson, sizeof(gjson),
                                  "{\"logical_width\":%d,\"logical_height\":%d,\"scale_factor\":1}",
                                  lw, lh);
                if (gn > 0) ipc_send(app, NEX_IPC_GEOMETRY_CHANGED, 0, NULL, 0, gjson, (size_t)gn);
            }
            break;
        }

        case NEX_IPC_SET_BITRATE:
            if (len >= 4) {
                uint32_t bps = get_u32_le(payload);
                EnterCriticalSection(&app->state_cs);
                app->bitrate_bps = bps;
                if (app->enc) nex_win_encoder_set_bitrate(app->enc, bps);
                LeaveCriticalSection(&app->state_cs);
            }
            break;

        case NEX_IPC_FORCE_IDR:
            EnterCriticalSection(&app->state_cs);
            app->force_idr = 1;
            LeaveCriticalSection(&app->state_cs);
            break;

        case NEX_IPC_SET_FPS:
            if (len >= 2) {
                uint16_t fps = get_u16_le(payload);
                if (fps < 1) fps = 1;
                if (fps > 120) fps = 120;
                EnterCriticalSection(&app->state_cs);
                app->max_fps = (int)fps;
                if (app->enc) nex_win_encoder_set_fps(app->enc, (int)fps);
                LeaveCriticalSection(&app->state_cs);
            }
            break;

        case NEX_IPC_PAUSE_STREAM:
            if (len >= 1) {
                EnterCriticalSection(&app->state_cs);
                app->paused = payload[0] ? 1 : 0;
                if (!app->paused) app->force_idr = 1;
                LeaveCriticalSection(&app->state_cs);
                if (payload[0] == 0) wake_display_win();
            }
            break;

        case NEX_IPC_INPUT_MOUSE:
            if (len >= 20) {
                wake_display_win();
                EnterCriticalSection(&app->state_cs);
                nex_monitor_t mon = app->active_mon;
                LeaveCriticalSection(&app->state_cs);
                inject_mouse_win(&mon, payload[0], payload[1],
                                 get_f32_le(payload + 4), get_f32_le(payload + 8),
                                 get_f32_le(payload + 12), get_f32_le(payload + 16));
            }
            break;

        case NEX_IPC_INPUT_KEY:
            if (len > 0) {
                wake_display_win();
                char code[64] = "";
                int down = 0;
                json_get_string(js, len, "code", code, sizeof(code));
                json_get_bool(js, len, "down", &down);
                if (code[0]) inject_key_win(code, down);
            }
            break;

        case NEX_IPC_INPUT_TEXT:
            if (len > 0) {
                wake_display_win();
                inject_text_win(js, len);
            }
            break;

        case NEX_IPC_CLIPBOARD_SET:
            set_clipboard_win(js, len);
            break;

        case NEX_IPC_SNAPSHOT_REQ: {
            int64_t req_id = 0, max_w = 0, max_h = 0;
            json_get_int(js, len, "req_id", &req_id);
            json_get_int(js, len, "max_width", &max_w);
            json_get_int(js, len, "max_height", &max_h);

            EnterCriticalSection(&app->state_cs);
            nex_monitor_t mon = app->active_mon;
            LeaveCriticalSection(&app->state_cs);

            uint8_t *bgra = NULL;
            int fw = 0, fh = 0;
            if (capture_gdi_bgra(&mon, &bgra, &fw, &fh) != 0 || !bgra) {
                ipc_send_error(app, "snapshot_failed", "GDI capture failed", 0);
                break;
            }
            int img_w = 0, img_h = 0;
            size_t png_len = 0;
            uint8_t *png = nex_win_encode_bgra_to_png(bgra, fw * 4, fw, fh,
                                                     (int)max_w, (int)max_h,
                                                     &img_w, &img_h, &png_len);
            free(bgra);
            if (!png || png_len == 0) {
                nex_win_free_buf(png);
                ipc_send_error(app, "snapshot_encode_failed", "PNG encoding failed", 0);
                break;
            }
            uint8_t sh[16];
            put_u32_le(sh + 0, (uint32_t)req_id);
            put_u16_le(sh + 4, (uint16_t)fw);
            put_u16_le(sh + 6, (uint16_t)fh);
            put_u16_le(sh + 8, (uint16_t)img_w);
            put_u16_le(sh + 10, (uint16_t)img_h);
            put_f32_le(sh + 12, 1.0f);
            ipc_send(app, NEX_IPC_SNAPSHOT_RESP, 0, sh, sizeof(sh), png, png_len);
            nex_win_free_buf(png);
            break;
        }

        case NEX_IPC_PING:
            ipc_send(app, NEX_IPC_PONG, 0, NULL, 0, payload, len);
            break;

        default:
            break;
    }
    return 0;
}

int main(int argc, char **argv) {
    enable_dpi_awareness();

    const char *ipc_tcp = NULL;
    int do_probe = 0;
    int show_version = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            show_version = 1;
        } else if (strcmp(argv[i], "--probe") == 0) {
            do_probe = 1;
        } else if (strcmp(argv[i], "--ipc-tcp") == 0 && i + 1 < argc) {
            ipc_tcp = argv[++i];
        }
    }

    if (show_version) {
        printf("nex-display %s (windows_gdi)\n", NEX_DISPLAY_VERSION);
        return 0;
    }
    if (do_probe) {
        return run_probe();
    }
    if (!ipc_tcp) {
        fprintf(stderr, "Usage: nex-display.exe [--probe | --version | --ipc-tcp <host:port>]\n");
        return 2;
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    SOCKET s = connect_tcp_win(ipc_tcp);
    if (s == INVALID_SOCKET) {
        fprintf(stderr, "nex-display: failed to connect %s\n", ipc_tcp);
        WSACleanup();
        return 1;
    }

    nex_win_app_t app;
    memset(&app, 0, sizeof(app));
    app.sock = s;
    app.max_fps = 30;
    app.bitrate_bps = 4000000;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    app.qpc_freq = (uint64_t)freq.QuadPart;
    InitializeCriticalSection(&app.write_cs);
    InitializeCriticalSection(&app.state_cs);
    collect_monitors(&app.monitors);
    app.active_mon = *pick_monitor(&app.monitors, NULL);

    int should_stop = 0;
    while (!should_stop) {
        uint8_t hdr[8];
        if (sock_read_exact(s, hdr, sizeof(hdr)) != 0) break;
        uint32_t plen = get_u32_le(hdr + 0);
        uint8_t ver = hdr[4];
        uint8_t mtype = hdr[5];
        if (ver != NEX_DISPLAY_IPC_VERSION || plen > NEX_DISPLAY_IPC_MAX_PAYLOAD_LEN) break;

        uint8_t *payload = NULL;
        if (plen > 0) {
            payload = (uint8_t *)malloc(plen + 1);
            if (!payload) break;
            if (sock_read_exact(s, payload, plen) != 0) {
                free(payload);
                break;
            }
            payload[plen] = '\0';
        }
        int rc = handle_ipc_frame(&app, mtype, payload, plen, &should_stop);
        free(payload);
        if (rc != 0) break;
    }

    app.quit = 1;
    if (app.cap_thread) {
        WaitForSingleObject(app.cap_thread, 3000);
        CloseHandle(app.cap_thread);
    }
    EnterCriticalSection(&app.state_cs);
    if (app.enc) {
        nex_win_encoder_destroy(app.enc);
        app.enc = NULL;
    }
    LeaveCriticalSection(&app.state_cs);

    closesocket(s);
    DeleteCriticalSection(&app.state_cs);
    DeleteCriticalSection(&app.write_cs);
    WSACleanup();
    return 0;
}
