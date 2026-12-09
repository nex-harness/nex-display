#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "nex_display_ipc.h"
#include "encoder_c.h"
#include "wayland_c.h"

#ifndef NEX_DISPLAY_VERSION
#define NEX_DISPLAY_VERSION "0.1.0"
#endif

static volatile sig_atomic_t g_sig_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_sig_stop = 1;
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* ============================================================================
 * Minimal safe JSON field extractors & writer helpers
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
    *out = strtoll(buf, NULL, 10);
    return 0;
}

static int json_get_double(const char *json, size_t len, const char *key, double *out) {
    const char *v = find_json_key(json, len, key);
    if (!v || (size_t)(v - json) >= len) return -1;
    char buf[64];
    size_t n = 0;
    const char *end = json + len;
    while (v < end && n + 1 < sizeof(buf) &&
           ((*v >= '0' && *v <= '9') || *v == '-' || *v == '+' || *v == '.')) {
        buf[n++] = *v++;
    }
    if (n == 0) return -1;
    buf[n] = '\0';
    *out = strtod(buf, NULL);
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
 * Little-endian IPC wire framing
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

static int write_exact(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

/* ============================================================================
 * Adaptor runtime & single-slot latest-frame encoder mailbox
 * ========================================================================== */

typedef struct {
    int ipc_fd;
    pthread_mutex_t write_mu;

    nex_wl_server_t *wl;

    /* Encoder & mailbox */
    pthread_mutex_t enc_mu;
    pthread_cond_t enc_cv;
    pthread_t enc_thread;
    int enc_started;
    int enc_quit;
    nex_encoder_t *enc;
    int codec_id;
    int width;
    int height;
    int scale_factor;
    int max_fps;
    uint32_t bitrate_bps;
    int paused;
    int force_idr;

    uint8_t *pending_argb;
    size_t pending_cap;
    int pending_w;
    int pending_h;
    uint64_t pending_pts_us;
    int has_pending_frame;
} nex_app_t;

static int ipc_send(nex_app_t *app, uint8_t msg_type, uint16_t flags,
                    const void *prefix, size_t prefix_len,
                    const void *payload, size_t payload_len) {
    size_t total = prefix_len + payload_len;
    if (total > NEX_DISPLAY_IPC_MAX_PAYLOAD_LEN) return -1;
    uint8_t hdr[8];
    put_u32_le(hdr + 0, (uint32_t)total);
    hdr[4] = NEX_DISPLAY_IPC_VERSION;
    hdr[5] = msg_type;
    put_u16_le(hdr + 6, flags);

    pthread_mutex_lock(&app->write_mu);
    int rc = write_exact(app->ipc_fd, hdr, sizeof(hdr));
    if (rc == 0 && prefix_len > 0) rc = write_exact(app->ipc_fd, (const uint8_t *)prefix, prefix_len);
    if (rc == 0 && payload_len > 0) rc = write_exact(app->ipc_fd, (const uint8_t *)payload, payload_len);
    pthread_mutex_unlock(&app->write_mu);
    return rc;
}

static void ipc_send_error(nex_app_t *app, const char *code, const char *msg, int fatal) {
    char c_esc[128], m_esc[512], json[768];
    json_escape(code, c_esc, sizeof(c_esc));
    json_escape(msg, m_esc, sizeof(m_esc));
    int n = snprintf(json, sizeof(json),
                     "{\"code\":\"%s\",\"message\":\"%s\",\"fatal\":%s}",
                     c_esc, m_esc, fatal ? "true" : "false");
    if (n > 0) ipc_send(app, NEX_IPC_ERROR, 0, NULL, 0, json, (size_t)n);
}

static void *encoder_worker(void *arg) {
    nex_app_t *app = (nex_app_t *)arg;
    uint8_t *local_buf = NULL;
    size_t local_cap = 0;
    nex_au_buffer_t au = {0};

    for (;;) {
        pthread_mutex_lock(&app->enc_mu);
        while (!app->enc_quit && (!app->has_pending_frame || app->paused || !app->enc)) {
            pthread_cond_wait(&app->enc_cv, &app->enc_mu);
        }
        if (app->enc_quit) {
            pthread_mutex_unlock(&app->enc_mu);
            break;
        }
        int w = app->pending_w;
        int h = app->pending_h;
        uint64_t pts = app->pending_pts_us;
        int force_idr = app->force_idr;
        app->force_idr = 0;
        app->has_pending_frame = 0;
        size_t need = (size_t)w * (size_t)h * 4;
        if (need > local_cap) {
            uint8_t *nb = (uint8_t *)realloc(local_buf, need);
            if (nb) {
                local_buf = nb;
                local_cap = need;
            }
        }
        if (local_buf && need <= local_cap && app->pending_argb) {
            memcpy(local_buf, app->pending_argb, need);
        }
        nex_encoder_t *enc = app->enc;
        int fps = app->max_fps > 0 ? app->max_fps : 30;
        pthread_mutex_unlock(&app->enc_mu);

        if (!local_buf || !enc || w <= 0 || h <= 0) continue;
        int got = nex_encoder_encode_argb(enc, local_buf, w * 4, w, h, pts, force_idr, &au);
        if (got == 1 && au.len > 0) {
            uint8_t vh[16];
            put_u64_le(vh + 0, pts);
            put_u32_le(vh + 8, (uint32_t)(1000000u / (uint32_t)fps));
            put_u16_le(vh + 12, (uint16_t)w);
            put_u16_le(vh + 14, (uint16_t)h);

            uint16_t flags = au.codec_id & NEX_VIDEO_CODEC_MASK;
            if (au.is_idr) flags |= NEX_VIDEO_FLAG_IDR;
            if (au.is_hw) flags |= NEX_VIDEO_FLAG_HW;
            ipc_send(app, NEX_IPC_VIDEO_AU, flags, vh, sizeof(vh), au.data, au.len);
        }
    }

    nex_au_buffer_free(&au);
    free(local_buf);
    return NULL;
}

static void on_wl_frame(void *userdata, const uint8_t *fb_argb, int width, int height, uint64_t pts_us) {
    nex_app_t *app = (nex_app_t *)userdata;
    if (!app || !fb_argb || width <= 0 || height <= 0) return;
    size_t need = (size_t)width * (size_t)height * 4;

    pthread_mutex_lock(&app->enc_mu);
    if (!app->paused && !app->enc_quit) {
        if (need > app->pending_cap) {
            uint8_t *nb = (uint8_t *)realloc(app->pending_argb, need);
            if (nb) {
                app->pending_argb = nb;
                app->pending_cap = need;
            }
        }
        if (app->pending_argb && need <= app->pending_cap) {
            memcpy(app->pending_argb, fb_argb, need);
            app->pending_w = width;
            app->pending_h = height;
            app->pending_pts_us = pts_us;
            app->has_pending_frame = 1;
            pthread_cond_signal(&app->enc_cv);
        }
    }
    pthread_mutex_unlock(&app->enc_mu);
}

static void on_wl_clipboard(void *userdata, const char *utf8_text, size_t len) {
    nex_app_t *app = (nex_app_t *)userdata;
    if (!app || !utf8_text || len == 0) return;
    ipc_send(app, NEX_IPC_CLIPBOARD_CHANGED, 0, NULL, 0, utf8_text, len);
}

static void on_wl_cursor(void *userdata, const char *shape, int visible) {
    nex_app_t *app = (nex_app_t *)userdata;
    if (!app) return;
    char s_esc[64], json[160];
    json_escape(shape ? shape : "default", s_esc, sizeof(s_esc));
    int n = snprintf(json, sizeof(json), "{\"shape\":\"%s\",\"visible\":%s}",
                     s_esc, visible ? "true" : "false");
    if (n > 0) ipc_send(app, NEX_IPC_CURSOR_SHAPE, 0, NULL, 0, json, (size_t)n);
}

static int codec_id_from_name(const char *s) {
    if (!s) return NEX_CODEC_H264;
    if (strcasecmp(s, "h265") == 0 || strcasecmp(s, "hevc") == 0) return NEX_CODEC_H265;
    if (strcasecmp(s, "av1") == 0) return NEX_CODEC_AV1;
    return NEX_CODEC_H264;
}

static const char *codec_name_from_id(int id) {
    switch (id) {
        case NEX_CODEC_H265: return "h265";
        case NEX_CODEC_AV1:  return "av1";
        default:             return "h264";
    }
}

/* ============================================================================
 * --probe and socket helpers
 * ========================================================================== */

static const char *host_arch_name(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "amd64";
#else
    return "unknown";
#endif
}

static int run_probe(void) {
    nex_gpu_probe_t gpu;
    nex_probe_gpu(&gpu);
    char rn_esc[256];
    json_escape(gpu.render_node, rn_esc, sizeof(rn_esc));

    printf("{"
           "\"version\":\"%s\","
           "\"platform\":\"linux\","
           "\"arch\":\"%s\","
           "\"backend\":\"linux_wayland\","
           "\"has_gpu\":%s,"
           "\"gpu_render_node\":\"%s\","
           "\"codecs\":["
             "{\"codec\":\"h264\",\"hardware\":%s,\"software\":true,\"hw_driver\":\"%s\"},"
             "{\"codec\":\"h265\",\"hardware\":%s,\"software\":true,\"hw_driver\":\"%s\"},"
             "{\"codec\":\"av1\",\"hardware\":%s,\"software\":true,\"hw_driver\":\"%s\"}"
           "],"
           "\"displays\":[{\"id\":\"virtual-0\",\"name\":\"Wayland Virtual Output\",\"width\":1280,\"height\":720,\"physical_width\":1280,\"physical_height\":720,\"scale_factor\":1,\"primary\":true}],"
           "\"permissions\":{\"screen_capture\":true,\"input_injection\":true,\"screen_recording\":true,\"accessibility\":true}"
           "}\n",
           NEX_DISPLAY_VERSION,
           host_arch_name(),
           gpu.has_gpu ? "true" : "false",
           rn_esc,
           (gpu.vaapi_h264 || gpu.nvenc_h264) ? "true" : "false",
           gpu.nvenc_h264 ? "nvenc" : (gpu.vaapi_h264 ? "vaapi" : "openh264"),
           (gpu.vaapi_h265 || gpu.nvenc_h265) ? "true" : "false",
           gpu.nvenc_h265 ? "nvenc" : (gpu.vaapi_h265 ? "vaapi" : "kvazaar"),
           (gpu.vaapi_av1 || gpu.nvenc_av1) ? "true" : "false",
           gpu.nvenc_av1 ? "nvenc" : (gpu.vaapi_av1 ? "vaapi" : "svt-av1"));
    return 0;
}

static int connect_unix_socket(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_tcp_socket(const char *hostport) {
    const char *colon = strrchr(hostport, ':');
    if (!colon || colon == hostport) return -1;
    char host[256];
    size_t hlen = (size_t)(colon - hostport);
    if (hlen >= sizeof(host)) return -1;
    memcpy(host, hostport, hlen);
    host[hlen] = '\0';
    const char *port = colon + 1;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return -1;
    int fd = -1;
    for (struct addrinfo *it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* ============================================================================
 * IPC command dispatch
 * ========================================================================== */

static int handle_ipc_frame(nex_app_t *app, uint8_t msg_type, const uint8_t *payload, uint32_t len, int *should_stop) {
    const char *js = (const char *)payload;
    switch (msg_type) {
        case NEX_IPC_INIT: {
            int64_t w = 1280, h = 720, fps = 30, br = 4000000;
            double dpr = 1.0;
            int enable_gpu = 1;
            char codec_str[32] = "h264";
            char tier_str[32] = "auto";
            char wl_sock[128] = "";

            json_get_int(js, len, "width", &w);
            json_get_int(js, len, "height", &h);
            json_get_int(js, len, "max_fps", &fps);
            json_get_int(js, len, "bitrate_bps", &br);
            json_get_double(js, len, "dpr", &dpr);
            json_get_bool(js, len, "enable_gpu", &enable_gpu);
            json_get_string(js, len, "codec", codec_str, sizeof(codec_str));
            json_get_string(js, len, "codec_tier", tier_str, sizeof(tier_str));
            json_get_string(js, len, "wayland_socket_name", wl_sock, sizeof(wl_sock));

            if (w <= 0) w = 1280;
            if (h <= 0) h = 720;
            if (fps <= 0) fps = 30;
            if (br <= 0) br = 4000000;
            int scale = dpr >= 1.5 ? (int)(dpr + 0.5) : 1;

            nex_gpu_probe_t gpu;
            nex_probe_gpu(&gpu);

            int prefer_hw = 1;
            if (strcasecmp(tier_str, "software") == 0 || !enable_gpu) prefer_hw = 0;

            int codec_id = codec_id_from_name(codec_str);
            char enc_name[64] = "openh264";
            int is_hw = 0;
            nex_encoder_t *enc = nex_encoder_create(codec_id, prefer_hw, (int)w, (int)h,
                                                    (int)fps, (uint32_t)br,
                                                    enc_name, sizeof(enc_name), &is_hw);
            if (!enc && codec_id != NEX_CODEC_H264) {
                codec_id = NEX_CODEC_H264;
                enc = nex_encoder_create(codec_id, prefer_hw, (int)w, (int)h,
                                         (int)fps, (uint32_t)br,
                                         enc_name, sizeof(enc_name), &is_hw);
            }
            if (!enc) {
                ipc_send_error(app, "encoder_init_failed", "Failed to initialize video encoder", 1);
                return -1;
            }

            nex_wl_config_t wcfg;
            memset(&wcfg, 0, sizeof(wcfg));
            wcfg.width = (int)w;
            wcfg.height = (int)h;
            wcfg.scale_factor = scale;
            wcfg.max_fps = (int)fps;
            wcfg.socket_name = wl_sock[0] ? wl_sock : NULL;
            wcfg.advertise_dmabuf = (enable_gpu && gpu.has_gpu) ? 1 : 0;
            wcfg.userdata = app;
            wcfg.on_frame = on_wl_frame;
            wcfg.on_clipboard = on_wl_clipboard;
            wcfg.on_cursor = on_wl_cursor;

            if (app->wl) nex_wl_server_destroy(app->wl);
            app->wl = nex_wl_server_create(&wcfg);
            if (!app->wl) {
                nex_encoder_destroy(enc);
                ipc_send_error(app, "wayland_init_failed", "Failed to create headless Wayland server", 1);
                return -1;
            }

            pthread_mutex_lock(&app->enc_mu);
            if (app->enc) nex_encoder_destroy(app->enc);
            app->enc = enc;
            app->codec_id = codec_id;
            app->width = (int)w;
            app->height = (int)h;
            app->scale_factor = scale;
            app->max_fps = (int)fps;
            app->bitrate_bps = (uint32_t)br;
            app->force_idr = 1;
            if (!app->enc_started) {
                app->enc_quit = 0;
                if (pthread_create(&app->enc_thread, NULL, encoder_worker, app) == 0) {
                    app->enc_started = 1;
                }
            }
            pthread_mutex_unlock(&app->enc_mu);

            /* Queue an immediate initial frame so stream clients receive an IDR right away */
            uint8_t *fb = NULL;
            int fw = 0, fh = 0;
            if (nex_wl_server_copy_fb(app->wl, &fb, &fw, &fh) == 0 && fb) {
                on_wl_frame(app, fb, fw, fh, monotonic_us());
                free(fb);
            }

            char sock_esc[256], xdg_esc[512], enc_esc[128], ready_json[2048];
            json_escape(nex_wl_server_socket_name(app->wl), sock_esc, sizeof(sock_esc));
            json_escape(nex_wl_server_runtime_dir(app->wl), xdg_esc, sizeof(xdg_esc));
            json_escape(enc_name, enc_esc, sizeof(enc_esc));

            int logical_w = (int)w / scale;
            int logical_h = (int)h / scale;
            int rn = snprintf(ready_json, sizeof(ready_json),
                              "{"
                              "\"version\":\"%s\","
                              "\"backend\":\"linux_wayland\","
                              "\"has_gpu\":%s,"
                              "\"codec\":\"%s\","
                              "\"codec_tier\":\"%s\","
                              "\"encoder_name\":\"%s\","
                              "\"logical_width\":%d,"
                              "\"logical_height\":%d,"
                              "\"physical_width\":%d,"
                              "\"physical_height\":%d,"
                              "\"scale_factor\":%d,"
                              "\"wayland_display\":\"%s\","
                              "\"xdg_runtime_dir\":\"%s\","
                              "\"displays\":[{\"id\":\"virtual-0\",\"name\":\"Wayland Virtual Output\",\"width\":%d,\"height\":%d,\"physical_width\":%d,\"physical_height\":%d,\"scale_factor\":%d,\"primary\":true}],"
                              "\"permissions\":{\"screen_capture\":true,\"input_injection\":true,\"screen_recording\":true,\"accessibility\":true}"
                              "}",
                              NEX_DISPLAY_VERSION,
                              gpu.has_gpu ? "true" : "false",
                              codec_name_from_id(codec_id),
                              is_hw ? "hardware" : "software",
                              enc_esc,
                              logical_w, logical_h,
                              (int)w, (int)h, scale,
                              sock_esc, xdg_esc,
                              logical_w, logical_h, (int)w, (int)h, scale);
            if (rn > 0) ipc_send(app, NEX_IPC_READY, 0, NULL, 0, ready_json, (size_t)rn);
            break;
        }

        case NEX_IPC_STOP:
            *should_stop = 1;
            break;

        case NEX_IPC_RESIZE: {
            int64_t w = app->width, h = app->height;
            double dpr = (double)app->scale_factor;
            json_get_int(js, len, "width", &w);
            json_get_int(js, len, "height", &h);
            json_get_double(js, len, "dpr", &dpr);
            if (w < 64) w = 64;
            if (h < 64) h = 64;
            if (w & 1) w++;
            if (h & 1) h++;
            int scale = dpr >= 1.5 ? (int)(dpr + 0.5) : 1;

            pthread_mutex_lock(&app->enc_mu);
            app->width = (int)w;
            app->height = (int)h;
            app->scale_factor = scale;
            app->force_idr = 1;
            if (app->enc) {
                nex_encoder_reconfigure(app->enc, (int)w, (int)h, app->max_fps, app->bitrate_bps);
            }
            pthread_mutex_unlock(&app->enc_mu);

            if (app->wl) {
                nex_wl_server_resize(app->wl, (int)w, (int)h, scale);
            }
            char gjson[256];
            int gn = snprintf(gjson, sizeof(gjson),
                              "{\"logical_width\":%d,\"logical_height\":%d,\"scale_factor\":%d}",
                              (int)w / scale, (int)h / scale, scale);
            if (gn > 0) ipc_send(app, NEX_IPC_GEOMETRY_CHANGED, 0, NULL, 0, gjson, (size_t)gn);
            break;
        }

        case NEX_IPC_SET_BITRATE:
            if (len >= 4) {
                uint32_t bps = get_u32_le(payload);
                pthread_mutex_lock(&app->enc_mu);
                app->bitrate_bps = bps;
                if (app->enc) nex_encoder_set_bitrate(app->enc, bps);
                pthread_mutex_unlock(&app->enc_mu);
            }
            break;

        case NEX_IPC_FORCE_IDR:
            pthread_mutex_lock(&app->enc_mu);
            app->force_idr = 1;
            pthread_cond_signal(&app->enc_cv);
            pthread_mutex_unlock(&app->enc_mu);
            break;

        case NEX_IPC_SET_FPS:
            if (len >= 2) {
                uint16_t fps = get_u16_le(payload);
                if (fps < 1) fps = 1;
                if (fps > 120) fps = 120;
                pthread_mutex_lock(&app->enc_mu);
                app->max_fps = (int)fps;
                if (app->enc) nex_encoder_set_fps(app->enc, (int)fps);
                pthread_mutex_unlock(&app->enc_mu);
                if (app->wl) nex_wl_server_set_fps(app->wl, (int)fps);
            }
            break;

        case NEX_IPC_PAUSE_STREAM:
            if (len >= 1) {
                pthread_mutex_lock(&app->enc_mu);
                app->paused = payload[0] ? 1 : 0;
                if (!app->paused) {
                    app->force_idr = 1;
                    pthread_cond_signal(&app->enc_cv);
                }
                pthread_mutex_unlock(&app->enc_mu);
            }
            break;

        case NEX_IPC_INPUT_MOUSE:
            if (app->wl && len >= 20) {
                uint8_t ev_type = payload[0];
                uint8_t btn = payload[1];
                uint16_t mods = get_u16_le(payload + 2);
                float xn = get_f32_le(payload + 4);
                float yn = get_f32_le(payload + 8);
                float dx = get_f32_le(payload + 12);
                float dy = get_f32_le(payload + 16);
                nex_wl_inject_mouse(app->wl, ev_type, btn, mods, xn, yn, dx, dy);
            }
            break;

        case NEX_IPC_INPUT_KEY:
            if (app->wl && len > 0) {
                char code[64] = "";
                int64_t mods = 0;
                int down = 0;
                json_get_string(js, len, "code", code, sizeof(code));
                json_get_int(js, len, "modifiers", &mods);
                json_get_bool(js, len, "down", &down);
                if (code[0]) {
                    nex_wl_inject_key(app->wl, code, (uint16_t)mods, down);
                }
            }
            break;

        case NEX_IPC_INPUT_TEXT:
            if (app->wl && len > 0) {
                nex_wl_inject_text(app->wl, js, len);
            }
            break;

        case NEX_IPC_CLIPBOARD_SET:
            if (app->wl) {
                nex_wl_set_clipboard(app->wl, js, len);
            }
            break;

        case NEX_IPC_SNAPSHOT_REQ: {
            int64_t req_id = 0, max_w = 0, max_h = 0;
            json_get_int(js, len, "req_id", &req_id);
            json_get_int(js, len, "max_width", &max_w);
            json_get_int(js, len, "max_height", &max_h);
            uint8_t *fb = NULL;
            int fw = 0, fh = 0;
            if (!app->wl || nex_wl_server_copy_fb(app->wl, &fb, &fw, &fh) != 0 || !fb) {
                ipc_send_error(app, "snapshot_failed", "No framebuffer available", 0);
                break;
            }
            int img_w = 0, img_h = 0;
            size_t png_len = 0;
            uint8_t *png = nex_encode_argb_to_png(fb, fw * 4, fw, fh,
                                                 (int)max_w, (int)max_h,
                                                 &img_w, &img_h, &png_len);
            free(fb);
            if (!png || png_len == 0) {
                nex_free_buf(png);
                ipc_send_error(app, "snapshot_encode_failed", "PNG encoding failed", 0);
                break;
            }
            uint8_t sh[16];
            int scale = app->scale_factor > 0 ? app->scale_factor : 1;
            put_u32_le(sh + 0, (uint32_t)req_id);
            put_u16_le(sh + 4, (uint16_t)(fw / scale));
            put_u16_le(sh + 6, (uint16_t)(fh / scale));
            put_u16_le(sh + 8, (uint16_t)img_w);
            put_u16_le(sh + 10, (uint16_t)img_h);
            put_f32_le(sh + 12, (float)scale);
            ipc_send(app, NEX_IPC_SNAPSHOT_RESP, 0, sh, sizeof(sh), png, png_len);
            nex_free_buf(png);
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

/* ============================================================================
 * Entrypoint
 * ========================================================================== */

int main(int argc, char **argv) {
    const char *ipc_socket = NULL;
    const char *ipc_tcp = NULL;
    int do_probe = 0;
    int show_version = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            show_version = 1;
        } else if (strcmp(argv[i], "--probe") == 0) {
            do_probe = 1;
        } else if (strcmp(argv[i], "--ipc-socket") == 0 && i + 1 < argc) {
            ipc_socket = argv[++i];
        } else if (strcmp(argv[i], "--ipc-tcp") == 0 && i + 1 < argc) {
            ipc_tcp = argv[++i];
        }
    }

    if (show_version) {
        printf("nex-display %s (linux_wayland)\n", NEX_DISPLAY_VERSION);
        return 0;
    }
    if (do_probe) {
        return run_probe();
    }

    if (!ipc_socket && !ipc_tcp) {
        fprintf(stderr, "Usage: nex-display [--probe | --version | --ipc-socket <path> | --ipc-tcp <host:port>]\n");
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int ipc_fd = ipc_socket ? connect_unix_socket(ipc_socket) : connect_tcp_socket(ipc_tcp);
    if (ipc_fd < 0) {
        fprintf(stderr, "nex-display: failed to connect IPC (%s)\n", ipc_socket ? ipc_socket : ipc_tcp);
        return 1;
    }

    nex_app_t app;
    memset(&app, 0, sizeof(app));
    app.ipc_fd = ipc_fd;
    app.scale_factor = 1;
    app.max_fps = 30;
    app.bitrate_bps = 4000000;
    pthread_mutex_init(&app.write_mu, NULL);
    pthread_mutex_init(&app.enc_mu, NULL);
    pthread_cond_init(&app.enc_cv, NULL);

    int should_stop = 0;
    while (!g_sig_stop && !should_stop) {
        struct pollfd fds[2];
        nfds_t nfds = 1;
        fds[0].fd = ipc_fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;

        int wl_fd = app.wl ? nex_wl_server_get_fd(app.wl) : -1;
        if (wl_fd >= 0) {
            fds[1].fd = wl_fd;
            fds[1].events = POLLIN;
            fds[1].revents = 0;
            nfds = 2;
        }

        int timeout_ms = app.wl ? 16 : 250;
        int pr = poll(fds, nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (!(fds[0].revents & POLLIN)) break;
        }

        if (fds[0].revents & POLLIN) {
            uint8_t hdr[8];
            if (read_exact(ipc_fd, hdr, sizeof(hdr)) != 0) break;
            uint32_t plen = get_u32_le(hdr + 0);
            uint8_t ver = hdr[4];
            uint8_t mtype = hdr[5];
            if (ver != NEX_DISPLAY_IPC_VERSION || plen > NEX_DISPLAY_IPC_MAX_PAYLOAD_LEN) break;

            uint8_t *payload = NULL;
            if (plen > 0) {
                payload = (uint8_t *)malloc(plen + 1);
                if (!payload) break;
                if (read_exact(ipc_fd, payload, plen) != 0) {
                    free(payload);
                    break;
                }
                payload[plen] = '\0';
            }
            int rc = handle_ipc_frame(&app, mtype, payload, plen, &should_stop);
            free(payload);
            if (rc != 0) break;
        }

        if (app.wl) {
            if (nex_wl_server_dispatch(app.wl, 0) < 0) break;
        }
    }

    pthread_mutex_lock(&app.enc_mu);
    app.enc_quit = 1;
    pthread_cond_broadcast(&app.enc_cv);
    pthread_mutex_unlock(&app.enc_mu);
    if (app.enc_started) {
        pthread_join(app.enc_thread, NULL);
    }

    pthread_mutex_lock(&app.enc_mu);
    if (app.enc) {
        nex_encoder_destroy(app.enc);
        app.enc = NULL;
    }
    free(app.pending_argb);
    app.pending_argb = NULL;
    pthread_mutex_unlock(&app.enc_mu);

    if (app.wl) {
        nex_wl_server_destroy(app.wl);
        app.wl = NULL;
    }

    close(ipc_fd);
    pthread_cond_destroy(&app.enc_cv);
    pthread_mutex_destroy(&app.enc_mu);
    pthread_mutex_destroy(&app.write_mu);
    return 0;
}
