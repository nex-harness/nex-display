#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
DIST_DIR="$ROOT_DIR/dist"
mkdir -p "$DIST_DIR"

echo "==> Building Windows adaptors (pure Go, CGO_ENABLED=0)"
GOOS=windows GOARCH=amd64 CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o "$DIST_DIR/nex-display-windows-amd64.exe" "$ROOT_DIR/cmd/nex-display"
GOOS=windows GOARCH=arm64 CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o "$DIST_DIR/nex-display-windows-arm64.exe" "$ROOT_DIR/cmd/nex-display"

echo "==> Building Linux adaptors (pure Go, CGO_ENABLED=0)"
GOOS=linux GOARCH=amd64 CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o "$DIST_DIR/nex-display-linux-amd64" "$ROOT_DIR/cmd/nex-display"
GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o "$DIST_DIR/nex-display-linux-arm64" "$ROOT_DIR/cmd/nex-display"

echo "==> Build summary:"
ls -lh "$DIST_DIR"/nex-display-*
