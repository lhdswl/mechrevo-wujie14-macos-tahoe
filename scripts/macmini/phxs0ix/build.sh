#!/bin/sh
# Builds PhxS0ix.kext natively on macOS with Command Line Tools + MacKernelSDK.
# Usage: ./build.sh <path-to-MacKernelSDK>
set -eu
MKSDK=${1:?usage: build.sh <MacKernelSDK>}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT="$HERE/build/PhxS0ix.kext"
rm -rf "$HERE/build"
mkdir -p "$OUT/Contents/MacOS"

CFLAGS="-arch x86_64 -mmacosx-version-min=11.0 -mkernel -fno-builtin -fno-common -nostdinc
  -I$MKSDK/Headers -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -Os -Wall"

clang -x c $CFLAGS -c "$HERE/kmod_info.c" -o "$HERE/build/kmod_info.o"
clang++ $CFLAGS -std=c++17 -fapple-kext -fno-rtti -fno-exceptions \
  -c "$HERE/PhxS0ix.cpp" -o "$HERE/build/PhxS0ix.o"
clang++ -arch x86_64 -mmacosx-version-min=11.0 -nostdlib -Xlinker -kext \
  -L"$MKSDK/Library/x86_64" -lkmod -lcc_kext \
  "$HERE/build/kmod_info.o" "$HERE/build/PhxS0ix.o" \
  -o "$OUT/Contents/MacOS/PhxS0ix"
cp "$HERE/Info.plist" "$OUT/Contents/Info.plist"
echo "built $OUT"
