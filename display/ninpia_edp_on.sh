#!/bin/bash
# ninpia_edp_on.sh — Clean-room zero-flash single-reveal eDP cold-retrain after True S0i3 (VDD=0).
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
# Use set -u (NOT set -e): a non-fatal helper error must never abort wake before edpkick + edpbl!
set -u

BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
RUN_DIR="${BASE}/.run"
LOCK_DIR="${RUN_DIR}/hdmid.lock"
P="${BIN}/ninpiactl"
DMUB="${BIN}/ninpiadmub"
USERWAKE="${BIN}/ninpia_userwake"
BRINGUP="${BIN}/ninpiabringup"
GFILE="${DISP}/edp_globals.txt"
L="${BASE}/s0i3-edpon.log"

mkdir -p "${RUN_DIR}"
cd "${DISP}" || exit 1

DUTY="${1:-0xc0008ca0}"
ZC_WANT="${2:-1}"
MMVM_WAS="${3:-1}"
if ! [[ "${DUTY}" =~ ^0[xX][0-9a-fA-F]{1,8}$ ]]; then
    DUTY="0xc0008ca0"
fi
DUTY_LOW=$(( DUTY & 0xFFFF ))
[ "${DUTY_LOW}" -lt 256 ] && DUTY="0xc0008ca0"

if [ -f "$L" ] && [ "$(stat -f %z "$L" 2>/dev/null || echo 0)" -gt 2097152 ]; then
    mv -f "$L" "${L}.prev" 2>/dev/null || true
fi

ACTIVE_FILE="${RUN_DIR}/edpon.active"
HELD_LOCK=0
CURTAIN_HELD=0
lock_dmub() {
    local i=0 owner=""
    until mkdir "${LOCK_DIR}" 2>/dev/null; do
        if [ -f "${LOCK_DIR}/pid" ]; then
            read -r owner < "${LOCK_DIR}/pid" 2>/dev/null || owner=""
            if [[ "${owner}" =~ ^[0-9]+$ ]] && ! kill -0 "${owner}" 2>/dev/null; then
                rm -rf "${LOCK_DIR}" 2>/dev/null || true
                continue
            fi
        elif [ "$i" -ge 15 ]; then
            # Legacy or crashed lock directory with no pid file: break after ~0.8s instead of 18s
            rm -rf "${LOCK_DIR}" 2>/dev/null || true
            i=0
            continue
        fi
        i=$((i + 1))
        [ "$i" -gt 200 ] && { rm -rf "${LOCK_DIR}" 2>/dev/null || true; i=0; }
        sleep 0.05
    done
    printf '%s\n' "$$" > "${LOCK_DIR}/pid" 2>/dev/null || true
    HELD_LOCK=1
}
unlock_dmub() {
    if [ "${HELD_LOCK}" -eq 1 ]; then
        rm -rf "${LOCK_DIR}" 2>/dev/null || true
        HELD_LOCK=0
    fi
}
cleanup_edpon() {
    if [ "${CURTAIN_HELD}" -eq 1 ]; then
        sysctl -w debug.ninpia_fb_wake_curtain=0 >/dev/null 2>&1 || true
        CURTAIN_HELD=0
    fi
    rm -f "${ACTIVE_FILE}" 2>/dev/null || true
    unlock_dmub
}
trap cleanup_edpon EXIT INT TERM

