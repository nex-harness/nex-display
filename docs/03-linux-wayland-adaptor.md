# 03. Linux Headless Wayland Adaptor Specification (Zig + `libwayland-server`)

- **Status**: Draft / Approved Architecture
- **Updated**: 2026-12-08
- **Target Artifacts**: `nex-display-linux-amd64`, `nex-display-linux-arm64`

---

## 1. Design Rationale

Headless Linux servers and containers lack physical displays, desktop environments (GNOME/KDE), and often GPUs. Traditional workarounds each fail at least one requirement:
- `chrome-headless-shell` / CDP Screencast cannot render Chrome's full UI shell (`chrome://settings`, address bar, extension popups, DevTools) and streams uncompressed MJPEG.
- `Xvfb` has heavy external X11/xkbcomp runtime dependencies and poor dynamic resize support.
- `wlroots` / `libweston` carry complex compositor build trees or dynamic plugin loaders.

`nex-display-linux` solves this cleanly by implementing a **purpose-built headless Wayland compositor in Zig directly on top of bare `libwayland-server`**. Chromium (launched in regular headed mode with `--ozone-platform=wayland`) and any standard Linux GUI application believe they are rendering to a real Wayland desktop, while every frame is captured in-memory (or zero-copy via `DMA-BUF`) and encoded straight into H.264 / H.265 / AV1.

---

## 2. Build Chain & Dependency Contract

- **Language & Build System**: Pinned **Zig** version (managed via `build.zig` + `build.zig.zon`; zero CMake/Meson required on build hosts).
- **Cross-Compilation Targets**:
  - `x86_64-linux-gnu.2.28`
  - `aarch64-linux-gnu.2.28`
- **Statically Linked C/C++ Libraries (All BSD / MIT)**:
  1. `libwayland-server.a` + `libffi.a` — Wayland wire protocol server.
  2. `libyuv.a` — SIMD-accelerated `ARGB8888/XRGB8888 → I420/NV12` & scaling (AVX2 / SSE4 / NEON).
  3. `libopenh264.a` — H.264 software encoder (BSD-2-Clause; Zig bundles static `libc++` cleanly).
  4. `libkvazaar.a` — H.265 / HEVC pure-C99 software encoder (BSD-3-Clause).
  5. `libSvtAv1Enc.a` — AV1 pure-C software encoder with Screen Content Coding (BSD-3-Clause).
  6. Minimal PNG encoder (e.g. `fpng` / `lodepng` / `stb_image_write`, MIT/BSD) for lossless `SNAPSHOT_PNG`.
- **Dynamic Linkage Verification Gate (CI)**:
  - `readelf -d nex-display-linux-*` MUST list ONLY standard system libraries (`libc.so.6`, `libm.so.6`, `libdl.so.2`, `libpthread.so.0` on older glibc) with every `GLIBC_*` symbol version `<= 2.28`.
  - Zero runtime dependency on `libwayland-server.so`, `libxkbcommon.so`, `/usr/share/X11/xkb`, `libva.so`, or `libstdc++.so`.

---

## 3. Minimal Wayland Protocol Set

Only the exact protocols needed to run modern Chromium, Electron, GTK, and Qt applications cleanly are implemented (generated from official XML definitions via `zig-wayland` or `wayland-scanner`):

