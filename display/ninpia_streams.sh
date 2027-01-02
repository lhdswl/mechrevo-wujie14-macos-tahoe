#!/bin/bash
# ninpia_streams.sh — Notify DMUB firmware of active display streams (GPINT 8).
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -u
P="/Users/Shared/ninpia/bin/ninpiactl"
DMUB="/Users/Shared/ninpia/bin/ninpiadmub"
r() { "$P" regs "$1" 2>/dev/null | awk '/^0x/{print $2}'; }
o1="$(r 0x5081)"; o2="$(r 0x5101)"; o3="$(r 0x5181)"
m=$(( 1 | (${o1:-0} & 1) << 1 | (${o2:-0} & 1) << 2 | (${o3:-0} & 1) << 3 ))
"$P" wreg 0x36b8 "$(printf '0x%x' $(( 0x10080000 | m )))" 1 >/dev/null 2>&1 || true
# Relax DCFCLK/DeepSleepDCFCLK back to 400/100 MHz when only internal eDP is active
# so disconnecting an external display does not leave FCLK/SOCCLK pinned at max DPM.
if [ "$m" -eq 1 ] && [ -x "${DMUB}" ]; then
    "${DMUB}" dcfrelax >/dev/null 2>&1 || true
fi
