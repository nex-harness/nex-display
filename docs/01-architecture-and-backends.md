# 01. Architecture & Platform Backends

- **Status**: Draft / Approved Architecture
- **Updated**: 2026-12-08
- **Related**:
  - [02-ipc-protocol.md](./02-ipc-protocol.md)
  - [03-linux-wayland-adaptor.md](./03-linux-wayland-adaptor.md)
  - [Nex-v3 WebRTC Display & Computer Use Spec](https://github.com/nex-harness/Nex/blob/main/docs/19-webrtc-display-and-computer-use-spec.md)

---

## 1. Goals & Hard Constraints

`nex-display` is a dedicated, single-binary-per-platform native display adaptor sidecar. It owns everything that requires OS graphics APIs, video encoders, or native input injection, while delegating WebRTC transport (`pion/webrtc`), signaling, permissions, and Agent orchestration to `nex-runner` (`CGO_ENABLED=0`).

### Hard Constraints

1. **Zero 3rd-party Runtime `.so` / `.dll` / `.dylib` Dependencies**:
   - Every bundled third-party library (`libwayland-server`, `libffi`, `libyuv`, `OpenH264`, `kvazaar`, `SVT-AV1`) MUST be statically linked.
   - Linux binaries target **`glibc 2.28`** baseline (`x86_64-linux-gnu.2.28`, `aarch64-linux-gnu.2.28`) via Zig, allowing both universal distro compatibility (Ubuntu 20.04+, Debian 10+, RHEL 8+, Arch, Fedora) and runtime `dlopen` of host GPU drivers.
2. **Permissive Licenses Only (No GPL)**:
   - H.264: `OpenH264` (BSD-2-Clause)
   - H.265 / HEVC: `kvazaar` (BSD-3-Clause, pure C99)
   - AV1: `SVT-AV1` (BSD-3-Clause, pure C)
   - Pixel conversion: `libyuv` (BSD-3-Clause)
3. **In-Process Encoding for WebRTC Feedback Loops**:
   - Encoders run inside `nex-display` (never spawning an `ffmpeg` CLI subprocess for primary streaming) so `FORCE_IDR`, `SET_BITRATE`, `RESIZE`, and VFR dirty-region encoding respond within a single frame without pipeline restart.
4. **Crash & Process Isolation**:
   - GPU driver crashes or codec faults only terminate the `nex-display` process; `nex-runner` detects EOF on IPC, notifies the user, and restarts cleanly without dropping Agent sessions or PTYs.
5. **Local-Only Security Surface**:
   - `nex-display` NEVER binds any TCP/UDP listening port. It communicates strictly over a parent-provided stdio pipe or user-private Unix Domain Socket (`0600`) / Windows Named Pipe (current-user ACL).

---

## 2. Repository Layout (Planned)

```text
nex-display/
├── README.md
├── docs/
│   ├── 01-architecture-and-backends.md
│   ├── 02-ipc-protocol.md
│   └── 03-linux-wayland-adaptor.md
├── protocol/
│   └── nex_display_ipc.h          # Canonical wire constants shared across Zig / Swift / C / Go
├── linux/                         # Zig project (glibc 2.28 + static C codecs + bare libwayland-server)
│   ├── build.zig
│   ├── build.zig.zon
│   └── src/
│       ├── main.zig
│       ├── ipc.zig
│       ├── wayland/               # Compositor, xdg-shell, shm, dmabuf, seat, data_device, text_input
│       ├── render/                # Dirty-region compositor + libyuv ARGB->I420/NV12
│       └── encode/                # OpenH264, kvazaar, SVT-AV1, dlopen VA-API, dlopen NVENC
├── darwin/                        # Swift Package (ScreenCaptureKit + VideoToolbox + CGEvent)
│   ├── Package.swift
│   └── Sources/NexDisplayDarwin/
│       ├── main.swift
│       ├── IPCChannel.swift
│       ├── CaptureEngine.swift    # SCStream display & window capture
│       ├── VideoEncoder.swift     # VTCompressionSession (H.264 / HEVC, zero-latency, PLI)
│       └── InputInjector.swift    # CGEvent mouse/wheel/keyboard + Unicode + NSPasteboard
└── windows/                       # Native Windows backend (WGC/DXGI + MediaFoundation + SendInput)
    └── ...
```

---

## 3. Unified Core Pipeline

Every platform backend implements the same internal state machine behind the binary IPC boundary ([02-ipc-protocol.md](./02-ipc-protocol.md)):

```text
                  ┌────────────────────────────────────────┐
   IPC Control ──►│ Session Controller (single event loop) │
   (INIT, RESIZE, │  • Manages active capture/compositor   │
    BITRATE, IDR, │  • Dispatches INPUT / CLIPBOARD        │
    INPUT, SNAP)  │  • Services lossless SNAPSHOT_PNG      │
                  └───────────────────┬────────────────────┘
                                      │
          ┌───────────────────────────┴───────────────────────────┐
          ▼                                                       ▼
┌──────────────────────┐                               ┌──────────────────────┐
│ Frame Source         │  Latest-frame double buffer   │ Encoder Worker       │
│ • Linux: Wayland fb  │ ─────────────────────────────►│ • VFR (skip clean)   │
│   or DMA-BUF surface │  (drop stale frame on back-   │ • Zero B-frames      │
│ • macOS: SCStream    │   pressure; never stall UI)   │ • Instant IDR / CBR  │
│ • Win: WGC / DXGI    │                               │ • Outputs VIDEO_AU   │
└──────────────────────┘                               └──────────┬───────────┘
                                                                  │
                                                                  ▼
                                                         IPC VIDEO_AU Frame
                                                         (to nex-runner pion)
```

### Common Encoding Requirements Across All Backends

- **Zero-Latency Profile**: B-frames strictly disabled (`max_b_frames = 0`), lookahead disabled (`rc_lookahead = 0`), single-frame output latency.
- **Bitstream Framing**:
  - H.264: Annex-B (`0x00 0x00 0x00 0x01` start codes). SPS + PPS MUST be prepended to every IDR frame (in-band parameter sets) so late joiners and PLI recoveries decode immediately.
  - H.265 / HEVC: Annex-B. VPS + SPS + PPS MUST be prepended to every IDR/CRA keyframe.
  - AV1: Raw OBU sequence (Temporal Delimiter + Sequence Header OBU prepended to every keyframe).
- **VFR (Variable Frame Rate)**: Do not re-encode identical frames while the desktop/page is static. Optional low-frequency keepalive or immediate IDR on `FORCE_IDR` satisfies WebRTC receivers without wasting CPU or bandwidth.
- **Lossless Agent Snapshot (`SNAPSHOT_PNG`)**: Captures the latest uncompressed compositor/capture framebuffer directly to PNG (downscaled optionally to requested max bounds), returning both PNG bytes and logical/physical geometry metadata.

---

## 4. Platform Backend Specifications

### 4.1 Linux Backend (`nex-display-linux`) — Zig

Detailed in [03-linux-wayland-adaptor.md](./03-linux-wayland-adaptor.md). Key highlights:
- Acts as a genuine headless Wayland compositor via bare `libwayland-server` (zero `wlroots` / `weston` / Xorg dependency).
- Supports both **headless Chromium** (launched in normal headed mode with `--ozone-platform=wayland`) and **arbitrary Linux GUI apps**.
- Supports dynamic window resize via `xdg_toplevel.configure(w, h)` and direct Unicode/IME commit via `zwp_text_input_v3` (no `fcitx`/`ibus` required).
- Built with a pinned Zig toolchain targeting `x86_64-linux-gnu.2.28` and `aarch64-linux-gnu.2.28`:
  - CPU path (always available): `wl_shm` → `libyuv` → statically linked `OpenH264` / `kvazaar` / `SVT-AV1`.
  - GPU path (runtime probed): `zwp_linux_dmabuf_v1` → runtime `dlopen` of host `libva.so.2` + `libva-drm.so.2` (Intel/AMD) or `libnvidia-encode.so.1` (NVIDIA).

### 4.2 macOS Backend (`nex-display-darwin`) — Swift

- **Target OS**: macOS 13.0+ (Ventura and newer, `arm64` + `amd64`).
- **Capture Modes**:
  1. `desktop`: Captures a physical `SCDisplay` via `ScreenCaptureKit` (`SCStream`), reporting logical points (`display.width × display.height`) and Retina `scale_factor`.
  2. `window`: Captures a specific `SCWindow` by `CGWindowID` (e.g., managed headed Chrome window) even when occluded by other windows.
- **Hardware Encoding (`VideoToolbox`)**:
  - `VTCompressionSession` with `kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder = true`, `kVTCompressionPropertyKey_RealTime = true`, `kVTCompressionPropertyKey_AllowFrameReordering = false`.
  - Codecs: `kCMVideoCodecType_H264` and `kCMVideoCodecType_HEVC` (Apple Silicon M1–M4 hardware HEVC delivers optimal quality/watt). Note: Apple Silicon has no hardware AV1 encoder, so `READY` advertises H.264 (`hardware`) and H.265 (`hardware`) only.
  - Converts `CMSampleBuffer` AVCC/HVCC length-prefixed NALUs into Annex-B with in-band VPS/SPS/PPS on keyframes.
  - `FORCE_IDR` passes `kVTEncodeFrameOptionKey_ForceKeyFrame = true` on the next submitted `CVPixelBuffer`.
- **Input Injection (`CGEvent`)**:
  - Mouse move / press / release / drag / wheel in logical display coordinates (`CGWarpMouseCursorPosition` / `CGEvent(mouseEventSource:...)`).
  - Keyboard virtual keycode mapping from W3C `KeyboardEvent.code` + modifier flags.
  - Direct Unicode/IME text via `CGEventKeyboardSetUnicodeString`.
  - Clipboard via `NSPasteboard.general`.
- **Permission Reporting**: `PROBE` / `READY` explicitly reports `CGPreflightScreenCaptureAccess()` and `AXIsProcessTrusted()` so Nex Settings UI can guide the user cleanly if macOS privacy permissions have not yet been granted.

### 4.3 Windows Backend (`nex-display-windows`) — Zig / C++

- **Target OS**: Windows 10 1903+ / Windows 11 (`x86_64`).
- **Capture Modes**:
  1. `desktop`: `DXGI Output Duplication` (`IDXGIOutputDuplication`) or `Windows.Graphics.Capture` (WGC) for monitor capture.
  2. `window`: WGC by `HWND` (allows capturing an occluded Chrome window).
- **Hardware Encoding**:
  - `MediaFoundation` hardware MFT (`MFT_CATEGORY_VIDEO_ENCODER`) backed by D3D11 textures (zero-copy GPU path across NVENC, Intel QSV, and AMD AMF), supporting H.264, H.265, and AV1 (on RTX 40+ / Arc / RX 7000+).
  - Falls back to statically linked `OpenH264` if no hardware MFT is present (e.g. headless Windows VM without vGPU).
- **Input Injection**: `SendInput` (`MOUSEINPUT`, `KEYBDINPUT` with scan codes and `KEYEVENTF_UNICODE` for IME text) + Win32 Clipboard API.

---

## 5. Release Artifacts & Distribution

Each tagged release (`vX.Y.Z`) publishes self-contained binaries plus a `checksums.sha256` manifest to GitHub Releases:

- `nex-display-vX.Y.Z-linux-amd64`
- `nex-display-vX.Y.Z-linux-arm64`
- `nex-display-vX.Y.Z-darwin-arm64` (signed & notarized)
- `nex-display-vX.Y.Z-darwin-amd64` (signed & notarized)
- `nex-display-vX.Y.Z-windows-amd64.exe`

`nex-runner` downloads the matching artifact into `~/.nex-runner/display/<version>/`, verifies its SHA-256 digest, and supports `NEX_DISPLAY_BIN=/path/to/local/build` for local development.

---

## 6. Phased Implementation Roadmap

1. **Phase 0 (Current)**: Repository bootstrap + finalized specs (`01`, `02`, `03`).
2. **Phase 1 — macOS MVP**: Implement `darwin/` Swift binary (`ScreenCaptureKit` + `VideoToolbox` H.264/HEVC + `CGEvent` + IPC) and verify end-to-end streaming with `nex-runner` `pion/webrtc`.
3. **Phase 2 — Linux Wayland CPU MVP**: Implement `linux/` Zig binary (bare `libwayland-server` + `wl_shm` + `xdg-shell` + `zwp_text_input_v3` + static `OpenH264`/`kvazaar`/`SVT-AV1`, targeting `glibc 2.28`) and verify headed Chromium (including `chrome://settings`) on headless Linux servers.
4. **Phase 3 — Linux GPU Zero-Copy & Windows**: Add `zwp_linux_dmabuf_v1` + runtime `dlopen` VA-API / NVENC to `linux/`, and implement `windows/` WGC + MediaFoundation backend.
