#define _GNU_SOURCE
#include "wayland_c.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <wayland-server.h>
#include "wayland-server-protocol.h"
#include "xdg-shell-server-protocol.h"
#include "text-input-unstable-v3-server-protocol.h"
#include "linux-dmabuf-v1-server-protocol.h"

/* DRM FourCC codes for linux-dmabuf-v1 advertisement */
#ifndef DRM_FORMAT_ARGB8888
#define DRM_FORMAT_ARGB8888 0x34325241u
#endif
#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888 0x34325258u
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

/* ============================================================================
 * Monotonic clocks
 * ========================================================================== */

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static uint32_t now_ms(void) {
    return (uint32_t)(now_us() / 1000ULL);
}

/* ============================================================================
 * Minimal self-contained XKB keymap (evdev US layout) for headless clients
 * ========================================================================== */

static const char MINIMAL_XKB_KEYMAP[] =
    "xkb_keymap {\n"
    "xkb_keycodes \"evdev_aliases(qwerty)\" {\n"
    "  minimum = 8; maximum = 255;\n"
    "  <ESC> = 9;\n"
    "  <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
    "  <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;\n"
    "  <AE11> = 20; <AE12> = 21; <BKSP> = 22; <TAB> = 23;\n"
    "  <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;\n"
    "  <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;\n"
    "  <AD11> = 34; <AD12> = 35; <RTRN> = 36; <LCTL> = 37;\n"
    "  <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;\n"
    "  <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47;\n"
    "  <AC11> = 48; <TLDE> = 49; <LFSH> = 50; <BKSL> = 51;\n"
    "  <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56;\n"
    "  <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
    "  <RTSH> = 62; <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
    "  <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71;\n"
    "  <FK06> = 72; <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76;\n"
    "  <FK11> = 95; <FK12> = 96;\n"
    "  <RCTL> = 105; <RALT> = 108;\n"
    "  <HOME> = 110; <UP> = 111; <PGUP> = 112; <LEFT> = 113;\n"
    "  <RGHT> = 114; <END> = 115; <DOWN> = 116; <PGDN> = 117;\n"
    "  <INS> = 118; <DELE> = 119; <LWIN> = 133; <RWIN> = 134;\n"
    "};\n"
    "xkb_types \"complete\" {\n"
    "  virtual_modifiers NumLock;\n"
    "  type \"ONE_LEVEL\" { modifiers= none; level_name[Level1]= \"Any\"; };\n"
    "  type \"TWO_LEVEL\" {\n"
    "    modifiers= Shift; map[Shift]= Level2; level_name[Level1]= \"Base\"; level_name[Level2]= \"Shift\";\n"
    "  };\n"
    "  type \"ALPHABETIC\" {\n"
    "    modifiers= Shift+Lock; map[Shift]= Level2; map[Lock]= Level2;\n"
    "    level_name[Level1]= \"Base\"; level_name[Level2]= \"Caps\";\n"
    "  };\n"
    "};\n"
    "xkb_compatibility \"complete\" {\n"
    "  interpret Any+AnyOf(all) { action= SetMods(modifiers=modMapMods,clearLocks); };\n"
    "};\n"
    "xkb_symbols \"pc+us\" {\n"
    "  key <ESC> { [ Escape ] };\n"
    "  key <AE01> { [ 1, exclam ] }; key <AE02> { [ 2, at ] };\n"
    "  key <AE03> { [ 3, numbersign ] }; key <AE04> { [ 4, dollar ] };\n"
    "  key <AE05> { [ 5, percent ] }; key <AE06> { [ 6, asciicircum ] };\n"
    "  key <AE07> { [ 7, ampersand ] }; key <AE08> { [ 8, asterisk ] };\n"
    "  key <AE09> { [ 9, parenleft ] }; key <AE10> { [ 0, parenright ] };\n"
    "  key <AE11> { [ minus, underscore ] }; key <AE12> { [ equal, plus ] };\n"
    "  key <BKSP> { [ BackSpace ] }; key <TAB> { [ Tab, ISO_Left_Tab ] };\n"
    "  key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] };\n"
    "  key <AD04> { [ r, R ] }; key <AD05> { [ t, T ] }; key <AD06> { [ y, Y ] };\n"
    "  key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] }; key <AD09> { [ o, O ] };\n"
    "  key <AD10> { [ p, P ] }; key <AD11> { [ bracketleft, braceleft ] };\n"
    "  key <AD12> { [ bracketright, braceright ] }; key <RTRN> { [ Return ] };\n"
    "  key <LCTL> { [ Control_L ] };\n"
    "  key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] };\n"
    "  key <AC04> { [ f, F ] }; key <AC05> { [ g, G ] }; key <AC06> { [ h, H ] };\n"
    "  key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] }; key <AC09> { [ l, L ] };\n"
    "  key <AC10> { [ semicolon, colon ] }; key <AC11> { [ apostrophe, quotedbl ] };\n"
    "  key <TLDE> { [ grave, asciitilde ] }; key <LFSH> { [ Shift_L ] };\n"
    "  key <BKSL> { [ backslash, bar ] };\n"
    "  key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] };\n"
    "  key <AB04> { [ v, V ] }; key <AB05> { [ b, B ] }; key <AB06> { [ n, N ] };\n"
    "  key <AB07> { [ m, M ] }; key <AB08> { [ comma, less ] };\n"
    "  key <AB09> { [ period, greater ] }; key <AB10> { [ slash, question ] };\n"
    "  key <RTSH> { [ Shift_R ] }; key <LALT> { [ Alt_L ] };\n"
    "  key <SPCE> { [ space ] }; key <CAPS> { [ Caps_Lock ] };\n"
    "  key <FK01> { [ F1 ] }; key <FK02> { [ F2 ] }; key <FK03> { [ F3 ] };\n"
    "  key <FK04> { [ F4 ] }; key <FK05> { [ F5 ] }; key <FK06> { [ F6 ] };\n"
    "  key <FK07> { [ F7 ] }; key <FK08> { [ F8 ] }; key <FK09> { [ F9 ] };\n"
    "  key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };\n"
    "  key <RCTL> { [ Control_R ] }; key <RALT> { [ Alt_R ] };\n"
    "  key <HOME> { [ Home ] }; key <UP> { [ Up ] }; key <PGUP> { [ Prior ] };\n"
    "  key <LEFT> { [ Left ] }; key <RGHT> { [ Right ] }; key <END> { [ End ] };\n"
    "  key <DOWN> { [ Down ] }; key <PGDN> { [ Next ] };\n"
    "  key <INS> { [ Insert ] }; key <DELE> { [ Delete ] };\n"
    "  key <LWIN> { [ Super_L ] }; key <RWIN> { [ Super_R ] };\n"
    "  modifier_map Shift { <LFSH>, <RTSH> };\n"
    "  modifier_map Lock { <CAPS> };\n"
    "  modifier_map Control { <LCTL>, <RCTL> };\n"
    "  modifier_map Mod1 { <LALT>, <RALT> };\n"
    "  modifier_map Mod4 { <LWIN>, <RWIN> };\n"
    "};\n"
    "};\n";

/* ============================================================================
 * Data structures
 * ========================================================================== */

enum surface_role {
    ROLE_NONE = 0,
    ROLE_TOPLEVEL = 1,
    ROLE_POPUP = 2,
    ROLE_CURSOR = 3,
    ROLE_SUBSURFACE = 4,
};

typedef struct nex_wl_frame_cb_node {
    struct wl_resource *resource;
    struct wl_list link;
} nex_wl_frame_cb_node_t;

typedef struct nex_wl_surface nex_wl_surface_t;

struct nex_wl_surface {
    nex_wl_server_t *srv;
    struct wl_resource *resource;
    struct wl_resource *xdg_surface_res;
    struct wl_resource *xdg_toplevel_res;
    struct wl_resource *xdg_popup_res;
    struct wl_resource *subsurface_res;

    enum surface_role role;
    int mapped;
    int32_t pos_x;
    int32_t pos_y;
    nex_wl_surface_t *parent;

    /* Pending state */
    struct wl_resource *pending_buffer;
    int has_pending_attach;
    int32_t pending_scale;
    int pending_damage;
    struct wl_list pending_frame_cbs;

    /* Committed shadow pixels (BGRA/ARGB8888 LE) */
    uint8_t *pixels;
    int width;
    int height;
    int stride;
    int is_opaque;
    int32_t buffer_scale;

    /* Cursor hotspot */
    int32_t hotspot_x;
    int32_t hotspot_y;

    struct wl_list link;
};

typedef struct {
    int32_t width;
    int32_t height;
    int32_t anchor_x;
    int32_t anchor_y;
    int32_t anchor_w;
    int32_t anchor_h;
    uint32_t anchor;
    uint32_t gravity;
    int32_t offset_x;
    int32_t offset_y;
} nex_xdg_positioner_t;

typedef struct {
    struct wl_resource *resource;
    struct wl_list link;
} nex_res_node_t;

typedef struct {
    nex_wl_server_t *srv;
    struct wl_resource *resource;
    int has_utf8;
    struct wl_list link;
} nex_data_source_t;

typedef struct {
    nex_wl_server_t *srv;
    int fd;
    struct wl_event_source *ev_src;
    char *buf;
    size_t len;
    size_t cap;
} nex_clip_read_t;

