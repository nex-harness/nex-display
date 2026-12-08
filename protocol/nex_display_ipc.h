#ifndef NEX_DISPLAY_IPC_H
#define NEX_DISPLAY_IPC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol version */
#define NEX_DISPLAY_IPC_VERSION         0x01u
#define NEX_DISPLAY_IPC_MAX_PAYLOAD_LEN (32u * 1024u * 1024u) /* 32 MiB */

/* Runner -> Adaptor message types (0x01 - 0x3F) */
enum nex_ipc_in_type {
    NEX_IPC_INIT         = 0x01, /* JSON */
    NEX_IPC_STOP         = 0x02, /* empty */
    NEX_IPC_RESIZE       = 0x03, /* JSON */
    NEX_IPC_SET_BITRATE  = 0x04, /* u32 LE bps */
    NEX_IPC_FORCE_IDR    = 0x05, /* empty */
    NEX_IPC_SET_FPS      = 0x06, /* u16 LE fps */
    NEX_IPC_PAUSE_STREAM = 0x07, /* u8 paused (0/1) */

    NEX_IPC_INPUT_MOUSE  = 0x10, /* struct nex_ipc_mouse_event (20 bytes) */
    NEX_IPC_INPUT_KEY    = 0x11, /* JSON */
    NEX_IPC_INPUT_TEXT   = 0x12, /* UTF-8 bytes */
    NEX_IPC_CLIPBOARD_SET = 0x13, /* UTF-8 bytes */

    NEX_IPC_SNAPSHOT_REQ = 0x20, /* JSON */
    NEX_IPC_PING         = 0x30  /* u64 LE timestamp_ns */
};

/* Adaptor -> Runner message types (0x81 - 0xBF) */
enum nex_ipc_out_type {
    NEX_IPC_READY             = 0x81, /* JSON */
    NEX_IPC_ERROR             = 0x82, /* JSON */
    NEX_IPC_GEOMETRY_CHANGED  = 0x83, /* JSON */

    NEX_IPC_VIDEO_AU          = 0x90, /* struct nex_ipc_video_au_header + raw bitstream */
    NEX_IPC_CURSOR_SHAPE      = 0x91, /* JSON */
    NEX_IPC_CLIPBOARD_CHANGED = 0x92, /* UTF-8 bytes */

    NEX_IPC_SNAPSHOT_RESP     = 0xA0, /* struct nex_ipc_snapshot_header + PNG bytes */
    NEX_IPC_PONG              = 0xB0  /* u64 LE timestamp_ns */
};

/* VIDEO_AU header flags */
#define NEX_VIDEO_CODEC_MASK 0x0007u
#define NEX_VIDEO_CODEC_H264 0x0001u
#define NEX_VIDEO_CODEC_H265 0x0002u
#define NEX_VIDEO_CODEC_AV1  0x0003u
#define NEX_VIDEO_FLAG_IDR   0x0008u
#define NEX_VIDEO_FLAG_HW    0x0010u

/* Mouse event types & buttons */
enum nex_mouse_event_type {
    NEX_MOUSE_MOVE  = 1,
    NEX_MOUSE_DOWN  = 2,
    NEX_MOUSE_UP    = 3,
    NEX_MOUSE_WHEEL = 4
};

enum nex_mouse_button {
    NEX_MOUSE_BTN_NONE    = 0,
    NEX_MOUSE_BTN_LEFT    = 1,
    NEX_MOUSE_BTN_MIDDLE  = 2,
    NEX_MOUSE_BTN_RIGHT   = 3,
    NEX_MOUSE_BTN_BACK    = 4,
    NEX_MOUSE_BTN_FORWARD = 5
};

/* Modifier bitmask */
#define NEX_MOD_SHIFT (1u << 0)
#define NEX_MOD_CTRL  (1u << 1)
#define NEX_MOD_ALT   (1u << 2)
#define NEX_MOD_META  (1u << 3)

/* Wire header (8 bytes, little-endian) */
struct nex_ipc_header {
    uint32_t payload_len;
    uint8_t  version;
    uint8_t  msg_type;
    uint16_t flags;
};

/* INPUT_MOUSE payload (20 bytes, little-endian) */
struct nex_ipc_mouse_event {
    uint8_t  event_type;
    uint8_t  button;
    uint16_t modifiers;
    float    x_norm;
    float    y_norm;
    float    delta_x;
    float    delta_y;
};

/* VIDEO_AU fixed prefix (16 bytes, little-endian), followed by raw bitstream */
struct nex_ipc_video_au_header {
    uint64_t pts_us;
    uint32_t duration_us;
    uint16_t coded_width;
    uint16_t coded_height;
};

/* SNAPSHOT_RESP fixed prefix (16 bytes, little-endian), followed by PNG bytes */
struct nex_ipc_snapshot_header {
    uint32_t req_id;
    uint16_t logical_width;
    uint16_t logical_height;
    uint16_t image_width;
    uint16_t image_height;
    float    scale_factor;
};

#ifdef __cplusplus
}
#endif

#endif /* NEX_DISPLAY_IPC_H */
