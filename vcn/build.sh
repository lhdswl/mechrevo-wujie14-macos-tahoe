#!/bin/sh
# Builds clean-room NinpiaVADriver, NinpiaAV1VideoDecoder, and NinpiaAV1VideoEncoder bundles.
# SPDX-License-Identifier: MIT
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
OUT="$ROOT/build/vcn"
rm -rf "$OUT"
mkdir -p "$OUT/NinpiaVADriver.bundle/Contents/MacOS" \
         "$OUT/AMDRadeonVADriver2.bundle/Contents/MacOS" \
         "$OUT/NinpiaAV1VideoDecoder.bundle/Contents/MacOS" \
         "$OUT/NinpiaAV1VideoEncoder.bundle/Contents/MacOS"

export MACOSX_DEPLOYMENT_TARGET=15.0
COMMON="-arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror -bundle -fvisibility=hidden -I$HERE"

clang $COMMON -framework IOKit -framework IOSurface -framework CoreFoundation \
  "$HERE/ninpiava_stub.c" -o "$OUT/NinpiaVADriver.bundle/Contents/MacOS/NinpiaVADriver"
cp "$HERE/NinpiaVADriver_Info.plist" "$OUT/NinpiaVADriver.bundle/Contents/Info.plist"

# AppleGVAHEVCEncoder hardcodes /Library/GPUBundles/AMDRadeonVADriver2.bundle/Contents/MacOS/AMDRadeonVADriver2
# rather than reading IODVDBundleName, so package the same clean-room NinpiaVADriver binary under that OS plugin name.
cp "$OUT/NinpiaVADriver.bundle/Contents/MacOS/NinpiaVADriver" \
   "$OUT/AMDRadeonVADriver2.bundle/Contents/MacOS/AMDRadeonVADriver2"
sed 's/NinpiaVADriver/AMDRadeonVADriver2/g' "$HERE/NinpiaVADriver_Info.plist" \
   > "$OUT/AMDRadeonVADriver2.bundle/Contents/Info.plist"

clang $COMMON -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework VideoToolbox -framework IOSurface -framework IOKit \
  "$HERE/ninpia_av1_vt_decoder.c" -o "$OUT/NinpiaAV1VideoDecoder.bundle/Contents/MacOS/NinpiaAV1VideoDecoder"
cp "$HERE/NinpiaAV1VideoDecoder_Info.plist" "$OUT/NinpiaAV1VideoDecoder.bundle/Contents/Info.plist"

clang $COMMON -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework VideoToolbox -framework IOSurface -framework IOKit \
  "$HERE/ninpia_av1_vt_encoder.c" -o "$OUT/NinpiaAV1VideoEncoder.bundle/Contents/MacOS/NinpiaAV1VideoEncoder"
cp "$HERE/NinpiaAV1VideoEncoder_Info.plist" "$OUT/NinpiaAV1VideoEncoder.bundle/Contents/Info.plist"

for b in NinpiaVADriver.bundle AMDRadeonVADriver2.bundle NinpiaAV1VideoDecoder.bundle NinpiaAV1VideoEncoder.bundle; do
  plutil -lint "$OUT/$b/Contents/Info.plist" >/dev/null
  codesign --force --sign - "$OUT/$b" >/dev/null
  codesign --verify --strict "$OUT/$b"
done
echo "built ninpia VCN bundles in $OUT"
