#!/bin/bash
# ninpiaboot.sh — Clean-room single-stage fail-safe AMD Phoenix boot orchestrator for ninpia.
# SPDX-License-Identifier: MIT
set -eu

BASE="/Users/Shared/ninpia"
CTL="${BASE}/ctl"
BIN="${BASE}/bin"
FW="${BASE}/fw"
LOG="/var/log/ninpiaboot.log"
MARK="/var/db/ninpiaboot.pending"
OFF="${BASE}/boot-off"
DR="/Library/Logs/DiagnosticReports"

mkdir -p "${CTL}" "${BASE}/.run"
rm -rf "${BASE}/.run/hdmid.lock" "${BASE}/.run/edpon.active" 2>/dev/null || true
exec >> "${LOG}" 2>&1
echo "=== [$(date '+%Y-%m-%d %H:%M:%S')] ninpiaboot starting ==="

release_hold() {
    sysctl -w debug.ninpia_fb_hold=0 >/dev/null 2>&1 || true
}

nv_commit() {
    nvram IONVRAM-FORCESYNCNOW-PROPERTY=ninpiafb >/dev/null 2>&1 || true
}

m2_fail() {
    echo "FAILSAFE ($1): setting ninpiafb-boot=0 + boot-off and rebooting cleanly"
    touch "${OFF}"
    nvram ninpiafb-boot=0 >/dev/null 2>&1 || true
    nv_commit
    rm -f "${MARK}" "${BASE}/boot-m2"
    sync
    sleep 1
    shutdown -r now
    exit 0
}

if [[ -e "${OFF}" ]]; then
    echo "kill switch ${OFF} present; releasing hold and exiting"
    release_hold
    exit 0
fi

if [[ -e "${MARK}" ]]; then
    echo "previous boot attempt did not finish; disarming ninpiafb-boot=0 and exiting safely"
    touch "${OFF}"
    rm -f "${MARK}"
    nvram ninpiafb-boot=0 >/dev/null 2>&1 || true
    nv_commit
    release_hold
    exit 0
fi

# 1. Wait for NinpiaKMD service registration
KMD_OK=0
for _ in $(seq 1 150); do
    if "${BIN}/ninpiactl" info >/dev/null 2>&1; then
        KMD_OK=1
        break
    fi
    sleep 0.2
done
if [[ "${KMD_OK}" -ne 1 ]]; then
    echo "NinpiaKMD not loaded; releasing hold"
    release_hold
    exit 0
fi

# Wait up to 10s for NinpiaAMDFramebuffer (M2) specifically unless explicitly disabled
M2=0
FB_BOOT_VAL=$(nvram ninpiafb-boot 2>/dev/null | awk '{print $2}' || true)
BOOT_ARGS=$(nvram boot-args 2>/dev/null || true)
if [[ "${FB_BOOT_VAL}" != "0" && "${BOOT_ARGS}" != *"-ninpiadisplayoff"* ]]; then
    for _ in $(seq 1 50); do
        if ioreg -rc NinpiaAMDFramebuffer -d0 2>/dev/null | grep -q NinpiaAMDFramebuffer; then
            M2=1
            break
        fi
        sleep 0.2
    done
fi
echo "NinpiaAMDFramebuffer on panel: ${M2}"

touch "${MARK}"
sync

# 2. Enable embedded AMD CPPC inside NinpiaS0ix
sysctl -w debug.ninpia_cppc_enable=1 >/dev/null 2>&1 || true

# 3. Keep GPU PM/GFXOFF quiescent during PSP/MES/GFX/VCN cold bringup
sysctl -w debug.ninpia_pm_gfxoff=0 debug.ninpia_pm_cg=0 debug.ninpia_pm_mode=0 >/dev/null 2>&1 || true

# 4. Run full clean-room hardware bringup (PSP -> 17 IP FWs -> RLC -> SMU -> GART -> MES/KIQ -> GFX+Compute -> VCN -> claim)
if ! "${BIN}/ninpiabringup" all "${FW}"; then
    if [[ "${M2}" -eq 1 ]]; then
        m2_fail "ninpiabringup failed"
    fi
    echo "ninpiabringup failed (non-M2); releasing hold"
    release_hold
    rm -f "${MARK}"
    exit 1
fi

# 5. Enable MMHUB 3.0.1 VM if VCN adopted, auto-capture host eDP cold-boot S0i3 plans once
#    while GOP native Pipe 0 is unscaled & lit, and wait for NinpiaAccelerator to attach after claim
if [[ "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" -eq 1 ]]; then
    sysctl -w debug.ninpia_mmvm=1 >/dev/null 2>&1 || true
fi
if [[ -x "${BIN}/ninpiadmub" ]] && { [[ ! -s "${BASE}/display/edp_link_host.txt" ]] || ! grep -q '^vrr_ok ' "${BASE}/display/edp_link_host.txt" 2>/dev/null; }; then
    "${BIN}/ninpiadmub" edpcapture "${BASE}/display" || true
fi
for _ in $(seq 1 100); do
    if ioreg -rc NinpiaAccelerator -d0 2>/dev/null | grep -q NinpiaAccelerator; then
        break
    fi
    sleep 0.2
done

