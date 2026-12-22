#!/bin/bash
# WUJIE 14 (Ryzen 7 7840HS / Radeon 780M 1002:15bf) safe bringup5 replacement.
# Addresses Issue #47: Linux amdgpu on this machine reserves 0x4a00000 (74 MiB) for PSP TMR
# (from 0x8010000000, i.e. FB_MC + 0x10000000) rather than 0x4000000 (64 MiB).
# Never proceeds to SMU EnableGfxImu or GFX MMIO writes if SETUP_TMR or any LOAD_IP_FW fails.
set -euo pipefail
SUDO=""; [ "$(id -u)" = 0 ] || SUDO=sudo
P(){ $SUDO /Users/Shared/gpu/phxctl/phxctl "$@"; }

FB_LAYOUT=$(ioreg -r -c PhxBringup -l -w0)
fb_number(){
    local value
    value=$(sed -n 's/.*"'"$1"'" = \([0-9][0-9]*\)$/\1/p' <<<"$FB_LAYOUT")
    [[ $value =~ ^[0-9]{1,15}$ ]] || { echo "invalid or missing $1" >&2; return 1; }
    printf '%s' "$((10#$value))"
}

FB_PHYS=$(fb_number phx-fb-phys)
FB_MC=$(fb_number phx-fb-mc-base)
FB_SIZE=$(fb_number phx-fb-size)
FB_APER=$(fb_number phx-fb-aper-len)
TMR_SIZE=0x4a00000

if (( FB_PHYS == 0 || FB_MC == 0 || (FB_PHYS & 0xffffff) || (FB_MC & 0xffffff) )); then
    echo "invalid framebuffer base: FB_PHYS=$FB_PHYS FB_MC=$FB_MC" >&2
    exit 1
fi

if (( FB_SIZE >= 0x14a00000 )); then
    # Match Linux amdgpu placement: FB_MC + 0x10000000, size 0x4a00000 (74 MiB)
    TMR_OFF=0x10000000
elif (( FB_SIZE >= 0xca00000 && FB_APER >= 0xca00000 )); then
    TMR_OFF=0x8000000
else
    echo "UMA too small for 74 MiB PSP TMR (FB_SIZE=$FB_SIZE, FB_APER=$FB_APER)" >&2
    exit 1
fi

TOC_MC=$((FB_MC + 0x4000000))
TMR_MC=$((FB_MC + TMR_OFF))
TMR_PHYS=$((FB_PHYS + TMR_OFF))

echo "== WUJIE 14 PSP Bring-Up =="
echo "FB_PHYS=$(printf '0x%x' "$FB_PHYS") FB_MC=$(printf '0x%x' "$FB_MC") FB_SIZE=$(printf '0x%x' "$FB_SIZE")"
echo "TMR_MC=$(printf '0x%x' "$TMR_MC") TMR_PHYS=$(printf '0x%x' "$TMR_PHYS") TMR_SIZE=$TMR_SIZE"

echo "== watchdog: reboot in 3 min unless cancelled =="
WATCHDOG_PID=$($SUDO bash -c 'nohup shutdown -r +3 </dev/null >/dev/null 2>&1 & echo $!')
cleanup_watchdog() {
    $SUDO /bin/kill "$WATCHDOG_PID" 2>/dev/null || true
}
trap cleanup_watchdog EXIT

P psp destroy >/dev/null 2>&1 || true
P psp create 0x13E0000 >/dev/null
P stage /Users/Shared/gpu/fw/psp_13_0_4_toc.bin 256 2304 0x0 >/dev/null

TOC_OUT=$(P raw 0x20 "$((TOC_MC & 0xffffffff))" "$((TOC_MC >> 32))" 0x900 0 0 0)
echo "LOAD_TOC: $TOC_OUT"