struct nex_wl_server {
    nex_wl_config_t cfg;
    int width;
    int height;
    int scale_factor;
    int max_fps;

    struct wl_display *display;
    struct wl_event_loop *loop;
    char runtime_dir[PATH_MAX];
    int owns_runtime_dir;
    char socket_name[128];

    int keymap_fd;
    uint32_t keymap_size;

    struct wl_list surfaces;
    struct wl_list outputs;
    struct wl_list pointers;
    struct wl_list keyboards;
    struct wl_list data_devices;
    struct wl_list text_inputs;

    nex_wl_surface_t *pointer_focus;
    nex_wl_surface_t *keyboard_focus;
    double pointer_x;
    double pointer_y;
    uint32_t pointer_buttons_down;
    uint32_t mods_depressed;

    int ti_enabled;
    uint32_t ti_commit_serial;

    char *clipboard_utf8;
    size_t clipboard_len;
    struct wl_resource *client_clip_source;

    pthread_mutex_t fb_mu;
    uint8_t *fb_argb;
    int fb_dirty;
    uint64_t last_frame_us;
};

/* ============================================================================
 * Helpers for resource lists
 * ========================================================================== */

static void res_list_add(struct wl_list *list, struct wl_resource *res) {
    nex_res_node_t *n = (nex_res_node_t *)calloc(1, sizeof(*n));
    if (!n) return;
    n->resource = res;
    wl_list_insert(list->prev, &n->link);
}

static void res_list_remove_by_res(struct wl_list *list, struct wl_resource *res) {
    nex_res_node_t *n, *tmp;
    wl_list_for_each_safe(n, tmp, list, link) {
        if (n->resource == res) {
            wl_list_remove(&n->link);
            free(n);
        }
    }
}

static void generic_resource_destroy(struct wl_resource *resource) {
    (void)resource;
}

static void send_xdg_toplevel_configure(nex_wl_surface_t *surf) {
    if (!surf || !surf->xdg_toplevel_res || !surf->xdg_surface_res) return;
    struct wl_array states;
    wl_array_init(&states);
    uint32_t *st = (uint32_t *)wl_array_add(&states, sizeof(uint32_t));
    if (st) *st = XDG_TOPLEVEL_STATE_ACTIVATED;
    uint32_t serial = wl_display_next_serial(surf->srv->display);
    xdg_toplevel_send_configure(surf->xdg_toplevel_res, surf->srv->width, surf->srv->height, &states);
    xdg_surface_send_configure(surf->xdg_surface_res, serial);
    wl_array_release(&states);
}

static void update_focus_to_latest_toplevel(nex_wl_server_t *srv) {
    nex_wl_surface_t *target = NULL;
    nex_wl_surface_t *s;
    wl_list_for_each(s, &srv->surfaces, link) {
        if (s->role == ROLE_TOPLEVEL && s->mapped) {
            target = s;
        }
    }
    if (!target) {
        wl_list_for_each(s, &srv->surfaces, link) {
            if (s->role == ROLE_TOPLEVEL) {
                target = s;
            }
        }
    }
    if (target == srv->keyboard_focus && target == srv->pointer_focus) return;

    struct wl_client *target_client = target ? wl_resource_get_client(target->resource) : NULL;
    uint32_t serial = wl_display_next_serial(srv->display);

    if (srv->keyboard_focus != target) {
        nex_res_node_t *kn;
        wl_list_for_each(kn, &srv->keyboards, link) {
            struct wl_client *kc = wl_resource_get_client(kn->resource);
            if (srv->keyboard_focus && wl_resource_get_client(srv->keyboard_focus->resource) == kc) {
                wl_keyboard_send_leave(kn->resource, serial, srv->keyboard_focus->resource);
            }
            if (target && kc == target_client) {
                struct wl_array empty;
                wl_array_init(&empty);
                wl_keyboard_send_enter(kn->resource, serial, target->resource, &empty);
                wl_keyboard_send_modifiers(kn->resource, serial, srv->mods_depressed, 0, 0, 0);
                wl_array_release(&empty);
            }
        }
        nex_res_node_t *tn;
        wl_list_for_each(tn, &srv->text_inputs, link) {
            struct wl_client *tc = wl_resource_get_client(tn->resource);
            if (srv->keyboard_focus && wl_resource_get_client(srv->keyboard_focus->resource) == tc) {
                zwp_text_input_v3_send_leave(tn->resource, srv->keyboard_focus->resource);
            }
            if (target && tc == target_client) {
                zwp_text_input_v3_send_enter(tn->resource, target->resource);
            }
        }
        srv->keyboard_focus = target;
    }

    if (srv->pointer_focus != target) {
        nex_res_node_t *pn;
        wl_list_for_each(pn, &srv->pointers, link) {
            struct wl_client *pc = wl_resource_get_client(pn->resource);
            if (srv->pointer_focus && wl_resource_get_client(srv->pointer_focus->resource) == pc) {
                wl_pointer_send_leave(pn->resource, serial, srv->pointer_focus->resource);
            }
            if (target && pc == target_client) {
                wl_pointer_send_enter(pn->resource, serial, target->resource,
                                      wl_fixed_from_double(srv->pointer_x),
                                      wl_fixed_from_double(srv->pointer_y));
                if (wl_resource_get_version(pn->resource) >= WL_POINTER_FRAME_SINCE_VERSION) {
                    wl_pointer_send_frame(pn->resource);
                }
            }
        }
        srv->pointer_focus = target;
    }
}

/* ============================================================================
 * wl_region
 * ========================================================================== */

static void region_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void region_add(struct wl_client *client, struct wl_resource *resource,
                       int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)resource; (void)x; (void)y; (void)w; (void)h;
}
static void region_subtract(struct wl_client *client, struct wl_resource *resource,
                            int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)resource; (void)x; (void)y; (void)w; (void)h;
}
static const struct wl_region_interface region_impl = {
    .destroy = region_destroy,
    .add = region_add,
    .subtract = region_subtract,
};

/* ============================================================================
 * wl_surface & wl_compositor
 * ========================================================================== */

static void surface_destroy_res(struct wl_resource *resource) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (!s) return;
    nex_wl_server_t *srv = s->srv;

    if (srv->pointer_focus == s) srv->pointer_focus = NULL;
    if (srv->keyboard_focus == s) srv->keyboard_focus = NULL;

    nex_wl_frame_cb_node_t *cb, *tmp;
    wl_list_for_each_safe(cb, tmp, &s->pending_frame_cbs, link) {
        wl_list_remove(&cb->link);
        free(cb);
    }

    nex_wl_surface_t *other;
    wl_list_for_each(other, &srv->surfaces, link) {
        if (other->parent == s) other->parent = NULL;
    }

    wl_list_remove(&s->link);
    free(s->pixels);
    free(s);
    srv->fb_dirty = 1;
}

static void surface_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client *client, struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)client; (void)x; (void)y;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (!s) return;
    s->pending_buffer = buffer;
    s->has_pending_attach = 1;
}

static void surface_damage(struct wl_client *client, struct wl_resource *resource,
                           int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)x; (void)y; (void)w; (void)h;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) s->pending_damage = 1;
}

static void frame_cb_destroy(struct wl_resource *resource) {
    nex_wl_frame_cb_node_t *cb = (nex_wl_frame_cb_node_t *)wl_resource_get_user_data(resource);
    if (!cb) return;
    wl_list_remove(&cb->link);
    free(cb);
}

static void surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t callback) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (!s) return;
    struct wl_resource *cb_res = wl_resource_create(client, &wl_callback_interface, 1, callback);
    if (!cb_res) {
        wl_client_post_no_memory(client);
        return;
    }
    nex_wl_frame_cb_node_t *cb = (nex_wl_frame_cb_node_t *)calloc(1, sizeof(*cb));
    if (!cb) {
        wl_resource_destroy(cb_res);
        wl_client_post_no_memory(client);
        return;
    }
    cb->resource = cb_res;
    wl_list_insert(s->pending_frame_cbs.prev, &cb->link);
    wl_resource_set_implementation(cb_res, NULL, cb, frame_cb_destroy);
}

static void surface_set_opaque_region(struct wl_client *client, struct wl_resource *resource,
                                      struct wl_resource *region) {
    (void)client; (void)resource; (void)region;
}

