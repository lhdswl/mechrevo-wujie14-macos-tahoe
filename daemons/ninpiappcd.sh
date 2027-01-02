#!/bin/bash
# ninpiappcd.sh — Clean-room unified power, CLPC, Virtual E-Core, CPPC, DRR, AWDL,
#                 AX200 ASPM L1.2, RSMU ALIB sync, True S0i3 arming, DDC/CI & GPU daemon.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Enforces all verified battery & stability invariants:
#   - 0-WRMSR idle invariant (debug.ninpia_s0ix_clpc_idle_epp_ac=-1, _dc=-1)
#   - S0i3 DCN invariant (debug.ninpia_pm_dcn_s0i3=127, trace_awake=0, no_rtc_wake=1)
#   - AX200 PCIe ASPM L1.2 (2:0.0 ASPM=2 via ps3_pulse 2048/1024, self-healing)
#   - RSMU ALIB hot-plug & post-wake sync (preserves pristine BIOS AC state when dc_dirty=0)
#   - Software-Defined Virtual E-Core Cluster (6P+2E @ cap=108 on Battery)
#   - Battery RDNA 3 V/f Knee GPU Guard (1500 MHz burst -> 1150 MHz sustained)
#   - Battery VBL-Staged=0 (halves VBL kernel wakeups) & DRR 400ms/600ms
#   - AWDL Auto policy (down on Battery, up on AC)
#   - Zero periodic all-core IPIs & minimal steady-state forks (preserves Zen 4 CC6 residency)

set -u

BASE="/Users/Shared/ninpia"
CTL="${BASE}/ctl"
RUN_DIR="${BASE}/.run"
STATE_FILE="${BASE}/daemon-state"
HANG_LOG="${BASE}/hang-flight-recorder.log"
mkdir -p "${CTL}" "${RUN_DIR}"

ctl_tightened=0
tighten_ctl_dir() {
    local u=""
    u="$(stat -f '%Su' /dev/console 2>/dev/null || true)"
    if [[ -n "${u}" && "${u}" != "root" && "${u}" != "loginwindow" ]]; then
        chown "${u}:staff" "${CTL}" 2>/dev/null || true
        chmod 0750 "${CTL}" 2>/dev/null || true
        ctl_tightened=1
    else
        chown root:staff "${CTL}" 2>/dev/null || true
        chmod 0770 "${CTL}" 2>/dev/null || true
    fi
}
tighten_ctl_dir

write_atomic() {
    local dst="$1" body="$2" tmp=""
    tmp="$(mktemp "${BASE}/.ninpiappcd.XXXXXX" 2>/dev/null)" || return 1
    printf '%s\n' "${body}" > "${tmp}" 2>/dev/null || { rm -f "${tmp}"; return 1; }
    chmod 0644 "${tmp}" 2>/dev/null || true
    mv -f "${tmp}" "${dst}" 2>/dev/null || { rm -f "${tmp}"; return 1; }
}

now_epoch() {
    if [[ "${BASH_VERSINFO[0]:-3}" -ge 4 ]]; then
        printf -v "$1" '%(%s)T' -1
    else
        printf -v "$1" '%s' "$(date +%s)"
    fi
}

EXITING=0
SLEEP_PID=""
cleanup() {
    EXITING=1
    if [[ -n "${SLEEP_PID}" ]]; then
        kill "${SLEEP_PID}" 2>/dev/null || true
    fi
}
trap cleanup TERM INT

sleep_int() {
    [[ "${EXITING}" -ne 0 ]] && return 0
    sleep "$1" &
    SLEEP_PID=$!
    wait "${SLEEP_PID}" 2>/dev/null || true
    SLEEP_PID=""
}

# Pure-bash zero-fork control file reader (eliminates 20+ subshell forks per 3s tick!)
read_ctl_into() {
    local _var="$1" _name="$2" _def="$3" _val=""
    if [[ -r "${CTL}/${_name}" && ! -L "${CTL}/${_name}" ]]; then
        read -r _val < "${CTL}/${_name}" || true
    fi
    if [[ -n "${_val}" ]]; then
        printf -v "${_var}" '%s' "${_val}"
    else
        printf -v "${_var}" '%s' "${_def}"
    fi
}

read_ctl() {
    local _v=""
    read_ctl_into _v "$1" "$2"
    printf '%s' "${_v}"
}

recover_vcn_hw() {
    local gfxoff_cur=""
    [[ -x "${BASE}/bin/ninpiabringup" ]] || return 1
    read_ctl_into gfxoff_cur gfxoff 1
    sysctl -w debug.ninpia_pm_gfxoff=0 >/dev/null 2>&1 || true
    sysctl -w debug.ninpia_mmvm=0 debug.ninpia_vcn=0 >/dev/null 2>&1 || true
    "${BASE}/bin/ninpiabringup" vcn "${BASE}/fw" >/dev/null 2>&1 || true
    sysctl -w debug.ninpia_vcn=1 debug.ninpia_mmvm=1 "debug.ninpia_pm_gfxoff=${gfxoff_cur}" >/dev/null 2>&1 || true
}

vcn_needs_hw_recover() {
    local vup="" vst=""
    vup="$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)"
    if [[ "${vup}" -eq 0 ]]; then
        return 0
    fi
    vst="$(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || true)"
    if [[ "${vst}" == *"stuck="* && "${vst}" != *"stuck=0"* ]]; then
        return 0
    fi
    return 1
}

record_hang_snapshot() {
    local kills="$1" hst="$2" ts="" sz=0 irq_st="" vcn_st="" gc_st=""
    ts="$(date '+%F %T')"
    if [[ -f "${HANG_LOG}" ]]; then
        sz="$(stat -f %z "${HANG_LOG}" 2>/dev/null || echo 0)"
        if [[ "${sz}" -gt 262144 ]]; then
            mv -f "${HANG_LOG}" "${HANG_LOG}.old" 2>/dev/null || true
        fi
    fi
    irq_st="$(sysctl -n debug.ninpia_irq_stat 2>/dev/null || echo n/a)"
    vcn_st="$(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo n/a)"
    gc_st="$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo n/a)"
    {
        printf '[%s] GPU HANG kills=%s\n' "${ts}" "${kills}"
        printf '  hang    : %s\n' "${hst}"
        printf '  irq     : %s\n' "${irq_st}"
        printf '  vcn     : %s\n' "${vcn_st}"
        printf '  gcfault : %s\n' "${gc_st}"
    } >> "${HANG_LOG}" 2>/dev/null || true
}

