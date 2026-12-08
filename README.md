# nex-display

> Cross-platform, low-latency native display capture, headless Linux Wayland compositor, and H.264 / H.265 / AV1 video encoding sidecar for [Nex](https://github.com/nex-harness/Nex) WebRTC Browser Use & Computer Use.

## Why `nex-display`?

`nex-runner` is strictly pure Go (`CGO_ENABLED=0`) for effortless cross-compilation, crash isolation, and zero runtime `.so` dependency hell. `nex-display` isolates all OS-native graphics capture, virtual Wayland rendering, hardware/software video encoding, and OS-level input injection into a tiny, standalone per-platform sidecar binary that communicates with `nex-runner` (or any WebRTC host) over a minimal local binary IPC protocol.

## Platform Backends

| Platform | Language | Capture / Virtual Display | Video Encoding (H.264 / H.265 / AV1) | Input Injection | Dependency Footprint |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Linux** (`amd64` / `arm64`) | **Zig** | Bare `libwayland-server` headless compositor (`wl_shm` + `zwp_linux_dmabuf_v1`) | Static `OpenH264` / `kvazaar` / `SVT-AV1` + runtime `dlopen` VA-API & NVENC | Native Wayland `wl_seat` + `zwp_text_input_v3` | Single binary, baseline `glibc 2.28`, zero 3rd-party `.so` |
| **macOS** (`arm64` / `amd64`) | **Swift** | `ScreenCaptureKit` (physical display & per-window capture) | `VideoToolbox` hardware H.264 / HEVC | `CGEvent` + Unicode text injection | System Frameworks only |
| **Windows** (`amd64`) | **Zig / C++** | `Windows.Graphics.Capture` / `DXGI Desktop Duplication` | `MediaFoundation` (NVENC / QSV / AMF) + software fallback | `SendInput` + `KEYEVENTF_UNICODE` | Static CRT, system DLLs only |

## Key Design Properties

- **Full GUI on Headless Linux**: Presents a genuine Wayland display socket (`WAYLAND_DISPLAY`) to headed Chromium (including address bar, extension popups, DevTools, and `chrome://settings`) and arbitrary Linux GUI applications without needing Xorg, desktop environments, or root privileges.
- **Real-Time WebRTC Closed Loop**: In-process encoders (no `ffmpeg` CLI subprocess) supporting millisecond `FORCE_IDR` (RTCP PLI), dynamic `SET_BITRATE` (REMB/TWCC), seamless `RESIZE`, and dirty-region VFR (0% CPU when idle).
- **Zero-Copy GPU Fast Path on Linux**: When `/dev/dri/renderD*` is available, imports `DMA-BUF` frames directly into VA-API (Intel/AMD) or NVENC (NVIDIA) via runtime `dlopen`, falling back gracefully to CPU SIMD (`libyuv` + static encoders) on headless cloud VMs.
- **Permissive Licensing**: All bundled codecs (`OpenH264`, `kvazaar`, `SVT-AV1`, `libyuv`) use BSD/MIT licenses—no GPL contamination.

## Specifications

- [01. Architecture & Platform Backends](docs/01-architecture-and-backends.md)
- [02. Local Binary IPC Protocol](docs/02-ipc-protocol.md)
- [03. Linux Headless Wayland Adaptor (Zig + `libwayland-server`)](docs/03-linux-wayland-adaptor.md)

## Release, Signing & Notarization

Releases are built automatically via `.github/workflows/release.yml` on `v*` tags (or manual `workflow_dispatch`).

To enable macOS Developer ID signing & Apple notarization in GitHub Actions, configure the same repository variable & secrets as `nex-harness/Nex`:

- **Variable**: `NEX_ENABLE_MAC_SIGN=1`
- **Secrets**:
  - `APPLE_CERT_P12` (base64-encoded Developer ID Application `.p12`)
  - `APPLE_CERT_PASSWORD`
  - `APPLE_SIGNING_IDENTITY` (e.g. `Developer ID Application: ...`)
  - `APPLE_ID`
  - `APPLE_TEAM_ID`
  - `APPLE_APP_SPECIFIC_PASSWORD`

Local signed + notarized macOS build example:

```bash
VERSION=0.1.0 MACOS_ARCH=universal CREATE_DMG=1 CREATE_ZIP=1 NOTARIZE=1 \
  APPLE_SIGNING_IDENTITY="Developer ID Application: ..." \
  APPLE_ID="..." APPLE_TEAM_ID="..." APPLE_APP_SPECIFIC_PASSWORD="..." \
  ./scripts/build-macos-app.sh
```

## Status

Currently in **Phase 1+ (macOS `NexDisplay.app` + Linux/Windows adaptors & automated signed releases)**. See the roadmap in [docs/01-architecture-and-backends.md](docs/01-architecture-and-backends.md).
