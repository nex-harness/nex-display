# 02. Local Binary IPC Protocol Specification

- **Status**: Draft / Protocol v1
- **Updated**: 2026-12-08

---

## 1. Overview & Transport

`nex-display` is spawned as a child process by `nex-runner` (or another host process). To keep latency minimal and avoid cross-process serialization overhead for video frames, both sides exchange length-prefixed binary frames over a full-duplex byte stream.

### Launch CLI Contract

```text
nex-display --ipc-socket <path>        # Linux / macOS: Unix domain socket (mode 0600)
nex-display --ipc-pipe <name>          # Windows: Named pipe (\\.\pipe\nex-display-<id>)
nex-display --ipc-stdio                # Optional: framed binary over stdin/stdout (logs on stderr)
nex-display --probe                    # One-shot JSON capability probe on stdout, then exit 0
```

- All diagnostic logs MUST go to `stderr` (structured single-line logs) and NEVER corrupt the binary IPC stream.
- When `--ipc-socket` or `--ipc-pipe` is used, `nex-runner` creates the listener first and passes the path to `nex-display`, ensuring zero race conditions and user-only ACLs.

---

## 2. Wire Framing

Every message uses a fixed **8-byte little-endian header** followed by `payload_len` bytes:

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        payload_len (u32 LE)                   |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  version (u8) | msg_type (u8) |          flags (u16 LE)       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       payload bytes ...                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- `version`: Protocol version, currently `0x01`.
- `msg_type`: Opcode identifying the frame (see Section 3).
- `flags`: Bitmask (codec/keyframe hints on `VIDEO_AU`, `0` otherwise).
- `payload_len`: Maximum allowed frame size is `32 MiB` (accommodates lossless 4K PNG snapshots).
- **Encoding rule**: Control messages use compact UTF-8 JSON payloads for easy extensibility and debugging; high-frequency data-plane frames (`VIDEO_AU`, `SNAPSHOT_RESP`, `INPUT_MOUSE`) use packed binary layouts to avoid JSON/Base64 overhead.

---

## 3. Message Type Registry

### 3.1 Runner → Adaptor (`0x01` – `0x3F`)

| Opcode | Name | Payload Format | Description |
| :--- | :--- | :--- | :--- |
| `0x01` | `INIT` | JSON | Start display session (target kind, display/window ID, initial geometry, codec, fps, bitrate) |
| `0x02` | `STOP` | Empty | Gracefully stop capture/compositor and exit |
| `0x03` | `RESIZE` | JSON | Dynamically update virtual display / output target dimensions (`width`, `height`, `dpr`) |
| `0x04` | `SET_BITRATE` | Binary (`u32 bps`) | Smoothly adjust encoder target bitrate in bits per second |
| `0x05` | `FORCE_IDR` | Empty | Request an immediate keyframe (IDR + in-band SPS/PPS/VPS/SeqHdr) on next encoded frame |
| `0x06` | `SET_FPS` | Binary (`u16 fps`) | Update max encoding frame rate cap |
| `0x07` | `PAUSE_STREAM` | Binary (`u8 paused`) | Pause (`1`) or resume (`0`) video encoding while keeping virtual display / desktop session alive |
| `0x10` | `INPUT_MOUSE` | Packed Binary (20B) | Mouse move / press / release / wheel event |
| `0x11` | `INPUT_KEY` | JSON | Keyboard key down/up (`code`, `key`, `modifiers`, `down`) |
| `0x12` | `INPUT_TEXT` | UTF-8 Bytes | Direct Unicode / IME committed text string |
| `0x13` | `CLIPBOARD_SET` | UTF-8 Bytes | Write UTF-8 text to remote/virtual clipboard |
| `0x20` | `SNAPSHOT_REQ` | JSON | Request lossless PNG screenshot (`req_id`, optional `max_width`, `max_height`) |
| `0x30` | `PING` | Binary (`u64 ts_ns`) | Health check / IPC latency probe |

### 3.2 Adaptor → Runner (`0x81` – `0xBF`)

| Opcode | Name | Payload Format | Description |
| :--- | :--- | :--- | :--- |
| `0x81` | `READY` | JSON | Session ready: reports `wayland_display` (Linux), active geometry, selected codec, capabilities |
| `0x82` | `ERROR` | JSON | Structured error (`code`, `message`, `fatal`) |
| `0x83` | `GEOMETRY_CHANGED` | JSON | Emitted when physical/virtual display resolution or scale factor changes |
| `0x90` | `VIDEO_AU` | Packed Binary | Encoded video Access Unit (H.264 / H.265 / AV1) |
| `0x91` | `CURSOR_SHAPE` | JSON | Cursor icon change (`shape`: `"default"\|"pointer"\|"text"\|"grab"\|"ew-resize"\|...`, `visible`) |
| `0x92` | `CLIPBOARD_CHANGED` | UTF-8 Bytes | Emitted when guest/host application writes text to clipboard |
| `0xA0` | `SNAPSHOT_RESP` | Packed Binary | Lossless PNG screenshot response correlated by `req_id` |
| `0xB0` | `PONG` | Binary (`u64 ts_ns`) | Echo of `PING` timestamp |

---

## 4. Detailed Message Schemas

### 4.1 `INIT` (`0x01`, Runner → Adaptor, JSON)

