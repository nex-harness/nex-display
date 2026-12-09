#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
VENDOR_DIR="${ROOT_DIR}/vendor"
BUILD_ROOT="${ROOT_DIR}/build"
HOST_DIR="${BUILD_ROOT}/host"

# Targets: linux-amd64, linux-arm64, windows-amd64
TARGETS=("$@")
if [ ${#TARGETS[@]} -eq 0 ]; then
  TARGETS=("linux-amd64" "linux-arm64" "windows-amd64")
fi

# 1. Fetch pinned upstream sources into vendor/ if absent
python3 - "${VENDOR_DIR}" <<'PYEOF'
import os, sys, urllib.request, tarfile, shutil

VENDOR = sys.argv[1]
DEPS = [
    ("openh264", "https://github.com/cisco/openh264/archive/refs/tags/v2.6.0.tar.gz"),
    ("kvazaar", "https://github.com/ultravideo/kvazaar/archive/refs/tags/v2.3.2.tar.gz"),
    ("svt-av1", "https://github.com/AOMediaCodec/SVT-AV1/archive/refs/tags/v2.3.0.tar.gz"),
    ("libyuv", "https://chromium.googlesource.com/libyuv/libyuv/+archive/refs/heads/main.tar.gz"),
    ("libffi", "https://github.com/libffi/libffi/releases/download/v3.4.6/libffi-3.4.6.tar.gz"),
    ("wayland", "https://gitlab.freedesktop.org/wayland/wayland/-/releases/1.23.1/downloads/wayland-1.23.1.tar.xz"),
    ("wayland-protocols", "https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/1.38/downloads/wayland-protocols-1.38.tar.xz"),
    ("stb", "https://github.com/nothings/stb/archive/refs/heads/master.tar.gz"),
]
os.makedirs(VENDOR, exist_ok=True)
for name, url in DEPS:
    dest = os.path.join(VENDOR, name)
    if os.path.exists(dest) and os.listdir(dest):
        continue
    ext = ".tar.xz" if url.endswith(".tar.xz") else ".tar.gz"
    tgz = os.path.join(VENDOR, name + ext)
    print(f"[fetch] {name} <- {url}")
    req = urllib.request.Request(url, headers={"User-Agent": "nex-display-build/1.0"})
    with urllib.request.urlopen(req, timeout=120) as resp, open(tgz, "wb") as out:
        shutil.copyfileobj(resp, out)
    tmp = os.path.join(VENDOR, name + ".tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp, exist_ok=True)
    with tarfile.open(tgz, "r:*") as tf:
        tf.extractall(tmp)
    entries = [e for e in os.listdir(tmp) if not e.startswith(".")]
    if len(entries) == 1 and os.path.isdir(os.path.join(tmp, entries[0])):
        shutil.move(os.path.join(tmp, entries[0]), dest)
        shutil.rmtree(tmp, ignore_errors=True)
    else:
        shutil.move(tmp, dest)
    os.remove(tgz)
PYEOF

# 2. Build host wayland-scanner + generate Wayland protocol headers/C files
mkdir -p "${HOST_DIR}" "${BUILD_ROOT}/generated/wayland"
if [ ! -x "${HOST_DIR}/wayland-scanner" ]; then
  echo "==> Building host wayland-scanner"
  sed \
    -e 's/@WAYLAND_VERSION_MAJOR@/1/g' \
    -e 's/@WAYLAND_VERSION_MINOR@/23/g' \
    -e 's/@WAYLAND_VERSION_MICRO@/1/g' \
    -e 's/@WAYLAND_VERSION@/1.23.1/g' \
    "${VENDOR_DIR}/wayland/src/wayland-version.h.in" > "${HOST_DIR}/wayland-version.h"
  cc -O2 -I"${HOST_DIR}" -I"${VENDOR_DIR}/wayland/src" \
    "${VENDOR_DIR}/wayland/src/scanner.c" \
    "${VENDOR_DIR}/wayland/src/wayland-util.c" \
    -lexpat -o "${HOST_DIR}/wayland-scanner"
fi

SCANNER="${HOST_DIR}/wayland-scanner"
GEN_WL="${BUILD_ROOT}/generated/wayland"
if [ ! -f "${GEN_WL}/wayland-server-protocol.h" ]; then
  echo "==> Generating Wayland protocol C/H files"
  cp "${HOST_DIR}/wayland-version.h" "${GEN_WL}/wayland-version.h"
  "${SCANNER}" -s server-header    "${VENDOR_DIR}/wayland/protocol/wayland.xml" "${GEN_WL}/wayland-server-protocol.h"
  "${SCANNER}" -s server-header -c "${VENDOR_DIR}/wayland/protocol/wayland.xml" "${GEN_WL}/wayland-server-protocol-core.h"
  "${SCANNER}" -s public-code      "${VENDOR_DIR}/wayland/protocol/wayland.xml" "${GEN_WL}/wayland-protocol.c"

  "${SCANNER}" -s server-header    "${VENDOR_DIR}/wayland-protocols/stable/xdg-shell/xdg-shell.xml" "${GEN_WL}/xdg-shell-server-protocol.h"
  "${SCANNER}" -s private-code     "${VENDOR_DIR}/wayland-protocols/stable/xdg-shell/xdg-shell.xml" "${GEN_WL}/xdg-shell-protocol.c"

  "${SCANNER}" -s server-header    "${VENDOR_DIR}/wayland-protocols/unstable/text-input/text-input-unstable-v3.xml" "${GEN_WL}/text-input-unstable-v3-server-protocol.h"
  "${SCANNER}" -s private-code     "${VENDOR_DIR}/wayland-protocols/unstable/text-input/text-input-unstable-v3.xml" "${GEN_WL}/text-input-unstable-v3-protocol.c"

  "${SCANNER}" -s server-header    "${VENDOR_DIR}/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml" "${GEN_WL}/linux-dmabuf-v1-server-protocol.h"
  "${SCANNER}" -s private-code     "${VENDOR_DIR}/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml" "${GEN_WL}/linux-dmabuf-v1-protocol.c"
fi

make_zig_wrappers() {
  local zig_target="$1"
  local wrap_dir="$2"
  mkdir -p "${wrap_dir}"
  for kind in cc cxx; do
    local subcmd="cc"
    if [ "${kind}" = "cxx" ]; then subcmd="c++"; fi
    cat > "${wrap_dir}/${kind}" <<EOF
#!/usr/bin/env bash
mcpu=""
args=()
for a in "\$@"; do
  case "\$a" in
    -march=armv8*+dotprod*+i8mm*|-march=armv8*+i8mm*+dotprod*)
      mcpu="generic+v8_2a+dotprod+i8mm"
      ;;
    -march=armv8*+dotprod*)
      mcpu="generic+v8_2a+dotprod"
      ;;
    -march=armv8*+i8mm*)
      mcpu="generic+v8_2a+i8mm"
      ;;
    -march=armv8*+sve2*)
      mcpu="generic+v8_2a+sve+sve2"
      ;;
    -march=armv8*+sve*)
      mcpu="generic+v8_2a+sve"
      ;;
    -march=armv8*+crc*)
      mcpu="generic+crc"
      ;;
    -march=armv8*|-march=armv9*)
      ;;
    *)
      args+=("\$a")
      ;;
  esac