# 6. Enable display hardware features (gate DRR strictly on hardware DPCD/EDID VRR probe so
#    non-VRR / fixed-Hz eDP panels never get 48 Hz V_TOTAL banding on desktop entry!),
#    release busy-hold for WindowServer, wait for NinpiaAccelerator sysctls, and arm PM/GFXOFF + ZC
DRR_BOOT_EN=1
DRR_BOOT_IDLE_HZ=48
if [[ -s "${BASE}/display/edp_link_host.txt" ]]; then
    VRR_OK_HEX="$(awk '$1=="vrr_ok"{print $2; exit}' "${BASE}/display/edp_link_host.txt" 2>/dev/null || true)"
    VRR_MIN_HEX="$(awk '$1=="vrr_min_hz"{print $2; exit}' "${BASE}/display/edp_link_host.txt" 2>/dev/null || true)"
    if [[ "${VRR_OK_HEX}" == "0" ]]; then
        DRR_BOOT_EN=0
    fi
    if [[ "${VRR_MIN_HEX}" =~ ^[0-9a-fA-F]+$ ]]; then
        VRR_MIN_DEC=$(( 16#${VRR_MIN_HEX} ))
        if [[ "${VRR_MIN_DEC}" -ge 48 && "${VRR_MIN_DEC}" -le 120 ]]; then
            DRR_BOOT_IDLE_HZ="${VRR_MIN_DEC}"
        fi
    fi
fi
sysctl -w "debug.ninpia_fb_drr=${DRR_BOOT_EN}" "debug.ninpia_fb_drr_idle_hz=${DRR_BOOT_IDLE_HZ}" debug.ninpia_fb_gamma=1 debug.ninpia_av1_cap=1 >/dev/null 2>&1 || true
BEFORE_WS=$(ls "${DR}" 2>/dev/null | grep -c '^WindowServer[-_]' || true)
release_hold
echo "Display released to WindowServer at $(date '+%T')"

for _ in $(seq 1 50); do
    if sysctl -n debug.ninpia_disp_iop_ok >/dev/null 2>&1; then
        break
    fi
    sleep 0.2
done

# Wait for WindowServer to render live frames AND finish any boot-time HiDPI mode-switch
# (stable scl= geometry across 2 ticks + >=12 frames) BEFORE arming VMID15 Zero-Copy
# (prevents cold-boot mode-switch vs VMID15 race causing FAULT_ADDR=0x0_08000000 on 2560x1600 panels).
if [[ "${M2}" -eq 1 ]]; then
    PREV_SCL=""
    STABLE_TICKS=0
    for _ in $(seq 1 30); do
        IOP_NOW="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
        CUR_SCL="$(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null | sed -n 's/.*\(scl=[^ ]*\).*/\1/p' || true)"
        if [[ "${IOP_NOW}" -ge 12 ]]; then
            if [[ -n "${CUR_SCL}" && "${CUR_SCL}" == "${PREV_SCL}" ]]; then
                STABLE_TICKS=$(( STABLE_TICKS + 1 ))
                if [[ "${STABLE_TICKS}" -ge 2 ]]; then
                    break
                fi
            else
                STABLE_TICKS=0
            fi
        fi
        PREV_SCL="${CUR_SCL}"
        sleep 0.5
    done
    sleep 0.5
fi

if [[ ! -e "${BASE}/zerocopy-off" ]]; then
    sysctl -w debug.ninpia_fb_zc_faults=0 debug.ninpia_fb_zerocopy=1 >/dev/null 2>&1 || true
fi

if [[ ! -e "${BASE}/gfxoff-off" ]]; then
    sleep 2
    sysctl -w debug.ninpia_pm_cg=1 >/dev/null 2>&1 || true
    sleep 0.3
    sysctl -w debug.ninpia_pm_gfxoff=1 debug.ninpia_pm_mode=3 debug.ninpia_irq_fence=1 >/dev/null 2>&1 || true
fi

# Prime VCN 4.0.2 SMU_DPM_IF (releases cold-boot VCLK=2400/DCLK=2057 -> 800/800 MHz) and
# relax UEFI BIOS GOP DCFCLK/DeepSleepDCFCLK to 400/100 MHz so cold-boot VDDCR_SOC idles ~0.5 W.
if [[ "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" -eq 1 ]]; then
    "${BIN}/ninpiactl" vcn-prime >/dev/null 2>&1 || true
fi
if [[ -x "${BIN}/ninpiadmub" ]]; then
    "${BIN}/ninpiadmub" dcfrelax >/dev/null 2>&1 || true
fi

# 7. Fast 15-second WindowServer stability gate (after live frame confirmation) before arming S0i3 DCN
if [[ "${M2}" -eq 1 ]]; then
    for ((t = 0; t < 15; t += 3)); do
        sleep 3
        NOW_WS=$(ls "${DR}" 2>/dev/null | grep -c '^WindowServer[-_]' || true)
        if (( NOW_WS - BEFORE_WS >= 3 )); then
            m2_fail "WindowServer crashed $((NOW_WS - BEFORE_WS)) times within 15s"
        fi
    done
    pgrep -qx WindowServer || m2_fail "WindowServer not running after 15s"
    [[ -e "${BASE}/boot-m2" ]] && nvram ninpiafb-boot=1 && nv_commit
fi

# Honor ctl/sleep-mode (Issue #13): only arm DCN S0i3=127 when sleep-mode is s0i3 (or unset);
# never overwrite shallow/display policy (dcn_s0i3=0) set earlier by ninpiappcd.
SLEEP_MODE_REQ="$(tr -d '[:space:]' < "${CTL}/sleep-mode" 2>/dev/null || true)"
if [[ -z "${SLEEP_MODE_REQ}" || "${SLEEP_MODE_REQ}" == "s0i3" ]]; then
    sysctl -w debug.ninpia_pm_dcn_s0i3=127 >/dev/null 2>&1 || true
else
    sysctl -w debug.ninpia_pm_dcn_s0i3=0 >/dev/null 2>&1 || true
fi
rm -f "${MARK}"
sync
echo "=== [$(date '+%Y-%m-%d %H:%M:%S')] ninpiaboot finished cleanly (iop_ok=$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)) ==="