wake_vcn() {
    local gfxoff_was vps fc lo hi
    gfxoff_was="$(sysctl -n debug.ninpia_pm_gfxoff 2>/dev/null || echo 1)"
    if [ "${gfxoff_was}" = "1" ]; then
        sysctl -w debug.ninpia_pm_gfxoff=0 >> "$L" 2>&1 || true
    fi
    "$P" smu 0x1a 0 >/dev/null 2>&1 || true
    if [ "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" = "1" ]; then
        vps="$("$P" regs 0x7e02 2>/dev/null | awk '/^0x/{print $2}')"
        if [ "${vps}" = "0x00000101" ]; then
            "$P" wreg 0x7e02 0x00000105 >/dev/null 2>&1 || true
            echo "edp-on: vcn still adopted; restored UVD_POWER_STATUS 0x101->0x105" >> "$L"
        fi
        if [ "${MMVM_WAS}" = "1" ] && [ "$(sysctl -n debug.ninpia_mmvm 2>/dev/null || echo 0)" != "1" ]; then
            sysctl -w debug.ninpia_mmvm=1 >> "$L" 2>&1 || true
        fi
    else
        sysctl -w debug.ninpia_mmvm=0 >> "$L" 2>&1 || true
        if [ -x "${BRINGUP}" ] && [ -d "${BASE}/fw" ]; then
            "${BRINGUP}" vcn "${BASE}/fw" >> "$L" 2>&1 || true
            if [ "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" = "1" ] && [ "${MMVM_WAS}" = "1" ]; then
                sysctl -w debug.ninpia_mmvm=1 >> "$L" 2>&1 || true
                "$P" vcn-prime >> "$L" 2>&1 || true
            fi
        fi
    fi
    # Restore GCVM protection-fault default page if wiped by deep S0i3 (VDD=0)
    "$P" smu 0x1a 0 >/dev/null 2>&1 || true
    fc="$("$P" regs 0x2824 2>/dev/null | awk '/^0x/{print $2}')"
    if [ "${fc}" = "0x00000000" ]; then
        lo="$("$P" regs 0x1a70f 2>/dev/null | awk '/^0x/{print $2}')"
        hi="$("$P" regs 0x1a710 2>/dev/null | awk '/^0x/{print $2}')"
        if [ -n "${lo}" ] && [ "${lo}" != "0x00000000" ]; then
            "$P" wreg 0x282b "${lo}" >/dev/null 2>&1 || true
            "$P" wreg 0x282c "${hi:-0x0}" >/dev/null 2>&1 || true
            "$P" wreg 0x2824 0x1ffe >/dev/null 2>&1 || true
            "$P" wreg 0x291c 0x00f80001 >/dev/null 2>&1 || true
            echo "edp-on: restored GCVM protection-fault default page (${hi}:${lo})" >> "$L"
        fi
    fi
    if [ "${gfxoff_was}" = "1" ]; then
        sysctl -w debug.ninpia_pm_gfxoff=1 >> "$L" 2>&1 || true
    fi
}

log_wake_health() {
    local tag="$1"
    {
        printf 'edp-on: HEALTH[%s] wf=%s stage=%s fence_ok=%s grbm=%s l2=%s db=%s gc_rest=%s vcn=%s dark=%s iop=%s\n' \
            "$tag" \
            "$(sysctl -n debug.ninpia_wake_flags 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_wake_stage 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_wake_fence_ok 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_wake_grbm 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_wake_l2 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_wake_db 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_pm_gc_s0i3_restores 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_fb_bl_dark 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo '?')"
        printf 'edp-on: HEALTH[%s] hang: %s | gcfault: %s\n' \
            "$tag" \
            "$(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo '?')" \
            "$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo '?')"
    } >> "$L" 2>&1
}

# DisallowGfxOff before touching SMU/DCN/MMHUB
"$P" smu 0x1a 0 >/dev/null 2>&1 || true

# Fast check: if Pipe 0 never lost VDD (shallow sleep), skip cold link retrain (panel-agnostic bitmasks)
OTG0="$("$P" regs 0x5001 2>/dev/null | awk '/^0x/{print $2}')"
VID0="$("$P" regs 0x55cc 2>/dev/null | awk '/^0x/{print $2}')"
BL0="$("$P" regs 0x63d4 2>/dev/null | awk '/^0x/{print $2}')"
DET0="$("$P" regs 0x397b 2>/dev/null | awk '/^0x/{print $2}')"
if [[ "${OTG0:-}" =~ ^0x[0-9a-fA-F]+$ && "${VID0:-}" =~ ^0x[0-9a-fA-F]+$ && "${BL0:-}" =~ ^0x[0-9a-fA-F]+$ && "${DET0:-}" =~ ^0x[0-9a-fA-F]+$ ]] && \
   [ $(( OTG0 & 1 )) -eq 1 ] && [ $(( VID0 & 1 )) -eq 1 ] && [ $(( BL0 & 0x11 )) -eq 17 ] && [ $(( DET0 & 0xFF )) -ne 0 ]; then
    echo "$(date '+%F %T') edp-on: Pipe 0 already lit (OTG0=$OTG0 VID0=$VID0 BL0=$BL0 DET0=$DET0)" >> "$L"
    # Always drop any leftover wake_curtain=1 armed during willSleep before exiting shallow path
    sysctl -w debug.ninpia_fb_wake_curtain=0 >/dev/null 2>&1 || true
    wake_vcn
    if [ "${ZC_WANT}" = "1" ] && [ ! -e "${BASE}/zerocopy-off" ]; then
        sysctl -w debug.ninpia_fb_zerocopy=1 >/dev/null 2>&1 || true
    fi
    exit 0