```json
{
  "target_kind": "desktop",
  "display_id": "",
  "window_id": 0,
  "width": 1280,
  "height": 720,
  "dpr": 1.0,
  "codec": "h264",
  "codec_tier": "auto",
  "max_fps": 30,
  "bitrate_bps": 3000000,
  "wayland_socket_name": "nex-wl-sess123",
  "enable_gpu": true
}
```

- `target_kind`: `"desktop"` (macOS/Windows physical screen or Linux virtual Wayland desktop), `"window"` (macOS/Windows single window capture), or `"virtual_wayland"` (Linux headless compositor for Chromium / GUI app).
- `codec`: `"h264"`, `"h265"`, or `"av1"` (already negotiated via WebRTC SDP by `nex-runner`, or initial preference).
- `codec_tier`: `"auto"` (hardware preferred, software fallback), `"hardware"`, or `"software"`.

### 4.2 `READY` (`0x81`, Adaptor → Runner, JSON)

```json
{
  "backend": "linux_wayland",
  "wayland_display": "nex-wl-sess123",
  "runtime_dir": "/run/user/1000",
  "codec": "h264",
  "codec_tier": "hardware",
  "encoder_name": "vaapi_h264",
  "logical_width": 1280,
  "logical_height": 720,
  "physical_width": 1280,
  "physical_height": 720,
  "scale_factor": 1.0,
  "permissions": {
    "screen_capture": true,
    "input_injection": true
  }
}
```

### 4.3 `VIDEO_AU` (`0x90`, Adaptor → Runner, Packed Binary)

Header `flags` bitmask:
- Bits `0..2` (`codec_id`): `1 = H.264 (Annex-B)`, `2 = H.265/HEVC (Annex-B)`, `3 = AV1 (OBU)`
- Bit `3` (`0x0008`): `1` if Access Unit is a **Keyframe (IDR / Random Access Point)**
- Bit `4` (`0x0010`): `1` if produced by **hardware encoder**

Payload layout:

```text
Offset  Size  Type     Field
------  ----  -------  -------------------------------------------
0       8     u64 LE   pts_us (monotonic capture timestamp in µs)
8       4     u32 LE   duration_us (frame duration hint, or 0)
12      2     u16 LE   coded_width
14      2     u16 LE   coded_height
16      N     bytes    Raw encoded bitstream (Annex-B / OBU)
```

`nex-runner` reads `pts_us`, `codec_id`, and the raw bitstream directly into `pion/webrtc`'s `TrackLocalStaticSample.WriteSample(media.Sample{Data, Duration})` with zero intermediate re-encoding.

### 4.4 `INPUT_MOUSE` (`0x10`, Runner → Adaptor, Packed Binary — 20 bytes)

```text
Offset  Size  Type     Field
------  ----  -------  -------------------------------------------
0       1     u8       event_type: 1=move, 2=down, 3=up, 4=wheel
1       1     u8       button: 0=none, 1=left, 2=middle, 3=right, 4=back, 5=forward
2       2     u16 LE   modifiers: bit0=Shift, bit1=Ctrl, bit2=Alt, bit3=Meta
4       4     f32 LE   x_norm (0.0 .. 1.0 across logical display width)
8       4     f32 LE   y_norm (0.0 .. 1.0 across logical display height)
12      4     f32 LE   delta_x (wheel horizontal delta in logical px, or 0)
16      4     f32 LE   delta_y (wheel vertical delta in logical px, or 0)
```

Using normalized coordinates `(x_norm, y_norm)` guarantees pixel-accurate targeting across dynamic resize and HiDPI scale changes without client/server race conditions.

### 4.5 `SNAPSHOT_RESP` (`0xA0`, Adaptor → Runner, Packed Binary)

```text
Offset  Size  Type     Field
------  ----  -------  -------------------------------------------
0       4     u32 LE   req_id (matches SNAPSHOT_REQ.req_id)
4       2     u16 LE   logical_width
6       2     u16 LE   logical_height
8       2     u16 LE   image_width (actual PNG pixel width)
10      2     u16 LE   image_height (actual PNG pixel height)
12      4     f32 LE   scale_factor
16      N     bytes    Raw PNG file bytes
```

### 4.6 `--probe` One-Shot JSON Output

Running `nex-display --probe` outputs a single JSON object to stdout and exits `0` without starting any stream:

```json
{
  "version": "0.1.0",
  "platform": "linux",
  "arch": "amd64",
  "backend": "linux_wayland",
  "has_gpu": true,
  "gpu_render_node": "/dev/dri/renderD128",
  "codecs": [
    { "codec": "h264", "hardware": true,  "software": true,  "hw_driver": "vaapi" },
    { "codec": "h265", "hardware": true,  "software": true,  "hw_driver": "vaapi" },
    { "codec": "av1",  "hardware": false, "software": true,  "hw_driver": "" }
  ],
  "displays": [],
  "permissions": {
    "screen_capture": true,
    "input_injection": true
  }
}
```

---

## 5. Error Codes (`ERROR` `0x82`)

| Code | Fatal? | Meaning |
| :--- | :--- | :--- |
| `permission_denied` | Yes | macOS Screen Recording / Accessibility or Linux render node permission denied |
| `target_not_found` | Yes | Requested `display_id` or `window_id` does not exist or closed |
| `encoder_init_failed` | No/Yes | Selected hardware encoder failed (Adaptor auto-falls back if `codec_tier == "auto"`) |
| `invalid_frame` | No | Malformed IPC payload or unsupported opcode |
| `internal_error` | Yes | Unrecoverable OS or compositor failure |