static void surface_set_input_region(struct wl_client *client, struct wl_resource *resource,
                                     struct wl_resource *region) {
    (void)client; (void)resource; (void)region;
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (!s) return;

    s->buffer_scale = s->pending_scale > 0 ? s->pending_scale : 1;

    if (s->has_pending_attach) {
        s->has_pending_attach = 0;
        if (!s->pending_buffer) {
            s->mapped = 0;
            s->width = 0;
            s->height = 0;
            s->srv->fb_dirty = 1;
        } else {
            struct wl_shm_buffer *shm = wl_shm_buffer_get(s->pending_buffer);
            if (shm) {
                int bw = wl_shm_buffer_get_width(shm);
                int bh = wl_shm_buffer_get_height(shm);
                int bstride = wl_shm_buffer_get_stride(shm);
                uint32_t fmt = wl_shm_buffer_get_format(shm);
                if (bw > 0 && bh > 0 && bstride >= bw * 4) {
                    size_t need = (size_t)bw * (size_t)bh * 4;
                    if (s->width != bw || s->height != bh || !s->pixels) {
                        uint8_t *nb = (uint8_t *)realloc(s->pixels, need);
                        if (nb) {
                            s->pixels = nb;
                            s->width = bw;
                            s->height = bh;
                            s->stride = bw * 4;
                        }
                    }
                    if (s->pixels && s->width == bw && s->height == bh) {
                        wl_shm_buffer_begin_access(shm);
                        const uint8_t *src = (const uint8_t *)wl_shm_buffer_get_data(shm);
                        for (int y = 0; y < bh; y++) {
                            memcpy(s->pixels + (size_t)y * (size_t)s->stride,
                                   src + (size_t)y * (size_t)bstride,
                                   (size_t)bw * 4);
                        }
                        wl_shm_buffer_end_access(shm);
                        s->is_opaque = (fmt == WL_SHM_FORMAT_XRGB8888);
                        if (s->role != ROLE_CURSOR) {
                            s->mapped = 1;
                        }
                        s->srv->fb_dirty = 1;
                    }
                }
            }
            wl_buffer_send_release(s->pending_buffer);
            s->pending_buffer = NULL;
        }
    } else if (s->pending_damage && s->mapped) {
        s->srv->fb_dirty = 1;
    }
    s->pending_damage = 0;

    if (s->role == ROLE_TOPLEVEL && s->mapped) {
        update_focus_to_latest_toplevel(s->srv);
    }

    uint32_t ms = now_ms();
    nex_wl_frame_cb_node_t *cb, *tmp;
    wl_list_for_each_safe(cb, tmp, &s->pending_frame_cbs, link) {
        wl_callback_send_done(cb->resource, ms);
        wl_resource_destroy(cb->resource);
    }
}

static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *resource,
                                         int32_t transform) {
    (void)client; (void)resource; (void)transform;
}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *resource,
                                     int32_t scale) {
    (void)client;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s && scale > 0) s->pending_scale = scale;
}

static void surface_damage_buffer(struct wl_client *client, struct wl_resource *resource,
                                  int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)x; (void)y; (void)w; (void)h;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) s->pending_damage = 1;
}

static void surface_offset(struct wl_client *client, struct wl_resource *resource,
                           int32_t x, int32_t y) {
    (void)client; (void)resource; (void)x; (void)y;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

static void compositor_create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &wl_surface_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    nex_wl_surface_t *s = (nex_wl_surface_t *)calloc(1, sizeof(*s));
    if (!s) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    s->srv = srv;
    s->resource = res;
    s->pending_scale = 1;
    s->buffer_scale = 1;
    wl_list_init(&s->pending_frame_cbs);
    wl_list_insert(srv->surfaces.prev, &s->link);
    wl_resource_set_implementation(res, &surface_impl, s, surface_destroy_res);
}

static void compositor_create_region(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    (void)resource;
    struct wl_resource *res = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &region_impl, NULL, generic_resource_destroy);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t ver = version < 5 ? version : 5;
    struct wl_resource *res = wl_resource_create(client, &wl_compositor_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &compositor_impl, data, generic_resource_destroy);
}

/* ============================================================================
 * wl_subcompositor & wl_subsurface
 * ========================================================================== */

static void subsurface_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void subsurface_destroy_res(struct wl_resource *resource) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) {
        s->subsurface_res = NULL;
        s->parent = NULL;
        s->mapped = 0;
        s->srv->fb_dirty = 1;
    }
}

static void subsurface_set_position(struct wl_client *client, struct wl_resource *resource,
                                    int32_t x, int32_t y) {
    (void)client;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) {
        s->pos_x = x;
        s->pos_y = y;
        s->srv->fb_dirty = 1;
    }
}

static void subsurface_place(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *sibling) {
    (void)client; (void)resource; (void)sibling;
}

static void subsurface_sync_noop(struct wl_client *client, struct wl_resource *resource) {
    (void)client; (void)resource;
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = subsurface_destroy,
    .set_position = subsurface_set_position,
    .place_above = subsurface_place,
    .place_below = subsurface_place,
    .set_sync = subsurface_sync_noop,
    .set_desync = subsurface_sync_noop,
};

static void subcompositor_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *resource,
                                         uint32_t id, struct wl_resource *surface_res,
                                         struct wl_resource *parent_res) {
    (void)resource;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(surface_res);
    nex_wl_surface_t *p = parent_res ? (nex_wl_surface_t *)wl_resource_get_user_data(parent_res) : NULL;
    struct wl_resource *res = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    if (s) {
        s->role = ROLE_SUBSURFACE;
        s->subsurface_res = res;
        s->parent = p;
    }
    wl_resource_set_implementation(res, &subsurface_impl, s, subsurface_destroy_res);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = subcompositor_destroy,
    .get_subsurface = subcompositor_get_subsurface,
};

static void bind_subcompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &wl_subcompositor_interface, 1, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &subcompositor_impl, data, generic_resource_destroy);
}

/* ============================================================================
 * wl_output
 * ========================================================================== */

static void output_release(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_output_interface output_impl = {
    .release = output_release,
};

static void output_destroy_res(struct wl_resource *resource) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) res_list_remove_by_res(&srv->outputs, resource);
}

static void send_output_state(nex_wl_server_t *srv, struct wl_resource *res) {
    uint32_t ver = wl_resource_get_version(res);
    int32_t logical_w = srv->width / (srv->scale_factor > 0 ? srv->scale_factor : 1);
    int32_t logical_h = srv->height / (srv->scale_factor > 0 ? srv->scale_factor : 1);
    if (logical_w <= 0) logical_w = srv->width;
    if (logical_h <= 0) logical_h = srv->height;
    wl_output_send_geometry(res, 0, 0,
                            (logical_w * 254) / 960,
                            (logical_h * 254) / 960,
                            WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "Nex", "Nex Virtual Display",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res,
                        WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        srv->width, srv->height,
                        (srv->max_fps > 0 ? srv->max_fps : 30) * 1000);
    if (ver >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(res, srv->scale_factor > 0 ? srv->scale_factor : 1);
    }
    if (ver >= WL_OUTPUT_NAME_SINCE_VERSION) {
        wl_output_send_name(res, "NEX-1");
        wl_output_send_description(res, "Nex Headless Output");
    }
    if (ver >= WL_OUTPUT_DONE_SINCE_VERSION) {
        wl_output_send_done(res);
    }
}

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    nex_wl_server_t *srv = (nex_wl_server_t *)data;
    uint32_t ver = version < 4 ? version : 4;
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &output_impl, srv, output_destroy_res);
    res_list_add(&srv->outputs, res);
    send_output_state(srv, res);
}

/* ============================================================================
 * wl_seat, wl_pointer, wl_keyboard
 * ========================================================================== */

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource,
                               uint32_t serial, struct wl_resource *surface_res,
                               int32_t hotspot_x, int32_t hotspot_y) {
    (void)client; (void)serial;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (!srv) return;
    if (!surface_res) {
        if (srv->cfg.on_cursor) srv->cfg.on_cursor(srv->cfg.userdata, "none", 0);
        return;
    }
    nex_wl_surface_t *cs = (nex_wl_surface_t *)wl_resource_get_user_data(surface_res);
    if (cs) {
        cs->role = ROLE_CURSOR;
        cs->mapped = 0;
        cs->hotspot_x = hotspot_x;
        cs->hotspot_y = hotspot_y;
    }
    if (srv->cfg.on_cursor) {
        srv->cfg.on_cursor(srv->cfg.userdata, "default", 1);
    }
}

static void pointer_release(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = pointer_release,
};

static void pointer_destroy_res(struct wl_resource *resource) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) res_list_remove_by_res(&srv->pointers, resource);
}

static void keyboard_release(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface keyboard_impl = {
    .release = keyboard_release,
};

static void keyboard_destroy_res(struct wl_resource *resource) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) res_list_remove_by_res(&srv->keyboards, resource);
}

static void seat_get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &wl_pointer_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &pointer_impl, srv, pointer_destroy_res);
    res_list_add(&srv->pointers, res);
    if (srv->pointer_focus && wl_resource_get_client(srv->pointer_focus->resource) == client) {
        uint32_t serial = wl_display_next_serial(srv->display);
        wl_pointer_send_enter(res, serial, srv->pointer_focus->resource,
                              wl_fixed_from_double(srv->pointer_x),
                              wl_fixed_from_double(srv->pointer_y));
        if (ver >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(res);
    }
}

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &wl_keyboard_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &keyboard_impl, srv, keyboard_destroy_res);
    res_list_add(&srv->keyboards, res);
    if (srv->keymap_fd >= 0) {
        wl_keyboard_send_keymap(res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                srv->keymap_fd, srv->keymap_size);
    }
    if (ver >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
        wl_keyboard_send_repeat_info(res, 25, 400);
    }
    if (srv->keyboard_focus && wl_resource_get_client(srv->keyboard_focus->resource) == client) {
        struct wl_array empty;
        wl_array_init(&empty);
        uint32_t serial = wl_display_next_serial(srv->display);
        wl_keyboard_send_enter(res, serial, srv->keyboard_focus->resource, &empty);
        wl_keyboard_send_modifiers(res, serial, srv->mods_depressed, 0, 0, 0);
        wl_array_release(&empty);
    }
}

static void seat_get_touch(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    (void)resource;
    struct wl_resource *res = wl_resource_create(client, &wl_touch_interface, 1, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, NULL, NULL, generic_resource_destroy);
}