done
if [ -n "\${mcpu}" ]; then
  exec zig ${subcmd} -target ${zig_target} -mcpu="\${mcpu}" "\${args[@]}"
else
  exec zig ${subcmd} -target ${zig_target} "\${args[@]}"
fi
EOF
  done
  cat > "${wrap_dir}/ar" <<EOF
#!/usr/bin/env bash
exec zig ar "\$@"
EOF
  cat > "${wrap_dir}/ranlib" <<EOF
#!/usr/bin/env bash
exec zig ranlib "\$@"
EOF
  chmod +x "${wrap_dir}/cc" "${wrap_dir}/cxx" "${wrap_dir}/ar" "${wrap_dir}/ranlib"
}

build_target_deps() {
  local target_name="$1"
  local zig_target=""
  local cmake_sys=""
  local cmake_proc=""
  local meson_sys=""
  local meson_cpu_family=""
  local meson_cpu=""
  local ffi_host=""
  local is_linux=0

  case "${target_name}" in
    linux-amd64)
      zig_target="x86_64-linux-gnu.2.28"
      cmake_sys="Linux"
      cmake_proc="x86_64"
      meson_sys="linux"
      meson_cpu_family="x86_64"
      meson_cpu="x86_64"
      ffi_host="x86_64-pc-linux-gnu"
      is_linux=1
      ;;
    linux-arm64)
      zig_target="aarch64-linux-gnu.2.28"
      cmake_sys="Linux"
      cmake_proc="aarch64"
      meson_sys="linux"
      meson_cpu_family="aarch64"
      meson_cpu="aarch64"
      ffi_host="aarch64-unknown-linux-gnu"
      is_linux=1
      ;;
    windows-amd64)
      zig_target="x86_64-windows-gnu"
      cmake_sys="Windows"
      cmake_proc="x86_64"
      meson_sys="windows"
      meson_cpu_family="x86_64"
      meson_cpu="x86_64"
      is_linux=0
      ;;
    *)
      echo "Unsupported target: ${target_name}" >&2
      exit 1
      ;;
  esac

  local TBUILD="${BUILD_ROOT}/${target_name}"
  local PREFIX="${TBUILD}/sysroot"
  local WRAP="${TBUILD}/wrappers"
  mkdir -p "${PREFIX}/include" "${PREFIX}/lib"
  make_zig_wrappers "${zig_target}" "${WRAP}"

  local TOOLCHAIN="${TBUILD}/toolchain.cmake"
  cat > "${TOOLCHAIN}" <<EOF
