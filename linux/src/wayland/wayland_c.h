#ifndef NEX_WAYLAND_C_H
#define NEX_WAYLAND_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nex_wl_server nex_wl_server_t;

/* Callback invoked on compositor thread whenever dirty surfaces were composited into fb_argb.
 * fb_argb is width*height*4 bytes in Wayland ARGB8888/XRGB8888 (BGRA byte order on LE). */
typedef void (*nex_wl_frame_cb)(
    void *userdata,
    const uint8_t *fb_argb,
    int width,
    int height,
    uint64_t pts_us);

/* Callback invoked when a Wayland client copies UTF-8 text to clipboard. */
typedef void (*nex_wl_clipboard_cb)(
    void *userdata,
    const char *utf8_text,
    size_t len);

/* Callback invoked when pointer cursor shape changes. */
typedef void (*nex_wl_cursor_cb)(
    void *userdata,
    const char *shape,
    int visible);

typedef struct {
    int  width;
    int  height;
    int  scale_factor;
    int  max_fps;
    const char *socket_name; /* optional, e.g. "nex-wl-sess1" */
    int  advertise_dmabuf;   /* 1 if host GPU render node present */
    void *userdata;
    nex_wl_frame_cb     on_frame;
    nex_wl_clipboard_cb on_clipboard;
    nex_wl_cursor_cb    on_cursor;
} nex_wl_config_t;

nex_wl_server_t *nex_wl_server_create(const nex_wl_config_t *cfg);
void nex_wl_server_destroy(nex_wl_server_t *srv);

/* Returns the active WAYLAND_DISPLAY socket name and XDG_RUNTIME_DIR. */
const char *nex_wl_server_socket_name(const nex_wl_server_t *srv);
const char *nex_wl_server_runtime_dir(const nex_wl_server_t *srv);

/* Returns the Wayland event loop epoll fd (can also drive via nex_wl_server_dispatch). */
int nex_wl_server_get_fd(const nex_wl_server_t *srv);

/* Dispatch Wayland events with timeout_ms (0 = non-blocking, -1 = wait).
 * Also renders dirty surfaces if frame interval elapsed. Returns <0 on fatal error. */
int nex_wl_server_dispatch(nex_wl_server_t *srv, int timeout_ms);

/* Dynamically resize virtual output and send xdg_toplevel.configure(w, h) to active toplevels. */
void nex_wl_server_resize(nex_wl_server_t *srv, int width, int height, int scale_factor);

/* Update max pacing fps. */
void nex_wl_server_set_fps(nex_wl_server_t *srv, int max_fps);

/* Copy latest composited framebuffer (thread-safe snapshot helper).
 * Returns 0 on success, writing width, height, and allocating *out_argb (caller frees with free()). */
int nex_wl_server_copy_fb(nex_wl_server_t *srv, uint8_t **out_argb, int *out_w, int *out_h);

/* Input injection (normalized 0.0..1.0 coordinates for pointer). */
void nex_wl_inject_mouse(
    nex_wl_server_t *srv,
    uint8_t event_type, /* 1=move, 2=down, 3=up, 4=wheel */
    uint8_t button,     /* 1=left, 2=middle, 3=right, 4=back, 5=forward */
    uint16_t modifiers, /* bit0=Shift, bit1=Ctrl, bit2=Alt, bit3=Meta */
    float x_norm,
    float y_norm,
    float delta_x,
    float delta_y);

void nex_wl_inject_key(
    nex_wl_server_t *srv,
    const char *w3c_code,
    uint16_t modifiers,
    int is_down);

/* Direct UTF-8 text commit via zwp_text_input_v3 (fallback to synthetic keystrokes for ASCII if inactive). */
void nex_wl_inject_text(nex_wl_server_t *srv, const char *utf8_text, size_t len);

/* Set Wayland clipboard selection offered to clients. */
void nex_wl_set_clipboard(nex_wl_server_t *srv, const char *utf8_text, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* NEX_WAYLAND_C_H */