static void seat_release(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = seat_release,
};

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t ver = version < 5 ? version : 5;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &seat_impl, data, generic_resource_destroy);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (ver >= WL_SEAT_NAME_SINCE_VERSION) {
        wl_seat_send_name(res, "seat0");
    }
}

/* ============================================================================
 * wl_data_device_manager / clipboard bridge
 * ========================================================================== */

static void data_offer_accept(struct wl_client *client, struct wl_resource *resource,
                              uint32_t serial, const char *mime_type) {
    (void)client; (void)resource; (void)serial; (void)mime_type;
}

static void data_offer_receive(struct wl_client *client, struct wl_resource *resource,
                               const char *mime_type, int32_t fd) {
    (void)client; (void)mime_type;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv && srv->clipboard_utf8 && srv->clipboard_len > 0) {
        size_t off = 0;
        while (off < srv->clipboard_len) {
            ssize_t w = write(fd, srv->clipboard_utf8 + off, srv->clipboard_len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    close(fd);
}

static void data_offer_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void data_offer_finish(struct wl_client *client, struct wl_resource *resource) {
    (void)client; (void)resource;
}

static void data_offer_set_actions(struct wl_client *client, struct wl_resource *resource,
                                   uint32_t dnd_actions, uint32_t preferred_action) {
    (void)client; (void)resource; (void)dnd_actions; (void)preferred_action;
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = data_offer_accept,
    .receive = data_offer_receive,
    .destroy = data_offer_destroy,
    .finish = data_offer_finish,
    .set_actions = data_offer_set_actions,
};

static void data_source_offer(struct wl_client *client, struct wl_resource *resource, const char *mime_type) {
    (void)client;
    nex_data_source_t *ds = (nex_data_source_t *)wl_resource_get_user_data(resource);
    if (!ds || !mime_type) return;
    if (strcmp(mime_type, "text/plain;charset=utf-8") == 0 ||
        strcmp(mime_type, "text/plain") == 0 ||
        strcmp(mime_type, "UTF8_STRING") == 0) {
        ds->has_utf8 = 1;
    }
}

static void data_source_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void data_source_set_actions(struct wl_client *client, struct wl_resource *resource, uint32_t dnd_actions) {
    (void)client; (void)resource; (void)dnd_actions;
}

static void data_source_destroy_res(struct wl_resource *resource) {
    nex_data_source_t *ds = (nex_data_source_t *)wl_resource_get_user_data(resource);
    if (!ds) return;
    if (ds->srv && ds->srv->client_clip_source == resource) {
        ds->srv->client_clip_source = NULL;
    }
    free(ds);
}

static const struct wl_data_source_interface data_source_impl = {
    .offer = data_source_offer,
    .destroy = data_source_destroy,
    .set_actions = data_source_set_actions,
};

static int clip_pipe_readable(int fd, uint32_t mask, void *data) {
    nex_clip_read_t *cr = (nex_clip_read_t *)data;
    if (mask & WL_EVENT_READABLE) {
        char tmp[4096];
        for (;;) {
            ssize_t n = read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (cr->len + (size_t)n <= 1024u * 1024u) {
                    if (cr->len + (size_t)n + 1 > cr->cap) {
                        size_t ncap = cr->cap ? cr->cap * 2 : 4096;
                        while (ncap < cr->len + (size_t)n + 1) ncap *= 2;
                        char *nb = (char *)realloc(cr->buf, ncap);
                        if (nb) {
                            cr->buf = nb;
                            cr->cap = ncap;
                        }
                    }
                    if (cr->buf && cr->len + (size_t)n + 1 <= cr->cap) {
                        memcpy(cr->buf + cr->len, tmp, (size_t)n);
                        cr->len += (size_t)n;
                    }
                }
            } else if (n == 0) {
                mask |= WL_EVENT_HANGUP;
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                mask |= WL_EVENT_ERROR;
                break;
            }
        }
    }
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        if (cr->ev_src) wl_event_source_remove(cr->ev_src);
        close(cr->fd);
        if (cr->buf && cr->len > 0) {
            cr->buf[cr->len] = '\0';
            free(cr->srv->clipboard_utf8);
            cr->srv->clipboard_utf8 = cr->buf;
            cr->srv->clipboard_len = cr->len;
            if (cr->srv->cfg.on_clipboard) {
                cr->srv->cfg.on_clipboard(cr->srv->cfg.userdata, cr->buf, cr->len);
            }
        } else {
            free(cr->buf);
        }
        free(cr);
    }
    return 0;
}

static void data_device_start_drag(struct wl_client *client, struct wl_resource *resource,
                                   struct wl_resource *source, struct wl_resource *origin,
                                   struct wl_resource *icon, uint32_t serial) {
    (void)client; (void)resource; (void)source; (void)origin; (void)icon; (void)serial;
}

static void data_device_set_selection(struct wl_client *client, struct wl_resource *resource,
                                      struct wl_resource *source_res, uint32_t serial) {
    (void)client; (void)serial;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (!srv) return;
    if (srv->client_clip_source && srv->client_clip_source != source_res) {
        wl_data_source_send_cancelled(srv->client_clip_source);
    }
    srv->client_clip_source = source_res;
    if (!source_res) return;

    nex_data_source_t *ds = (nex_data_source_t *)wl_resource_get_user_data(source_res);
    if (!ds || !ds->has_utf8) return;

    int pipefd[2];
    if (pipe(pipefd) != 0) return;
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

    wl_data_source_send_send(source_res, "text/plain;charset=utf-8", pipefd[1]);
    close(pipefd[1]);

    nex_clip_read_t *cr = (nex_clip_read_t *)calloc(1, sizeof(*cr));
    if (!cr) { close(pipefd[0]); return; }
    cr->srv = srv;
    cr->fd = pipefd[0];
    cr->ev_src = wl_event_loop_add_fd(srv->loop, pipefd[0],
                                      WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                                      clip_pipe_readable, cr);
    if (!cr->ev_src) {
        close(pipefd[0]);
        free(cr);
    }
}

static void data_device_release(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release = data_device_release,
};

static void data_device_destroy_res(struct wl_resource *resource) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) res_list_remove_by_res(&srv->data_devices, resource);
}

static void ddm_create_data_source(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &wl_data_source_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    nex_data_source_t *ds = (nex_data_source_t *)calloc(1, sizeof(*ds));
    if (!ds) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    ds->srv = srv;
    ds->resource = res;
    wl_resource_set_implementation(res, &data_source_impl, ds, data_source_destroy_res);
}

static void ddm_get_data_device(struct wl_client *client, struct wl_resource *resource,
                                uint32_t id, struct wl_resource *seat) {
    (void)seat;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &wl_data_device_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &data_device_impl, srv, data_device_destroy_res);
    res_list_add(&srv->data_devices, res);
}

static const struct wl_data_device_manager_interface ddm_impl = {
    .create_data_source = ddm_create_data_source,
    .get_data_device = ddm_get_data_device,
};

static void bind_ddm(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t ver = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &wl_data_device_manager_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &ddm_impl, data, generic_resource_destroy);
}

/* ============================================================================
 * xdg_wm_base / xdg_positioner / xdg_surface / xdg_toplevel / xdg_popup
 * ========================================================================== */

static void positioner_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void positioner_destroy_res(struct wl_resource *resource) {
    free(wl_resource_get_user_data(resource));
}
static void positioner_set_size(struct wl_client *client, struct wl_resource *resource, int32_t w, int32_t h) {
    (void)client;
    nex_xdg_positioner_t *p = (nex_xdg_positioner_t *)wl_resource_get_user_data(resource);
    if (p) { p->width = w; p->height = h; }
}
static void positioner_set_anchor_rect(struct wl_client *client, struct wl_resource *resource,
                                       int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client;
    nex_xdg_positioner_t *p = (nex_xdg_positioner_t *)wl_resource_get_user_data(resource);
    if (p) { p->anchor_x = x; p->anchor_y = y; p->anchor_w = w; p->anchor_h = h; }
}
static void positioner_set_anchor(struct wl_client *client, struct wl_resource *resource, uint32_t anchor) {
    (void)client;
    nex_xdg_positioner_t *p = (nex_xdg_positioner_t *)wl_resource_get_user_data(resource);
    if (p) p->anchor = anchor;
}
static void positioner_set_gravity(struct wl_client *client, struct wl_resource *resource, uint32_t gravity) {
    (void)client;
    nex_xdg_positioner_t *p = (nex_xdg_positioner_t *)wl_resource_get_user_data(resource);
    if (p) p->gravity = gravity;
}
static void positioner_set_ca(struct wl_client *client, struct wl_resource *resource, uint32_t ca) {
    (void)client; (void)resource; (void)ca;
}
static void positioner_set_offset(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y) {
    (void)client;
    nex_xdg_positioner_t *p = (nex_xdg_positioner_t *)wl_resource_get_user_data(resource);
    if (p) { p->offset_x = x; p->offset_y = y; }
}
static void positioner_set_reactive(struct wl_client *client, struct wl_resource *resource) {
    (void)client; (void)resource;
}
static void positioner_set_parent_size(struct wl_client *client, struct wl_resource *resource, int32_t w, int32_t h) {
    (void)client; (void)resource; (void)w; (void)h;
}
static void positioner_set_parent_configure(struct wl_client *client, struct wl_resource *resource, uint32_t s) {
    (void)client; (void)resource; (void)s;
}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = positioner_destroy,
    .set_size = positioner_set_size,
    .set_anchor_rect = positioner_set_anchor_rect,
    .set_anchor = positioner_set_anchor,
    .set_gravity = positioner_set_gravity,
    .set_constraint_adjustment = positioner_set_ca,
    .set_offset = positioner_set_offset,
    .set_reactive = positioner_set_reactive,
    .set_parent_size = positioner_set_parent_size,
    .set_parent_configure = positioner_set_parent_configure,
};

