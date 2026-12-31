#!/bin/bash
# ninpia_dp_on.sh <edid.bin> [plans dir] [WxH[@Hz]] — Light USB-C DP Alt Mode (Head 2 / Head 3).
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -euo pipefail

BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
PLANS_BASE="${DISP}/plans"
RUN_DIR="${BASE}/.run"
P="${BIN}/ninpiactl"
DMUB="${BIN}/ninpiadmub"
L="${BASE}/ninpiadmub.log"
mkdir -p "${RUN_DIR}"
cd "${DISP}" || exit 1

E="${1:-${RUN_DIR}/dp-edid.bin}"
PD="${2:-${RUN_DIR}/dp-plans}"
WANT="${3:-}"
PIPE="${PIPE:-2}"
DP_PORT="${DP_PORT:-$([ "${PIPE}" = "3" ] && echo 3 || echo 2)}"
export DP_PORT
echo "=== $(date '+%F %T') ninpia_dp_on (pipe ${PIPE} port ${DP_PORT})" >> "$L"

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

"${DMUB}" aux hpd >/dev/null 2>&1 || { echo "no DP sink on USB-C port ${DP_PORT}"; exit 1; }
fw_st="$("$P" regs 0x36a3 | awk '/^0x/{print $2}')"
fw_ver="$("$P" regs 0x36a4 | awk '/^0x/{print $2}')"
if [ "${fw_st:-}" != "0x00000003" ] || [ -z "${fw_ver:-}" ] || [ "${fw_ver}" = "0x00000000" ] || [ "${fw_ver}" = "0xffffffff" ]; then
    dmcub_sz=350880
    if [ -f "${DISP}/dcn_3_1_4_dmcub.bin" ]; then
        fbytes="$(stat -f%z "${DISP}/dcn_3_1_4_dmcub.bin" 2>/dev/null || echo 0)"
        [ "${fbytes}" -gt 256 ] && dmcub_sz=$(( fbytes - 256 ))
    fi
    "$P" loadfw "${DISP}/dcn_3_1_4_dmcub.bin" 256 "${dmcub_sz}" 51 0x900000 2>&1 | grep loadfw >> "$L" || true
    "${DMUB}" start "${DISP}/vbios.bin" >/dev/null 2>&1 || { echo "DMUB did not start"; exit 2; }
fi

rm -f "$E"
for _ in 1 2 3; do
    "${DMUB}" aux edid "$E" >/dev/null 2>&1 && [ "$(stat -f %z "$E" 2>/dev/null || echo 0)" -ge 128 ] && break
    sleep 1
done
[ -f "$E" ] && [ "$(stat -f %z "$E" 2>/dev/null || echo 0)" -ge 128 ] || { echo "DP EDID failed"; exit 5; }

link=""
for dtry in 1 2 3; do
    link="$("${DMUB}" dptrain 2>/dev/null | awk '/^link [0-9]/{print $2, $3}' || true)"
    [ -n "${link}" ] && break
    [ "${dtry}" -lt 3 ] && sleep 0.3
done
[ -n "${link}" ] || { echo "DP link training failed"; "${DMUB}" dpoff >/dev/null 2>&1 || true; exit 4; }
"${DMUB}" dpoff >/dev/null 2>&1 || true

rm -rf "${PD}"
T="${PLANS_BASE}/plan_dp"; FMT="${PLANS_BASE}/plan_fmt8.txt"
[ "${PIPE}" = "2" ] && { T="${PLANS_BASE}/plan_dp2"; FMT="${PLANS_BASE}/plan_fmt8_2.txt"; }
[ "${PIPE}" = "3" ] && { T="${PLANS_BASE}/plan_dp3"; FMT="${PLANS_BASE}/plan_fmt8_3.txt"; }

if /usr/bin/python3 "${DISP}/ninpiamode.py" "$E" "${PD}" ${WANT} --dp ${link} --pipe "${PIPE}" --dp-port "${DP_PORT}"; then
    PRE="${PD}/dp_pre.txt"; POST="${PD}/dp_post.txt"; PL="${PD}/dp_plane.txt"
