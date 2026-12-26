#!/bin/bash
# edp-on.sh — Cold-retrain & light WUJIE 14 built-in BOE eDP panel (2880x1800@120Hz, Pipe 0) after True S0i3 (VDD=0).
# Serializes with local.hdmid via root-owned /Users/Shared/gpu/.run/hdmid.lock so DMUB inbox1 never collides.
# Sequences VCN 4.0.2 + MMHUB 3.0.1 + GCVM fault-default + NVAccel::resumeDisplay(nvaccelfb=9) + WindowServer first frame
# BEFORE lighting BLON and running edpkick on VMID=0, avoiding post-VDD=0 DCN_VM_CONTEXT15 (0x000f0004) page faults.
set -u
cd "$(dirname "$0")" || exit 1
P="/Users/Shared/gpu/phxctl/phxctl"
L="/Users/Shared/gpu/s0i3-edpon.log"
GFILE="/Users/Shared/gpu/hdmi/edp_globals.txt"
RUN_DIR="/Users/Shared/gpu/.run"
LOCK_DIR="${RUN_DIR}/hdmid.lock"
mkdir -p "$RUN_DIR" && chmod 755 "$RUN_DIR" 2>/dev/null || true
DMUB_LOCKED=0

lock_dmub() {
    local i=0
    until mkdir "$LOCK_DIR" 2>/dev/null; do
        i=$((i + 1))
        if [ "$i" -gt 200 ]; then
            rm -rf "$LOCK_DIR" 2>/dev/null || true
            i=0
        fi
        sleep 0.05
    done
    DMUB_LOCKED=1
}
unlock_dmub() {
    if [ "$DMUB_LOCKED" -eq 1 ]; then
        rm -rf "$LOCK_DIR" 2>/dev/null || true
        DMUB_LOCKED=0
    fi
}
trap unlock_dmub EXIT INT TERM