static void toplevel_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void toplevel_destroy_res(struct wl_resource *resource) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) {
        s->xdg_toplevel_res = NULL;
        s->mapped = 0;
        s->srv->fb_dirty = 1;
    }
}
static void toplevel_set_parent(struct wl_client *client, struct wl_resource *resource, struct wl_resource *p) {
    (void)client; (void)resource; (void)p;
}
static void toplevel_set_title(struct wl_client *client, struct wl_resource *resource, const char *title) {
    (void)client; (void)resource; (void)title;
}
static void toplevel_set_app_id(struct wl_client *client, struct wl_resource *resource, const char *app_id) {
    (void)client; (void)resource; (void)app_id;
}
static void toplevel_show_window_menu(struct wl_client *client, struct wl_resource *resource,
                                      struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)x; (void)y;
}
static void toplevel_move(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *seat, uint32_t serial) {
    (void)client; (void)resource; (void)seat; (void)serial;
}
static void toplevel_resize(struct wl_client *client, struct wl_resource *resource,
                            struct wl_resource *seat, uint32_t serial, uint32_t edges) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)edges;
}
static void toplevel_set_size_noop(struct wl_client *client, struct wl_resource *resource, int32_t w, int32_t h) {
    (void)client; (void)resource; (void)w; (void)h;
}
static void toplevel_state_noop(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) send_xdg_toplevel_configure(s);
}
static void toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *resource, struct wl_resource *out) {
    (void)client; (void)out;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) send_xdg_toplevel_configure(s);
}
static void toplevel_set_minimized(struct wl_client *client, struct wl_resource *resource) {
    (void)client; (void)resource;
}

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = toplevel_destroy,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id,
    .show_window_menu = toplevel_show_window_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_size_noop,
    .set_min_size = toplevel_set_size_noop,
    .set_maximized = toplevel_state_noop,
    .unset_maximized = toplevel_state_noop,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_state_noop,
    .set_minimized = toplevel_set_minimized,
};

static void popup_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void popup_destroy_res(struct wl_resource *resource) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) {
        s->xdg_popup_res = NULL;
        s->mapped = 0;
        s->srv->fb_dirty = 1;
    }
}
static void popup_grab(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *seat, uint32_t serial) {
    (void)client; (void)resource; (void)seat; (void)serial;
}
static void popup_reposition(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *pos_res, uint32_t token) {
    (void)client;
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    nex_xdg_positioner_t *p = pos_res ? (nex_xdg_positioner_t *)wl_resource_get_user_data(pos_res) : NULL;
    if (!s || !s->xdg_surface_res) return;
    int32_t x = p ? p->anchor_x + p->offset_x : s->pos_x;
    int32_t y = p ? p->anchor_y + p->offset_y : s->pos_y;
    int32_t w = (p && p->width > 0) ? p->width : 200;
    int32_t h = (p && p->height > 0) ? p->height : 200;
    s->pos_x = x;
    s->pos_y = y;
    if (wl_resource_get_version(resource) >= XDG_POPUP_REPOSITIONED_SINCE_VERSION) {
        xdg_popup_send_repositioned(resource, token);
    }
    xdg_popup_send_configure(resource, x, y, w, h);
    xdg_surface_send_configure(s->xdg_surface_res, wl_display_next_serial(s->srv->display));
}

static const struct xdg_popup_interface popup_impl = {
    .destroy = popup_destroy,
    .grab = popup_grab,
    .reposition = popup_reposition,
};

static void xdg_surface_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void xdg_surface_destroy_res(struct wl_resource *resource) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    if (s) s->xdg_surface_res = NULL;
}

static void xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &xdg_toplevel_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    if (s) {
        s->role = ROLE_TOPLEVEL;
        s->xdg_toplevel_res = res;
        wl_resource_set_implementation(res, &toplevel_impl, s, toplevel_destroy_res);
        send_xdg_toplevel_configure(s);
    } else {
        wl_resource_set_implementation(res, &toplevel_impl, NULL, NULL);
    }
}

static void xdg_surface_get_popup(struct wl_client *client, struct wl_resource *resource,
                                  uint32_t id, struct wl_resource *parent_xdg_res,
                                  struct wl_resource *pos_res) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(resource);
    nex_wl_surface_t *parent_surf = parent_xdg_res ? (nex_wl_surface_t *)wl_resource_get_user_data(parent_xdg_res) : NULL;
    nex_xdg_positioner_t *p = pos_res ? (nex_xdg_positioner_t *)wl_resource_get_user_data(pos_res) : NULL;
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &xdg_popup_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    if (s) {
        s->role = ROLE_POPUP;
        s->xdg_popup_res = res;
        s->parent = parent_surf;
        s->pos_x = p ? p->anchor_x + p->offset_x : 0;
        s->pos_y = p ? p->anchor_y + p->offset_y : 0;
        int32_t w = (p && p->width > 0) ? p->width : 200;
        int32_t h = (p && p->height > 0) ? p->height : 200;
        wl_resource_set_implementation(res, &popup_impl, s, popup_destroy_res);
        xdg_popup_send_configure(res, s->pos_x, s->pos_y, w, h);
        xdg_surface_send_configure(resource, wl_display_next_serial(s->srv->display));
    } else {
        wl_resource_set_implementation(res, &popup_impl, NULL, NULL);
    }
}

static void xdg_surface_set_window_geometry(struct wl_client *client, struct wl_resource *resource,
                                            int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)resource; (void)x; (void)y; (void)w; (void)h;
}

static void xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial) {
    (void)client; (void)resource; (void)serial;
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_destroy,
    .get_toplevel = xdg_surface_get_toplevel,
    .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure = xdg_surface_ack_configure,
};

static void wm_base_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void wm_base_create_positioner(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &xdg_positioner_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    nex_xdg_positioner_t *p = (nex_xdg_positioner_t *)calloc(1, sizeof(*p));
    if (!p) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &positioner_impl, p, positioner_destroy_res);
}

static void wm_base_get_xdg_surface(struct wl_client *client, struct wl_resource *resource,
                                    uint32_t id, struct wl_resource *surface_res) {
    nex_wl_surface_t *s = (nex_wl_surface_t *)wl_resource_get_user_data(surface_res);
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &xdg_surface_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    if (s) s->xdg_surface_res = res;
    wl_resource_set_implementation(res, &xdg_surface_impl, s, xdg_surface_destroy_res);
}

static void wm_base_pong(struct wl_client *client, struct wl_resource *resource, uint32_t serial) {
    (void)client; (void)resource; (void)serial;
}

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

static void bind_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t ver = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &xdg_wm_base_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &wm_base_impl, data, generic_resource_destroy);
}

/* ============================================================================
 * zwp_text_input_manager_v3 / zwp_text_input_v3
 * ========================================================================== */

static void ti_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void ti_destroy_res(struct wl_resource *resource) {
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) res_list_remove_by_res(&srv->text_inputs, resource);
}
static void ti_enable(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) srv->ti_enabled = 1;
}
static void ti_disable(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) srv->ti_enabled = 0;
}
static void ti_set_surrounding(struct wl_client *client, struct wl_resource *resource,
                               const char *text, int32_t cursor, int32_t anchor) {
    (void)client; (void)resource; (void)text; (void)cursor; (void)anchor;
}
static void ti_set_cause(struct wl_client *client, struct wl_resource *resource, uint32_t cause) {
    (void)client; (void)resource; (void)cause;
}
static void ti_set_content_type(struct wl_client *client, struct wl_resource *resource,
                                uint32_t hint, uint32_t purpose) {
    (void)client; (void)resource; (void)hint; (void)purpose;
}
static void ti_set_cursor_rect(struct wl_client *client, struct wl_resource *resource,
                               int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)client; (void)resource; (void)x; (void)y; (void)w; (void)h;
}
static void ti_commit(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    if (srv) srv->ti_commit_serial++;
}

static const struct zwp_text_input_v3_interface ti_impl = {
    .destroy = ti_destroy,
    .enable = ti_enable,
    .disable = ti_disable,
    .set_surrounding_text = ti_set_surrounding,
    .set_text_change_cause = ti_set_cause,
    .set_content_type = ti_set_content_type,
    .set_cursor_rectangle = ti_set_cursor_rect,
    .commit = ti_commit,
};

static void ti_mgr_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void ti_mgr_get_ti(struct wl_client *client, struct wl_resource *resource,
                          uint32_t id, struct wl_resource *seat) {
    (void)seat;
    nex_wl_server_t *srv = (nex_wl_server_t *)wl_resource_get_user_data(resource);
    struct wl_resource *res = wl_resource_create(client, &zwp_text_input_v3_interface, 1, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &ti_impl, srv, ti_destroy_res);
    res_list_add(&srv->text_inputs, res);
    if (srv->keyboard_focus && wl_resource_get_client(srv->keyboard_focus->resource) == client) {
        zwp_text_input_v3_send_enter(res, srv->keyboard_focus->resource);
    }
}

