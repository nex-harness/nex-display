#!/usr/bin/env bash
set -euo pipefail

# Build, optionally sign, package (.dmg + .app.zip), and optionally notarize NexDisplay.app.
#
# Environment variables:
#   VERSION                     App version (default: 0.1.0)
#   MACOS_ARCH                  arm64 | x86_64 | universal (default: host arch)
#   OUT_DIR                     Output directory (default: dist/macos)
#   CODESIGN_IDENTITY           Signing identity (default: "-" ad-hoc)
#   APPLE_SIGNING_IDENTITY      Alias for CODESIGN_IDENTITY (matches CI secret name)
#   CREATE_DMG                  1 to package NexDisplay.dmg (default: 0)
#   CREATE_ZIP                  1 to package NexDisplay.app.zip (default: 0)
#   NOTARIZE                    1 to submit DMG & app zip to Apple notarytool and staple (default: 0)
#   APPLE_ID                    Apple ID for notarytool
#   APPLE_TEAM_ID               Apple Developer Team ID for notarytool
#   APPLE_APP_SPECIFIC_PASSWORD App-specific password for notarytool

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
PKG_DIR="$ROOT_DIR/macos"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/dist/macos}"
OUT_APP="$OUT_DIR/NexDisplay.app"
ENTITLEMENTS="$PKG_DIR/NexDisplay.entitlements"

SIGN_IDENTITY="${APPLE_SIGNING_IDENTITY:-${CODESIGN_IDENTITY:--}}"
VERSION="${VERSION:-0.1.0}"
RAW_VERSION="${VERSION#v}"
# CFBundleShortVersionString / CFBundleVersion must be numeric dot-separated for notarization & LaunchServices.
BUNDLE_VERSION="$(echo "$RAW_VERSION" | sed -E 's/^([0-9]+(\.[0-9]+){0,2}).*/\1/')"
if ! [[ "$BUNDLE_VERSION" =~ ^[0-9]+(\.[0-9]+){0,2}$ ]]; then
  BUNDLE_VERSION="0.1.0"
fi

HOST_ARCH="$(uname -m)"
MACOS_ARCH="${MACOS_ARCH:-$HOST_ARCH}"
CREATE_DMG="${CREATE_DMG:-0}"
CREATE_ZIP="${CREATE_ZIP:-0}"
NOTARIZE="${NOTARIZE:-0}"

mkdir -p "$OUT_DIR"

build_arch() {
  local arch="$1"
  local scratch="$PKG_DIR/.build-${arch}"
  echo "==> Building NexDisplay (release, arch=$arch) in $PKG_DIR" >&2
  swift build --package-path "$PKG_DIR" --scratch-path "$scratch" -c release --arch "$arch" >&2
  local bin_dir
  bin_dir="$(swift build --package-path "$PKG_DIR" --scratch-path "$scratch" -c release --arch "$arch" --show-bin-path)"
  echo "$bin_dir/NexDisplay"
}

BIN_PATH=""
if [ "$MACOS_ARCH" = "universal" ]; then
  ARM_BIN="$(build_arch arm64 | tail -n 1)"
  X64_BIN="$(build_arch x86_64 | tail -n 1)"
  BIN_PATH="$OUT_DIR/NexDisplay-universal"
  echo "==> Creating universal binary via lipo"
  lipo -create -output "$BIN_PATH" "$ARM_BIN" "$X64_BIN"
  lipo -info "$BIN_PATH"
else
  BIN_PATH="$(build_arch "$MACOS_ARCH" | tail -n 1)"
fi

echo "==> Assembling $OUT_APP (version=${RAW_VERSION}, bundleVersion=${BUNDLE_VERSION})"
rm -rf "$OUT_APP"
mkdir -p "$OUT_APP/Contents/MacOS" "$OUT_APP/Contents/Resources"
cp "$BIN_PATH" "$OUT_APP/Contents/MacOS/NexDisplay"
chmod +x "$OUT_APP/Contents/MacOS/NexDisplay"
if [ "$MACOS_ARCH" = "universal" ]; then
  rm -f "$BIN_PATH"
fi