wake_vcn() {
    local gfxoff_was
    gfxoff_was="$(sysctl -n debug.phx_pm_gfxoff 2>/dev/null || echo 1)"
    if [ "$gfxoff_was" = "1" ]; then
        sysctl -w debug.phx_pm_gfxoff=0 >> "$L" 2>&1 || true
    fi
    # PPSMC_MSG_DisallowGfxOff = 0x1a (wakes GC 11.0.1 out of GFXOFF so GB_ADDR_CONFIG 0x263e == 0x242 & SMU_RESP == 1!)
    "$P" smu 0x1a 0 >/dev/null 2>&1 || true
    # Force PhxBringup::mmvmCtl to reprogram hardware MMHUB 3.0.1 (wiped by VDD=0 while gMmvmOn stayed 1 in kernel RAM)
    sysctl -w debug.phxmmvm=0 >> "$L" 2>&1 || true
    if [ -x /Users/Shared/gpu/vcnup/vcn_up.sh ] && [ ! -e /Users/Shared/gpu/vcnup/off ]; then
        if [ "$(sysctl -n debug.phxvcn 2>/dev/null)" = "1" ]; then
            local vps
            vps=$("$P" regs 0x7e02 2>/dev/null | awk '/^0x/{print $2}')
            if [ "$vps" = "0x00000101" ]; then
                "$P" wreg 0x7e02 0x00000105 >/dev/null 2>&1 || true
                echo "edp-on: vcn still adopted; restored UVD_POWER_STATUS 0x101->0x105" >> "$L"
            else
                echo "vcn: still adopted: nothing to do" >> "$L"
            fi
        else
            local vps from vrc
            vps=$("$P" regs 0x7e02 2>/dev/null | awk '/^0x/{print $2}')
            if [ -z "$vps" ] || [ "$vps" = "0xffffffff" ]; then
                from=1
            else
                if [ $(( vps & 3 )) -ne 1 ]; then
                    "$P" wreg 0x7e02 "$(printf '0x%x' $(( (vps & ~7) | 1 )))" >/dev/null 2>&1 || true
                fi
                from=3
            fi
            echo "edp-on: vcn wake (pre 0x7e02=${vps:-?} -> FROM=$from, gfxoff paused)" >> "$L"
            LC_ALL=C VCN_BOOT=1 FROM="$from" bash /Users/Shared/gpu/vcnup/vcn_up.sh --run > /Users/Shared/gpu/vcnup/wake.log 2>&1
            vrc=$?
            if [ "$vrc" = "0" ] && grep -q '^M1 PASS' /Users/Shared/gpu/vcnup/wake.log; then
                sysctl -w debug.phxvcn=1 debug.phxmmvm=1 2>&1 | tr '\n' ' ' >> "$L"
                echo "vcn: up again (FROM=$from)" >> "$L"
            else
                echo "vcn: bring-up failed (FROM=$from rc=$vrc): $(tail -1 /Users/Shared/gpu/vcnup/wake.log 2>/dev/null)" >> "$L"
            fi
        fi
    fi
    if [ "${MMVM_WAS:-1}" = "1" ] && [ "$(sysctl -n debug.phxmmvm 2>/dev/null)" != "1" ]; then
        sysctl -w debug.phxmmvm=1 >> "$L" 2>&1 || true
    fi
    # Re-apply GC hub protection-fault default page (gcfd.sh logic, zero sleep) if wiped by deep S0i3
    "$P" smu 0x1a 0 >/dev/null 2>&1 || true
    local fc lo hi
    fc=$("$P" regs 0x2824 2>/dev/null | awk '/^0x/{print $2}')
    if [ "$fc" = "0x00000000" ]; then
        lo=$("$P" regs 0x1a70f 2>/dev/null | awk '/^0x/{print $2}')
        hi=$("$P" regs 0x1a710 2>/dev/null | awk '/^0x/{print $2}')
        if [ -n "$lo" ] && [ "$lo" != "0x00000000" ]; then
            "$P" wreg 0x282b "$lo" >/dev/null 2>&1 || true
            "$P" wreg 0x282c "${hi:-0x0}" >/dev/null 2>&1 || true
            "$P" wreg 0x2824 0x1ffe >/dev/null 2>&1 || true
            "$P" wreg 0x291c 0x00f80001 >/dev/null 2>&1 || true
            echo "edp-on: restored GCVM protection-fault default page ($hi:$lo)" >> "$L"
        fi
    fi
    if [ "$gfxoff_was" = "1" ]; then
        sysctl -w debug.phx_pm_gfxoff=1 >> "$L" 2>&1 || true
    fi
}

log_wake_health() {
    local tag="$1"
    local wf st fnc grbm l2 gb db gcr hang gcf irq vmd vcn dark iop
    wf="$(sysctl -n debug.phx_wake_flags 2>/dev/null || echo '?')"
    st="$(sysctl -n debug.phx_wake_stage 2>/dev/null || echo '?')"
    fnc="$(sysctl -n debug.phx_wake_fence_ok 2>/dev/null || echo '?')"
    grbm="$(sysctl -n debug.phx_wake_grbm 2>/dev/null || echo '?')"
    l2="$(sysctl -n debug.phx_wake_l2 2>/dev/null || echo '?')"
    gb="$(sysctl -n debug.phx_wake_gbaddr 2>/dev/null || echo '?')"
    db="$(sysctl -n debug.phx_wake_db 2>/dev/null || echo '?')"
    gcr="$(sysctl -n debug.phx_pm_gc_s0i3_restores 2>/dev/null || echo '?')"
    hang="$(sysctl -n debug.phx_hang_stat 2>/dev/null || echo '?')"
    gcf="$(sysctl -n debug.phx_gcfault_stat 2>/dev/null || echo '?')"
    irq="$(sysctl -n debug.phx_irq_stat 2>/dev/null || echo '?')"
    vmd="$(sysctl -n debug.phx_vm_diag 2>/dev/null || echo '?')"
    vcn="$(sysctl -n debug.phxvcn 2>/dev/null || echo '?')"
    dark="$(sysctl -n debug.phxfb_bl_dark 2>/dev/null || echo '?')"
    iop="$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo '?')"
    {
        echo "edp-on: HEALTH[$tag] wf=$wf stage=$st fence_ok=$fnc grbm=$grbm l2=$l2 gb=$gb db=$db gc_restores=$gcr vcn=$vcn dark=$dark iop_ok=$iop"
        echo "edp-on: HEALTH[$tag] hang: $hang"
        echo "edp-on: HEALTH[$tag] gcfault: $gcf"
        echo "edp-on: HEALTH[$tag] irq: $irq | vm: $vmd"
    } >> "$L" 2>&1 || true
}