fi

# Select eDP Pipe 0 register plans: use auto-captured host plans on non-2880x1800 panels
# (or when NINPIA_EDP_USE_HOST_PLANS=1), keeping proven golden 2880x1800 plans on WUJIE 14.
PLAN_PRE="${DISP}/plans/plan_edp_pre.txt"
PLAN_POST="${DISP}/plans/plan_edp_post.txt"
PLAN_PLANE="${DISP}/plans/plan_edp_plane.txt"
HOST_W="$(awk '$1=="w"{print strtonum("0x"$2)}' "${DISP}/edp_link_host.txt" 2>/dev/null || true)"
HOST_H="$(awk '$1=="h"{print strtonum("0x"$2)}' "${DISP}/edp_link_host.txt" 2>/dev/null || true)"
if [ -z "${HOST_W}" ] || [ -z "${HOST_H}" ]; then
    HOST_W="$(python3 -c 'import re,pathlib; p=pathlib.Path("/Users/Shared/ninpia/display/edp_link_host.txt"); t=p.read_text() if p.exists() else ""; m=re.search(r"^w\s+([0-9a-fA-F]+)",t,re.M); print(int(m.group(1),16) if m else "")' 2>/dev/null || true)"
    HOST_H="$(python3 -c 'import re,pathlib; p=pathlib.Path("/Users/Shared/ninpia/display/edp_link_host.txt"); t=p.read_text() if p.exists() else ""; m=re.search(r"^h\s+([0-9a-fA-F]+)",t,re.M); print(int(m.group(1),16) if m else "")' 2>/dev/null || true)"
fi
if [ -s "${DISP}/plans/plan_edp_pre_host.txt" ] && [ -s "${DISP}/plans/plan_edp_post_host.txt" ] && [ -s "${DISP}/plans/plan_edp_plane_host.txt" ]; then
    if [ "${NINPIA_EDP_USE_HOST_PLANS:-0}" = "1" ] || { [ -n "${HOST_W}" ] && [ -n "${HOST_H}" ] && { [ "${HOST_W}" != "2880" ] || [ "${HOST_H}" != "1800" ]; }; }; then
        PLAN_PRE="${DISP}/plans/plan_edp_pre_host.txt"
        PLAN_POST="${DISP}/plans/plan_edp_post_host.txt"
        PLAN_PLANE="${DISP}/plans/plan_edp_plane_host.txt"
    fi
fi

# Engage S0i3 wake curtain: freezes kernel BLON, DRR, MPCC OGAM, and DCN VMID15 Zero-Copy
# (while keeping WC BAR0 linear VRAM +0x0 blits active) until edpkick finishes latching VMID=0.
printf '%s\n' "$$" > "${ACTIVE_FILE}" 2>/dev/null || true
CURTAIN_HELD=1
sysctl -w debug.ninpia_fb_wake_curtain=1 debug.ninpia_fb_zerocopy=0 >/dev/null 2>&1 || true

load_dmub_fw() {
    local try fw_file="${DISP}/dcn_3_1_4_dmcub.bin" fw_sz=350880
    if [ -f "${fw_file}" ]; then
        local fbytes
        fbytes="$(stat -f%z "${fw_file}" 2>/dev/null || echo 0)"
        [ "${fbytes}" -gt 256 ] && fw_sz=$(( fbytes - 256 ))
    fi
    for try in 1 2 3; do
        if "$P" loadfw "${fw_file}" 256 "${fw_sz}" 51 0x900000; then
            return 0
        fi
        echo "edp-on: loadfw DMUB attempt ${try}/3 failed; retrying..."
        sleep 0.1
    done
    echo "edp-on: loadfw DMUB FAILED after 3 attempts"
    return 1
}

