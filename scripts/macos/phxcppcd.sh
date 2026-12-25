#!/bin/bash
# local.phxcppcd: lightweight root power-control daemon for WUJIE 14 (PhxCPPC + PhxBringup + WujieBar).
# Watches /Users/Shared/gpu/ctl/ (world-writable so WujieBar.app toggles modes with zero password prompts):
#   ctl/cppc-mode  : "auto" (AC=128, Battery=192) | "epp <0-255>"
#   ctl/cppc-boost : "1" (boost on) | "0" (boost off)
#   ctl/gfxoff     : "1" (CG+GFXOFF on, clears gfxoff-off) | "0" (off, touches gfxoff-off)
#   ctl/gpu-cap    : "auto" (mode=0, max=0) | "eco" (mode=2, max=1200) | "silent" (mode=1, max=800) | "max" (mode=0, max=2700)
#   ctl/zerocopy   : "1" (DCN 3.1.4 VMID15 zero-copy ON, clears zerocopy-off) | "0" (SSE fallback, touches zerocopy-off)
#   ctl/surf-sync  : "1" (default: debug.nvaccel_surface_gpu_on=0, prevents scroll/hover ghosting) | "0" (upstream async=1)
#   ctl/vcn        : "full" (HW decode+encode) | "decode" (HW decode only, phxva-no-enc) | "off" (disable PhxVADriver, phxva-off)
#   ctl/rsmu-auto  : "1"/"auto" (default: sync AC 54W/0x11 <-> Battery 28W/0x12 on hotplug/wake) | "ac" | "dc" | "0" (off)
# Backwards compatible with /Users/Shared/gpu/cppc-mode, cppc-off, zerocopy-off, and surf-async-on.
set -u

G="/Users/Shared/gpu"
CTL="${G}/ctl"
RUN_DIR="${G}/.run"
OFF="${G}/cppc-off"
STATUS_FILE="${G}/cppc-status"
STATE_FILE="${G}/daemon-state"
AC_EPP=128
BATT_EPP=208

mkdir -p "$CTL" "$RUN_DIR"
chmod 755 "$RUN_DIR" 2>/dev/null || true
# Restrict ctl/ to the desktop user (not world-writable 0777) so unprivileged/sandboxed accounts cannot inject toggles.
CTL_OWNER="$(stat -f '%Su' /dev/console 2>/dev/null || true)"
[[ -z "$CTL_OWNER" || "$CTL_OWNER" == "root" ]] && CTL_OWNER="$(id -un 501 2>/dev/null || echo root)"
if id "$CTL_OWNER" >/dev/null 2>&1; then
  chown "${CTL_OWNER}:staff" "$CTL" 2>/dev/null || true
  chmod 750 "$CTL" 2>/dev/null || true
else
  chmod 1770 "$CTL" 2>/dev/null || true
fi

write_atomic() {
  local path="$1" val="$2" mode="${3:-644}" tmp
  # Stage in root-owned $G (0755) via mktemp so symlinks inside user-writable directories can never be followed as root.
  tmp="$(mktemp "${G}/.phxcppcd.XXXXXX")" || return 1
  printf '%s\n' "$val" > "$tmp"
  chmod "$mode" "$tmp" 2>/dev/null || true
  mv -f "$tmp" "$path"
}

# Wait up to 120s for PhxCPPC.kext sysctls (registered ~20s after boot)
for ((i=0; i<60; i++)); do
  if sysctl -n debug.phx_cppc_supported >/dev/null 2>&1; then
    break
  fi
  sleep 2
done

cppc_ok="$(sysctl -n debug.phx_cppc_supported 2>/dev/null || echo 0)"
if [[ "$cppc_ok" != "1" ]]; then
  write_atomic "$STATUS_FILE" "unsupported or PhxCPPC not loaded"
fi

last_epp=""
last_boost=""
last_gfxoff=""
last_gpucap=""
last_zc=""
last_surf_gpu=""
last_vcn=""
last_av1_cap=""
av1_boot_off=0
case " $(sysctl -n kern.bootargs 2>/dev/null || true) " in
  *" -phx_no_av1_cap "*) av1_boot_off=1 ;;
