#!/usr/bin/env bash
# verify_ninpia.sh — Post-reboot empirical verifier for the clean-room ninpia driver stack.
# SPDX-License-Identifier: MIT
set -eu

PASS=0
FAIL=0
chk() {
    local label="$1"; shift
    if "$@"; then
        echo "  [PASS] ${label}"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] ${label}"
        FAIL=$((FAIL + 1))
    fi
}

echo "=== [1/3] Loaded ninpia Kexts & Sysctl Invariants ==="
chk "NinpiaS0ix.kext loaded" bash -c "kextstat 2>/dev/null | grep -q 'com.ninpia.NinpiaS0ix'"
chk "NinpiaKMD.kext loaded (Build >= 105 S0i3-hardened)" bash -c "kextstat 2>/dev/null | grep -q 'com.ninpia.NinpiaKMD' && test \"\$(ioreg -rc NinpiaKMD -d0 2>/dev/null | awk '/ninpia-kmd-build/{print \$NF; exit}')\" -ge 105"
chk "NinpiaDisplay.kext loaded" bash -c "kextstat 2>/dev/null | grep -q 'com.ninpia.NinpiaDisplay'"
chk "NinpiaAMDFramebuffer active + IOPowerManagement online (CurrentPowerState=1) & wake_curtain ready" bash -c "ioreg -rc NinpiaAMDFramebuffer -d0 2>/dev/null | grep -q NinpiaAMDFramebuffer && ioreg -rc NinpiaAMDFramebuffer -d0 2>/dev/null | grep -Fq '\"CurrentPowerState\"=1' && test \"\$(sysctl -n debug.ninpia_fb_wake_curtain 2>/dev/null || echo -1)\" -eq 0"
chk "NinpiaAccelerator active (Metal 3 GPU claimed)" bash -c "ioreg -rc NinpiaAccelerator -d0 2>/dev/null | grep -q NinpiaAccelerator"
chk "OpenGL-over-Metal armed (IOGLBundleName == AppleMetalOpenGLRenderer)" bash -c "ioreg -rc NinpiaAccelerator -d0 2>/dev/null | grep -Fq 'AppleMetalOpenGLRenderer'"
chk "HEVC VideoToolbox HW encode armed (Root board-id active)" bash -c "test \"\$(sysctl -n debug.ninpia_hevc_boardid 2>/dev/null || echo 0)\" -eq 1 && ioreg -d 1 -r -n Root 2>/dev/null | grep -Fq 'Mac-27AD2F918AE68F61'"
chk "GPU model published (AMD Radeon 780M/760M/740M)" bash -c "ioreg -rc NinpiaAccelerator -d0 2>/dev/null | grep -Eq 'AMD Radeon 7[468]0M'"
chk "Reported VRAM >= 2048 MB (2 GB unified APU floor)" bash -c "test \"\$(ioreg -rc NinpiaAccelerator -d0 2>/dev/null | awk '/\"VRAM,totalMB\"/{print \$NF; exit}')\" -ge 2048"
chk "Dynamic GPUVM UMA/GTT budget & PT pool active (uma_mb >= 4096, pt_cap >= 16384)" bash -c "diag=\"\$(sysctl -n debug.ninpia_vm_diag 2>/dev/null || true)\"; uma=\"\$(sed -n 's/.*uma_mb=\\([0-9]*\\).*/\\1/p' <<< \"\$diag\")\"; ptc=\"\$(sed -n 's/.*pt_cap=\\([0-9]*\\).*/\\1/p' <<< \"\$diag\")\"; test -n \"\$uma\" && test \"\$uma\" -ge 4096 && test -n \"\$ptc\" && test \"\$ptc\" -ge 16384"
chk "Universal DCN 3.1.4 DSCL0 HiDPI scaled modes ready" bash -c "ioreg -rc NinpiaAMDFramebuffer -d1 2>/dev/null | grep -Fq '\"NinpiaFBScaledModesEnabled\" = Yes' && sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null | grep -Eq 'scl=[01]\\([0-9]+x[0-9]+\\)'"
chk "DisplayPipe WindowServer transactions live (iop_ok > 0)" test "$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)" -gt 0
chk "AppleBacklightDisplay matched + DisplayProductID=0x717 + brightness live" bash -c "ioreg -rn backlight -c NinpiaBacklight -d0 2>/dev/null | grep -q NinpiaBacklight && ioreg -rc AppleBacklightDisplay -d1 2>/dev/null | grep -Fq '\"DisplayProductID\" = 1815' && ioreg -rc AppleBacklightDisplay -d1 2>/dev/null | grep -Fq '\"brightness\"=' && python3 -c 'import ctypes; ds=ctypes.CDLL(\"/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices\"); cg=ctypes.CDLL(\"/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics\"); ds.DisplayServicesCanChangeBrightness.restype=ctypes.c_bool; assert ds.DisplayServicesCanChangeBrightness(cg.CGMainDisplayID())'"
chk "MPCC OGAM v2 hardware Gamma LUT ready (pwr_fails == 0)" bash -c "sysctl -n debug.ninpia_fb_gamma_stat 2>/dev/null | grep -q 'pwr_fails=0'"
chk "Embedded AMD CPPC active (supported == 1, enable == 1)" test "$(sysctl -n debug.ninpia_cppc_supported 2>/dev/null || echo 0)" -eq 1 -a "$(sysctl -n debug.ninpia_cppc_enable 2>/dev/null || echo 0)" -eq 1
chk "0-WRMSR idle invariant (idle_epp_ac/dc == -1)" test "$(sysctl -n debug.ninpia_s0ix_clpc_idle_epp_ac 2>/dev/null || echo 0)" -eq -1 -a "$(sysctl -n debug.ninpia_s0ix_clpc_idle_epp_dc 2>/dev/null || echo 0)" -eq -1
SLEEP_MODE_LIVE="$(tr -d '[:space:]' < /Users/Shared/ninpia/ctl/sleep-mode 2>/dev/null || echo s0i3)"
[[ -z "${SLEEP_MODE_LIVE}" ]] && SLEEP_MODE_LIVE="s0i3"
if [[ "${SLEEP_MODE_LIVE}" == "s0i3" ]]; then
    chk "S0i3 DCN invariant (debug.ninpia_pm_dcn_s0i3 == 127)" test "$(sysctl -n debug.ninpia_pm_dcn_s0i3 2>/dev/null || echo 0)" -eq 127
    chk "True S0i3 kernel armed (cstate=2 oshint=1 d3hot=64)" test "$(sysctl -n debug.ninpia_s0ix_cstate 2>/dev/null || echo 0)" -eq 2 -a "$(sysctl -n debug.ninpia_s0ix_oshint 2>/dev/null || echo 0)" -eq 1 -a "$(sysctl -n debug.ninpia_s0ix_d3hot 2>/dev/null || echo 0)" -eq 64