lock_dmub
{
    echo "=== $(date '+%F %T') edp-on start (pre OTG0=${OTG0:-?} VID0=${VID0:-?} BL0=${BL0:-?} DET0=${DET0:-?}) ==="
    "${DMUB}" edpclks
    "${DMUB}" edppwm "${DUTY}"

    # Phase A: Cold UNIPHY_A PHY PLL calibration from VDD=0
    DMUB_COLD_Z10=0
    if [ "${BL0:-}" = "0x00000000" ] && [ "${DET0:-}" = "0x00000000" ]; then
        DMUB_COLD_Z10=1
        echo "edp-on: WARN cold DCN/Z10 state detected (OTG0=${OTG0:-?} BL0=0 DET0=0) -> issuing DMUB DCN_RESTORE"
    fi
    load_dmub_fw || echo "edp-on: WARN Phase-A loadfw failed; continuing to DMUB start"
    "${DMUB}" start "${DISP}/vbios.bin" || echo "edp-on: WARN Phase-A DMUB start returned $?"
    "${DMUB}" cmd 0x0000000104000348 0 || true
    if [ "${DMUB_COLD_Z10}" -eq 1 ]; then
        "${DMUB}" cmd 0x0000000000000048 0 || true
    fi
    "${DMUB}" edpvdd || echo "edp-on: WARN edpvdd returned $?"
    "${DMUB}" edpwarmup || echo "edp-on: WARN edpwarmup returned $?"

    # Phase B: Clean DMUB + HUBBUB/DCCG + OTG0/DIG0/DP0 pre-plan + 4-lane 5.40 Gbps link train
    TRAIN_OK=0
    for ATT in 1 2 3; do
        echo "edp-on: warm link-train attempt ${ATT}/3..."
        load_dmub_fw || true
        "${DMUB}" start "${DISP}/vbios.bin" || true
        "${DMUB}" edpglobals "${GFILE}" || true
        "${DMUB}" edpdccg "${GFILE}" || true
        "${DMUB}" run "${PLAN_PRE}" || true
        if "${DMUB}" edptrain; then
            TRAIN_OK=1
            break
        fi
        sleep 0.05
    done
    if [ "${TRAIN_OK}" -ne 1 ]; then
        echo "edp-on: ERROR edptrain did not converge after 3 attempts; keeping BLON=0 to prevent white-screen flash"
    fi

    # Enable DP0 video stream & Pipe 0 plane under continuous OPP0 DPG0 pure-black curtain (0x31)
    "${DMUB}" edpblack || true
    "${DMUB}" run "${PLAN_POST}" || true
    "${DMUB}" run "${PLAN_PLANE}" || true
    "${DMUB}" edppostplane "${GFILE}" || true
    D124="$("$P" regs 0x124 2>/dev/null | awk '/^0x/{print $2}')"
    [ -n "${D124}" ] && "$P" wreg 0x124 "${D124}" 1 >/dev/null || true
    "${DISP}/ninpia_streams.sh" || true
    "${DMUB}" edppwm "${DUTY}" || true
} >> "$L" 2>&1
unlock_dmub

wake_vcn
log_wake_health "pre-ws"

# Two-stage zero-blit, zero-flash unveil:
#  1. Under wake_curtain=1 (Full), zero linear BAR0 VRAM+0x0 (edpclear) and latch HUBP0 onto
#     pure black (edpkick) with BLON=0.
#  2. Switch to wake_curtain=2 (BLON-only curtain) + arm DCN VMID15 Zero-Copy BEFORE waking
#     WindowServer, so Frame #1/#2 silently initialize Head 0's 5-slot ZC PT, switch 8/10-bit
#     format, and latch the live desktop onto HUBP0 while BLON stays strictly 0 (zero flash!).
#  3. Wait for WindowServer live frames (+1 VBLANK scanout settle), THEN drop wake_curtain=0
#     and let edpbl assert BLON=1 aligned on VBLANK in ONE clean, flash-free reveal!
PANEL_OK=0
lock_dmub
{
    "${DMUB}" edpclear || true
    "${DMUB}" edpkick
} >> "$L" 2>&1
unlock_dmub

ZC0="$(sysctl -n debug.ninpia_fb_zc_flips 2>/dev/null || echo 0)"
ZC1="${ZC0}"
if [ "${ZC_WANT}" = "1" ] && [ ! -e "${BASE}/zerocopy-off" ]; then
    sysctl -w debug.ninpia_fb_zc_faults=0 debug.ninpia_fb_zerocopy=1 debug.ninpia_fb_wake_curtain=2 >> "$L" 2>&1 || true
else
    sysctl -w debug.ninpia_fb_wake_curtain=2 >> "$L" 2>&1 || true
fi

IOP0="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
DARK0="$(sysctl -n debug.ninpia_fb_bl_dark 2>/dev/null || echo '?')"
sysctl -w debug.ninpia_fb_wake=1 debug.ninpia_disp_resume=1 >> "$L" 2>&1 || true
DARK1="$(sysctl -n debug.ninpia_fb_bl_dark 2>/dev/null || echo '?')"
if [ -x "${USERWAKE}" ]; then
    "${USERWAKE}" 45 >> "$L" 2>&1 &