DUTY="${1:-0xc0008ca0}"
# Strictly validate hex before arithmetic expansion to prevent Bash $(( ... )) command injection under sudoers
if [[ ! "$DUTY" =~ ^0[xX][0-9a-fA-F]{1,8}$ ]]; then
    DUTY="0xc0008ca0"
fi
DUTY_LOW=$(( DUTY & 0xFFFF ))
[ "$DUTY_LOW" -lt 256 ] && DUTY="0xc0008ca0"
ZC_WANT="${2:-}"
MMVM_WAS="${3:-1}"
if [ -z "$ZC_WANT" ]; then
    if [ -e /Users/Shared/gpu/zerocopy-off ]; then ZC_WANT=0; else ZC_WANT=1; fi
fi

# PPSMC_MSG_DisallowGfxOff = 0x1a before touching SMU/DCN/MMHUB
"$P" smu 0x1a 0 >/dev/null 2>&1 || true

# Fast check: if OTG0 (0x5001) & DP0_VID_STREAM (0x55cc) & BLON (0x63d4) & DET0 (0x397b) are all active, panel never lost VDD
OTG0=$("$P" regs 0x5001 2>/dev/null | awk '/^0x/{print $2}')
VID0=$("$P" regs 0x55cc 2>/dev/null | awk '/^0x/{print $2}')
BL0=$("$P" regs 0x63d4 2>/dev/null | awk '/^0x/{print $2}')
DET0=$("$P" regs 0x397b 2>/dev/null | awk '/^0x/{print $2}')
if [ "$OTG0" = "0x00011201" ] && [ "$VID0" = "0x00010201" ] && [ "$BL0" = "0x00030011" ] && [ "$DET0" = "0x00000303" ]; then
    echo "$(date '+%F %T') edp-on: Pipe 0 already lit (OTG0=$OTG0 VID0=$VID0 BL0=$BL0 DET0=$DET0)" >> "$L"
    wake_vcn
    if [ "$ZC_WANT" = "1" ] && [ ! -e /Users/Shared/gpu/zerocopy-off ]; then
        sysctl -w debug.phxfb_zerocopy=1 >/dev/null 2>&1 || true
    fi
    exit 0
fi

sysctl -w debug.phxfb_zerocopy=0 >/dev/null 2>&1 || true

lock_dmub

