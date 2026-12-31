#!/bin/sh
# Builds clean-room ninpia daemons (x86_64, minos 15.0) and validates shell daemons & display scripts.
# SPDX-License-Identifier: MIT
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
OUT="$ROOT/build/bin"
DISP_OUT="$ROOT/build/display"
mkdir -p "$OUT" "$DISP_OUT/plans"

export MACOSX_DEPLOYMENT_TARGET=15.0
CFLAGS="-O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=15.0"
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra -Werror -arch x86_64 -mmacosx-version-min=15.0"
S0IXD_CFLAGS="-O2 -Wall -Wno-unused-function -arch x86_64 -mmacosx-version-min=15.0"

clang $S0IXD_CFLAGS -framework IOKit -framework CoreFoundation -lobjc "$HERE/ninpias0ixd.c" -o "$OUT/ninpias0ixd"
clang $CFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiahdmid_wait.c" -o "$OUT/ninpiahdmid_wait"
clang++ $CXXFLAGS -framework IOKit -framework CoreFoundation "$HERE/ninpiappcd.cpp" -o "$OUT/ninpiappcd"
codesign --force --sign - "$OUT/ninpias0ixd" "$OUT/ninpiahdmid_wait" "$OUT/ninpiappcd" >/dev/null
codesign --verify --strict "$OUT/ninpias0ixd" "$OUT/ninpiahdmid_wait" "$OUT/ninpiappcd"

for shf in ninpiahdmid.sh ninpiappcd.sh ninpiaboot.sh; do
  bash -n "$HERE/$shf"
  install -m 0755 "$HERE/$shf" "$OUT/$shf"
done
for scf in verify_ninpia.sh test_ninpia_hil.sh test_ninpia_s0i3.sh ninpia_diag.sh; do
  bash -n "$ROOT/scripts/$scf"
  install -m 0755 "$ROOT/scripts/$scf" "$OUT/$scf"
done

for dsh in ninpia_edp_on.sh ninpia_hdmi_on.sh ninpia_hdmi_off.sh ninpia_dp_on.sh ninpia_dp_off.sh ninpia_streams.sh; do
  bash -n "$ROOT/display/$dsh"
  install -m 0755 "$ROOT/display/$dsh" "$DISP_OUT/$dsh"
done
python3 -m py_compile "$ROOT/display/ninpiamode.py"
install -m 0755 "$ROOT/display/ninpiamode.py" "$DISP_OUT/ninpiamode.py"
cp -f "$ROOT/display/plans/"plan_*.txt "$DISP_OUT/plans/"
echo "built ninpia daemons & display suite in $OUT and $DISP_OUT"