fi
IOP1="${IOP0}"
for i in $(seq 1 100); do
    IOP1="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
    if [ $(( IOP1 - IOP0 )) -ge 4 ]; then
        if [ "${ZC_WANT}" = "1" ] && [ ! -e "${BASE}/zerocopy-off" ]; then
            ZC1="$(sysctl -n debug.ninpia_fb_zc_flips 2>/dev/null || echo 0)"
            if [ $(( ZC1 - ZC0 )) -ge 3 ] || [ "$i" -ge 40 ]; then
                break
            fi
        else
            break
        fi
    elif [ $(( IOP1 - IOP0 )) -ge 2 ] && [ "$i" -ge 35 ]; then
        break
    fi
    if [ "$i" -eq 40 ] && [ "${IOP1}" -eq "${IOP0}" ]; then
        sysctl -w debug.ninpia_fb_wake=1 debug.ninpia_disp_resume=1 >> "$L" 2>&1 || true
    fi
    sleep 0.02
done
if [ "${IOP1}" -eq "${IOP0}" ]; then
    echo "edp-on: WARN iop_ok stalled at ${IOP0} after 2.0s; retrying wake" >> "$L"
    sysctl -w debug.ninpia_fb_wake=1 debug.ninpia_disp_resume=1 >> "$L" 2>&1 || true
    [ -x "${USERWAKE}" ] && "${USERWAKE}" 45 >> "$L" 2>&1 &
    for _ in $(seq 1 30); do
        IOP1="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
        [ $(( IOP1 - IOP0 )) -ge 1 ] && break
        sleep 0.02
    done
fi
# Allow 3-4 full VBLANKs under BLON=0 curtain (60 ms @ <=60 Hz, 40 ms @ 120 Hz) so active
# OTG0_V_TOTAL (60/120 Hz), HUBP0 VMID15 address, and loginwindow 8->10-bit format switch
# latch completely before backlight reveals the panel in one clean, flash-free step.
DRR_PRE="$(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null || true)"
MODE_MHZ="$(echo "${DRR_PRE}" | sed -n 's/.*mode_mhz=\([0-9]*\).*/\1/p')"
if [ -n "${MODE_MHZ}" ] && [ "${MODE_MHZ}" -le 65000 ]; then
    sleep 0.06
else
    sleep 0.04
fi
DARK2="$(sysctl -n debug.ninpia_fb_bl_dark 2>/dev/null || echo '?')"
DISP_PRE="$(sysctl -n debug.ninpia_disp_stat 2>/dev/null || true)"
echo "edp-on: WindowServer frames iop_ok=${IOP0}->${IOP1} dark=${DARK0}->${DARK1}->${DARK2} | ${DISP_PRE}" >> "$L"
if [ "${IOP1:-$IOP0}" -eq "${IOP0}" ]; then
    log_wake_health "ws-stalled"
fi

if [ "${ZC_WANT}" = "1" ] && [ ! -e "${BASE}/zerocopy-off" ]; then
    ZC1="$(sysctl -n debug.ninpia_fb_zc_flips 2>/dev/null || echo 0)"
    FST="$("$P" regs 0x3a8c 2>/dev/null | awk '/^0x/{print $2}')"
    ZCNOW="$(sysctl -n debug.ninpia_fb_zerocopy 2>/dev/null || echo 0)"
    if { [ -n "${FST}" ] && [ "${FST}" != "0x00000000" ]; } || [ "${ZCNOW}" != "1" ]; then
        echo "edp-on: DCN VMID15 faulted (FAULT=${FST:-?} zc=${ZCNOW}) — reverting to WC BAR0 + edpkick" >> "$L"
        sysctl -w debug.ninpia_fb_zerocopy=0 >> "$L" 2>&1 || true
        lock_dmub
        "${DMUB}" edpkick >> "$L" 2>&1 || true
        unlock_dmub
    else
        echo "edp-on: DCN VMID15 Zero-Copy active from Frame #1 (flips=${ZC0}->${ZC1} FAULT=0x00000000)" >> "$L"
    fi
fi

