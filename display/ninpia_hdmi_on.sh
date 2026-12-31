#!/bin/bash
# ninpia_hdmi_on.sh — Light Head 1 HDMI 2.0 (>340 MHz SCDC supported) on DCN 3.1.4.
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
DDC="${BIN}/ninpiaddc"
L="${BASE}/ninpiadmub.log"
mkdir -p "${RUN_DIR}"
cd "${DISP}" || exit 1

echo "=== $(date '+%F %T') ninpia_hdmi_on" >> "$L"
hpd="$("$P" regs 0x53dc | awk '/^0x/{print $2}')"
[ $(( ${hpd:-0} & 0x10 )) -ne 0 ] || { echo "no monitor on HDMI (HPD 0x53dc = ${hpd:-?})"; exit 1; }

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

SIG="${PLANS_BASE}/plan_signal.txt"
PL="${PLANS_BASE}/plan_plane6.txt"
AUD="${PLANS_BASE}/plan_audio.txt"
[ "${MIRROR:-0}" = "1" ] && PL="${PLANS_BASE}/plan_plane.txt"
[ -n "${PLANS:-}" ] && [ -f "${PLANS}/plane.txt" ] && { SIG="${PLANS}/signal.txt"; PL="${PLANS}/plane.txt"; AUD="${PLANS}/audio.txt"; }

if [ -n "${PLANS:-}" ] && [ -f "${PLANS}/pclk_mhz.txt" ]; then
    PMHZ="$(tr -dc '0-9' < "${PLANS}/pclk_mhz.txt")"
    if [ "${PMHZ:-0}" -gt 340 ]; then
        "${DMUB}" hdmipclk "${PMHZ}" >> "$L" 2>&1 || true
    fi
fi

cur176="$("$P" regs 0x176 | awk '/^0x/{print $NF}')"; cur176="${cur176:-0}"
otg0="$("$P" regs 0x5001 | awk '/^0x/{print $NF}')"; otg0=$(( ${otg0:-0} & 1 ))
otg2="$("$P" regs 0x5101 | awk '/^0x/{print $NF}')"; otg2=$(( ${otg2:-0} & 1 ))
otg3="$("$P" regs 0x5181 | awk '/^0x/{print $NF}')"; otg3=$(( ${otg3:-0} & 1 ))
dpp176="$(printf '%x' $(( (cur176 & 1) | otg0 | 0x10 | (otg2 << 8) | (otg3 << 12) )))"
run_plan() {
    if grep -q '^w 176 ' "$1"; then
        sed -E "s/^w 176 [0-9a-fA-F]+ /w 176 ${dpp176} /" "$1" > "${RUN_DIR}/hdmi-on-plan.txt"
        "${DMUB}" run "${RUN_DIR}/hdmi-on-plan.txt"
    else
        "${DMUB}" run "$1"
    fi
}

for p in "${PLANS_BASE}/plan_init_off.txt" "${AUD}"; do
    run_plan "$p" >/dev/null 2>&1 || { echo "$p failed"; exit 3; }
done

SCDC_CFG=""
if [ -n "${PLANS:-}" ] && [ -f "${PLANS}/signal_pre.txt" ] && [ -f "${PLANS}/signal_link.txt" ]; then
    run_plan "${PLANS}/signal_pre.txt" >/dev/null 2>&1 || { echo "signal_pre failed"; exit 3; }
    if [ -f "${PLANS}/scdc.txt" ]; then
        SCDC_CFG="$(tr -dc '0-9' < "${PLANS}/scdc.txt")"
        sv="$("${DDC}" rd 0x54 0x01 1 2>/dev/null | tail -1 | awk '{print $NF}')"
        [ "${sv:-}" = "01" ] && "${DDC}" wr 0x54 0x02 0x01 >> "$L" 2>&1 || true
        scdc_ok=0
        for _ in 1 2 3; do
            if "${DDC}" wr 0x54 0x20 "0x0${SCDC_CFG}" >> "$L" 2>&1; then scdc_ok=1; break; fi
            sleep 0.05
        done
        if [ "${SCDC_CFG}" = "3" ] && [ "${scdc_ok}" -eq 0 ]; then
            echo "SCDC TMDS_CONFIG=0x03 write failed" | tee -a "$L"
            exit 5
        fi
        sleep 0.02
    fi
    run_plan "${PLANS}/signal_link.txt" >/dev/null 2>&1 || { echo "signal_link failed"; exit 3; }
else
    run_plan "${SIG}" >/dev/null 2>&1 || { echo "${SIG} failed"; exit 3; }
fi

for p in "${PL}" "${PLANS_BASE}/plan_fmt8.txt"; do
    run_plan "$p" >/dev/null 2>&1 || { echo "$p failed"; exit 3; }
done
"$P" wreg 0x5d28 0x80 1 >/dev/null; "$P" wreg 0x565c 0 1 >/dev/null
D124="$("$P" regs 0x124 2>/dev/null | awk '/^0x/{print $2}')"
[ -n "${D124}" ] && "$P" wreg 0x124 "${D124}" 1 >/dev/null
"${DISP}/ninpia_streams.sh"
[ -n "${PLANS:-}" ] && [ -f "${PLANS}/audio_on.txt" ] && "${DMUB}" run "${PLANS}/audio_on.txt" >/dev/null 2>&1 || true

if [ "${SCDC_CFG:-}" = "3" ]; then
    sleep 0.15
    for _ in 1 2 3; do
        line="$("${DDC}" rd 0x54 0x20 2 2>/dev/null | tail -1 || true)"
        set -- $line
        [ "${1:-}" = "03" ] && break
        "${DDC}" wr 0x54 0x02 0x01 >> "$L" 2>&1 || true
        "${DDC}" wr 0x54 0x20 0x03 >> "$L" 2>&1 || true
        sleep 0.25
    done
fi
echo "HDMI on: BE_EN $("$P" regs 0x5672 | awk '/^0x/{print $2}') OTG1 $("$P" regs 0x5081 | awk '/^0x/{print $2}')" | tee -a "$L"