{
    echo "=== $(date '+%F %T') edp-on start (pre OTG0=$OTG0 VID0=$VID0 BL0=$BL0 DET0=$DET0) ==="
    # 1. Restore DCN clocks (DISPCLK/DPPCLK 738 MHz, DCFCLK 960 MHz, DTBCLK 600 MHz, PHYCLK 540 MHz)
    ./dmubboot edpclks

    # 1b. Arm BL0/BL1 PWM immediately while DIGON=0 & BLON=0 so panel never powers on with PWM=0 (100% flash)
    ./dmubboot edppwm "$DUTY"

    # 2. Phase A — Cold UNIPHY_A PHY PLL calibration from VDD=0
    "$P" loadfw dcn_3_1_4_dmcub.bin 256 350880 51 0x900000
    ./dmubboot start vbios.bin
    ./dmubboot cmd 0x0000000104000348 0 || true
    ./dmubboot edpvdd
    ./dmubboot edpwarmup

    # 3..6. Phase B — Restart clean DMUB, restore HUBBUB + unconditionally strobe all 36 DCCG regs,
    # program OTG0/DIG0/DP0 pre-plan while SYMCLKA is running, and lock 4-lane 5.40 Gbps link (up to 3 attempts).
    TRAIN_OK=0
    for ATT in 1 2 3; do
        echo "edp-on: warm link-train attempt $ATT/3..."
        "$P" loadfw dcn_3_1_4_dmcub.bin 256 350880 51 0x900000
        ./dmubboot start vbios.bin
        ./dmubboot edpglobals "$GFILE"
        ./dmubboot edpdccg "$GFILE"
        ./dmubboot run plan_edp_pre.txt
        if ./dmubboot edptrain; then
            TRAIN_OK=1
            break
        fi
        echo "edp-on: attempt $ATT edptrain failed"
        sleep 0.05
    done
    if [ "$TRAIN_OK" -ne 1 ]; then
        echo "edp-on: edptrain FAILED after 3 attempts"
        exit 4
    fi

    # 7. Enable DP0 video stream & Pipe 0 plane under continuous OPP0 DPG0 pure-black curtain (0x31)
    ./dmubboot edpblack
    ./dmubboot run plan_edp_post.txt
    ./dmubboot run plan_edp_plane.txt
    ./dmubboot edppostplane "$GFILE"
    D124=$("$P" regs 0x124 2>/dev/null | awk '/^0x/{print $2}')
    [ -n "$D124" ] && "$P" wreg 0x124 "$D124" >/dev/null
    ./streams.sh
    ./dmubboot edppwm "$DUTY"
} >> "$L" 2>&1

unlock_dmub

# 8. Restore VCN 4.0.2 + MMHUB 3.0.1 + GCVM fault-default page
wake_vcn
log_wake_health "pre-ws"

# 9. Re-enable PhxAMDFB + NVAccel::resumeDisplay(nvaccelfb=9) and wake WindowServer on VMID=0 FIRST
# so real desktop pixels are blitted into physical VRAM +0x0 BEFORE lighting BLON & latching OPP0->HUBP0!
IOP0=$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)
DARK0=$(sysctl -n debug.phxfb_bl_dark 2>/dev/null || echo "?")
sysctl -w debug.phxfb_wake=1 >> "$L" 2>&1 || true
DARK1=$(sysctl -n debug.phxfb_bl_dark 2>/dev/null || echo "?")
sysctl -w debug.nvaccelfb=9 >> "$L" 2>&1 || true
if [ -x ./phx_userwake ]; then
    ./phx_userwake 45 >> "$L" 2>&1 &
fi
for i in $(seq 1 100); do
    IOP1=$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)
    if [ $(( IOP1 - IOP0 )) -ge 2 ]; then
        break
    fi
    # After long overnight S0i3 or aborted DarkWake, re-nudge both PhxAMDFB and NVAccel at 0.8s if still 0 frames
    if [ "$i" -eq 40 ] && [ "$IOP1" -eq "$IOP0" ]; then
        sysctl -w debug.phxfb_wake=1 debug.nvaccelfb=9 >> "$L" 2>&1 || true
    fi
    sleep 0.02
done
if [ "${IOP1:-$IOP0}" -eq "$IOP0" ]; then
    echo "edp-on: WARN iop_ok stalled at $IOP0 after 2.0s (dark=$DARK0->$DARK1); retrying forceWake + resumeDisplay" >> "$L"
    sysctl -w debug.phxfb_wake=1 debug.nvaccelfb=9 >> "$L" 2>&1 || true
    if [ -x ./phx_userwake ]; then
        ./phx_userwake 45 >> "$L" 2>&1 &
    fi
    for _ in $(seq 1 30); do
        IOP1=$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)
        [ $(( IOP1 - IOP0 )) -ge 1 ] && break
        sleep 0.02
    done
