#!/bin/sh
# Builds clean-room ninpia userspace tools (x86_64, minos 15.0).
# SPDX-License-Identifier: MIT
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
OUT="$ROOT/build/bin"
mkdir -p "$OUT"

export MACOSX_DEPLOYMENT_TARGET=15.0
CFLAGS="-O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=15.0 -I$ROOT/include"
DMUB_CFLAGS="-O2 -Wall -Wno-unused-function -arch x86_64 -mmacosx-version-min=15.0 -I$ROOT/include"

clang $CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiactl.c" -o "$OUT/ninpiactl"
clang $CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiadisp.c" -o "$OUT/ninpiadisp"
clang $CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiabringup.c" -o "$OUT/ninpiabringup"
clang $CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiaddc.c" -o "$OUT/ninpiaddc"
clang $CFLAGS "$HERE/ninpiafbcfg.c" -o "$OUT/ninpiafbcfg"
clang $CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpia_userwake.c" -o "$OUT/ninpia_userwake"
clang $DMUB_CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiadmub.c" -o "$OUT/ninpiadmub"

codesign --force --sign - \
  "$OUT/ninpiactl" "$OUT/ninpiadisp" "$OUT/ninpiabringup" \
  "$OUT/ninpiaddc" "$OUT/ninpiafbcfg" "$OUT/ninpia_userwake" "$OUT/ninpiadmub" >/dev/null
codesign --verify --strict \
  "$OUT/ninpiactl" "$OUT/ninpiadisp" "$OUT/ninpiabringup" \
  "$OUT/ninpiaddc" "$OUT/ninpiafbcfg" "$OUT/ninpia_userwake" "$OUT/ninpiadmub"
echo "built ninpia tools in $OUT"