# Assert BLON=1 aligned on VBLANK ONLY when eDP link training actually converged (TRAIN_OK=1)!
# Driving BLON=1 onto an untrained eDP panel causes a solid physical white screen on IPS panels.
lock_dmub
{
    PRE_VMIN="$("$P" regs 0x4ff0 2>/dev/null | awk '/^0x/{print $2}')"
    PRE_VCTL="$("$P" regs 0x4ff3 2>/dev/null | awk '/^0x/{print $2}')"
    if [ "${TRAIN_OK}" -eq 1 ]; then
        "${DMUB}" edpbl "${DUTY}"
    else
        echo "edp-on: SKIPPING edpbl (TRAIN_OK=0) — keeping backlight dark to avoid white screen"
    fi
    FIN_OTG="$("$P" regs 0x5001 2>/dev/null | awk '/^0x/{print $2}')"
    FIN_VID="$("$P" regs 0x55cc 2>/dev/null | awk '/^0x/{print $2}')"
    FIN_LINK="$("$P" regs 0x55c8 2>/dev/null | awk '/^0x/{print $2}')"
    FIN_BL0="$("$P" regs 0x63d4 2>/dev/null | awk '/^0x/{print $2}')"
    FIN_FLT="$("$P" regs 0x3a8c 2>/dev/null | awk '/^0x/{print $2}')"
    FIN_PWR="$("$P" regs 0x63d5 2>/dev/null | awk '/^0x/{print $2}')"
    if [ "${TRAIN_OK}" -eq 1 ] && [ -n "${FIN_LINK}" ] && [ "${FIN_LINK}" != "0x00000000" ] && [ -n "${FIN_BL0}" ] && [ $(( FIN_BL0 & 0x11 )) -eq 17 ]; then
        echo "=== $(date '+%F %T') edp-on PANEL LIT (OTG0=${FIN_OTG} VID0=${FIN_VID} LINK=${FIN_LINK} BL0=${FIN_BL0} VMIN=${PRE_VMIN:-?} VCTL=${PRE_VCTL:-?} FAULT=${FIN_FLT}) ==="
    else
        echo "=== $(date '+%F %T') edp-on PANEL DARK FAILED (train=${TRAIN_OK} OTG0=${FIN_OTG:-?} VID0=${FIN_VID:-?} LINK=${FIN_LINK:-?} BL0=${FIN_BL0:-?} PWRSEQ_ST=${FIN_PWR:-?} FAULT=${FIN_FLT:-?}) ==="
    fi
} >> "$L" 2>&1
unlock_dmub

sysctl -w debug.ninpia_fb_wake_curtain=0 >> "$L" 2>&1 || true
CURTAIN_HELD=0

FIN_LINK_CHK="$("$P" regs 0x55c8 2>/dev/null | awk '/^0x/{print $2}')"
FIN_BL0_CHK="$("$P" regs 0x63d4 2>/dev/null | awk '/^0x/{print $2}')"
if [ "${TRAIN_OK}" -eq 1 ] && [ -n "${FIN_LINK_CHK}" ] && [ "${FIN_LINK_CHK}" != "0x00000000" ] && [ -n "${FIN_BL0_CHK}" ] && [ $(( FIN_BL0_CHK & 0x11 )) -eq 17 ]; then
    PANEL_OK=1
fi
rm -f "${ACTIVE_FILE}" 2>/dev/null || true

log_wake_health "post-wake"
chmod 644 "$L" 2>/dev/null || true

# One-shot zero-overhead post-wake WindowServer spin flight-recorder (+10s / +20s)
if [ "${EDPON_WS_SPIN_WATCH:-1}" = "1" ] && [ -x /usr/bin/sample ]; then
    (
        for delay in 10 10; do
            sleep "$delay"
            WS_PID="$(pgrep -x WindowServer 2>/dev/null | head -n 1 || true)"
            [ -z "${WS_PID}" ] && exit 0
            MAX_TCPU="$(ps -M -p "${WS_PID}" -o pcpu= 2>/dev/null | awk 'NR>1 && ($NF+0) > m { m = $NF+0 } END { printf "%.1f", m+0 }')"
            IS_SPIN="$(awk -v c="${MAX_TCPU:-0}" 'BEGIN { print (c >= 85.0) ? 1 : 0 }')"
            if [ "${IS_SPIN}" = "1" ]; then
                OUT="${BASE}/wake-ws-spin-last.txt"
                /usr/bin/sample "${WS_PID}" 2 -mayDie -f "${OUT}" >/dev/null 2>&1 || true
                chmod 644 "${OUT}" 2>/dev/null || true
                echo "edp-on: WARN post-wake WindowServer thread spin detected (max_tcpu=${MAX_TCPU}% pid=${WS_PID}) -> captured ${OUT}" >> "$L" 2>&1 || true
                exit 0
            fi
        done
    ) </dev/null >/dev/null 2>&1 &
fi
if [ "${PANEL_OK}" -ne 1 ]; then
    exit 4
fi
exit 0