| Protocol | Interfaces | Purpose & Chromium-Specific Rules |
| :--- | :--- | :--- |
| **Core** | `wl_compositor`, `wl_surface`, `wl_region`, `wl_subcompositor`, `wl_subsurface` | Surface tree, double-buffered state (`attach` → `damage_buffer` → `frame` → `commit`), Z-order subsurface compositing |
| **Shared Memory** | `wl_shm`, `wl_shm_pool`, `wl_buffer` | CPU pixel buffer sharing (`WL_SHM_FORMAT_ARGB8888`, `WL_SHM_FORMAT_XRGB8888`) |
| **Output** | `wl_output` (v4) | Advertises virtual monitor geometry, scale factor (`dpr`), and refresh rate |
| **XDG Shell** | `xdg_wm_base`, `xdg_surface`, `xdg_toplevel`, `xdg_popup`, `xdg_positioner` | Fullscreen/maximized toplevel sizing; Chromium requires initial `xdg_toplevel.configure(w, h, [ACTIVATED, MAXIMIZED])` + `xdg_surface.configure(serial)` before its first frame commit. Clicking outside an active `xdg_popup` MUST emit `xdg_popup.popup_done` |
| **Input Seat** | `wl_seat` (v7), `wl_pointer`, `wl_keyboard` | Mouse hit-testing (topmost popup → toplevel, surface-local coordinates), scroll axis, key events. Keymap is a **built-in static US XKB keymap string** delivered via `memfd_create` (eliminating `libxkbcommon` and `/usr/share/X11/xkb`) |
| **Clipboard** | `wl_data_device_manager`, `wl_data_device`, `wl_data_source`, `wl_data_offer` | Bidirectional `text/plain;charset=utf-8` copy/paste between remote Web client and Chromium |
| **IME / Unicode** | `zwp_text_input_manager_v3`, `zwp_text_input_v3` | Direct UTF-8 string commit (`commit_string` + `done`) from remote client IME—supports CJK/emoji without installing `fcitx`/`ibus` on the headless host |
| **GPU Zero-Copy** *(Phase 3)* | `zwp_linux_dmabuf_v1` (v4) + `wp_linux_drm_syncobj_v1` | Receives GPU `DMA-BUF` fds (`SCM_RIGHTS`) from Chromium rendered against `/dev/dri/renderD128` for zero-copy GPU color conversion & hardware encoding |

---

## 4. Event Loop, Rendering & Threading Model

```text
Main Thread (wl_event_loop / epoll)
  ├── Wayland client socket fd (Chromium / GUI apps)
  ├── IPC socket fd (nex-runner control & input)
  ├── Frame pacing timerfd (capped at max_fps, disarmed when idle!)
  └── On dirty commit + pacing tick:
        ├── Composite surface tree (toplevel → subsurfaces → popups) into fb_argb
        ├── Signal wl_surface.frame callbacks immediately (natural backpressure)
        ├── Service pending SNAPSHOT_REQ directly from fb_argb (lossless)
        └── Swap latest frame into single-slot lock-free/mutex mailbox -> wake Encoder Thread

Encoder Worker Thread
  ├── Waits on mailbox (always encodes latest frame; drops superseded intermediate frames)
  ├── Processes FORCE_IDR / SET_BITRATE / RESIZE inline before next encode
  ├── Converts ARGB -> I420/NV12 via libyuv (CPU path) or VA-API VPP / CUDA (GPU path)
  ├── Encodes via active backend (OpenH264 / kvazaar / SVT-AV1 / VA-API / NVENC)
  └── Writes VIDEO_AU frame to IPC socket (synchronized write mutex)
```

### Idle Power / CPU Behavior
- When no surface commits a `damage_buffer`, the pacing `timerfd` remains disarmed and the Encoder Worker sleeps.
- Result: **~0% CPU usage** while the browser page or desktop is static.

---

## 5. Multi-Codec Encoder Abstraction (`encode/encoder.zig`)

All CPU and GPU encoders conform to one Zig interface:

```zig
pub const Encoder = struct {
    ptr: *anyopaque,
    vtable: *const VTable,

    pub const VTable = struct {
        encode: *const fn (ptr: *anyopaque, frame: *const VideoFrame, force_idr: bool, out: *AuBuffer) anyerror!void,
        reconfigure: *const fn (ptr: *anyopaque, width: u32, height: u32, bitrate_bps: u32, max_fps: u16) anyerror!void,
        setBitrate: *const fn (ptr: *anyopaque, bitrate_bps: u32) anyerror!void,
        deinit: *const fn (ptr: *anyopaque) void,
    };
};
```

### 5.1 CPU Software Encoder Presets

