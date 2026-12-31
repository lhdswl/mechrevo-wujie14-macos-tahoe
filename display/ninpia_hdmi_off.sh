#!/bin/bash
# ninpia_hdmi_off.sh — Turn off Head 1 HDMI port cleanly on DCN 3.1.4.
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -u
BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
P="${BIN}/ninpiactl"
DMUB="${BIN}/ninpiadmub"
DDC="${BIN}/ninpiaddc"

GFXOFF_WAS="$(sysctl -n debug.ninpia_pm_gfxoff 2>/dev/null || echo 0)"
restore_gfxoff() {
    [ "${GFXOFF_WAS}" = "1" ] && sysctl -w debug.ninpia_pm_gfxoff=1 >/dev/null 2>&1 || true
}
trap restore_gfxoff EXIT
if [ "${GFXOFF_WAS}" = "1" ]; then
    sysctl -w debug.ninpia_pm_gfxoff=0 >/dev/null 2>&1 || true
    "$P" smu 0x1a 0 >/dev/null 2>&1 || true
    sleep 0.05
fi
"${DDC}" wr 0x54 0x20 0x00 >/dev/null 2>&1 || true
"${DMUB}" run "${DISP}/plans/plan_off.txt" >/dev/null 2>&1 || true
"${DISP}/ninpia_streams.sh"
echo "HDMI off: BE_EN $("$P" regs 0x5672 | awk '/^0x/{print $2}')"