static const struct zwp_text_input_manager_v3_interface ti_mgr_impl = {
    .destroy = ti_mgr_destroy,
    .get_text_input = ti_mgr_get_ti,
};

static void bind_ti_mgr(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *res = wl_resource_create(client, &zwp_text_input_manager_v3_interface, 1, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &ti_mgr_impl, data, generic_resource_destroy);
}

/* ============================================================================
 * zwp_linux_dmabuf_v1 (graceful advertisement + params fail -> shm fallback)
 * ========================================================================== */

static void dmabuf_params_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void dmabuf_params_add(struct wl_client *client, struct wl_resource *resource,
                              int32_t fd, uint32_t plane_idx, uint32_t offset,
                              uint32_t stride, uint32_t mod_hi, uint32_t mod_lo) {
    (void)client; (void)resource; (void)plane_idx; (void)offset; (void)stride; (void)mod_hi; (void)mod_lo;
    if (fd >= 0) close(fd);
}
static void dmabuf_params_create(struct wl_client *client, struct wl_resource *resource,
                                 int32_t w, int32_t h, uint32_t fmt, uint32_t flags) {
    (void)client; (void)w; (void)h; (void)fmt; (void)flags;
    zwp_linux_buffer_params_v1_send_failed(resource);
}
static void dmabuf_params_create_immed(struct wl_client *client, struct wl_resource *resource,
                                       uint32_t buf_id, int32_t w, int32_t h, uint32_t fmt, uint32_t flags) {
    (void)buf_id; (void)w; (void)h; (void)fmt; (void)flags;
    wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                           "dmabuf import unsupported in headless shm adaptor");
    (void)client;
}

static const struct zwp_linux_buffer_params_v1_interface dmabuf_params_impl = {
    .destroy = dmabuf_params_destroy,
    .add = dmabuf_params_add,
    .create = dmabuf_params_create,
    .create_immed = dmabuf_params_create_immed,
};

static void dmabuf_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}
static void dmabuf_create_params(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    uint32_t ver = wl_resource_get_version(resource);
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &dmabuf_params_impl, NULL, generic_resource_destroy);
}
static void dmabuf_get_default_fb(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    (void)resource;
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, 4, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, NULL, NULL, generic_resource_destroy);
    zwp_linux_dmabuf_feedback_v1_send_done(res);
}
static void dmabuf_get_surface_fb(struct wl_client *client, struct wl_resource *resource,
                                  uint32_t id, struct wl_resource *surface) {
    (void)surface;
    dmabuf_get_default_fb(client, resource, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_destroy,
    .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_get_default_fb,
    .get_surface_feedback = dmabuf_get_surface_fb,
};

static void bind_dmabuf(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    uint32_t ver = version < 3 ? version : 3;
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, (int)ver, id);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &dmabuf_impl, data, generic_resource_destroy);
    zwp_linux_dmabuf_v1_send_format(res, DRM_FORMAT_XRGB8888);
    zwp_linux_dmabuf_v1_send_format(res, DRM_FORMAT_ARGB8888);
    if (ver >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
        uint32_t hi = (uint32_t)(DRM_FORMAT_MOD_LINEAR >> 32);
        uint32_t lo = (uint32_t)(DRM_FORMAT_MOD_LINEAR & 0xFFFFFFFFu);
        zwp_linux_dmabuf_v1_send_modifier(res, DRM_FORMAT_XRGB8888, hi, lo);
        zwp_linux_dmabuf_v1_send_modifier(res, DRM_FORMAT_ARGB8888, hi, lo);
    }
}

/* ============================================================================
 * Compositing into fb_argb
 * ========================================================================== */

static void composite_surface(uint8_t *fb, int fb_w, int fb_h,
                              const nex_wl_surface_t *s, int off_x, int off_y) {
    if (!s || !s->mapped || !s->pixels || s->width <= 0 || s->height <= 0) return;

    int sx0 = off_x < 0 ? -off_x : 0;
    int sy0 = off_y < 0 ? -off_y : 0;
    int dx0 = off_x < 0 ? 0 : off_x;
    int dy0 = off_y < 0 ? 0 : off_y;

    int copy_w = s->width - sx0;
    if (dx0 + copy_w > fb_w) copy_w = fb_w - dx0;
    int copy_h = s->height - sy0;
    if (dy0 + copy_h > fb_h) copy_h = fb_h - dy0;
    if (copy_w <= 0 || copy_h <= 0) return;

    int fb_stride = fb_w * 4;
    if (s->is_opaque) {
        for (int row = 0; row < copy_h; row++) {
            const uint8_t *src = s->pixels + (size_t)(sy0 + row) * (size_t)s->stride + (size_t)sx0 * 4;
            uint8_t *dst = fb + (size_t)(dy0 + row) * (size_t)fb_stride + (size_t)dx0 * 4;
            memcpy(dst, src, (size_t)copy_w * 4);
        }
        return;
    }

    /* Premultiplied ARGB8888 (BGRA byte order on LE) over opaque fb */
    for (int row = 0; row < copy_h; row++) {
        const uint8_t *src = s->pixels + (size_t)(sy0 + row) * (size_t)s->stride + (size_t)sx0 * 4;
        uint8_t *dst = fb + (size_t)(dy0 + row) * (size_t)fb_stride + (size_t)dx0 * 4;
        for (int col = 0; col < copy_w; col++) {
            uint8_t a = src[3];
            if (a == 255) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = 255;
            } else if (a > 0) {
                uint32_t inv = 255u - a;
                dst[0] = (uint8_t)(src[0] + (dst[0] * inv + 127u) / 255u);
                dst[1] = (uint8_t)(src[1] + (dst[1] * inv + 127u) / 255u);
                dst[2] = (uint8_t)(src[2] + (dst[2] * inv + 127u) / 255u);
                dst[3] = 255;
            }
            src += 4;
            dst += 4;
        }
    }
}

static void render_compositor_frame(nex_wl_server_t *srv) {
    pthread_mutex_lock(&srv->fb_mu);
    if (!srv->fb_argb || srv->width <= 0 || srv->height <= 0) {
        pthread_mutex_unlock(&srv->fb_mu);
        return;
    }

    size_t npx = (size_t)srv->width * (size_t)srv->height;
    uint32_t *fb32 = (uint32_t *)srv->fb_argb;
    /* Clear background to subtle slate #12161F (LE ARGB8888: 0xFF12161F) */
    for (size_t i = 0; i < npx; i++) {
        fb32[i] = 0xFF12161Fu;
    }

    nex_wl_surface_t *s;
    /* Pass 1: toplevel surfaces */
    wl_list_for_each(s, &srv->surfaces, link) {
        if (s->role == ROLE_TOPLEVEL && s->mapped) {
            composite_surface(srv->fb_argb, srv->width, srv->height, s, s->pos_x, s->pos_y);
        }
    }
    /* Pass 2: subsurfaces */
    wl_list_for_each(s, &srv->surfaces, link) {
        if (s->role == ROLE_SUBSURFACE && s->mapped) {
            int px = s->pos_x + (s->parent ? s->parent->pos_x : 0);
            int py = s->pos_y + (s->parent ? s->parent->pos_y : 0);
            composite_surface(srv->fb_argb, srv->width, srv->height, s, px, py);
        }
    }
    /* Pass 3: popups */
    wl_list_for_each(s, &srv->surfaces, link) {
        if (s->role == ROLE_POPUP && s->mapped) {
            int px = s->pos_x + (s->parent ? s->parent->pos_x : 0);
            int py = s->pos_y + (s->parent ? s->parent->pos_y : 0);
            composite_surface(srv->fb_argb, srv->width, srv->height, s, px, py);
        }
    }

    srv->fb_dirty = 0;
    uint64_t pts = now_us();
    srv->last_frame_us = pts;
    pthread_mutex_unlock(&srv->fb_mu);

    if (srv->cfg.on_frame) {
        srv->cfg.on_frame(srv->cfg.userdata, srv->fb_argb, srv->width, srv->height, pts);
    }
}

/* ============================================================================
 * Public API: create / destroy / dispatch / resize / snapshot
 * ========================================================================== */

static int create_keymap_fd(uint32_t *out_size) {
    size_t len = sizeof(MINIMAL_XKB_KEYMAP);
    char tmpl[] = "/tmp/nex-xkb-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    unlink(tmpl);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, MINIMAL_XKB_KEYMAP + off, len - off);
        if (w <= 0) { close(fd); return -1; }
        off += (size_t)w;
    }
    lseek(fd, 0, SEEK_SET);
    *out_size = (uint32_t)len;
    return fd;
}