esac
last_sleep_mode=""
last_idle=""
last_awdl=""
last_ax200_aspm=""
last_irq_fence=""
last_rsmu=""
last_rsmu_sleeps=""
rsmu_wake_defer=0
rsmu_pending=0
prev_sleeps=""
pmset_batt_done=0
zc_auto_done=0
surf_gpu_done=0
prev_ts=""
tick=0
src=""

while :; do
  # Check AC/Battery every 3 ticks (~6s with 2s loop) or on first iteration
  if [[ $((tick % 3)) -eq 0 || -z "$src" ]]; then
    if pmset -g ps 2>/dev/null | head -n 1 | grep -q "AC Power"; then
      src="ac"
    else
      src="batt"
    fi
  fi

  now_ts="$(date +%s)"
  top_sleeps="$(sysctl -n debug.phxs0ix_sleeps 2>/dev/null || echo 0)"
  woke=0
  if [[ ( -n "$prev_ts" && $((now_ts - prev_ts)) -gt 12 ) || ( -n "$prev_sleeps" && "$top_sleeps" != "$prev_sleeps" ) ]]; then
    woke=1
    sleep 3
    now_ts="$(date +%s)"
    top_sleeps="$(sysctl -n debug.phxs0ix_sleeps 2>/dev/null || echo "$top_sleeps")"
    [[ "$rsmu_wake_defer" -lt 4 ]] && rsmu_wake_defer=4
    rsmu_pending=1
  fi
  prev_ts="$now_ts"
  prev_sleeps="$top_sleeps"

  # ---- 1. CPU CPPC / EPP ----
  mode="auto"
  epp="$AC_EPP"
  if [[ "$cppc_ok" == "1" && ! -e "$OFF" ]]; then
    m="auto"; v=""
    if [[ -r "${CTL}/cppc-mode" ]]; then
      read -r m v < "${CTL}/cppc-mode" || true
    elif [[ -r "${G}/cppc-mode" ]]; then
      read -r m v < "${G}/cppc-mode" || true
    fi
    case "$m" in
      epp)
        if [[ "$v" =~ ^[0-9]+$ ]]; then
          epp=$((10#$v))
          [[ "$epp" -gt 255 ]] && epp=255
        else
          epp="$AC_EPP"
        fi
        mode="epp"
        ;;
      *)
        mode="auto"
        [[ "$src" == "ac" ]] && epp="$AC_EPP" || epp="$BATT_EPP"
        ;;
    esac

    if [[ "$epp" != "$last_epp" || "$woke" -eq 1 ]]; then
      sysctl -w debug.phx_cppc_enable=1 >/dev/null 2>&1 || true
      sysctl -w debug.phx_cppc_max=-2 debug.phx_cppc_min=-2 "debug.phx_cppc_epp=${epp}" >/dev/null 2>&1 || true
      sysctl -w debug.phx_cppc_apply=1 >/dev/null 2>&1 || true
      write_atomic "$STATUS_FILE" "${mode} epp=${epp} src=${src} updated=$(date '+%H:%M:%S')"
      last_epp="$epp"
    fi

    # ---- 2. CPU Boost ----
    boost_req=""
    if [[ -r "${CTL}/cppc-boost" ]]; then
      read -r boost_req < "${CTL}/cppc-boost" || true
    fi
    if [[ "$boost_req" == "0" || "$boost_req" == "1" ]]; then
      if [[ "$boost_req" != "$last_boost" || "$woke" -eq 1 ]]; then
        sysctl -w "debug.phx_cppc_boost=${boost_req}" >/dev/null 2>&1 || true
        last_boost="$boost_req"
      fi
    fi
  elif [[ -e "$OFF" ]]; then
    write_atomic "$STATUS_FILE" "disabled (cppc-off present)"
  fi

  # ---- 3. GPU GFXOFF + Clock Gating ----
  gfxoff_req=""
  if [[ -r "${CTL}/gfxoff" ]]; then
    read -r gfxoff_req < "${CTL}/gfxoff" || true
  fi
  if [[ "$gfxoff_req" == "0" || "$gfxoff_req" == "1" ]]; then
    if [[ "$gfxoff_req" != "$last_gfxoff" || "$woke" -eq 1 ]]; then
      if [[ "$gfxoff_req" == "1" ]]; then
        # Defer re-enabling GFXOFF on wake while edp-on.sh / wake_vcn() may still hold the DMUB lock
        if [[ "$woke" -eq 1 && -d "${RUN_DIR}/hdmid.lock" ]]; then
          last_gfxoff=""
        else
          rm -f "${G}/gfxoff-off"
          sysctl -w debug.phx_pm_cg=1 debug.phx_pm_gfxoff=1 >/dev/null 2>&1 || true
          last_gfxoff="$gfxoff_req"
        fi
      else
        touch "${G}/gfxoff-off"
        sysctl -w debug.phx_pm_gfxoff=0 debug.phx_pm_cg=0 >/dev/null 2>&1 || true
        last_gfxoff="$gfxoff_req"
      fi
    fi
  fi

  # ---- 4. GPU Frequency Cap Policy (PhxBringup SMU) ----
  gpucap_req="auto"
  if [[ -r "${CTL}/gpu-cap" ]]; then
    read -r gpucap_req < "${CTL}/gpu-cap" || true
  fi
  case "$gpucap_req" in
    eco|silent|max|auto) ;;
    *) gpucap_req="auto" ;;
  esac
  if [[ "$gpucap_req" == "auto" ]]; then
    gpucap_target="auto:${src}"
  else
    gpucap_target="$gpucap_req"
  fi
  if [[ "$gpucap_target" != "$last_gpucap" || "$woke" -eq 1 ]]; then
    case "$gpucap_target" in
      auto:ac)
        sysctl -w debug.phx_pm_mode=0 debug.phx_pm_gfx_max=0 debug.phx_pm_gfxoff_delay_ms=50 >/dev/null 2>&1 || true
        ;;
      auto:batt)
        sysctl -w debug.phx_pm_gfx_max=1200 debug.phx_pm_mode=2 debug.phx_pm_gfxoff_delay_ms=30 >/dev/null 2>&1 || true
        ;;
      eco)
        sysctl -w debug.phx_pm_gfx_max=1200 debug.phx_pm_mode=2 debug.phx_pm_gfxoff_delay_ms=40 >/dev/null 2>&1 || true
        ;;
      silent)
        sysctl -w debug.phx_pm_gfx_max=800 debug.phx_pm_mode=1 debug.phx_pm_gfxoff_delay_ms=30 >/dev/null 2>&1 || true
        ;;
      max)
        sysctl -w debug.phx_pm_gfx_max=2700 debug.phx_pm_mode=0 debug.phx_pm_gfxoff_delay_ms=100 >/dev/null 2>&1 || true
        ;;
    esac
    last_gpucap="$gpucap_target"
  fi

  # ---- 5. DCN 3.1.4 Hardware Zero-Copy Scanout (PhxAMDFB VMID15) ----
  # Pre-sleep phxs0ixd drains zerocopy=0 cleanly (tears down CTX15); post-S0i3 edp-on.sh restores
  # DCN_VM global/aperture state before re-enabling zerocopy=1. Trip to 0 on any hardware VM fault.
  zc_faults="$(sysctl -n debug.phxfb_zc_faults 2>/dev/null || echo 0)"
  if [[ "$zc_faults" -gt 0 ]]; then
    cur_zc_chk="$(sysctl -n debug.phxfb_zerocopy 2>/dev/null || echo 0)"
    [[ "$cur_zc_chk" == "1" ]] && sysctl -w debug.phxfb_zerocopy=0 >/dev/null 2>&1 || true
    last_zc="0"
    zc_auto_done=1
  elif sysctl -n debug.phxfb_zerocopy >/dev/null 2>&1; then
    zc_req=""
    if [[ -r "${CTL}/zerocopy" ]]; then
      read -r zc_req < "${CTL}/zerocopy" || true
    fi
    if [[ "$zc_req" == "0" || "$zc_req" == "1" ]]; then
      if [[ "$zc_req" != "$last_zc" ]]; then
        if [[ "$zc_req" == "1" ]]; then
          rm -f "${G}/zerocopy-off"
          sysctl -w debug.phxfb_zerocopy=1 >/dev/null 2>&1 || true
        else
          touch "${G}/zerocopy-off"
          sysctl -w debug.phxfb_zerocopy=0 >/dev/null 2>&1 || true
        fi
        last_zc="$zc_req"
        zc_auto_done=1
      fi
    elif [[ "$zc_auto_done" -eq 0 && ! -e "${G}/zerocopy-off" ]]; then
      # Auto-enable once WindowServer DisplayPipe is live & zero hardware faults
      iop_ok="$(sysctl -n debug.nvaccel_iop_ok 2>/dev/null || echo 0)"
      if [[ "$iop_ok" -gt 0 ]]; then
        sysctl -w debug.phxfb_zerocopy=1 >/dev/null 2>&1 || true
        zc_auto_done=1
        last_zc="1"
      fi
    fi
  fi

  # ---- 5b. WindowServer Host-Surface Sync (Fix Physical-Display Scroll/Hover Ghosting) ----
  # Upstream default debug.nvaccel_surface_gpu_on=1 lets WindowServer swap host-imported
  # IOSurface framebuffers asynchronously before RADV finishes compositing, causing
  # physical-display scroll/hover ghosting (while ScreenCaptureKit recordings look sharp).
  # Enforce =0 by default; override by touching /Users/Shared/gpu/surf-async-on or ctl/surf-sync=0.
  if sysctl -n debug.nvaccel_surface_gpu_on >/dev/null 2>&1; then
    want_surf_gpu=0
    if [[ -e "${G}/surf-async-on" ]]; then
      want_surf_gpu=1
    elif [[ -r "${CTL}/surf-sync" ]]; then
      ss_req=""
      read -r ss_req < "${CTL}/surf-sync" || true
      [[ "$ss_req" == "0" ]] && want_surf_gpu=1
    fi
    if [[ "$surf_gpu_done" -eq 0 || "$want_surf_gpu" != "$last_surf_gpu" || "$woke" -eq 1 ]]; then
      sysctl -w "debug.nvaccel_surface_gpu_on=${want_surf_gpu}" >/dev/null 2>&1 || true
      last_surf_gpu="$want_surf_gpu"
      surf_gpu_done=1
    fi
  fi

  # ---- 6. VCN 4.0.2 VideoToolbox Hardware Codec Policy (PhxVADriver) ----
  vcn_req=""
  if [[ -r "${CTL}/vcn" ]]; then
    read -r vcn_req < "${CTL}/vcn" || true
  fi
  if [[ -n "$vcn_req" && "$vcn_req" != "$last_vcn" ]]; then
    case "$vcn_req" in
      full)
        rm -f /Library/GPUBundles/phxva-off /Library/GPUBundles/phxva-no-enc
        killall VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
        last_vcn="full"
        ;;
      decode)
        rm -f /Library/GPUBundles/phxva-off
        touch /Library/GPUBundles/phxva-no-enc
        killall VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
        last_vcn="decode"
        ;;
      off)
        touch /Library/GPUBundles/phxva-off
        killall VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
        last_vcn="off"
        ;;
    esac
  fi

  # ---- 6b. System-wide AV1 Hardware Decode Capability Sync (PhxAccel debug.phx_av1_cap) ----
  # Sync IOAVDAV1DecodeCapabilities on NMXAccel with AV1/VCN kill-switches so
  # VTIsHardwareDecodeSupported('av01') Call #1 (Safari/WebKit/CLI) honors all kill-switches.
  if sysctl -n debug.phx_av1_cap >/dev/null 2>&1; then
    want_av1_cap=1
    if [[ "$av1_boot_off" -eq 1 || -e "${G}/av1-hw-off" || -e /Library/GPUBundles/phxav1-off || -e /Library/GPUBundles/phxva-off ]]; then
      want_av1_cap=0
    fi
    if [[ "$want_av1_cap" != "$last_av1_cap" || "$woke" -eq 1 ]]; then
      cur_av1_cap="$(sysctl -n debug.phx_av1_cap 2>/dev/null || echo "")"
      if [[ "$cur_av1_cap" != "$want_av1_cap" ]]; then
        sysctl -w "debug.phx_av1_cap=${want_av1_cap}" >/dev/null 2>&1 || true
      fi
      last_av1_cap="$want_av1_cap"
    fi
  fi

  # ---- 7. Sleep Mode Policy (PhxS0ix + local.phxs0ixd) ----
  # NEVER enable sleep while /var/db/phxboot.pending (90s boot canary) is still present!
  if [[ ! -e /var/db/phxboot.pending ]] && sysctl -n debug.phxs0ix_ready >/dev/null 2>&1; then
    sleep_req=""
    if [[ -r "${CTL}/sleep-mode" ]]; then
      read -r sleep_req < "${CTL}/sleep-mode" || true
    fi
    case "$sleep_req" in
      s0i3|shallow|display) ;;
      *)
        sleep_req="s0i3"
        write_atomic "${CTL}/sleep-mode" "$sleep_req" 644
        chown "${CTL_OWNER}:staff" "${CTL}/sleep-mode" 2>/dev/null || true
        ;;
    esac
    if [[ "$pmset_batt_done" -eq 0 ]]; then
      pmset -a tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
      pmset_batt_done=1
    fi
    if [[ "$sleep_req" != "$last_sleep_mode" || "$woke" -eq 1 ]]; then
      case "$sleep_req" in
        s0i3)
          sysctl -w debug.phx_deep_idle_resume=1 debug.phxs0ix_cstate=2 debug.phxs0ix_oshint=1 debug.phxs0ix_hpetfix=1 debug.phxs0ix_gpe_only=1 debug.phxs0ix_gpe_mask=51464 debug.phxs0ix_gpe_clear=1 debug.phxs0ix_ec_drain=1 debug.phxs0ix_gpio_wake=7 debug.phxs0ix_gpio_pin=0 debug.phxs0ix_ec_mods=11 debug.phxs0ix_trace_cmos=127 debug.phxs0ix_trace_awake=0 debug.phx_wake_cmos=0 debug.phxs0ix_d3hot=64 debug.phxs0ix_lps0=0 debug.phxs0ix_pc6_en=0 debug.phxs0ix_aspm_l12=0 debug.phxs0ix_acpi_ps3=0 debug.phx_pm_dcn_s0i3=127 debug.phx_pm_vcn_s0i3=1 >/dev/null 2>&1 || true
          if [[ ! -e "${RUN_DIR}/s0i3-test-active" && ! -e /Users/Shared/gpu/allow-rtc-wake ]]; then
            sysctl -w debug.phxs0ix_no_rtc_wake=1 >/dev/null 2>&1 || true
          fi
          pmset -a disablesleep 0 hibernatemode 0 standby 0 autopoweroff 0 >/dev/null 2>&1 || true
          pmset -a tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
          ;;
        shallow)
          sysctl -w debug.phx_deep_idle_resume=1 debug.phxs0ix_cstate=2 debug.phxs0ix_oshint=0 debug.phxs0ix_hpetfix=1 debug.phxs0ix_gpe_only=1 debug.phxs0ix_gpe_mask=51464 debug.phxs0ix_gpe_clear=1 debug.phxs0ix_ec_drain=1 debug.phxs0ix_gpio_wake=7 debug.phxs0ix_gpio_pin=0 debug.phxs0ix_ec_mods=11 debug.phxs0ix_d3hot=0 debug.phxs0ix_lps0=0 debug.phxs0ix_pc6_en=0 debug.phxs0ix_aspm_l12=0 debug.phxs0ix_acpi_ps3=0 debug.phx_pm_dcn_s0i3=0 debug.phx_pm_vcn_s0i3=0 >/dev/null 2>&1 || true
          pmset -a disablesleep 0 hibernatemode 0 standby 0 autopoweroff 0 >/dev/null 2>&1 || true
          pmset -a tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
          ;;
        display)
          sysctl -w debug.phx_pm_dcn_s0i3=0 debug.phx_pm_vcn_s0i3=0                     debug.phxs0ix_d3hot=0 debug.phxs0ix_gpe_only=1 >/dev/null 2>&1 || true
          pmset -a disablesleep 1 >/dev/null 2>&1 || true
          pmset -a tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
          ;;
      esac
      last_sleep_mode="$sleep_req"
    fi
  fi

  # ---- 8. Opt-in Runtime C2/CC6 Idle (PhxS0ix v19+ MachineIdle) ----
  # "auto" (recommended): C1 HLT (0) on AC for zero S0i3 wake risk, Adaptive C2/CC6 (3) on Battery for 3.7W idle.
  if [[ -r "${CTL}/idle-cstate" ]] && sysctl -n debug.phxs0ix_idle_cstate >/dev/null 2>&1; then
    idle_req=""
    read -r idle_req < "${CTL}/idle-cstate" || true
    idle_val=""
    case "$idle_req" in
      auto) [[ "$src" == "batt" ]] && idle_val="3" || idle_val="0" ;;
      0|1|2|3) idle_val="$idle_req" ;;
    esac
    if [[ -n "$idle_val" && ( "$idle_val" != "$last_idle" || "$woke" -eq 1 ) ]]; then
      sysctl -w "debug.phxs0ix_idle_cstate=${idle_val}" >/dev/null 2>&1 || true
      last_idle="$idle_val"
    fi
  fi

  # ---- 9. Opt-in AWDL AirDrop Duty Cycle Policy (ctl/awdl: on | off | auto) ----
  if [[ -r "${CTL}/awdl" ]]; then
    awdl_req=""
    read -r awdl_req < "${CTL}/awdl" || true
    want_awdl=""
    case "$awdl_req" in
      off)  want_awdl="down" ;;
      on)   want_awdl="up" ;;
      auto) [[ "$src" == "batt" ]] && want_awdl="down" || want_awdl="up" ;;
    esac
    if [[ -n "$want_awdl" && ( "$want_awdl" != "$last_awdl" || "$woke" -eq 1 ) ]]; then
      ifconfig awdl0 "$want_awdl" >/dev/null 2>&1 || true
      last_awdl="$want_awdl"
    fi
  fi

  # ---- 10. Opt-in Runtime PCIe ASPM L1.2 (ctl/ax200-aspm: 1 | 0) ----
  if [[ -r "${CTL}/ax200-aspm" && ! -e /var/db/phxboot.pending ]] && sysctl -n debug.phxs0ix_ready >/dev/null 2>&1; then
    aspm_req=""
    read -r aspm_req < "${CTL}/ax200-aspm" || true
    if [[ "$aspm_req" == "1" ]]; then
      aspm_need=0
      if [[ "$last_ax200_aspm" != "1" || "$woke" -eq 1 ]]; then
        aspm_need=1
      elif [[ $((tick % 3)) -eq 0 ]]; then
        aspm_now="$(sysctl -n debug.phxs0ix_pcie_aspm 2>/dev/null || true)"
        [[ "$aspm_now" == *"2:0.0(8086:2723) ASPM=0"* ]] && aspm_need=1
      fi
      if [[ "$aspm_need" -eq 1 ]]; then
        sysctl -w debug.phxs0ix_ps3_pulse=2048 >/dev/null 2>&1 || true
        sysctl -w debug.phxs0ix_ps3_pulse=1024 >/dev/null 2>&1 || true
        last_ax200_aspm="1"
      fi
    elif [[ "$aspm_req" == "0" && "$last_ax200_aspm" == "1" ]]; then
      sysctl -w debug.phxs0ix_ps3_pulse=2048 >/dev/null 2>&1 || true
      last_ax200_aspm="0"
    fi
  fi

  # ---- 11. Opt-in IH v6.0 Hardware MSI Fence Wakeup (ctl/irq-fence: 0 | 1) ----
  if [[ -r "${CTL}/irq-fence" ]] && sysctl -n debug.phx_irq_fence >/dev/null 2>&1; then
    irq_req=""
    read -r irq_req < "${CTL}/irq-fence" || true
    case "$irq_req" in
      0|1)
        if [[ "$irq_req" != "$last_irq_fence" || "$woke" -eq 1 ]]; then
          sysctl -w "debug.phx_irq_fence=${irq_req}" >/dev/null 2>&1 || true
          last_irq_fence="$irq_req"
        fi
        ;;
    esac
  fi

  # ---- 12. AMD RSMU ALIB Power Profile Sync (PhxS0ix v21.5+: Battery 28W/0x12, preserve pristine BIOS AC state) ----
  # PhxS0ix v21.5 applies the 28W/0x12 profile on Battery cold-boot (+2.5s) while leaving AC cold-boot at BIOS's
  # pristine 54W SMU state (dc_dirty=0, avoiding post-S0i3 AC wake lockups). Here we sync AC<->Battery hot-plug
  # transitions and post-S0i3 Battery wakes AFTER an >=8s settle delay; pure AC boots/wakes skip RSMU completely.
  # Kill-switch: ctl/rsmu-auto = 0.
  if sysctl -n debug.phxs0ix_rsmu_send >/dev/null 2>&1; then
    rsmu_req="auto"
    if [[ -r "${CTL}/rsmu-auto" ]]; then
      read -r rsmu_req < "${CTL}/rsmu-auto" || true
    fi
    case "$rsmu_req" in
      0|off) rsmu_target="off" ;;
      ac)    rsmu_target="ac" ;;
      dc)    rsmu_target="dc" ;;
      *)     rsmu_target="auto:${src}" ;;
    esac
    cur_sleeps="$(sysctl -n debug.phxs0ix_sleeps 2>/dev/null || echo 0)"
    if [[ -n "$last_rsmu_sleeps" && "$cur_sleeps" != "$last_rsmu_sleeps" ]]; then
      if [[ "$rsmu_target" != "auto:ac" ]]; then
        [[ "$rsmu_wake_defer" -lt 4 ]] && rsmu_wake_defer=4
        rsmu_pending=1
      fi
    fi
    last_rsmu_sleeps="$cur_sleeps"
    if [[ "$rsmu_target" == "off" ]]; then
      last_rsmu="off"
      rsmu_pending=0
      rsmu_wake_defer=0
    elif [[ "$rsmu_wake_defer" -gt 0 ]]; then
      rsmu_wake_defer=$((rsmu_wake_defer - 1))
    elif [[ "$rsmu_target" != "$last_rsmu" || "$rsmu_pending" -eq 1 ]]; then
      # Kernel PhxS0ix v21.5+ is a pure no-op (zero SMN/RSMU I/O) on auto:ac when dc_dirty==0,
      # while still restoring 54W AC if the machine booted on Battery (dc_dirty==1) and hot-plugged AC.
      case "$rsmu_target" in
        ac) rsmu_arg="ac" ;;
        dc) rsmu_arg="dc" ;;
        *)  rsmu_arg="auto" ;;
      esac
      if sysctl -w "debug.phxs0ix_rsmu_send=${rsmu_arg}" >/dev/null 2>&1; then
        last_rsmu="$rsmu_target"
        rsmu_pending=0
      else
        rsmu_pending=1
      fi
    fi
  fi

  # ---- 13. One-Click Health Repair Bridge (ctl/repair, triggered by WujieBar.app) ----
  # Strict allowlist; never follow symlinks inside user-owned ctl/.
  if [[ -f "${CTL}/repair" && ! -L "${CTL}/repair" ]]; then
    repair_cmd=""
    read -r repair_cmd _ < "${CTL}/repair" || true
    rm -f "${CTL}/repair" 2>/dev/null || true
    case "$repair_cmd" in
      repair-all)
        # 1) Restore VCN 4.0.2 if offline and not intentionally paused
        cur_vcn_now="$(sysctl -n debug.phxvcn 2>/dev/null || echo 0)"
        if [[ "$cur_vcn_now" != "1" && ! -e "${G}/vcnup/off" && -x "${G}/vcnup/vcn_up.sh" ]]; then
          sysctl -w debug.phx_pm_gfxoff=0 >/dev/null 2>&1 || true
          "${G}/vcnup/vcn_up.sh" --run >/dev/null 2>&1 || true
          [[ ! -e "${G}/gfxoff-off" ]] && sysctl -w debug.phx_pm_gfxoff=1 >/dev/null 2>&1 || true
        fi
        # 2) Restore HEVC/AV1 capability sysctls (respecting kill-switches)
        if [[ ! -e /Library/GPUBundles/phxva-off ]]; then
          sysctl -w debug.phx_hevc_boardid=1 >/dev/null 2>&1 || true
          if [[ "$av1_boot_off" -eq 0 && ! -e "${G}/av1-hw-off" && ! -e /Library/GPUBundles/phxav1-off ]]; then
            sysctl -w debug.phx_av1_cap=1 >/dev/null 2>&1 || true
          fi
        fi
        # 3) Restore DCN zero-copy if zero hardware faults and not disabled
        zc_f_now="$(sysctl -n debug.phxfb_zc_faults 2>/dev/null || echo 0)"
        if [[ "$zc_f_now" == "0" && ! -e "${G}/zerocopy-off" ]]; then
          sysctl -w debug.phxfb_zerocopy=1 >/dev/null 2>&1 || true
        fi
        # 4) Recycle stale video/Safari GPU XPC helpers (never touches WindowServer or Safari tabs)
        killall com.apple.WebKit.GPU VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
        # 5) If iconservicesagent is still mapping a stale .old Metal bundle, refresh it cleanly
        for ipid in $(pgrep -x iconservicesagent 2>/dev/null || true); do
          if lsof -p "$ipid" 2>/dev/null | grep -q "NVMTLDriver\.bundle\.old\."; then
            rm -rf /Library/Caches/com.apple.iconservices.store 2>/dev/null || true
            killall -9 iconservicesagent iconservicesd com.apple.dock.extra Dock 2>/dev/null || true
            break
          fi
        done
        write_atomic "${CTL}/repair-status" "ok $(date '+%H:%M:%S') repair-all" 644
        ;;
      repair-vcn)
        cur_vcn_now="$(sysctl -n debug.phxvcn 2>/dev/null || echo 0)"
        if [[ "$cur_vcn_now" != "1" && ! -e "${G}/vcnup/off" && -x "${G}/vcnup/vcn_up.sh" ]]; then
          sysctl -w debug.phx_pm_gfxoff=0 >/dev/null 2>&1 || true
          "${G}/vcnup/vcn_up.sh" --run >/dev/null 2>&1 || true
          [[ ! -e "${G}/gfxoff-off" ]] && sysctl -w debug.phx_pm_gfxoff=1 >/dev/null 2>&1 || true
        fi
        if [[ ! -e /Library/GPUBundles/phxva-off ]]; then
          sysctl -w debug.phx_hevc_boardid=1 >/dev/null 2>&1 || true
          if [[ "$av1_boot_off" -eq 0 && ! -e "${G}/av1-hw-off" && ! -e /Library/GPUBundles/phxav1-off ]]; then
            sysctl -w debug.phx_av1_cap=1 >/dev/null 2>&1 || true
          fi
        fi
        killall com.apple.WebKit.GPU VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
        write_atomic "${CTL}/repair-status" "ok $(date '+%H:%M:%S') repair-vcn" 644
        ;;
      repair-icons)
        rm -rf /Library/Caches/com.apple.iconservices.store 2>/dev/null || true
        find /var/folders -maxdepth 4 \( -name "com.apple.iconservices" -o -name "com.apple.dock.iconcache" \) \
          -exec rm -rf {} + 2>/dev/null || true
        killall -9 iconservicesagent iconservicesd com.apple.dock.extra Dock 2>/dev/null || true
        write_atomic "${CTL}/repair-status" "ok $(date '+%H:%M:%S') repair-icons" 644
        ;;
      repair-wifi)
        /usr/sbin/networksetup -setairportpower en0 on >/dev/null 2>&1 || true
        ifconfig awdl0 up >/dev/null 2>&1 || true
        write_atomic "${CTL}/repair-status" "ok $(date '+%H:%M:%S') repair-wifi" 644
        ;;
    esac
  fi

  if [[ $((tick % 3)) -eq 0 || "$woke" -eq 1 ]]; then
    cur_boost="$(sysctl -n debug.phx_cppc_boost 2>/dev/null || echo 1)"
    cur_gfxoff="$(sysctl -n debug.phx_pm_gfxoff 2>/dev/null || echo 0)"
    cur_zc="$(sysctl -n debug.phxfb_zerocopy 2>/dev/null || echo 0)"
    cur_vcn="$(sysctl -n debug.phxvcn 2>/dev/null || echo 0)"
    write_atomic "$STATE_FILE" "cppc=${mode}:${epp}:${src} boost=${cur_boost} gfxoff=${cur_gfxoff} gpu=${last_gpucap:-auto} zc=${cur_zc} vcn=${cur_vcn} sleep=${last_sleep_mode:-s0i3}"
  fi

  tick=$((tick + 1))
  sleep 2
done