apply_repair() {
    local req="$1" ts status="完成"
    ts="$(date '+%H:%M:%S')"
    case "${req}" in
        repair-vcn*)
            if [[ -e /var/db/ninpiaboot.pending || "${gpu_ready}" -ne 1 || "${edpon_busy}" -ne 0 ]]; then
                status="GPU/显示初始化中，跳过 VCN 修复 (${ts})"
            else
                rm -f /Library/GPUBundles/ninpiava-off /Library/GPUBundles/ninpiava-no-enc
                sysctl -w debug.ninpia_hevc_boardid=1 debug.ninpia_av1_cap=1 >/dev/null 2>&1 || true
                if vcn_needs_hw_recover; then
                    recover_vcn_hw || true
                fi
                killall VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
                status="视频硬解已刷新 (${ts})"
            fi
            ;;
        repair-icons*)
            rm -rf /Library/Caches/com.apple.iconservices.store 2>/dev/null || true
            rm -rf /private/var/folders/*/*/C/com.apple.iconservices 2>/dev/null || true
            killall -9 iconservicesagent iconservicesd 2>/dev/null || true
            killall Dock 2>/dev/null || true
            status="图标缓存已刷新 (${ts})"
            ;;
        repair-wifi*)
            /usr/sbin/networksetup -setairportpower en0 on >/dev/null 2>&1 || true
            ifconfig en0 up 2>/dev/null || true
            ifconfig awdl0 up 2>/dev/null || true
            status="Wi-Fi/AirDrop 已恢复 (${ts})"
            ;;
        repair-all*)
            if [[ -e /var/db/ninpiaboot.pending || "${gpu_ready}" -ne 1 || "${edpon_busy}" -ne 0 ]]; then
                status="启动或唤醒未完成，跳过修复 (${ts})"
            else
                rm -f /Library/GPUBundles/ninpiava-off /Library/GPUBundles/ninpiava-no-enc "${BASE}/zerocopy-off"
                rep_drr_req="$(read_ctl drr auto)"
                rep_drr=1
                if [[ "${rep_drr_req}" == "0" ]]; then
                    rep_drr=0
                elif [[ "${rep_drr_req}" != "1" && -s "${BASE}/display/edp_link_host.txt" ]] && grep -q '^vrr_ok 0$' "${BASE}/display/edp_link_host.txt" 2>/dev/null; then
                    rep_drr=0
                fi
                rep_sleep_req="$(read_ctl sleep-mode s0i3)"
                rep_dcn_s0i3=127
                if [[ -n "${rep_sleep_req}" && "${rep_sleep_req}" != "s0i3" ]]; then
                    rep_dcn_s0i3=0
                fi
                sysctl -w debug.ninpia_fb_zc_faults=0 debug.ninpia_fb_zerocopy=1 "debug.ninpia_fb_drr=${rep_drr}" \
                    debug.ninpia_fb_gamma=1 debug.ninpia_hevc_boardid=1 debug.ninpia_av1_cap=1 \
                    "debug.ninpia_pm_dcn_s0i3=${rep_dcn_s0i3}" >/dev/null 2>&1 || true
                # Refresh current-tick ZC fault variable & invalidate cached DRR/sleep keys (Issue #11)
                zc_flt=0
                last_zc="1"
                zc_auto_done=1
                last_drr_cfg=""
                last_sleep_mode=""
                if vcn_needs_hw_recover; then
                    recover_vcn_hw || true
                fi
                # Preserve warm iconservices.store during general repair-all (explicit repair-icons wipes it).
                status="一键自检修复完成 (${ts})"
            fi
            ;;
    esac
    write_atomic "${CTL}/repair-status" "${status}" || true
}

apply_ext_brightness() {
    local req="$1" out="" cur="" max=""
    if [[ ! -x "${BASE}/bin/ninpiaddc" ]]; then
        write_atomic "${CTL}/ext-brightness-state" "na" || true
        return
    fi
    if [[ "${req}" == "read" ]]; then
        out="$("${BASE}/bin/ninpiaddc" vcp 0x10 2>/dev/null | grep 'vcp 0x10 =' | tail -n 1 || true)"
        if [[ -n "${out}" ]]; then
            cur="$(awk '{print $4}' <<< "${out}")"
            max="$(awk '{print $6}' <<< "${out}")"
            if [[ -n "${cur}" && -n "${max}" && "${max}" -gt 0 ]]; then
                write_atomic "${CTL}/ext-brightness-state" "$(( cur * 100 / max ))% (${cur}/${max})" || true
            else
                write_atomic "${CTL}/ext-brightness-state" "na" || true
            fi
        else
            write_atomic "${CTL}/ext-brightness-state" "na" || true
        fi
    elif [[ "${req}" =~ ^[0-9]+$ ]]; then
        local pct="${req}"
        [[ "${pct}" -gt 100 ]] && pct=100
        if "${BASE}/bin/ninpiaddc" vcp 0x10 "${pct}" >/dev/null 2>&1; then
            write_atomic "${CTL}/ext-brightness-state" "${pct}%" || true
        else
            write_atomic "${CTL}/ext-brightness-state" "err" || true
        fi
    fi
}

# Cached capability flags (probed lazily to avoid steady-state forks)
gpu_ready=0
s0ix_ready=0
has_s0i3_kmd=0
has_rsmu=0
pmset_init_done=0

src="batt"
last_awdl=""
last_vbl=""
last_drr_cfg=""
last_zc=""
zc_auto_done=0
last_surf_sync=""
last_vcn_mode=""
last_gpu_cfg=""
last_irq_fence=""
last_clpc_cfg=""
last_cppc_cfg=""
last_boost=""
last_sleep_mode=""
last_ax200_aspm=""
last_rsmu=""
last_lpm=""
last_repair=""
last_state_line=""
prev_sleeps=""
prev_hang_kills=""
prev_vcn_subs=""
rsmu_wake_defer=0
rsmu_pending=0
batt_hi_streak=0
batt_lo_streak=0
batt_cur_max=1500
auto_boost_hold=0
gpu_heavy_streak=0
boost_reason="idle"
last_therm_c=-1
vcn_stuck_streak=0
last_vcn_recover=0
gpu_wake_pending=0

BOOT_SEC="$(sysctl -n kern.boottime 2>/dev/null | awk -F'sec = |,' '{print $2}' || true)"
if ! [[ "${BOOT_SEC}" =~ ^[0-9]+$ ]]; then
    now_epoch BOOT_SEC
fi
now_epoch boot_check_ts
up_sec=$((boot_check_ts - BOOT_SEC))
tick=0