fi
DARK2=$(sysctl -n debug.phxfb_bl_dark 2>/dev/null || echo "?")
echo "edp-on: WindowServer pre-BLON frames iop_ok=$IOP0->${IOP1:-$IOP0} dark=$DARK0->$DARK1->$DARK2" >> "$L"
if [ "${IOP1:-$IOP0}" -eq "$IOP0" ]; then
    log_wake_health "ws-stalled"
fi

# 10. Latch WindowServer frames via edpkick and unveil once in edpbl (preserving live PhxAMDFB PWM duty)
lock_dmub
{
    ./dmubboot edpkick
    ./dmubboot edpbl "$DUTY"
    if [ "${EDPON_DPG_TEST:-0}" = "1" ]; then
        ./dmubboot dpgtest 1500 1500
    elif [ "${EDPON_DPG_GREEN:-0}" = "1" ]; then
        ./dmubboot dpgtest 0 1200
    fi
    echo "=== $(date '+%F %T') edp-on PANEL LIT ON VMID=0 (OTG0=$("$P" regs 0x5001 | awk '/^0x/{print $2}') VID0=$("$P" regs 0x55cc | awk '/^0x/{print $2}') LINK=$("$P" regs 0x55c8 | awk '/^0x/{print $2}') CM0=$("$P" regs 0x41e0 | awk '/^0x/{print $2}') FAULT=$("$P" regs 0x3a8c | awk '/^0x/{print $2}')) ==="
} >> "$L" 2>&1
unlock_dmub

# Post-S0i3 Zero-Copy restore (re-arms DCN_VM_CONTEXT15 after edp_globals/edpkick restored DCN_VM_LOCAL_HBM_*,
# with automatic VM-fault + circuit-breaker fallback back to VMID=0 SSE if FAULT != 0 or zerocopy tripped off).
if [ "${EDPON_TRY_ZC:-1}" = "1" ] && [ "$ZC_WANT" = "1" ] && [ ! -e /Users/Shared/gpu/zerocopy-off ]; then
    ZC0=$(sysctl -n debug.phxfb_zc_flips 2>/dev/null || echo 0)
    ZC1="$ZC0"
    sysctl -w debug.phxfb_zerocopy=1 >> "$L" 2>&1 || true
    for _ in $(seq 1 40); do
        ZC1=$(sysctl -n debug.phxfb_zc_flips 2>/dev/null || echo 0)
        [ $(( ZC1 - ZC0 )) -ge 1 ] && break
        sleep 0.025
    done
    sleep 0.05
    FST=$("$P" regs 0x3a8c 2>/dev/null | awk '/^0x/{print $2}')
    ZCNOW=$(sysctl -n debug.phxfb_zerocopy 2>/dev/null || echo 0)
    if { [ -n "$FST" ] && [ "$FST" != "0x00000000" ]; } || [ "$ZCNOW" != "1" ]; then
        echo "edp-on: DCN_VM_CONTEXT15 faulted (FAULT=${FST:-?} zc=$ZCNOW) — reverting to VMID=0 SSE + edpkick!" >> "$L"
        sysctl -w debug.phxfb_zerocopy=0 >> "$L" 2>&1 || true
        lock_dmub
        ./dmubboot edpkick >> "$L" 2>&1 || true
        ./dmubboot edpbl "$DUTY" >> "$L" 2>&1 || true
        unlock_dmub
    else
        echo "edp-on: DCN_VM_CONTEXT15 Zero-Copy restored post-S0i3 (flips=$ZC0->$ZC1 FAULT=0x00000000)" >> "$L"
    fi
fi

log_wake_health "post-wake"
chmod 644 "$L" 2>/dev/null || true
exit 0
