#!/bin/bash
# ninpia_dp_off.sh — Turn off USB-C DP Alt Mode output cleanly (PIPE=1/2/3, DP_PORT=2/3).
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -u
BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
PLANS_BASE="${DISP}/plans"
P="${BIN}/ninpiactl"
DMUB="${BIN}/ninpiadmub"

PIPE="${PIPE:-2}"
DP_PORT="${DP_PORT:-$([ "${PIPE}" = "3" ] && echo 3 || echo 2)}"
export DP_PORT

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

T="${PLANS_BASE}/plan_dp"
[ "${PIPE}" = "2" ] && T="${PLANS_BASE}/plan_dp2"
[ "${PIPE}" = "3" ] && T="${PLANS_BASE}/plan_dp3"
"${DMUB}" run "${T}_off1.txt" >/dev/null 2>&1 || true
"${DMUB}" dpoff >/dev/null 2>&1 || true
"${DMUB}" run "${T}_off2.txt" >/dev/null 2>&1 || true
if [ "${PIPE}" = "2" ]; then
    cur="$("$P" regs 0x176 | awk '/^0x/{print $2}')"
    "$P" wreg 0x176 "$(printf '0x%x' $(( ${cur:-0} & ~0x100 )))" 1 >/dev/null 2>&1 || true
elif [ "${PIPE}" = "3" ]; then
    cur="$("$P" regs 0x176 | awk '/^0x/{print $2}')"
    "$P" wreg 0x176 "$(printf '0x%x' $(( ${cur:-0} & ~0x1000 )))" 1 >/dev/null 2>&1 || true
fi
"${DISP}/ninpia_streams.sh"
BE_REG=0x5772; [ "${DP_PORT}" = "3" ] && BE_REG=0x5872
echo "DP off (pipe ${PIPE}, port ${DP_PORT}): BE_EN $("$P" regs "${BE_REG}" | awk '/^0x/{print $2}')"