else
    chk "Sleep-mode '${SLEEP_MODE_LIVE}' DCN invariant (debug.ninpia_pm_dcn_s0i3 == 0)" test "$(sysctl -n debug.ninpia_pm_dcn_s0i3 2>/dev/null || echo -1)" -eq 0
    chk "Sleep-mode '${SLEEP_MODE_LIVE}' wake safety armed (cstate=2 oshint=0 gpe_mask=51464 gpio_wake=7)" test "$(sysctl -n debug.ninpia_s0ix_cstate 2>/dev/null || echo 0)" -eq 2 -a "$(sysctl -n debug.ninpia_s0ix_oshint 2>/dev/null || echo -1)" -eq 0 -a "$(sysctl -n debug.ninpia_s0ix_gpe_mask 2>/dev/null || echo 0)" -eq 51464 -a "$(sysctl -n debug.ninpia_s0ix_gpio_wake 2>/dev/null || echo 0)" -eq 7
fi
chk "PCIe ASPM L1.2 telemetry active (AX200 ASPM=2 if present)" bash -c "out=\"\$(sysctl -n debug.ninpia_s0ix_pcie_aspm 2>/dev/null || true)\"; test -n \"\$out\" && { ! grep -Fq '8086:2723' <<< \"\$out\" || grep -Fq '(8086:2723) ASPM=2' <<< \"\$out\"; }"
chk "External 4-head display & S0i3 KMD hooks active" bash -c "sysctl -n debug.ninpia_fb1_hw >/dev/null 2>&1 && sysctl -n debug.ninpia_wake_flags >/dev/null 2>&1"
chk "4-head external hotplug daemon active (HDMI + dual USB-C DP)" bash -c "ps -Ao args | grep -q 'ninpiahdmid.sh$' && ps -Ao args | grep -q 'ninpiahdmid.sh dp$' && ps -Ao args | grep -q 'ninpiahdmid.sh dp2$'"
chk "SMU DPM range active (dpm_max >= 1200 MHz)" test "$(sysctl -n debug.ninpia_pm_dpm_max 2>/dev/null || echo 0)" -ge 1200
chk "GC 11.0.1 Clock Gating & 3D CGCG/CGLS armed (cg_state == 1)" test "$(sysctl -n debug.ninpia_pm_cg_state 2>/dev/null || echo 0)" -eq 1
chk "OSSSYS IH v6.0 MSI fence interrupts active (active=1)" bash -c "sysctl -n debug.ninpia_irq_stat 2>/dev/null | grep -q 'active=1'"
chk "GPU hang kills == 0" bash -c "sysctl -n debug.ninpia_hang_stat 2>/dev/null | grep -q 'kills=0'"
chk "GFXHUB fault status == 0x00000000" bash -c "sysctl -n debug.ninpia_gcfault_stat 2>/dev/null | grep -q 'STATUS 0x00000000'"
chk "Deferred TLB + PTE_FRAG + Contig BO enabled" test "$(sysctl -n debug.ninpia_tlb_defer 2>/dev/null || echo 0)" -eq 1 -a "$(sysctl -n debug.ninpia_vm_frag 2>/dev/null || echo 0)" -eq 1 -a "$(sysctl -n debug.ninpia_bo_contig 2>/dev/null || echo 0)" -eq 1
chk "VCN 4.0.2 active (debug.ninpia_vcn == 1)" test "$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)" -eq 1
chk "VCN 4.0.2 healthy (stuck == 0, mm_fault == 0x0)" bash -c "sysctl -n debug.ninpia_vcn_stat 2>/dev/null | grep -q 'stuck=0' && sysctl -n debug.ninpia_vcn_stat 2>/dev/null | grep -q 'mm_fault=0x00000000'"

