#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
PKG_DIR="$ROOT_DIR/macos"
OUT_APP="$ROOT_DIR/dist/macos/NexDisplay.app"
SIGN_IDENTITY="${CODESIGN_IDENTITY:--}"
VERSION="${VERSION:-0.1.0}"

echo "==> Building NexDisplay (release) in $PKG_DIR"
swift build --package-path "$PKG_DIR" -c release

BIN_PATH="$(swift build --package-path "$PKG_DIR" -c release --show-bin-path)/NexDisplay"

echo "==> Assembling $OUT_APP"
rm -rf "$OUT_APP"
mkdir -p "$OUT_APP/Contents/MacOS" "$OUT_APP/Contents/Resources"
cp "$BIN_PATH" "$OUT_APP/Contents/MacOS/NexDisplay"
chmod +x "$OUT_APP/Contents/MacOS/NexDisplay"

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
  <string>${VERSION}</string>
  <key>CFBundleVersion</key>
  <string>${VERSION}</string>
  <key>LSMinimumSystemVersion</key>
  <string>13.0</string>
  <key>LSUIElement</key>
  <true/>
  <key>NSScreenCaptureUsageDescription</key>
  <string>NexDisplay captures your screen to stream live desktop video and take screenshots for Nex Computer Use.</string>
</dict>
</plist>
EOF

echo "==> Codesigning with identity '$SIGN_IDENTITY'"
codesign --force --deep --sign "$SIGN_IDENTITY" "$OUT_APP"

echo "==> Built $OUT_APP ($(du -sh "$OUT_APP" | awk '{print $1}'))"