TMR_OUT=$(P raw 0x5 "$((TMR_MC & 0xffffffff))" "$((TMR_MC >> 32))" "$TMR_SIZE" 0x2 \
    "$((TMR_PHYS & 0xffffffff))" "$((TMR_PHYS >> 32))")
echo "SETUP_TMR (0x4a00000 @ +$(printf '0x%x' "$TMR_OFF")): $TMR_OUT"

if ! grep -q "status 0x00000000" <<<"$TMR_OUT"; then
    if (( TMR_OFF != 0x8000000 && FB_APER >= 0xca00000 )); then
        echo "Retrying SETUP_TMR at +0x8000000..."
        TMR_MC=$((FB_MC + 0x8000000))
        TMR_PHYS=$((FB_PHYS + 0x8000000))
        TMR_OUT=$(P raw 0x5 "$((TMR_MC & 0xffffffff))" "$((TMR_MC >> 32))" "$TMR_SIZE" 0x2 \
            "$((TMR_PHYS & 0xffffffff))" "$((TMR_PHYS >> 32))")
        echo "SETUP_TMR (0x4a00000 @ +0x8000000): $TMR_OUT"
    fi
fi

if ! grep -q "status 0x00000000" <<<"$TMR_OUT"; then
    echo "ABORTING safely before firmware/GFX writes: SETUP_TMR did not return status 0x00000000" >&2
    exit 1
fi

echo "== load firmware =="
FW_LOG=/Users/Shared/gpu/fwaddr.log
: > "$FW_LOG"
FW_FAIL=0
L(){
    local out
    out=$(P loadfw "$@" 2>&1 || true)
    grep loadfw <<<"$out" >> "$FW_LOG" || true
    if ! grep -q "status 0x00000000" <<<"$out"; then
        echo "LOADFW FAILED ($*): $out" >&2
        FW_FAIL=1
    fi
}
FW=/Users/Shared/gpu/fw
L "$FW/gc_11_0_1_pfp.bin"   256    263168 2  0x000000
L "$FW/gc_11_0_1_me.bin"    256    263168 1  0x100000
L "$FW/gc_11_0_1_mec.bin"   256    267008 4  0x200000
L "$FW/sdma_6_0_1.bin"      256    17408  71 0x380000
L "$FW/sdma_6_0_1.bin"      17664  16896  72 0x3C0000
L "$FW/gc_11_0_1_mes_2.bin" 256    132288 33 0x400000
L "$FW/gc_11_0_1_mes_2.bin" 132544 131072 34 0x440000
L "$FW/gc_11_0_1_mes1.bin"  256    103984 81 0x480000
L "$FW/gc_11_0_1_mes1.bin"  104240 131072 82 0x4C0000
L "$FW/gc_11_0_1_imu.bin"   256    66048  68 0x500000
L "$FW/gc_11_0_1_imu.bin"   66304  66048  69 0x600000
L "$FW/gc_11_0_1_rlc.bin"   25344  2560   20 0x700000
L "$FW/gc_11_0_1_rlc.bin"   27904  21104  21 0x720000
L "$FW/gc_11_0_1_rlc.bin"   49008  66048  26 0x800000
L "$FW/gc_11_0_1_rlc.bin"   115056 33280  48 0x840000
L "$FW/gc_11_0_1_rlc.bin"   148336 8704   25 0x880000
L "$FW/gc_11_0_1_rlc.bin"   256    25088  8  0x300000

if [ "$FW_FAIL" -ne 0 ]; then
    echo "ABORTING safely before AUTOLOAD_RLC/SMU/GFX: one or more firmware loads failed." >&2
    exit 1
fi

echo "== AUTOLOAD_RLC =="
P autoload
echo "== SMU 0x3, 0x2, EnableGfxImu(param=1) =="
P smu 0x3 0 | tail -1
P smu 0x2 0 | tail -1
P smu 0x16 1 | tail -1
sleep 2
P regs 0xee7e 0x21a0 0x2004 0x263e
echo "bringup5_wujie14 finished cleanly."