echo "=== [2/3] Active Metal 3 & VCN Bundles & Telemetry ==="
chk "NinpiaMTLDriver.bundle installed & signed" codesign --verify --strict /Library/GPUBundles/NinpiaMTLDriver.bundle
chk "NinpiaVADriver.bundle installed & signed" codesign --verify --strict /Library/GPUBundles/NinpiaVADriver.bundle
chk "AMDRadeonVADriver2.bundle (HEVC HW enc) -> NinpiaGPU & signed" bash -c "readlink /Library/GPUBundles/AMDRadeonVADriver2.bundle 2>/dev/null | grep -Fq '/NinpiaGPU/AMDRadeonVADriver2.bundle' && codesign --verify --strict /Library/GPUBundles/AMDRadeonVADriver2.bundle"
chk "NinpiaAV1VideoDecoder.bundle installed & signed" codesign --verify --strict /Library/Video/Plug-Ins/NinpiaAV1VideoDecoder.bundle
chk "NinpiaAV1VideoEncoder.bundle installed & signed" codesign --verify --strict /Library/Video/Plug-Ins/NinpiaAV1VideoEncoder.bundle
chk "NinpiaBar.app installed & running" bash -c "test -x /Applications/NinpiaBar.app/Contents/MacOS/NinpiaBar && pgrep -qx NinpiaBar"
echo "  DRR/FB : $(sysctl -n debug.ninpia_fb_drr_stat 2>/dev/null || echo n/a) | zc_flips=$(sysctl -n debug.ninpia_fb_zc_flips 2>/dev/null || echo ?) bl_guard=$(sysctl -n debug.ninpia_fb_bl_zero_guard 2>/dev/null || echo ?)"
echo "  GAMMA  : $(sysctl -n debug.ninpia_fb_gamma_stat 2>/dev/null || echo n/a) | EXT_HW=$(sysctl -n debug.ninpia_fb1_hw 2>/dev/null || echo n/a)"
echo "  CSC/PSR: CSC[$(sysctl -n debug.ninpia_fb_csc_stat 2>/dev/null || echo n/a)] | PSR[$(sysctl -n debug.ninpia_fb_psr_stat 2>/dev/null || echo n/a)]"
echo "  DISP   : $(sysctl -n debug.ninpia_disp_stat 2>/dev/null || echo n/a)"
echo "  VM     : $(sysctl -n debug.ninpia_vm_diag 2>/dev/null || echo n/a)"
echo "  VCN    : $(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo n/a) | vclk=$(sysctl -n debug.ninpia_pm_vclk 2>/dev/null || echo ?)MHz dclk=$(sysctl -n debug.ninpia_pm_dclk 2>/dev/null || echo ?)MHz vcn_busy=$(sysctl -n debug.ninpia_pm_vcn_busy 2>/dev/null || echo ?)%"
echo "  IRQ    : $(sysctl -n debug.ninpia_irq_stat 2>/dev/null || echo n/a) | TLB: $(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo n/a)"
echo "  ASPM   : $(sysctl -n debug.ninpia_s0ix_pcie_aspm 2>/dev/null || echo n/a)"
echo "  PM     : build=$(ioreg -rc NinpiaKMD -d0 2>/dev/null | awk '/ninpia-kmd-build/{print $NF; exit}') busy=$(sysctl -n debug.ninpia_pm_busy 2>/dev/null || echo ?)% gfxclk=$(sysctl -n debug.ninpia_pm_gfxclk 2>/dev/null || echo ?)MHz dpm=$(sysctl -n debug.ninpia_pm_dpm_min 2>/dev/null || echo ?)..$(sysctl -n debug.ninpia_pm_dpm_max 2>/dev/null || echo ?)MHz gfxoff=$(sysctl -n debug.ninpia_pm_gfxoff_state 2>/dev/null || echo ?) sock=$(sysctl -n debug.ninpia_pm_socket_mw 2>/dev/null || echo ?)mW vdd=$(sysctl -n debug.ninpia_pm_vdd_mw 2>/dev/null || echo ?)mW"

echo "=== [3/3] Summary: PASS=${PASS} FAIL=${FAIL} ==="
[[ "${FAIL}" -eq 0 ]]