nex_wl_server_t *nex_wl_server_create(const nex_wl_config_t *cfg) {
    if (!cfg) return NULL;
    nex_wl_server_t *srv = (nex_wl_server_t *)calloc(1, sizeof(*srv));
    if (!srv) return NULL;

    srv->cfg = *cfg;
    srv->width = cfg->width > 0 ? cfg->width : 1280;
    srv->height = cfg->height > 0 ? cfg->height : 720;
    srv->scale_factor = cfg->scale_factor > 0 ? cfg->scale_factor : 1;
    srv->max_fps = cfg->max_fps > 0 ? cfg->max_fps : 30;
    srv->keymap_fd = -1;

    pthread_mutex_init(&srv->fb_mu, NULL);
    wl_list_init(&srv->surfaces);
    wl_list_init(&srv->outputs);
    wl_list_init(&srv->pointers);
    wl_list_init(&srv->keyboards);
    wl_list_init(&srv->data_devices);
    wl_list_init(&srv->text_inputs);

    const char *env_xdg = getenv("XDG_RUNTIME_DIR");
    if (env_xdg && env_xdg[0] != '\0') {
        snprintf(srv->runtime_dir, sizeof(srv->runtime_dir), "%s", env_xdg);
    } else {
        snprintf(srv->runtime_dir, sizeof(srv->runtime_dir), "/tmp/nex-wl-%d", (int)getpid());
        mkdir(srv->runtime_dir, 0700);
        setenv("XDG_RUNTIME_DIR", srv->runtime_dir, 1);
        srv->owns_runtime_dir = 1;
    }

    srv->display = wl_display_create();
    if (!srv->display) {
        nex_wl_server_destroy(srv);
        return NULL;
    }
    srv->loop = wl_display_get_event_loop(srv->display);

    if (cfg->socket_name && cfg->socket_name[0] != '\0') {
        if (wl_display_add_socket(srv->display, cfg->socket_name) == 0) {
            snprintf(srv->socket_name, sizeof(srv->socket_name), "%s", cfg->socket_name);
        }
    }
    if (srv->socket_name[0] == '\0') {
        const char *auto_sock = wl_display_add_socket_auto(srv->display);
        if (!auto_sock) {
            nex_wl_server_destroy(srv);
            return NULL;
        }
        snprintf(srv->socket_name, sizeof(srv->socket_name), "%s", auto_sock);
    }

    wl_display_init_shm(srv->display);
    wl_display_add_shm_format(srv->display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(srv->display, WL_SHM_FORMAT_XRGB8888);

    wl_global_create(srv->display, &wl_compositor_interface, 5, srv, bind_compositor);
    wl_global_create(srv->display, &wl_subcompositor_interface, 1, srv, bind_subcompositor);
    wl_global_create(srv->display, &wl_output_interface, 4, srv, bind_output);
    wl_global_create(srv->display, &wl_seat_interface, 5, srv, bind_seat);
    wl_global_create(srv->display, &wl_data_device_manager_interface, 3, srv, bind_ddm);
    wl_global_create(srv->display, &xdg_wm_base_interface, 3, srv, bind_wm_base);
    wl_global_create(srv->display, &zwp_text_input_manager_v3_interface, 1, srv, bind_ti_mgr);
    if (cfg->advertise_dmabuf) {
        wl_global_create(srv->display, &zwp_linux_dmabuf_v1_interface, 3, srv, bind_dmabuf);
    }

    srv->keymap_fd = create_keymap_fd(&srv->keymap_size);

    srv->fb_argb = (uint8_t *)calloc((size_t)srv->width * (size_t)srv->height, 4);
    if (!srv->fb_argb) {
        nex_wl_server_destroy(srv);
        return NULL;
    }
    srv->fb_dirty = 1;
    render_compositor_frame(srv);
    return srv;
}

void nex_wl_server_destroy(nex_wl_server_t *srv) {
    if (!srv) return;
    if (srv->display) {
        wl_display_destroy_clients(srv->display);
        wl_display_destroy(srv->display);
        srv->display = NULL;
    }
    if (srv->keymap_fd >= 0) close(srv->keymap_fd);
    free(srv->clipboard_utf8);
    pthread_mutex_lock(&srv->fb_mu);
    free(srv->fb_argb);
    srv->fb_argb = NULL;
    pthread_mutex_unlock(&srv->fb_mu);
    pthread_mutex_destroy(&srv->fb_mu);
    if (srv->owns_runtime_dir && srv->runtime_dir[0] != '\0') {
        rmdir(srv->runtime_dir);
    }
    free(srv);
}

const char *nex_wl_server_socket_name(const nex_wl_server_t *srv) {
    return srv ? srv->socket_name : "";
}

const char *nex_wl_server_runtime_dir(const nex_wl_server_t *srv) {
    return srv ? srv->runtime_dir : "";
}

int nex_wl_server_get_fd(const nex_wl_server_t *srv) {
    return (srv && srv->loop) ? wl_event_loop_get_fd(srv->loop) : -1;
}

int nex_wl_server_dispatch(nex_wl_server_t *srv, int timeout_ms) {
    if (!srv || !srv->display || !srv->loop) return -1;
    wl_display_flush_clients(srv->display);
    int rc = wl_event_loop_dispatch(srv->loop, timeout_ms);
    wl_display_flush_clients(srv->display);
    if (rc < 0) return rc;

    if (srv->fb_dirty) {
        uint64_t interval_us = srv->max_fps > 0 ? (1000000ULL / (uint64_t)srv->max_fps) : 33333ULL;
        uint64_t t = now_us();
        if (t - srv->last_frame_us >= interval_us) {
            render_compositor_frame(srv);
        }
    }
    return 0;
}

void nex_wl_server_resize(nex_wl_server_t *srv, int width, int height, int scale_factor) {
    if (!srv || width <= 0 || height <= 0) return;
    pthread_mutex_lock(&srv->fb_mu);
    if (srv->width != width || srv->height != height) {
        uint8_t *nb = (uint8_t *)calloc((size_t)width * (size_t)height, 4);
        if (nb) {
            free(srv->fb_argb);
            srv->fb_argb = nb;
            srv->width = width;
            srv->height = height;
        }
    }
    if (scale_factor > 0) srv->scale_factor = scale_factor;
    srv->fb_dirty = 1;
    pthread_mutex_unlock(&srv->fb_mu);

    nex_res_node_t *on;
    wl_list_for_each(on, &srv->outputs, link) {
        send_output_state(srv, on->resource);
    }

    nex_wl_surface_t *s;
    wl_list_for_each(s, &srv->surfaces, link) {
        if (s->role == ROLE_TOPLEVEL) {
            send_xdg_toplevel_configure(s);
        }
    }
    wl_display_flush_clients(srv->display);
    render_compositor_frame(srv);
}

void nex_wl_server_set_fps(nex_wl_server_t *srv, int max_fps) {
    if (!srv) return;
    if (max_fps < 1) max_fps = 1;
    if (max_fps > 120) max_fps = 120;
    srv->max_fps = max_fps;
}

int nex_wl_server_copy_fb(nex_wl_server_t *srv, uint8_t **out_argb, int *out_w, int *out_h) {
    if (!srv || !out_argb || !out_w || !out_h) return -1;
    pthread_mutex_lock(&srv->fb_mu);
    if (!srv->fb_argb || srv->width <= 0 || srv->height <= 0) {
        pthread_mutex_unlock(&srv->fb_mu);
        return -1;
    }
    size_t sz = (size_t)srv->width * (size_t)srv->height * 4;
    uint8_t *cp = (uint8_t *)malloc(sz);
    if (!cp) {
        pthread_mutex_unlock(&srv->fb_mu);
        return -1;
    }
    memcpy(cp, srv->fb_argb, sz);
    *out_argb = cp;
    *out_w = srv->width;
    *out_h = srv->height;
    pthread_mutex_unlock(&srv->fb_mu);
    return 0;
}

/* ============================================================================
 * Input & clipboard injection
 * ========================================================================== */

static uint32_t evdev_btn_for_nex(uint8_t button) {
    switch (button) {
        case 1: return 0x110u; /* BTN_LEFT */
        case 2: return 0x112u; /* BTN_MIDDLE */
        case 3: return 0x111u; /* BTN_RIGHT */
        case 4: return 0x113u; /* BTN_SIDE */
        case 5: return 0x114u; /* BTN_EXTRA */
        default: return 0x110u;
    }
}

static uint32_t xkb_mods_from_nex(uint16_t modifiers) {
    uint32_t m = 0;
    if (modifiers & 1u) m |= 1u; /* Shift */
    if (modifiers & 2u) m |= 4u; /* Control */
    if (modifiers & 4u) m |= 8u; /* Mod1 / Alt */
    if (modifiers & 8u) m |= 64u; /* Mod4 / Logo */
    return m;
}

static void send_modifiers_all(nex_wl_server_t *srv, uint16_t modifiers) {
    uint32_t xkb_m = xkb_mods_from_nex(modifiers);
    if (xkb_m == srv->mods_depressed) return;
    srv->mods_depressed = xkb_m;
    if (!srv->keyboard_focus) return;
    struct wl_client *fc = wl_resource_get_client(srv->keyboard_focus->resource);
    uint32_t serial = wl_display_next_serial(srv->display);
    nex_res_node_t *kn;
    wl_list_for_each(kn, &srv->keyboards, link) {
        if (wl_resource_get_client(kn->resource) == fc) {
            wl_keyboard_send_modifiers(kn->resource, serial, xkb_m, 0, 0, 0);
        }
    }
}

void nex_wl_inject_mouse(nex_wl_server_t *srv, uint8_t event_type, uint8_t button,
                         uint16_t modifiers, float x_norm, float y_norm,
                         float delta_x, float delta_y) {
    if (!srv || !srv->display) return;
    update_focus_to_latest_toplevel(srv);
    send_modifiers_all(srv, modifiers);

    if (x_norm < 0.0f) x_norm = 0.0f;
    if (x_norm > 1.0f) x_norm = 1.0f;
    if (y_norm < 0.0f) y_norm = 0.0f;
    if (y_norm > 1.0f) y_norm = 1.0f;

    int32_t scale = srv->scale_factor > 0 ? srv->scale_factor : 1;
    double logical_w = (double)srv->width / (double)scale;
    double logical_h = (double)srv->height / (double)scale;
    srv->pointer_x = (double)x_norm * logical_w;
    srv->pointer_y = (double)y_norm * logical_h;

    if (!srv->pointer_focus) return;
    struct wl_client *fc = wl_resource_get_client(srv->pointer_focus->resource);
    uint32_t ms = now_ms();
    uint32_t serial = wl_display_next_serial(srv->display);

    nex_res_node_t *pn;
    wl_list_for_each(pn, &srv->pointers, link) {
        if (wl_resource_get_client(pn->resource) != fc) continue;
        uint32_t ver = wl_resource_get_version(pn->resource);
        wl_pointer_send_motion(pn->resource, ms,
                               wl_fixed_from_double(srv->pointer_x),
                               wl_fixed_from_double(srv->pointer_y));
        if (event_type == 2 || event_type == 3) {
            uint32_t state = (event_type == 2)
                ? WL_POINTER_BUTTON_STATE_PRESSED
                : WL_POINTER_BUTTON_STATE_RELEASED;
            wl_pointer_send_button(pn->resource, serial, ms, evdev_btn_for_nex(button), state);
        } else if (event_type == 4) {
            if (ver >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION) {
                wl_pointer_send_axis_source(pn->resource, WL_POINTER_AXIS_SOURCE_WHEEL);
            }
            if (delta_y != 0.0f) {
                wl_pointer_send_axis(pn->resource, ms, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     wl_fixed_from_double((double)delta_y));
            }
            if (delta_x != 0.0f) {
                wl_pointer_send_axis(pn->resource, ms, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                     wl_fixed_from_double((double)delta_x));
            }
        }
        if (ver >= WL_POINTER_FRAME_SINCE_VERSION) {
            wl_pointer_send_frame(pn->resource);
        }
    }
    wl_display_flush_clients(srv->display);
}

/* Map W3C KeyboardEvent.code -> Linux input-event-codes.h evdev keycode */
static uint32_t w3c_code_to_evdev(const char *code) {
    if (!code || !code[0]) return 0;
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        static const uint32_t map[26] = {
            30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
            49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44
        };
        return map[code[3] - 'A'];
    }
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        static const uint32_t dmap[10] = { 11, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
        return dmap[code[5] - '0'];
    }
    static const struct { const char *name; uint32_t code; } tbl[] = {
        { "Escape", 1 }, { "Minus", 12 }, { "Equal", 13 }, { "Backspace", 14 },
        { "Tab", 15 }, { "BracketLeft", 26 }, { "BracketRight", 27 }, { "Enter", 28 },
        { "NumpadEnter", 28 }, { "ControlLeft", 29 }, { "Semicolon", 39 }, { "Quote", 40 },
        { "Backquote", 41 }, { "ShiftLeft", 42 }, { "Backslash", 43 }, { "Comma", 51 },
        { "Period", 52 }, { "Slash", 53 }, { "ShiftRight", 54 }, { "AltLeft", 56 },
        { "Space", 57 }, { "CapsLock", 58 },
        { "F1", 59 }, { "F2", 60 }, { "F3", 61 }, { "F4", 62 }, { "F5", 63 },
        { "F6", 64 }, { "F7", 65 }, { "F8", 66 }, { "F9", 67 }, { "F10", 68 },
        { "F11", 87 }, { "F12", 88 },
        { "ControlRight", 97 }, { "AltRight", 100 },
        { "Home", 102 }, { "ArrowUp", 103 }, { "PageUp", 104 },
        { "ArrowLeft", 105 }, { "ArrowRight", 106 },
        { "End", 107 }, { "ArrowDown", 108 }, { "PageDown", 109 },
        { "Insert", 110 }, { "Delete", 111 },
        { "MetaLeft", 125 }, { "OSLeft", 125 }, { "MetaRight", 126 }, { "OSRight", 126 },
        { NULL, 0 }
    };
    for (int i = 0; tbl[i].name; i++) {
        if (strcmp(code, tbl[i].name) == 0) return tbl[i].code;
    }
    return 0;
}

