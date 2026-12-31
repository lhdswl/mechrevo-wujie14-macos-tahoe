#!/bin/sh
# Builds NinpiaS0ix.kext (S0i3 + CLPC + pmChooseCPU + Virtual E-Core + Embedded AMD CPPC).
# SPDX-License-Identifier: MIT
set -eu
MKSDK=${1:?usage: build.sh <MacKernelSDK>}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT="$ROOT/build/NinpiaS0ix.kext"
OBJ="$ROOT/build/obj/NinpiaS0ix"
rm -rf "$OUT" "$OBJ"
mkdir -p "$OUT/Contents/MacOS" "$OBJ"

CFLAGS="-arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -fno-strict-aliasing -nostdinc
  -I$MKSDK/Headers -I$HERE -I$ROOT/include -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -Os -Wall"

clang -x c $CFLAGS -c "$HERE/kmod_info.c" -o "$OBJ/kmod_info.o"
clang++ $CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions \
  -c "$HERE/NinpiaS0ix.cpp" -o "$OBJ/NinpiaS0ix.o"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext \
  -L"$MKSDK/Library/x86_64" -lkmod -lcc_kext \
  "$OBJ/kmod_info.o" "$OBJ/NinpiaS0ix.o" \
  -o "$OUT/Contents/MacOS/NinpiaS0ix"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"
codesign --force --sign - "$OUT" >/dev/null
codesign --verify --strict "$OUT"
echo "built $OUT"