while [[ "${EXITING}" -eq 0 ]]; do
    # Re-tighten ctl dir once console user logs in (avoid 0770 fallback permanently)
    if [[ "${ctl_tightened}" -eq 0 && $((tick % 10)) -eq 0 ]]; then
        tighten_ctl_dir
    fi

    # Detect S0i3 sleep/wake + batch ALL steady-state kernel reads into ONE sysctl fork
    woke=0
    busy_avg=0
    soc_t=0
    zc_flt=0
    hang_stat_line=""
    cur_sleeps=""

    if [[ "${s0ix_ready}" -eq 0 ]]; then
        if [[ "$(sysctl -n debug.ninpia_s0ix_ready 2>/dev/null || echo 0)" -eq 1 ]]; then
            s0ix_ready=1
            sysctl -n debug.ninpia_s0ix_rsmu_stat >/dev/null 2>&1 && has_rsmu=1
        fi
    fi

    if [[ "${s0ix_ready}" -eq 1 && "${gpu_ready}" -eq 1 ]]; then
        vcn_stat_line=""
        while IFS= read -r _line; do
            _k="${_line%%: *}"
            _v="${_line#*: }"
            case "${_k}" in
                debug.ninpia_s0ix_sleeps)  cur_sleeps="${_v}" ;;
                debug.ninpia_pm_soc_temp)  soc_t="${_v}" ;;
                debug.ninpia_pm_busy_avg)  busy_avg="${_v}" ;;
                debug.ninpia_fb_zc_faults) zc_flt="${_v}" ;;
                debug.ninpia_hang_stat)    hang_stat_line="${_v}" ;;
                debug.ninpia_vcn_stat)     vcn_stat_line="${_v}" ;;
            esac
        done < <(sysctl -i debug.ninpia_s0ix_sleeps debug.ninpia_pm_soc_temp \
                           debug.ninpia_pm_busy_avg debug.ninpia_fb_zc_faults \
                           debug.ninpia_hang_stat debug.ninpia_vcn_stat 2>/dev/null)
        if [[ -n "${prev_sleeps}" && -n "${cur_sleeps}" && "${cur_sleeps}" != "${prev_sleeps}" ]]; then
            woke=1
        fi
        [[ -n "${cur_sleeps}" ]] && prev_sleeps="${cur_sleeps}"
        vcn_active=0
        if [[ -n "${vcn_stat_line}" && "${vcn_stat_line}" == *"submits="* ]]; then
            _vs="${vcn_stat_line#*submits=}"
            _cur_vs="${_vs%% *}"
            if [[ "${_cur_vs}" =~ ^[0-9]+$ ]]; then
                if [[ -n "${prev_vcn_subs}" && "${_cur_vs}" -gt "${prev_vcn_subs}" ]]; then
                    vcn_active=1
                fi
                prev_vcn_subs="${_cur_vs}"
            fi
        fi
    elif [[ "${s0ix_ready}" -eq 1 ]]; then
        cur_sleeps="$(sysctl -n debug.ninpia_s0ix_sleeps 2>/dev/null || echo 0)"
        if [[ -n "${prev_sleeps}" && "${cur_sleeps}" != "${prev_sleeps}" ]]; then
            woke=1
        fi
        prev_sleeps="${cur_sleeps}"
    fi

    # Probe AC/Battery power source every 3 ticks (~9s) or immediately on startup/wake
    if [[ "${tick}" -eq 0 || "${woke}" -eq 1 || $((tick % 3)) -eq 0 ]]; then
        src="batt"
        case "$(pmset -g ps 2>/dev/null || true)" in
            *"AC Power"*) src="ac" ;;
        esac
    fi

    # 60-second Battery cold-boot burst window (avoids date fork once past 60s)
    boot_burst=0
    if [[ "${up_sec}" -ge 0 && "${up_sec}" -lt 60 ]]; then
        now_epoch now_ts
        up_sec=$((now_ts - BOOT_SEC))
        if [[ "${up_sec}" -ge 0 && "${up_sec}" -lt 60 ]]; then
            boot_burst=1
        fi
    fi
    eff_src="${src}"
    if [[ "${src}" == "batt" && "${boot_burst}" -eq 1 ]]; then
        eff_src="ac"
    fi

    # Probe GPU readiness once via lightweight sysctl (ZERO ioreg/pgrep forks in steady state!)
    if [[ "${gpu_ready}" -eq 0 ]]; then
        if [[ ! -e /var/db/ninpiaboot.pending ]]; then
            iop_now="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
            pm_st="$(sysctl -n debug.ninpia_pm_state 2>/dev/null || echo 0)"
            if [[ "${iop_now}" -gt 0 && "${pm_st}" -ge 1 ]]; then
                gpu_ready=1
                sysctl -n debug.ninpia_wake_flags >/dev/null 2>&1 && has_s0i3_kmd=1
            fi
        fi
    elif [[ "${has_s0i3_kmd}" -eq 0 && $((tick % 30)) -eq 0 ]]; then
        sysctl -n debug.ninpia_wake_flags >/dev/null 2>&1 && has_s0i3_kmd=1
    fi

    # Check whether ninpia_edp_on.sh is actively retraining eDP during S0i3 wake:
    # NEVER touch GPU GFXOFF/DPM, VCN watchdog, DRR, or Zero-Copy while edpon.active is held!
    edpon_busy=0
    if [[ -e "${RUN_DIR}/edpon.active" ]]; then
        edpon_pid=""
        read -r edpon_pid < "${RUN_DIR}/edpon.active" 2>/dev/null || edpon_pid=""
        if [[ "${edpon_pid}" =~ ^[0-9]+$ ]] && kill -0 "${edpon_pid}" 2>/dev/null; then
            edpon_busy=1
        else
            rm -f "${RUN_DIR}/edpon.active" 2>/dev/null || true
        fi
    fi
    if [[ "${woke}" -eq 1 && "${edpon_busy}" -eq 1 ]]; then
        gpu_wake_pending=1
    fi

    # 0. One-shot repair & external HDMI DDC/CI brightness requests from NinpiaBar
    if [[ -r "${CTL}/repair" && ! -L "${CTL}/repair" ]]; then
        read_ctl_into rep_val repair ""
        if [[ -n "${rep_val}" && "${rep_val}" != "${last_repair}" ]]; then
            last_repair="${rep_val}"
            apply_repair "${rep_val}"
            rm -f "${CTL}/repair" 2>/dev/null || true
        fi
    fi
    if [[ -r "${CTL}/ext-brightness" && ! -L "${CTL}/ext-brightness" ]]; then
        read_ctl_into eb_val ext-brightness ""
        if [[ -n "${eb_val}" ]]; then
            apply_ext_brightness "${eb_val}"
            rm -f "${CTL}/ext-brightness" 2>/dev/null || true
        fi
    fi

    # 1. Virtual E-Core Cluster & Race-to-Idle CLPC + 0-WRMSR Idle Invariant (zero-fork pure bash ctl reads!)
    read_ctl_into clpc_mode clpc auto
    read_ctl_into choose_mode choose-cpu auto
    read_ctl_into ecore_sel ecore auto
    read_ctl_into auto_boost_req auto-boost 1
    case "${ecore_sel}" in
        0|off)  ecore_cnt=0; ecore_cap=0 ;;
        1)      ecore_cnt=1; ecore_cap=108 ;;
        2-eco)  ecore_cnt=2; ecore_cap=84 ;;
        2-nom)  ecore_cnt=2; ecore_cap=0 ;;
        4)      ecore_cnt=4; ecore_cap=108 ;;
        4-eco)  ecore_cnt=4; ecore_cap=96 ;;
        *)      read_ctl_into ecore_cnt ecore-cnt 2; read_ctl_into ecore_cap ecore-cap 108 ;;
    esac

    # Workload-aware Battery Auto-Boost (editing / VCN 4.0.2 decode+encode / heavy GPU >=65%):
    # Keeps single-digit idle/browsing power, while automatically unlocking 2200 MHz GPU & 4.9 GHz CPU
    # during video editing, 4K export, or heavy Metal rendering (subject to <80C thermal guard).
    auto_boost_active=0
    _soc_tc=$((soc_t / 100))
    if [[ "${eff_src}" == "batt" && "${gpu_ready}" -eq 1 && "${edpon_busy}" -eq 0 && \
          "${auto_boost_req}" != "0" && ( "${clpc_mode}" == "auto" || "${clpc_mode}" == "2" ) ]]; then
        if [[ "${_soc_tc}" -ge 80 ]]; then
            auto_boost_hold=0
            gpu_heavy_streak=0
            boost_reason="therm"
        elif [[ "${vcn_active:-0}" -eq 1 ]]; then
            auto_boost_hold=4
            gpu_heavy_streak=0
            boost_reason="vcn"
        elif [[ "${busy_avg}" -ge 65 && "${_soc_tc}" -lt 78 ]]; then
            gpu_heavy_streak=$((gpu_heavy_streak + 1))
            if [[ "${gpu_heavy_streak}" -ge 2 ]]; then
                auto_boost_hold=3
                boost_reason="gpu"
            fi
        else
            gpu_heavy_streak=0
            if [[ "${auto_boost_hold}" -gt 0 ]]; then
                auto_boost_hold=$((auto_boost_hold - 1))
            fi
            [[ "${auto_boost_hold}" -eq 0 ]] && boost_reason="idle"
        fi
        [[ "${auto_boost_hold}" -gt 0 ]] && auto_boost_active=1
    else
        auto_boost_hold=0
        gpu_heavy_streak=0
        boost_reason="idle"
    fi
    case "${choose_mode}" in
        0) choose_val=0 ;;
        1) choose_val=1 ;;
        *) choose_val=2 ;;
    esac
    read_ctl_into idle_cstate_req idle-cstate auto
    case "${idle_cstate_req}" in
        0|1|2|3) idle_cstate_val="${idle_cstate_req}" ;;
        *)       [[ "${eff_src}" == "batt" ]] && idle_cstate_val=3 || idle_cstate_val=0 ;;
    esac
    read_ctl_into cppc_mode cppc-mode auto
    read_ctl_into cppc_boost cppc-boost 1

    # When manual CPPC EPP ("epp <N>") is requested, switch CLPC to telemetry-only (1)
    # so CLPC does not overwrite the user's manual EPP on every scheduler tick.
    manual_epp=""
    case "${cppc_mode}" in
        "epp "*)
            _cand="${cppc_mode#epp }"
            if [[ "${_cand}" =~ ^[0-9]+$ && "${_cand}" -le 255 ]]; then
                manual_epp="${_cand}"
            fi
            ;;
    esac

    cur_clpc_cfg="${eff_src}:${clpc_mode}:${choose_val}:${ecore_cnt}:${ecore_cap}:${idle_cstate_val}:${auto_boost_active}:${manual_epp:+M}"
    if [[ "${s0ix_ready}" -eq 1 && ( "${cur_clpc_cfg}" != "${last_clpc_cfg}" || "${woke}" -eq 1 ) ]]; then
        clpc_val=2
        rt_dc=16; fg_dc=48; norm_dc=136; util_dc=184; bg_dc=192; max_fg=180; max_norm=152; bg_cap=1
        rt_ac=0;  fg_ac=16; norm_ac=64;  util_ac=128; bg_ac=176
        case "${clpc_mode}" in
            0)      clpc_val=0 ;;
            1)      clpc_val=1 ;;
            sprint)
                rt_dc=16; fg_dc=32; norm_dc=112; util_dc=160; bg_dc=192; max_fg=0;   max_norm=180; bg_cap=1
                rt_ac=0;  fg_ac=0;  norm_ac=32;  util_ac=96;  bg_ac=160
                ;;
            eco)
                rt_dc=24; fg_dc=80; norm_dc=168; util_dc=216; bg_dc=224; max_fg=145; max_norm=120; bg_cap=3
                rt_ac=16; fg_ac=48; norm_ac=128; util_ac=176; bg_ac=192
                ;;
            *)
                if [[ "${auto_boost_active}" -eq 1 ]]; then
                    fg_dc=32; norm_dc=112; max_fg=212; max_norm=180
                fi
                ;;
        esac
        if [[ -n "${manual_epp}" && "${clpc_val}" -eq 2 ]]; then
            clpc_val=1
        fi
        clpc_ok=0
        if [[ "${eff_src}" == "batt" ]]; then
            if sysctl -w \
                "debug.ninpia_s0ix_clpc=${clpc_val}" \
                debug.ninpia_s0ix_clpc_use_task_qos=2 \
                debug.ninpia_s0ix_clpc_rt_cstate=1 \
                debug.ninpia_s0ix_clpc_ac=0 \
                debug.ninpia_s0ix_clpc_idle_epp_ac=-1 \
                debug.ninpia_s0ix_clpc_idle_epp_dc=-1 \
                "debug.ninpia_s0ix_clpc_epp_rt_dc=${rt_dc}" \
                "debug.ninpia_s0ix_clpc_epp_fg_dc=${fg_dc}" \
                "debug.ninpia_s0ix_clpc_epp_norm_dc=${norm_dc}" \
                "debug.ninpia_s0ix_clpc_epp_util_dc=${util_dc}" \
                "debug.ninpia_s0ix_clpc_epp_bg_dc=${bg_dc}" \
                "debug.ninpia_s0ix_clpc_dc_max_fg=${max_fg}" \
                "debug.ninpia_s0ix_clpc_dc_max_norm=${max_norm}" \
                "debug.ninpia_s0ix_clpc_bg_cap=${bg_cap}" \
                debug.ninpia_s0ix_clpc_down_hold_us=4000 \
                "debug.ninpia_s0ix_choose_cpu=${choose_val}" \
                debug.ninpia_s0ix_choose_pack=1 \
                debug.ninpia_s0ix_choose_bg_smt=1 \
                "debug.ninpia_s0ix_ecore_cnt=${ecore_cnt}" \
                "debug.ninpia_s0ix_ecore_max_perf=${ecore_cap}" \
                "debug.ninpia_s0ix_idle_cstate=${idle_cstate_val}" \
                debug.ninpia_s0ix_trace_awake=0 >/dev/null 2>&1; then
                clpc_ok=1
            fi
        else
            if sysctl -w \
                "debug.ninpia_s0ix_clpc=${clpc_val}" \
                debug.ninpia_s0ix_clpc_use_task_qos=2 \
                debug.ninpia_s0ix_clpc_rt_cstate=1 \
                debug.ninpia_s0ix_clpc_ac=1 \
                debug.ninpia_s0ix_clpc_idle_epp_ac=-1 \
                debug.ninpia_s0ix_clpc_idle_epp_dc=-1 \
                "debug.ninpia_s0ix_clpc_epp_rt_ac=${rt_ac}" \
                "debug.ninpia_s0ix_clpc_epp_fg_ac=${fg_ac}" \
                "debug.ninpia_s0ix_clpc_epp_norm_ac=${norm_ac}" \
                "debug.ninpia_s0ix_clpc_epp_util_ac=${util_ac}" \
                "debug.ninpia_s0ix_clpc_epp_bg_ac=${bg_ac}" \
                debug.ninpia_s0ix_clpc_down_hold_us=1500 \
                "debug.ninpia_s0ix_choose_cpu=${choose_val}" \
                debug.ninpia_s0ix_choose_pack=1 \
                debug.ninpia_s0ix_choose_bg_smt=1 \
                "debug.ninpia_s0ix_ecore_cnt=${ecore_cnt}" \
                "debug.ninpia_s0ix_ecore_max_perf=${ecore_cap}" \
                "debug.ninpia_s0ix_idle_cstate=${idle_cstate_val}" \
                debug.ninpia_s0ix_trace_awake=0 >/dev/null 2>&1; then
                clpc_ok=1
            fi
        fi
        [[ "${clpc_ok}" -eq 1 ]] && last_clpc_cfg="${cur_clpc_cfg}"
    fi

    # 1b. Manual CPPC override & Core Performance Boost from NinpiaBar
    if [[ "${s0ix_ready}" -eq 1 && ( "${cppc_mode}" != "${last_cppc_cfg}" || "${woke}" -eq 1 ) ]]; then
        if [[ -n "${manual_epp}" ]]; then
            if sysctl -w debug.ninpia_cppc_enable=1 debug.ninpia_cppc_max=0 debug.ninpia_cppc_min=0 \
                "debug.ninpia_cppc_epp=${manual_epp}" debug.ninpia_cppc_apply=1 >/dev/null 2>&1; then
                last_cppc_cfg="${cppc_mode}"
            fi
        elif [[ "${cppc_mode}" == "auto" ]]; then
            if sysctl -w debug.ninpia_cppc_epp=-1 >/dev/null 2>&1; then
                last_cppc_cfg="${cppc_mode}"
            fi
        else
            last_cppc_cfg="${cppc_mode}"
        fi
    fi
    if [[ "${s0ix_ready}" -eq 1 && ( "${cppc_boost}" != "${last_boost}" || "${woke}" -eq 1 ) ]]; then
        if sysctl -w "debug.ninpia_cppc_boost=${cppc_boost}" >/dev/null 2>&1; then
            last_boost="${cppc_boost}"
        fi
    fi

    # 2. True Hardware S0i3 Arming & Sleep-Mode Policy (s0i3 | shallow | display)
    if [[ "${pmset_init_done}" -eq 0 ]]; then
        pmset -a tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
        pmset_init_done=1
    fi
    read_ctl_into sleep_req sleep-mode s0i3
    effective_sleep="${sleep_req}"
    if [[ "${sleep_req}" == "s0i3" && "${has_s0i3_kmd}" -eq 0 ]]; then
        effective_sleep="shallow-compat"
    fi
    if [[ "${s0ix_ready}" -eq 1 && ( "${effective_sleep}" != "${last_sleep_mode}" || "${woke}" -eq 1 ) ]]; then
        case "${effective_sleep}" in
            s0i3)
                sysctl -w \
                    debug.ninpia_deep_idle_resume=1 \
                    debug.ninpia_s0ix_cstate=2 \
                    debug.ninpia_s0ix_oshint=1 \
                    debug.ninpia_s0ix_hpetfix=1 \
                    debug.ninpia_s0ix_gpe_only=1 \
                    debug.ninpia_s0ix_gpe_mask=51464 \
                    debug.ninpia_s0ix_gpe_clear=1 \
                    debug.ninpia_s0ix_ec_drain=1 \
                    debug.ninpia_s0ix_gpio_wake=7 \
                    debug.ninpia_s0ix_gpio_pin=0 \
                    debug.ninpia_s0ix_ec_mods=11 \
                    debug.ninpia_s0ix_trace_cmos=127 \
                    debug.ninpia_s0ix_trace_awake=0 \
                    debug.ninpia_s0ix_d3hot=64 \
                    debug.ninpia_s0ix_lps0=0 \
                    debug.ninpia_s0ix_pc6_en=0 \
                    debug.ninpia_s0ix_aspm_l12=0 \
                    debug.ninpia_s0ix_acpi_ps3=0 \
                    debug.ninpia_pm_dcn_s0i3=127 \
                    debug.ninpia_pm_vcn_s0i3=1 >/dev/null 2>&1 || true
                if [[ ! -e "${RUN_DIR}/s0i3-test-active" && ! -e "${BASE}/allow-rtc-wake" ]]; then
                    sysctl -w debug.ninpia_s0ix_no_rtc_wake=1 >/dev/null 2>&1 || true
                fi
                pmset -a disablesleep 0 hibernatemode 0 standby 0 autopoweroff 0 tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
                ;;
            shallow|shallow-compat)
                sysctl -w \
                    debug.ninpia_deep_idle_resume=1 \
                    debug.ninpia_s0ix_cstate=2 \
                    debug.ninpia_s0ix_oshint=0 \
                    debug.ninpia_s0ix_hpetfix=1 \
                    debug.ninpia_s0ix_gpe_only=1 \
                    debug.ninpia_s0ix_gpe_mask=51464 \
                    debug.ninpia_s0ix_gpe_clear=1 \
                    debug.ninpia_s0ix_ec_drain=1 \
                    debug.ninpia_s0ix_gpio_wake=7 \
                    debug.ninpia_s0ix_gpio_pin=0 \
                    debug.ninpia_s0ix_ec_mods=11 \
                    debug.ninpia_s0ix_d3hot=0 \
                    debug.ninpia_s0ix_lps0=0 \
                    debug.ninpia_s0ix_pc6_en=0 \
                    debug.ninpia_s0ix_aspm_l12=0 \
                    debug.ninpia_s0ix_acpi_ps3=0 \
                    debug.ninpia_pm_vcn_s0i3=0 >/dev/null 2>&1 || true
                if [[ "${effective_sleep}" == "shallow" ]]; then
                    sysctl -w debug.ninpia_pm_dcn_s0i3=0 >/dev/null 2>&1 || true
                else
                    sysctl -w debug.ninpia_pm_dcn_s0i3=127 >/dev/null 2>&1 || true
                fi
                pmset -a disablesleep 0 hibernatemode 0 standby 0 autopoweroff 0 tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
                ;;
            display)
                sysctl -w \
                    debug.ninpia_deep_idle_resume=1 \
                    debug.ninpia_s0ix_cstate=2 \
                    debug.ninpia_s0ix_oshint=0 \
                    debug.ninpia_s0ix_hpetfix=1 \
                    debug.ninpia_s0ix_gpe_only=1 \
                    debug.ninpia_s0ix_gpe_mask=51464 \
                    debug.ninpia_s0ix_gpe_clear=1 \
                    debug.ninpia_s0ix_ec_drain=1 \
                    debug.ninpia_s0ix_gpio_wake=7 \
                    debug.ninpia_s0ix_gpio_pin=0 \
                    debug.ninpia_s0ix_ec_mods=11 \
                    debug.ninpia_s0ix_trace_cmos=127 \
                    debug.ninpia_s0ix_trace_awake=0 \
                    debug.ninpia_s0ix_d3hot=0 \
                    debug.ninpia_s0ix_lps0=0 \
                    debug.ninpia_s0ix_pc6_en=0 \
                    debug.ninpia_s0ix_aspm_l12=0 \
                    debug.ninpia_s0ix_acpi_ps3=0 \
                    debug.ninpia_pm_dcn_s0i3=0 \
                    debug.ninpia_pm_vcn_s0i3=0 >/dev/null 2>&1 || true
                pmset -a disablesleep 1 tcpkeepalive 0 proximitywake 0 womp 0 >/dev/null 2>&1 || true
                ;;
        esac
        last_sleep_mode="${effective_sleep}"
    fi

    # 3. Runtime PCIe ASPM L1.2 for AX200 Wi-Fi (ctl/ax200-aspm, default 1 -> 2:0.0 ASPM=2)
    if [[ "${s0ix_ready}" -eq 1 && ! -e /var/db/ninpiaboot.pending ]]; then
        read_ctl_into aspm_req ax200-aspm 1
        if [[ "${aspm_req}" == "1" ]]; then
            aspm_need=0
            if [[ "${last_ax200_aspm}" != "1" || "${woke}" -eq 1 ]]; then
                aspm_need=1
            elif [[ $((tick % 20)) -eq 0 ]]; then
                aspm_now="$(sysctl -n debug.ninpia_s0ix_pcie_aspm 2>/dev/null || true)"
                [[ "${aspm_now}" == *"2:0.0(8086:2723) ASPM=0"* ]] && aspm_need=1
            fi
            if [[ "${aspm_need}" -eq 1 ]]; then
                sysctl -w debug.ninpia_s0ix_ps3_pulse=2048 >/dev/null 2>&1 || true
                sysctl -w debug.ninpia_s0ix_ps3_pulse=1024 >/dev/null 2>&1 || true
                last_ax200_aspm="1"
            fi
        elif [[ "${aspm_req}" == "0" && "${last_ax200_aspm}" == "1" ]]; then
            sysctl -w debug.ninpia_s0ix_ps3_pulse=2048 >/dev/null 2>&1 || true
            last_ax200_aspm="0"
        fi
    fi

    # 4. AMD RSMU ALIB Power Profile Sync (AC<->Battery hot-plug & >=8s post-wake settle)
    if [[ "${has_rsmu}" -eq 1 && "${gpu_ready}" -eq 1 ]]; then
        read_ctl_into rsmu_req rsmu-auto auto
        case "${rsmu_req}" in
            0|off) rsmu_target="off" ;;
            ac)    rsmu_target="ac" ;;
            dc)    rsmu_target="dc" ;;
            dc15)  rsmu_target="dc15:${src}" ;;
            dc10)  rsmu_target="dc10:${src}" ;;
            *)     rsmu_target="auto:${src}" ;;
        esac
        if [[ "${woke}" -eq 1 && "${rsmu_target}" != "auto:ac" && "${rsmu_target}" != "dc15:ac" && "${rsmu_target}" != "dc10:ac" ]]; then
            [[ "${rsmu_wake_defer}" -lt 4 ]] && rsmu_wake_defer=4
            rsmu_pending=1
        fi
        if [[ "${rsmu_target}" == "off" ]]; then
            last_rsmu="off"
            rsmu_pending=0
            rsmu_wake_defer=0
        elif [[ "${rsmu_wake_defer}" -gt 0 ]]; then
            rsmu_wake_defer=$((rsmu_wake_defer - 1))
        elif [[ "${rsmu_target}" != "${last_rsmu}" || "${rsmu_pending}" -eq 1 ]]; then
            case "${rsmu_target}" in
                ac)       rsmu_arg="ac" ;;
                dc)       rsmu_arg="dc" ;;
                dc15:batt) rsmu_arg="dc15" ;;
                dc10:batt) rsmu_arg="dc10" ;;
                *)        rsmu_arg="auto" ;;
            esac
            if sysctl -w "debug.ninpia_s0ix_rsmu_send=${rsmu_arg}" >/dev/null 2>&1; then
                last_rsmu="${rsmu_target}"
                rsmu_pending=0
            elif [[ "${rsmu_arg}" == "dc15" || "${rsmu_arg}" == "dc10" ]] && \
                 sysctl -w "debug.ninpia_s0ix_rsmu_send=dc" >/dev/null 2>&1; then
                last_rsmu="${rsmu_target}"
                rsmu_pending=0
            fi
        fi
    fi

    # 4b. Native macOS Battery Low Power Mode linkage (ctl/lpm: off | auto | on; default off in Balanced)
    # Empirical A/B (wujie14-v72) proved lowpowermode=1 chokes VideoToolbox/CPU bursts by -37% while
    # saving only 0.27 W at idle; keep off in Balanced for Race-to-Idle & editing, auto-ON in Eco preset.
    read_ctl_into lpm_req lpm off
    case "${lpm_req}" in
        on|1)   want_lpm="on" ;;
        auto)   want_lpm="auto" ;;
        *)      want_lpm="off" ;;
    esac
    if [[ "${want_lpm}" != "${last_lpm}" ]]; then
        case "${want_lpm}" in
            on)   pmset -a lowpowermode 1 >/dev/null 2>&1 || true ;;
            off)  pmset -a lowpowermode 0 >/dev/null 2>&1 || true ;;
            auto) pmset -b lowpowermode 1 -c lowpowermode 0 >/dev/null 2>&1 || true ;;
        esac
        last_lpm="${want_lpm}"
    fi

    # 5. GPU DPM Modes (Mode 0 max, Mode 1 silent, Mode 2 eco, Mode 3 race/race-max) & Battery Power Guard
    read_ctl_into gpu_mode gpu-cap race
    read_ctl_into gfxoff_req gfxoff 1
    want_gpu="${gpu_mode}:${gfxoff_req}:${eff_src}"
    if [[ "${gpu_ready}" -eq 1 && "${edpon_busy}" -eq 0 && ( "${want_gpu}" != "${last_gpu_cfg}" || "${woke}" -eq 1 || "${gpu_wake_pending}" -eq 1 ) ]]; then
        gpu_wake_pending=0
        case "${gpu_mode}" in
            silent)
                sysctl -w debug.ninpia_pm_gfx_max=800 debug.ninpia_pm_mode=1 debug.ninpia_pm_cg=1 \
                    "debug.ninpia_pm_gfxoff=${gfxoff_req}" debug.ninpia_pm_gfxoff_fast=1 \
                    debug.ninpia_pm_gfxoff_delay_ms=10 debug.ninpia_tlb_defer=1 >/dev/null 2>&1 || true
                batt_cur_max=800
                ;;
            eco)
                sysctl -w debug.ninpia_pm_gfx_max=1200 debug.ninpia_pm_up=55 debug.ninpia_pm_mode=2 debug.ninpia_pm_cg=1 \
                    "debug.ninpia_pm_gfxoff=${gfxoff_req}" debug.ninpia_pm_gfxoff_fast=1 \
                    debug.ninpia_pm_gfxoff_delay_ms=10 debug.ninpia_tlb_defer=1 >/dev/null 2>&1 || true
                batt_cur_max=1200
                ;;
            max)
                sysctl -w debug.ninpia_pm_gfx_max=0 debug.ninpia_pm_mode=0 debug.ninpia_pm_cg=1 \
                    "debug.ninpia_pm_gfxoff=${gfxoff_req}" debug.ninpia_pm_gfxoff_fast=1 \
                    debug.ninpia_pm_gfxoff_delay_ms=30 debug.ninpia_tlb_defer=1 >/dev/null 2>&1 || true
                batt_cur_max=2700
                ;;
            race-max)
                sysctl -w debug.ninpia_pm_gfx_max=0 debug.ninpia_pm_race_idle_cap=1400 debug.ninpia_pm_up=55 \
                    debug.ninpia_pm_race_burst_subs=40 debug.ninpia_pm_race_burst_busy=25 debug.ninpia_pm_mode=3 \
                    debug.ninpia_pm_cg=1 "debug.ninpia_pm_gfxoff=${gfxoff_req}" debug.ninpia_pm_gfxoff_fast=1 \
                    debug.ninpia_pm_gfxoff_delay_ms=30 debug.ninpia_tlb_defer=1 >/dev/null 2>&1 || true
                batt_cur_max=2700
                ;;
            *)
                if [[ "${eff_src}" == "batt" ]]; then
                    sysctl -w debug.ninpia_pm_gfx_max=1500 debug.ninpia_pm_race_idle_cap=1100 debug.ninpia_pm_up=55 \
                        debug.ninpia_pm_race_burst_subs=36 debug.ninpia_pm_race_burst_busy=25 debug.ninpia_pm_mode=3 \
                        debug.ninpia_pm_cg=1 "debug.ninpia_pm_gfxoff=${gfxoff_req}" debug.ninpia_pm_gfxoff_fast=1 \
                        debug.ninpia_pm_gfxoff_delay_ms=10 debug.ninpia_tlb_defer=1 >/dev/null 2>&1 || true
                    batt_cur_max=1500
                else
                    sysctl -w debug.ninpia_pm_gfx_max=0 debug.ninpia_pm_race_idle_cap=1400 debug.ninpia_pm_up=55 \
                        debug.ninpia_pm_race_burst_subs=40 debug.ninpia_pm_race_burst_busy=25 debug.ninpia_pm_mode=3 \
                        debug.ninpia_pm_cg=1 "debug.ninpia_pm_gfxoff=${gfxoff_req}" debug.ninpia_pm_gfxoff_fast=1 \
                        debug.ninpia_pm_gfxoff_delay_ms=30 debug.ninpia_tlb_defer=1 >/dev/null 2>&1 || true
                    batt_cur_max=2700
                fi
                ;;
        esac
        last_gpu_cfg="${want_gpu}"
        batt_hi_streak=0
        batt_lo_streak=0
    elif [[ "${gpu_ready}" -eq 1 && "${edpon_busy}" -eq 0 && "${eff_src}" == "batt" && ( "${gpu_mode}" == "race" || "${gpu_mode}" == "auto" ) ]]; then
        soc_tc=$((soc_t / 100))
        if [[ "${auto_boost_active}" -eq 1 ]]; then
            batt_hi_streak=0
            batt_lo_streak=0
            if [[ "${batt_cur_max}" -ne 2200 ]]; then
                sysctl -w debug.ninpia_pm_gfx_max=2200 >/dev/null 2>&1 || true
                batt_cur_max=2200
            fi
        elif [[ "${batt_cur_max}" -eq 2200 ]]; then
            sysctl -w debug.ninpia_pm_gfx_max=1500 >/dev/null 2>&1 || true
            batt_cur_max=1500
            batt_hi_streak=0
            batt_lo_streak=0
        elif [[ "${busy_avg}" -ge 55 || ( "${busy_avg}" -ge 45 && "${soc_tc}" -ge 62 ) ]]; then
            batt_hi_streak=$((batt_hi_streak + 1))
            batt_lo_streak=0
            if [[ "${batt_hi_streak}" -ge 3 && "${batt_cur_max}" -ne 1150 ]]; then
                sysctl -w debug.ninpia_pm_gfx_max=1150 >/dev/null 2>&1 || true
                batt_cur_max=1150
            fi
        elif [[ "${busy_avg}" -le 35 && "${soc_tc}" -lt 60 ]]; then
            batt_lo_streak=$((batt_lo_streak + 1))
            batt_hi_streak=0
            if [[ "${batt_lo_streak}" -ge 2 && "${batt_cur_max}" -ne 1500 ]]; then
                sysctl -w debug.ninpia_pm_gfx_max=1500 >/dev/null 2>&1 || true
                batt_cur_max=1500
            fi
        else
            batt_hi_streak=0
            batt_lo_streak=0
        fi
    fi

    # 5a. Interrupt-driven fence toggle (ctl/irq-fence, default 1)
    read_ctl_into irq_fence_req irq-fence 1
    if [[ "${gpu_ready}" -eq 1 && ( "${irq_fence_req}" != "${last_irq_fence}" || "${woke}" -eq 1 ) ]]; then
        if [[ "${irq_fence_req}" == "0" || "${irq_fence_req}" == "1" ]]; then
            if sysctl -w "debug.ninpia_irq_fence=${irq_fence_req}" >/dev/null 2>&1; then
                last_irq_fence="${irq_fence_req}"
            fi
        fi
    fi

    # 5b. Push SoC temperature (C) to NinpiaS0ix thermal governor with 2C hysteresis
    if [[ "${gpu_ready}" -eq 1 ]]; then
        if [[ "${soc_t}" -le 0 ]]; then
            soc_t="$(sysctl -n debug.ninpia_pm_cur_temp 2>/dev/null || echo 0)"
        fi
        soc_tc=$((soc_t / 100))
        therm_delta=$((soc_tc - last_therm_c))
        [[ "${therm_delta}" -lt 0 ]] && therm_delta=$((-therm_delta))
        if [[ "${soc_tc}" -gt 0 && "${soc_tc}" -lt 120 && ( "${last_therm_c}" -lt 0 || "${woke}" -eq 1 || "${therm_delta}" -ge 2 ) ]]; then
            if sysctl -w "debug.ninpia_s0ix_clpc_therm_c=${soc_tc}" >/dev/null 2>&1; then
                last_therm_c="${soc_tc}"
            fi
        fi
    fi

    # 6. DRR Idle Hold (750ms Battery / 600ms AC), optional fixed DRR Hz, Zero-Copy & Staged VBL
    # Keep vbl_staged=1 on Battery too: NinpiaDisplay::shouldUseStagedVbl() automatically bypasses
    # staged VBL whenever DRR drops to 48 Hz idle, so active UI gets zero-jitter pacing at 0 idle cost.
    read_ctl_into drr_req drr auto
    read_ctl_into drr_hz_req drr-hz 0
    if ! [[ "${drr_hz_req}" =~ ^[0-9]+$ ]]; then drr_hz_req=0; fi
    want_drr_en=1
    want_drr_idle_hz=48
    if [[ -s "${BASE}/display/edp_link_host.txt" ]]; then
        vrr_ok_hex="$(awk '$1=="vrr_ok"{print $2; exit}' "${BASE}/display/edp_link_host.txt" 2>/dev/null || true)"
        vrr_min_hex="$(awk '$1=="vrr_min_hz"{print $2; exit}' "${BASE}/display/edp_link_host.txt" 2>/dev/null || true)"
        [[ "${vrr_ok_hex}" == "0" ]] && want_drr_en=0
        if [[ "${vrr_min_hex}" =~ ^[0-9a-fA-F]+$ ]]; then
            vrr_min_dec=$(( 16#${vrr_min_hex} ))
            if [[ "${vrr_min_dec}" -ge 48 && "${vrr_min_dec}" -le 120 ]]; then
                want_drr_idle_hz="${vrr_min_dec}"
            fi
        fi
    fi
    if [[ "${drr_req}" == "0" || "${drr_req}" == "off" ]]; then
        want_drr_en=0
    elif [[ "${drr_req}" == "1" || "${drr_req}" == "force" ]]; then
        want_drr_en=1
    fi
    want_drr_ms=600
    want_vbl=1
    if [[ "${src}" == "batt" ]]; then
        want_drr_ms=750
        want_vbl=1
    fi
    cur_drr_cfg="${want_drr_en}:${want_drr_ms}:${want_drr_idle_hz}:${drr_hz_req}"
    if [[ "${edpon_busy}" -eq 0 && ( "${cur_drr_cfg}" != "${last_drr_cfg}" || "${woke}" -eq 1 ) ]]; then
        if sysctl -w "debug.ninpia_fb_drr=${want_drr_en}" "debug.ninpia_fb_drr_idle_ms=${want_drr_ms}" \
                     "debug.ninpia_fb_drr_idle_hz=${want_drr_idle_hz}" "debug.ninpia_fb_drr_hz=${drr_hz_req}" >/dev/null 2>&1; then
            last_drr_cfg="${cur_drr_cfg}"
        fi
    fi
    if [[ "${want_vbl}" != "${last_vbl}" || "${woke}" -eq 1 ]]; then
        if sysctl -w "debug.ninpia_fb_vbl_staged=${want_vbl}" >/dev/null 2>&1; then
            last_vbl="${want_vbl}"
        fi
    fi
    read_ctl_into zc_req zerocopy ""
    if [[ "${gpu_ready}" -eq 1 && "${edpon_busy}" -eq 0 ]]; then
        if [[ "${zc_req}" == "1" && "${zc_req}" != "${last_zc}" ]]; then
            # Explicit user request to enable Zero-Copy also clears any prior transient ZC fault latch
            rm -f "${BASE}/zerocopy-off" 2>/dev/null || true
            if sysctl -w debug.ninpia_fb_zc_faults=0 debug.ninpia_fb_zerocopy=1 >/dev/null 2>&1; then
                zc_flt=0
                last_zc="1"
                zc_auto_done=1
            fi
        elif [[ "${zc_flt:-0}" -gt 0 ]]; then
            sysctl -w debug.ninpia_fb_zerocopy=0 >/dev/null 2>&1 || true
            last_zc="0"
            zc_auto_done=1
        elif [[ "${zc_req}" == "0" ]]; then
            if [[ "${zc_req}" != "${last_zc}" ]]; then
                touch "${BASE}/zerocopy-off" 2>/dev/null || true
                sysctl -w debug.ninpia_fb_zerocopy=0 >/dev/null 2>&1 || true
                last_zc="0"
                zc_auto_done=1
            fi
        elif [[ "${zc_auto_done}" -eq 0 && ! -e "${BASE}/zerocopy-off" ]]; then
            if sysctl -w debug.ninpia_fb_zerocopy=1 >/dev/null 2>&1; then
                last_zc="1"
                zc_auto_done=1
            fi
        fi
    fi

    # 6b. Async zero-copy flip & IOSurface GPU sync control (event-driven)
    read_ctl_into surf_sync_req surf-sync 0
    if [[ "${gpu_ready}" -eq 1 && ( "${surf_sync_req}" != "${last_surf_sync}" || "${woke}" -eq 1 ) ]]; then
        if [[ "${surf_sync_req}" == "1" ]]; then
            if sysctl -w debug.ninpia_disp_surf_gpu_on=0 debug.ninpia_fb_async_flip=1 >/dev/null 2>&1; then
                last_surf_sync="${surf_sync_req}"
            fi
        else
            if sysctl -w debug.ninpia_disp_surf_gpu_on=1 debug.ninpia_fb_async_flip=1 debug.ninpia_disp_vsync=1 >/dev/null 2>&1; then
                last_surf_sync="${surf_sync_req}"
            fi
        fi
    fi

    # 7. VCN 4.0.2 mode toggle, stuck/down watchdog auto-recovery & GPU hang flight recorder
    read_ctl_into vcn_req vcn full
    if [[ "${vcn_req}" != "${last_vcn_mode}" ]]; then
        case "${vcn_req}" in
            off)
                touch /Library/GPUBundles/ninpiava-off
                rm -f /Library/GPUBundles/ninpiava-no-enc
                sysctl -w debug.ninpia_av1_cap=0 >/dev/null 2>&1 || true
                ;;
            decode)
                rm -f /Library/GPUBundles/ninpiava-off
                touch /Library/GPUBundles/ninpiava-no-enc
                sysctl -w debug.ninpia_av1_cap=1 >/dev/null 2>&1 || true
                ;;
            *)
                rm -f /Library/GPUBundles/ninpiava-off /Library/GPUBundles/ninpiava-no-enc
                sysctl -w debug.ninpia_av1_cap=1 >/dev/null 2>&1 || true
                ;;
        esac
        if [[ -n "${last_vcn_mode}" ]]; then
            killall VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
        fi
        last_vcn_mode="${vcn_req}"
    fi
    if [[ "${gpu_ready}" -eq 1 && "${edpon_busy}" -eq 0 && $((tick % 10)) -eq 0 && "${vcn_req}" != "off" ]]; then
        if vcn_needs_hw_recover; then
            vcn_stuck_streak=$((vcn_stuck_streak + 1))
            now_epoch now_s
            if [[ "${vcn_stuck_streak}" -ge 2 && $((now_s - last_vcn_recover)) -ge 60 ]]; then
                recover_vcn_hw || true
                last_vcn_recover="${now_s}"
                vcn_stuck_streak=0
            fi
        else
            vcn_stuck_streak=0
        fi
    fi

    # 7b. GPU hang flight recorder (zero extra forks when healthy; logs snapshot only if kills increments)
    if [[ -n "${hang_stat_line}" && "${hang_stat_line}" == *"kills="* ]]; then
        _k_part="${hang_stat_line#*kills=}"
        cur_kills="${_k_part%% *}"
        if [[ "${cur_kills}" =~ ^[0-9]+$ ]]; then
            if [[ -n "${prev_hang_kills}" && "${cur_kills}" -gt "${prev_hang_kills}" ]]; then
                record_hang_snapshot "${cur_kills}" "${hang_stat_line}"
            fi
            prev_hang_kills="${cur_kills}"
        fi
    fi

    # 8. AWDL AirDrop Duty Policy (default: auto -> down on Battery, up on AC; zero periodic spam)
    read_ctl_into awdl_req awdl auto
    want_awdl="up"
    case "${awdl_req}" in
        off)  want_awdl="down" ;;
        on)   want_awdl="up" ;;
        auto) [[ "${src}" == "batt" ]] && want_awdl="down" || want_awdl="up" ;;
    esac
    if [[ "${want_awdl}" != "${last_awdl}" || "${woke}" -eq 1 ]]; then
        ifconfig awdl0 "${want_awdl}" >/dev/null 2>&1 || true
        last_awdl="${want_awdl}"
    elif [[ "${want_awdl}" == "down" && "${tick}" -gt 0 && $((tick % 100)) -eq 0 ]]; then
        case "$(ifconfig awdl0 2>/dev/null || true)" in
            *"<UP,"*) ifconfig awdl0 down >/dev/null 2>&1 || true ;;
        esac
    fi

    # 9. Publish atomic daemon-state ONLY when state changes (zero steady-state disk writes!)
    state_line="src=${src} gpu=${gpu_mode}(${batt_cur_max}MHz) boost=${boost_reason} drr=${drr_req}(${want_drr_ms}ms) vbl_staged=${want_vbl} zc=${last_zc:-0} awdl=${want_awdl} aspm=${last_ax200_aspm:-0} lpm=${last_lpm:-off} rsmu=${last_rsmu:-auto} sleep=${effective_sleep}"
    if [[ "${state_line}" != "${last_state_line}" ]]; then
        write_atomic "${STATE_FILE}" "${state_line}" && last_state_line="${state_line}"
    fi

    tick=$((tick + 1))
    sleep_int 3
done
