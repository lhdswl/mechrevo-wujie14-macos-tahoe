#!/bin/sh
# Builds clean-room NinpiaBar.app (x86_64, minos 15.0).
# SPDX-License-Identifier: MIT
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT="$ROOT/build/NinpiaBar.app"
rm -rf "$OUT"
mkdir -p "$OUT/Contents/MacOS"

export MACOSX_DEPLOYMENT_TARGET=15.0
swiftc -O -target x86_64-apple-macos15.0 \
  -framework Cocoa -framework IOKit -framework CoreGraphics -framework ServiceManagement \
  "$HERE/NinpiaBar.swift" -o "$OUT/Contents/MacOS/NinpiaBar"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"
plutil -lint "$OUT/Contents/Info.plist" >/dev/null
codesign --force --sign - "$OUT" >/dev/null
codesign --verify --strict "$OUT"
echo "built $OUT"