| Codec | Library | Low-Latency Configuration |
| :--- | :--- | :--- |
| **H.264** | `OpenH264` | `CAMERA_VIDEO_REAL_TIME` or `SCREEN_CONTENT_REAL_TIME`, `iComplexityMode = LOW_COMPLEXITY`, `bEnableFrameSkip = false`, `iRCMode = RC_BITRATE_MODE`, in-band SPS/PPS on IDR |
| **H.265** | `kvazaar` | `preset = ultrafast`, `gop = 0` (low-delay P), `owf = 0`, `wpp = 1`, `period = 0` (IDR on demand), `rc_algorithm = lambda` |
| **AV1** | `SVT-AV1` | `enc_mode = 10..12`, `pred_struct = 1` (low-delay), `screen_content_mode = 2` (SCC enabled for crisp UI/code text), `rate_control_mode = 2` (CBR) |

### 5.2 GPU Hardware Encoder Path (Phase 3, Runtime `dlopen`)

Using `std.DynLib.open`, `nex-display-linux` probes host libraries at runtime without failing startup if absent:

1. **Intel / AMD (VA-API)**:
   - Open `/dev/dri/renderD128` (or first accessible `renderD*`), `dlopen("libva.so.2")` + `dlopen("libva-drm.so.2")`.
   - Import incoming `DMA-BUF` fd via `vaCreateSurfaces` (`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`).
   - Run VA-API VPP (`VAProcPipelineParameterBuffer`) to convert `ARGB/XRGB → NV12` inside VRAM.
   - Encode via `VAEntrypointEncSliceLP` (low-power) / `VAEntrypointEncSlice` for H.264 / HEVC / AV1.
2. **NVIDIA (NVENC)**:
   - `dlopen("libnvidia-encode.so.1")` + `libEGL.so.1` + `libcuda.so.1`.
   - Import `DMA-BUF` → `EGLImage` → `cuGraphicsEGLRegisterImage` → NVENC low-latency preset (`NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, `P1`/`P2`).
3. **Graceful Fallback**:
   - Any missing driver, unsupported codec profile, or container without `/dev/dri` silently falls back to the static CPU encoder and advertises `wl_shm` only (signaling `nex-runner` to launch Chromium with `--disable-gpu`).

---

## 6. Chromium Launch Contract on Headless Linux

When `nex-runner` starts a Browser Use session backed by `nex-display-linux`:

1. `nex-runner` launches `nex-display-linux`, sends `INIT { target_kind: "virtual_wayland", ... }`, and receives `READY { wayland_display, runtime_dir, codec_tier }`.
2. `nex-runner` spawns standard full Chromium (not `chrome-headless-shell`) with:
   - Environment: `WAYLAND_DISPLAY=<wayland_display>`, `XDG_RUNTIME_DIR=<runtime_dir>`
   - Flags:
     - `--ozone-platform=wayland`
     - `--remote-debugging-port=0` (retains fast CDP DOM snapshot & semantic Ref automation)
     - `--user-data-dir=<profile_dir>`
     - `--no-first-run --no-default-browser-check`
     - `--disable-gpu` (added **only** when `READY.codec_tier == "software"` / no render node)
     - `--disable-dev-shm-usage`
3. Chromium opens its full browser window inside `nex-display-linux`, immediately streaming at 30–60fps over WebRTC while the Agent continues controlling pages via CDP.

---

## 7. Verification Criteria

- **Phase 2 Exit Gate**:
  1. `readelf -d` confirms zero third-party `.so` dependencies and max symbol version `<= GLIBC_2.28` on both `amd64` and `arm64`.
  2. Inside a clean `debian:bookworm-slim` / `ubuntu:20.04` container with no X11/Wayland packages installed, `nex-display-linux` starts, Chromium connects over `WAYLAND_DISPLAY`, renders `chrome://settings` and normal pages, handles mouse/wheel/keyboard/CJK text commit/popup menus/dynamic resize, and streams Annex-B H.264, H.265, and AV1 frames verified by `ffprobe` / WebRTC receiver.
  3. Idle CPU usage drops below `1%` within `500ms` after page activity stops.
  4. `FORCE_IDR` yields a decodable IDR frame within `< 33ms`.