static void emit_evdev_key(nex_wl_server_t *srv, uint32_t evcode, int is_down) {
    if (!srv->keyboard_focus || evcode == 0) return;
    struct wl_client *fc = wl_resource_get_client(srv->keyboard_focus->resource);
    uint32_t serial = wl_display_next_serial(srv->display);
    uint32_t ms = now_ms();
    uint32_t state = is_down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
    nex_res_node_t *kn;
    wl_list_for_each(kn, &srv->keyboards, link) {
        if (wl_resource_get_client(kn->resource) == fc) {
            wl_keyboard_send_key(kn->resource, serial, ms, evcode, state);
        }
    }
}

void nex_wl_inject_key(nex_wl_server_t *srv, const char *w3c_code, uint16_t modifiers, int is_down) {
    if (!srv || !srv->display) return;
    update_focus_to_latest_toplevel(srv);
    send_modifiers_all(srv, modifiers);
    uint32_t evcode = w3c_code_to_evdev(w3c_code);
    if (evcode == 0) return;
    emit_evdev_key(srv, evcode, is_down);
    wl_display_flush_clients(srv->display);
}

void nex_wl_inject_text(nex_wl_server_t *srv, const char *utf8_text, size_t len) {
    if (!srv || !srv->display || !utf8_text || len == 0) return;
    update_focus_to_latest_toplevel(srv);
    if (!srv->keyboard_focus) return;

    char *z = (char *)malloc(len + 1);
    if (!z) return;
    memcpy(z, utf8_text, len);
    z[len] = '\0';

    struct wl_client *fc = wl_resource_get_client(srv->keyboard_focus->resource);
    int sent_ti = 0;
    if (srv->ti_enabled) {
        nex_res_node_t *tn;
        wl_list_for_each(tn, &srv->text_inputs, link) {
            if (wl_resource_get_client(tn->resource) == fc) {
                zwp_text_input_v3_send_commit_string(tn->resource, z);
                zwp_text_input_v3_send_done(tn->resource, srv->ti_commit_serial);
                sent_ti = 1;
            }
        }
    }

    if (!sent_ti) {
        /* Fallback synthetic ASCII typing when client has not enabled zwp_text_input_v3 */
        uint16_t prev_mods = (uint16_t)srv->mods_depressed;
        for (size_t i = 0; i < len; i++) {
            unsigned char ch = (unsigned char)z[i];
            const char *code = NULL;
            uint16_t mods = 0;
            char kbuf[8] = {0};
            if (ch >= 'a' && ch <= 'z') {
                snprintf(kbuf, sizeof(kbuf), "Key%c", (char)(ch - 'a' + 'A'));
                code = kbuf;
            } else if (ch >= 'A' && ch <= 'Z') {
                snprintf(kbuf, sizeof(kbuf), "Key%c", (char)ch);
                code = kbuf;
                mods = 1;
            } else if (ch >= '0' && ch <= '9') {
                snprintf(kbuf, sizeof(kbuf), "Digit%c", (char)ch);
                code = kbuf;
            } else if (ch == ' ') {
                code = "Space";
            } else if (ch == '\n' || ch == '\r') {
                code = "Enter";
            } else if (ch == '\t') {
                code = "Tab";
            }
            if (code) {
                uint32_t ev = w3c_code_to_evdev(code);
                send_modifiers_all(srv, mods);
                emit_evdev_key(srv, ev, 1);
                emit_evdev_key(srv, ev, 0);
            }
        }
        send_modifiers_all(srv, prev_mods);
    }

    free(z);
    wl_display_flush_clients(srv->display);
}

void nex_wl_set_clipboard(nex_wl_server_t *srv, const char *utf8_text, size_t len) {
    if (!srv || !srv->display) return;
    free(srv->clipboard_utf8);
    srv->clipboard_utf8 = NULL;
    srv->clipboard_len = 0;
    if (utf8_text && len > 0) {
        srv->clipboard_utf8 = (char *)malloc(len + 1);
        if (!srv->clipboard_utf8) return;
        memcpy(srv->clipboard_utf8, utf8_text, len);
        srv->clipboard_utf8[len] = '\0';
        srv->clipboard_len = len;
    }

    nex_res_node_t *dn;
    wl_list_for_each(dn, &srv->data_devices, link) {
        struct wl_client *dc = wl_resource_get_client(dn->resource);
        uint32_t ver = wl_resource_get_version(dn->resource);
        struct wl_resource *offer = wl_resource_create(dc, &wl_data_offer_interface, (int)ver, 0);
        if (!offer) continue;
        wl_resource_set_implementation(offer, &data_offer_impl, srv, generic_resource_destroy);
        wl_data_device_send_data_offer(dn->resource, offer);
        wl_data_offer_send_offer(offer, "text/plain;charset=utf-8");
        wl_data_offer_send_offer(offer, "text/plain");
        wl_data_device_send_selection(dn->resource, offer);
    }
    wl_display_flush_clients(srv->display);
}