set(CMAKE_SYSTEM_NAME ${cmake_sys})
set(CMAKE_SYSTEM_PROCESSOR ${cmake_proc})
set(CMAKE_C_COMPILER "${WRAP}/cc")
set(CMAKE_CXX_COMPILER "${WRAP}/cxx")
set(CMAKE_AR "${WRAP}/ar")
set(CMAKE_RANLIB "${WRAP}/ranlib")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH "${PREFIX}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
EOF

  local MESON_CROSS="${TBUILD}/meson-cross.ini"
  cat > "${MESON_CROSS}" <<EOF
[binaries]
c = '${WRAP}/cc'
cpp = '${WRAP}/cxx'
ar = '${WRAP}/ar'
ranlib = '${WRAP}/ranlib'
nasm = '$(command -v nasm)'

[host_machine]
system = '${meson_sys}'
cpu_family = '${meson_cpu_family}'
cpu = '${meson_cpu}'
endian = 'little'
EOF

  echo "============================================================"
  echo "==> Building static dependencies for ${target_name} (${zig_target})"
  echo "============================================================"

  # --- A. OpenH264 (H.264, BSD-2-Clause) ---
  if [ ! -f "${PREFIX}/lib/libopenh264.a" ]; then
    echo "==> [${target_name}] Building OpenH264 (static)"
    rm -rf "${TBUILD}/openh264"
    meson setup "${TBUILD}/openh264" "${VENDOR_DIR}/openh264" \
      --cross-file "${MESON_CROSS}" \
      --prefix "${PREFIX}" \
      --libdir lib \
      --default-library static \
      --buildtype release \
      -Dtests=disabled
    ninja -C "${TBUILD}/openh264" install
  fi

  # --- B. libyuv (ARGB/BGRA -> I420/NV12 + scaling, BSD-3-Clause) ---
  if [ ! -f "${PREFIX}/lib/libyuv.a" ]; then
    echo "==> [${target_name}] Building libyuv (static)"
    rm -rf "${TBUILD}/libyuv"
    local yuv_extra=""
    if [ "${target_name}" = "linux-arm64" ]; then
      # Target baseline ARMv8-A NEON (no dotprod/i8mm/SVE/SME instructions required on host CPU)
      yuv_extra="-DLIBYUV_DISABLE_ASM=OFF -DCMAKE_CXX_FLAGS=-DLIBYUV_DISABLE_SVE=1 -DCMAKE_C_FLAGS=-DLIBYUV_DISABLE_SVE=1"
    fi
    cmake -S "${VENDOR_DIR}/libyuv" -B "${TBUILD}/libyuv" -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
      -DBUILD_SHARED_LIBS=OFF \
      -DUNIT_TEST=OFF \
      -DLIBYUV_DISABLE_JPEG=ON \
      ${yuv_extra}
    ninja -C "${TBUILD}/libyuv" yuv
    cp "${TBUILD}/libyuv/libyuv.a" "${PREFIX}/lib/libyuv.a"
    cp -R "${VENDOR_DIR}/libyuv/include/"* "${PREFIX}/include/"
  fi

  # --- Linux-only dependencies: kvazaar (H.265), SVT-AV1 (AV1), libffi, libwayland-server ---
  if [ "${is_linux}" -eq 1 ]; then
    # --- C. kvazaar (H.265/HEVC, BSD-3-Clause) ---
    if [ ! -f "${PREFIX}/lib/libkvazaar.a" ]; then
      echo "==> [${target_name}] Building kvazaar (static)"
      rm -rf "${TBUILD}/kvazaar"
      cmake -S "${VENDOR_DIR}/kvazaar" -B "${TBUILD}/kvazaar" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
        -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_TESTS=OFF \
        -DBUILD_KVAZAAR_BINARY=OFF \
        -DUSE_CRYPTO=OFF
      ninja -C "${TBUILD}/kvazaar" kvazaar
      cp "${TBUILD}/kvazaar/libkvazaar.a" "${PREFIX}/lib/libkvazaar.a"
      cp "${VENDOR_DIR}/kvazaar/src/kvazaar.h" "${PREFIX}/include/kvazaar.h"
    fi

    # --- D. SVT-AV1 (AV1, BSD-3-Clause) ---
    if [ ! -f "${PREFIX}/lib/libSvtAv1Enc.a" ]; then
      echo "==> [${target_name}] Building SVT-AV1 (static)"
      rm -rf "${TBUILD}/svt-av1"
      cmake -S "${VENDOR_DIR}/svt-av1" -B "${TBUILD}/svt-av1" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
        -DCMAKE_ARCHIVE_OUTPUT_DIRECTORY="${TBUILD}/svt-av1/lib" \
        -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_APPS=OFF \
        -DBUILD_TESTING=OFF \
        -DENABLE_AVX512=OFF \
        -DREPRODUCIBLE_BUILDS=ON \
        -DSVT_AV1_LTO=OFF
      ninja -C "${TBUILD}/svt-av1" SvtAv1Enc
      if [ -f "${TBUILD}/svt-av1/lib/libSvtAv1Enc.a" ]; then
        cp "${TBUILD}/svt-av1/lib/libSvtAv1Enc.a" "${PREFIX}/lib/libSvtAv1Enc.a"
      else
        cp "${VENDOR_DIR}/svt-av1/Bin/Release/libSvtAv1Enc.a" "${PREFIX}/lib/libSvtAv1Enc.a"
      fi
      mkdir -p "${PREFIX}/include/svt-av1"
      cp "${VENDOR_DIR}/svt-av1/Source/API/"*.h "${PREFIX}/include/svt-av1/"
    fi

    # --- E. libffi (static, MIT) ---
    if [ ! -f "${PREFIX}/lib/libffi.a" ]; then
      echo "==> [${target_name}] Building libffi (static)"
      rm -rf "${TBUILD}/libffi"
      mkdir -p "${TBUILD}/libffi"
      (
        cd "${TBUILD}/libffi"
        CC="${WRAP}/cc" CXX="${WRAP}/cxx" AR="${WRAP}/ar" RANLIB="${WRAP}/ranlib" \
        CFLAGS="-O2 -fPIC" \
        "${VENDOR_DIR}/libffi/configure" \
          --host="${ffi_host}" \
          --prefix="${PREFIX}" \
          --enable-static \
          --disable-shared \
          --disable-docs \
          --disable-multi-os-directory
        make -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)"
        make install
      )
    fi

    # --- F. libwayland-server (static, MIT) ---
    if [ ! -f "${PREFIX}/lib/libwayland-server.a" ]; then
      echo "==> [${target_name}] Building libwayland-server (static)"
      local WLBUILD="${TBUILD}/wayland"
      rm -rf "${WLBUILD}"
      mkdir -p "${WLBUILD}/sub"
      cat > "${WLBUILD}/config.h" <<'EOF'
