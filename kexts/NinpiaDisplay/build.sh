#!/bin/sh
# Builds NinpiaDisplay.kext (Clean-room IOFramebuffer + IOGraphicsAccelerator2 + AGDC).
# SPDX-License-Identifier: MIT
set -eu
MKSDK=${1:?usage: build.sh <MacKernelSDK>}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT="$ROOT/build/NinpiaDisplay.kext"
OBJ="$ROOT/build/obj/NinpiaDisplay"
rm -rf "$OUT" "$OBJ"
mkdir -p "$OUT/Contents/MacOS" "$OBJ"

# Regenerate Apple Tahoe KPI headers if missing
if [ ! -f "$HERE/abi/NinpiaTahoeIOAccelAbi.hpp" ]; then
  python3 "$ROOT/scripts/gen_tahoe_abi.py"
fi

CFLAGS="-arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -fno-strict-aliasing -nostdinc
  -I$MKSDK/Headers -I$HERE -I$HERE/abi -I$ROOT/include
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -O2 -Wall -Wno-unused-parameter"

clang -x c $CFLAGS -c "$HERE/kmod_info.c" -o "$OBJ/kmod_info.o"
clang++ $CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions \
  -c "$HERE/NinpiaBacklight.cpp" -o "$OBJ/NinpiaBacklight.o"
clang++ $CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions \
  -c "$HERE/NinpiaFramebuffer.cpp" -o "$OBJ/NinpiaFramebuffer.o"
clang++ $CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions \
  -c "$HERE/NinpiaAccelerator.cpp" -o "$OBJ/NinpiaAccelerator.o"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext \
  -L"$MKSDK/Library/x86_64" -lkmodc++ -lkmod -lcc_kext \
  "$OBJ/kmod_info.o" "$OBJ/NinpiaBacklight.o" "$OBJ/NinpiaFramebuffer.o" "$OBJ/NinpiaAccelerator.o" \
  -o "$OUT/Contents/MacOS/NinpiaDisplay"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"
codesign --force --sign - "$OUT" >/dev/null
codesign --verify --strict "$OUT"
echo "built $OUT"
