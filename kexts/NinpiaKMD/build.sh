#!/bin/sh
# Builds NinpiaKMD.kext (Clean-room modular AMD Phoenix GPU Kernel Mode Driver).
# SPDX-License-Identifier: MIT
set -eu
MKSDK=${1:?usage: build.sh <MacKernelSDK>}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT="$ROOT/build/NinpiaKMD.kext"
OBJ="$ROOT/build/obj/NinpiaKMD"
rm -rf "$OUT" "$OBJ"
mkdir -p "$OUT/Contents/MacOS" "$OBJ"

CFLAGS="-arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -fno-strict-aliasing -nostdinc
  -I$MKSDK/Headers -I$HERE -I$ROOT/include
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -O2 -Wall -Wno-unused-parameter"

clang -x c $CFLAGS -c "$HERE/kmod_info.c" -o "$OBJ/kmod_info.o"
for src in NinpiaGpuVm NinpiaSmuPm NinpiaRings NinpiaFwBoot NinpiaKmdService NinpiaUserClient; do
  clang++ $CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions \
    -c "$HERE/${src}.cpp" -o "$OBJ/${src}.o"
done
clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext \
  -L"$MKSDK/Library/x86_64" -lkmodc++ -lkmod -lcc_kext \
  "$OBJ/kmod_info.o" "$OBJ/NinpiaGpuVm.o" "$OBJ/NinpiaSmuPm.o" \
  "$OBJ/NinpiaRings.o" "$OBJ/NinpiaFwBoot.o" "$OBJ/NinpiaKmdService.o" "$OBJ/NinpiaUserClient.o" \
  -o "$OUT/Contents/MacOS/NinpiaKMD"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"
codesign --force --sign - "$OUT" >/dev/null
codesign --verify --strict "$OUT"
echo "built $OUT"