cat > "$OUT_APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleExecutable</key>
  <string>NexDisplay</string>
  <key>CFBundleIdentifier</key>
  <string>io.nex-harness.NexDisplay</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>NexDisplay</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>${BUNDLE_VERSION}</string>
  <key>CFBundleVersion</key>
  <string>${BUNDLE_VERSION}</string>
  <key>LSMinimumSystemVersion</key>
  <string>13.0</string>
  <key>LSUIElement</key>
  <true/>
  <key>NSScreenCaptureUsageDescription</key>
  <string>NexDisplay captures your screen to stream live desktop video and take screenshots for Nex Computer Use.</string>
</dict>
</plist>
EOF

echo "==> Codesigning $OUT_APP with identity '$SIGN_IDENTITY'"
if [ "$SIGN_IDENTITY" = "-" ]; then
  codesign --force --deep --sign "-" "$OUT_APP"
else
  SIGN_ARGS=(--force --deep --options runtime --timestamp --sign "$SIGN_IDENTITY")
  if [ -f "$ENTITLEMENTS" ]; then
    SIGN_ARGS+=(--entitlements "$ENTITLEMENTS")
  fi
  codesign "${SIGN_ARGS[@]}" "$OUT_APP"
  codesign --verify --deep --strict --verbose=2 "$OUT_APP"
fi

echo "==> Built $OUT_APP ($(du -sh "$OUT_APP" | awk '{print $1}'))"

notarize_item() {
  local target="$1"
  : "${APPLE_ID:?APPLE_ID is required when NOTARIZE=1}"
  : "${APPLE_TEAM_ID:?APPLE_TEAM_ID is required when NOTARIZE=1}"
  : "${APPLE_APP_SPECIFIC_PASSWORD:?APPLE_APP_SPECIFIC_PASSWORD is required when NOTARIZE=1}"
  echo "==> Submitting $target to Apple notarytool"
  xcrun notarytool submit "$target" --no-s3-acceleration \
    --apple-id "$APPLE_ID" \
    --team-id "$APPLE_TEAM_ID" \
    --password "$APPLE_APP_SPECIFIC_PASSWORD" \
    --wait
}

DMG_PATH="${DMG_PATH:-$OUT_DIR/NexDisplay.dmg}"
ZIP_PATH="${ZIP_PATH:-$OUT_DIR/NexDisplay.app.zip}"

if [ "$NOTARIZE" = "1" ] && [ "$SIGN_IDENTITY" != "-" ]; then
  # Notarize and staple the .app bundle directly first so both .app.zip and .dmg contain a stapled app.
  APP_NOTARY_ZIP="$OUT_DIR/.NexDisplay-notary.zip"
  rm -f "$APP_NOTARY_ZIP"
  ditto -c -k --sequesterRsrc --keepParent "$OUT_APP" "$APP_NOTARY_ZIP"
  notarize_item "$APP_NOTARY_ZIP"
  rm -f "$APP_NOTARY_ZIP"
  echo "==> Stapling notarization ticket to $OUT_APP"
  xcrun stapler staple "$OUT_APP"
  xcrun stapler validate "$OUT_APP"
  spctl -a -t exec -vv "$OUT_APP"
fi

if [ "$CREATE_ZIP" = "1" ]; then
  echo "==> Packaging $ZIP_PATH"
  rm -f "$ZIP_PATH"
  ditto -c -k --sequesterRsrc --keepParent "$OUT_APP" "$ZIP_PATH"
fi

if [ "$CREATE_DMG" = "1" ]; then
  echo "==> Packaging $DMG_PATH"
  STAGE_DIR="$(mktemp -d)"
  cp -R "$OUT_APP" "$STAGE_DIR/NexDisplay.app"
  ln -s /Applications "$STAGE_DIR/Applications"
  rm -f "$DMG_PATH"
  hdiutil create -volname "NexDisplay" -srcfolder "$STAGE_DIR" -ov -format UDZO "$DMG_PATH"
  rm -rf "$STAGE_DIR"

  if [ "$SIGN_IDENTITY" != "-" ]; then
    echo "==> Signing DMG $DMG_PATH"
    codesign --force --timestamp --sign "$SIGN_IDENTITY" "$DMG_PATH"
    codesign --verify --strict --verbose=2 "$DMG_PATH"
    if [ "$NOTARIZE" = "1" ]; then
      notarize_item "$DMG_PATH"
      xcrun stapler staple "$DMG_PATH"
      xcrun stapler validate "$DMG_PATH"
      spctl -a -t open --context context:primary-signature -vv "$DMG_PATH"
    fi
  fi
fi