else
    PRE="${T}_pre.txt"; POST="${T}_post.txt"; PL="${T}_plane.txt"
    mkdir -p "${PD}"
    echo "2560 1440 244800 2720 2608 2640 1500 1443 1448 0" > "${PD}/mode.txt"
fi

PMHZ="$(tr -dc '0-9' < "${PD}/pclk_mhz.txt" 2>/dev/null || echo 0)"
LRATE="$(echo "${link}" | awk '{print $2}')"
REQ_MHZ="${PMHZ:-0}"
[ "${LRATE:-0}" = "30" ] && [ "${REQ_MHZ}" -lt 810 ] && REQ_MHZ=810
[ "${REQ_MHZ}" -gt 340 ] && "${DMUB}" hdmipclk "${REQ_MHZ}" >> "$L" 2>&1 || true

otg0="$("$P" regs 0x5001 | awk '/^0x/{print $NF}')"; otg0=$(( ${otg0:-0} & 1 ))
otg1="$("$P" regs 0x5081 | awk '/^0x/{print $NF}')"; otg1=$(( ${otg1:-0} & 1 ))
otg2="$("$P" regs 0x5101 | awk '/^0x/{print $NF}')"; otg2=$(( ${otg2:-0} & 1 ))
otg3="$("$P" regs 0x5181 | awk '/^0x/{print $NF}')"; otg3=$(( ${otg3:-0} & 1 ))
cur176="$("$P" regs 0x176 | awk '/^0x/{print $NF}')"; cur176="${cur176:-0}"
mybit=0x10; [ "${PIPE}" = "2" ] && mybit=0x100; [ "${PIPE}" = "3" ] && mybit=0x1000
dpp176="$(printf '%x' $(( (cur176 & 1) | otg0 | (otg1 << 4) | (otg2 << 8) | (otg3 << 12) | mybit )))"

run_plan() {
    if grep -q '^w 176 ' "$1"; then
        local tmp="${RUN_DIR}/dp-on-plan-${PIPE}.txt"
        sed -E "s/^w 176 [0-9a-fA-F]+ /w 176 ${dpp176} /" "$1" > "${tmp}"
        "${DMUB}" run "${tmp}"
    else
        "${DMUB}" run "$1"
    fi
}

run_plan "${PRE}" >/dev/null 2>&1 || { echo "${PRE} failed"; exit 3; }
[ -f "${PD}/dp_audio.txt" ] && "${DMUB}" run "${PD}/dp_audio.txt" >/dev/null 2>&1 || true
LINK_REG=0x57c8; VID_REG=0x57cc
[ "${DP_PORT}" = "3" ] && { LINK_REG=0x58c8; VID_REG=0x58cc; }

link_up=0
for dtry in 1 2 3; do
    "${DMUB}" dptrain ${link} 2>/dev/null | grep -E "LINK UP|failed" || true
    lval="$("$P" regs "${LINK_REG}" 2>/dev/null | awk '/^0x/{print $2}')"
    if [ -n "${lval}" ] && [ $(( lval & 0x10 )) -eq 16 ]; then link_up=1; break; fi
    [ "${dtry}" -lt 3 ] && sleep 0.3
done
[ "${link_up}" -eq 1 ] || { echo "DP link not up (port ${DP_PORT})"; exit 4; }

for p in "${POST}" "${PL}" "${FMT}"; do
    run_plan "$p" >/dev/null 2>&1 || { echo "$p failed"; exit 3; }
done
D124="$("$P" regs 0x124 2>/dev/null | awk '/^0x/{print $2}')"
[ -n "${D124}" ] && "$P" wreg 0x124 "${D124}" 1 >/dev/null
"${DISP}/ninpia_streams.sh"
[ -f "${PD}/dp_audio_on.txt" ] && "${DMUB}" run "${PD}/dp_audio_on.txt" >/dev/null 2>&1 || true
echo "DP on (pipe ${PIPE}, port ${DP_PORT}): link ${link}, video $("$P" regs "${VID_REG}" | awk '/^0x/{print $2}')" | tee -a "$L"