#define PACKAGE "wayland"
#define PACKAGE_VERSION "1.23.1"
#define HAVE_SYS_PRCTL_H 1
#define HAVE_ACCEPT4 1
#define HAVE_MKOSTEMP 1
#define HAVE_POSIX_FALLOCATE 1
#define HAVE_PRCTL 1
#define HAVE_MEMFD_CREATE 1
#define HAVE_MREMAP 1
#define HAVE_STRNDUP 1
#define HAVE_XUCRED_CR_PID 0
#define HAVE_BROKEN_MSG_CMSG_CLOEXEC 0
EOF
      local WL_CFLAGS="-O2 -fPIC -std=c99 -D_POSIX_C_SOURCE=200809L -Wno-unused-parameter -I${WLBUILD}/sub -I${WLBUILD} -I${GEN_WL} -I${VENDOR_DIR}/wayland/src -I${PREFIX}/include"
      local objs=()
      for src in \
        "${VENDOR_DIR}/wayland/src/wayland-util.c" \
        "${VENDOR_DIR}/wayland/src/wayland-os.c" \
        "${VENDOR_DIR}/wayland/src/connection.c" \
        "${VENDOR_DIR}/wayland/src/event-loop.c" \
        "${VENDOR_DIR}/wayland/src/wayland-server.c" \
        "${VENDOR_DIR}/wayland/src/wayland-shm.c" \
        "${GEN_WL}/wayland-protocol.c" \
        "${GEN_WL}/xdg-shell-protocol.c" \
        "${GEN_WL}/text-input-unstable-v3-protocol.c" \
        "${GEN_WL}/linux-dmabuf-v1-protocol.c"
      do
        local base
        base="$(basename "${src}" .c).o"
        "${WRAP}/cc" ${WL_CFLAGS} -c "${src}" -o "${WLBUILD}/${base}"
        objs+=("${WLBUILD}/${base}")
      done
      "${WRAP}/ar" rcs "${PREFIX}/lib/libwayland-server.a" "${objs[@]}"
      "${WRAP}/ranlib" "${PREFIX}/lib/libwayland-server.a"

      cp "${VENDOR_DIR}/wayland/src/wayland-server.h" \
         "${VENDOR_DIR}/wayland/src/wayland-server-core.h" \
         "${VENDOR_DIR}/wayland/src/wayland-util.h" \
         "${GEN_WL}/wayland-version.h" \
         "${GEN_WL}/wayland-server-protocol.h" \
         "${GEN_WL}/wayland-server-protocol-core.h" \
         "${GEN_WL}/xdg-shell-server-protocol.h" \
         "${GEN_WL}/text-input-unstable-v3-server-protocol.h" \
         "${GEN_WL}/linux-dmabuf-v1-server-protocol.h" \
         "${PREFIX}/include/"
    fi
  fi

  # Copy stb_image_write.h for lossless PNG snapshots
  cp "${VENDOR_DIR}/stb/stb_image_write.h" "${PREFIX}/include/stb_image_write.h"
  echo "==> [${target_name}] Static dependencies ready in ${PREFIX}/lib:"
  ls -lh "${PREFIX}/lib/"*.a
}

for tgt in "${TARGETS[@]}"; do
  build_target_deps "${tgt}"
done
