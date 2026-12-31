#!/usr/bin/env bash
# test_ninpia_s0i3.sh — Layer 3B Controlled S0i3 & Short-Lid-Bounce Live Verifier with Watchdog.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Modes:
#   sudo bash test_ninpia_s0i3.sh --auto [sec]   # Schedules RTC auto-wake (default 35s -> ~18s S0i3
#                                                # after 16s darkwakelinger), arms a rescue watchdog,
#                                                # and prints a full S0i3 acceptance scorecard on wake.
#   sudo bash test_ninpia_s0i3.sh --lid-bounce   # Records 1s fsync-flushed timeline to
#                                                # /Users/Shared/ninpia/lid-trace.log while you test
#                                                # a 5-10s short lid close & reopen (darkwakelinger abort).
set -eu

if [[ ${EUID} -ne 0 ]]; then
    echo "ERROR: run with sudo: sudo bash $0 [--auto [sec] | --lid-bounce]" >&2
    exit 1
fi

MODE="${1:---auto}"
WAKE_SEC="${2:-35}"
BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
TRACE_LOG="${BASE}/lid-trace.log"

case "${MODE}" in
    --lid-bounce)
        echo "=== Short Lid-Bounce Tracer (darkwakelinger <15s abort test) ==="
        echo "Tracing 1s snapshots (fsync) to ${TRACE_LOG} for 60s."
        echo ">>> Now CLOSE the lid for 6-10 seconds, then OPEN it. Press Ctrl-C once screen is back. <<<"
        : > "${TRACE_LOG}"
        chmod 644 "${TRACE_LOG}" 2>/dev/null || true
        for t in $(seq 1 60); do
            ts="$(date '+%F %T')"
            if strings "${BIN}/ninpias0ixd" 2>/dev/null | grep -Fx -- "--check-state" >/dev/null; then
                st="$("${BIN}/ninpias0ixd" --check-state 2>/dev/null || echo 'err')"
            else
                st="STALE_BINARY(run install_ninpia.sh --userspace first)"
            fi
            dark="$(sysctl -n debug.ninpia_fb_bl_dark 2>/dev/null || echo '?')"
            iop="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo '?')"
            line="[${ts}] t=${t}s ${st} dark=${dark} iop=${iop}"
            echo "${line}"
            python3 -c 'import os, sys; fd=os.open(sys.argv[1], os.O_WRONLY|os.O_APPEND|os.O_CREAT, 0o644); os.write(fd, (sys.argv[2]+"\n").encode()); os.fsync(fd); os.close(fd)' "${TRACE_LOG}" "${line}"
            sleep 1
        done
        echo "=== Last 15 lines of ${BASE}/ninpias0ixd.log ==="
        tail -n 15 "${BASE}/ninpias0ixd.log" 2>/dev/null || true
        exit 0
        ;;
    --auto)
        ;;
    *)
        echo "Usage: sudo bash $0 [--auto [25] | --lid-bounce]" >&2
        exit 2
        ;;
esac

if ! [[ "${WAKE_SEC}" =~ ^[0-9]+$ ]] || [[ "${WAKE_SEC}" -lt 12 || "${WAKE_SEC}" -gt 180 ]]; then
    echo "ERROR: wake seconds must be 12..180 (got ${WAKE_SEC})" >&2
    exit 2
fi

echo "=== [1/4] Pre-Sleep Baseline, DMUB Parity Check & Watchdog Setup (auto-wake in ${WAKE_SEC}s) ==="
dmub_pre="$("${BIN}/ninpiadmub" status 2>&1 || true)"
dmub_l1="$(grep 'DMCUB_CNTL' <<< "${dmub_pre}" | head -n 1 || true)"
dmub_s0="$(awk '{for(i=1;i<=NF;i++) if($i=="SCRATCH0") print $(i+1)}' <<< "${dmub_l1}" || true)"
dmub_s1="$(awk '{for(i=1;i<=NF;i++) if($i=="SCRATCH1(fw") print $(i+2)}' <<< "${dmub_l1}" || true)"
echo "  DMUB pre-sleep: ${dmub_l1:-unavailable}"
if [[ -z "${dmub_s0}" || "${dmub_s0}" == "0x00000000" || -z "${dmub_s1}" || "${dmub_s1}" == "0x00000000" ]]; then
    echo "ERROR: DMUB SCRATCH0=${dmub_s0:-?} SCRATCH1=${dmub_s1:-?} is zero — refusing to enter S0i3 into a dead DMUB state!" >&2
    exit 3
fi
ORIG_NO_RTC="$(sysctl -n debug.ninpia_s0ix_no_rtc_wake 2>/dev/null || echo 1)"
HAD_ALLOW_RTC=0
if [[ -e "${BASE}/allow-rtc-wake" ]]; then
    HAD_ALLOW_RTC=1
fi
SLEEPS0="$(sysctl -n debug.ninpia_s0ix_sleeps 2>/dev/null || echo 0)"
GPUW0="$(sysctl -n debug.ninpia_deep_idle_wakes 2>/dev/null || echo 0)"
IOP0="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
KILLS0="$(sysctl -n debug.ninpia_hang_stat 2>/dev/null | sed -n 's/.*kills=\([0-9]*\).*/\1/p')"
KILLS0="${KILLS0:-0}"
T0="$(date +%s)"
WDOG_PID=""

cleanup() {
    if [[ -n "${WDOG_PID}" ]]; then
        kill "${WDOG_PID}" 2>/dev/null || true
    fi
    if [[ "${HAD_ALLOW_RTC}" -eq 0 ]]; then
        rm -f "${BASE}/allow-rtc-wake" 2>/dev/null || true
    fi
    sysctl -w "debug.ninpia_s0ix_no_rtc_wake=${ORIG_NO_RTC}" >/dev/null 2>&1 || true
    pmset schedule cancelall >/dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

# Arm single-shot RTC wake while leaving ninpias0ixd in full control (do NOT create s0i3-test-active!)
# Touch allow-rtc-wake so ninpiappcd.sh never re-asserts no_rtc_wake=1 during the 25s test window.
touch "${BASE}/allow-rtc-wake" 2>/dev/null || true
WAKE_DATE="$(date -v+"${WAKE_SEC}"S '+%m/%d/%y %H:%M:%S')"
sysctl -w debug.ninpia_s0ix_no_rtc_wake=0 >/dev/null
pmset schedule cancelall >/dev/null 2>&1 || true
pmset schedule wakeorpoweron "${WAKE_DATE}"
echo "  Baseline: sleeps=${SLEEPS0} gpu_wakes=${GPUW0} iop_ok=${IOP0}"
echo "  Scheduled RTC wake at ${WAKE_DATE} (no_rtc_wake temporarily 0 -> restored to ${ORIG_NO_RTC} on exit)"

# Background 60s safety rescue watchdog: if screen is still dark 20s after expected wake, recover unconditionally!
(
    sleep $((WAKE_SEC + 20))
    otg="$("${BIN}/ninpiactl" regs 0x5001 2>/dev/null | awk '/^0x/{print $2}')"
    if [[ "${otg:-}" != "0x00011201" ]]; then
        echo "[$(date '+%F %T')] test_ninpia_s0i3 WATCHDOG: OTG0=${otg:-?} still off -> forcing ninpia_edp_on.sh + Wi-Fi rescue" >> "${BASE}/ninpias0ixd.log"
        /bin/bash "${DISP}/ninpia_edp_on.sh" 0xc0007a12 1 1 >> "${BASE}/ninpias0ixd.log" 2>&1 || true
        /usr/sbin/networksetup -setairportpower en0 on >/dev/null 2>&1 || true
    fi
) </dev/null >/dev/null 2>&1 &
WDOG_PID=$!

echo "=== [2/4] Triggering True S0i3 via pmset sleepnow (leave lid OPEN; auto-wakes in ${WAKE_SEC}s) ==="
sleep 1
pmset sleepnow

echo "=== [3/4] Waiting for S0i3 Wake & Display Unveil ==="
WOKE=0
for _ in $(seq 1 $((WAKE_SEC + 35))); do
    SLEEPS1="$(sysctl -n debug.ninpia_s0ix_sleeps 2>/dev/null || echo 0)"
    NOW="$(date +%s)"
    if [[ "${SLEEPS1}" -gt "${SLEEPS0}" ]] && [[ $((NOW - T0)) -ge 5 ]]; then
        WOKE=1
        break
    fi
    sleep 1
done

# Give ninpias0ixd + ninpia_edp_on.sh up to 8s to finish unveil & ZC restore
sleep 4
for _ in $(seq 1 8); do
    if [[ ! -e "${BASE}/.run/edpon.active" ]]; then
        break
    fi
    sleep 0.5
done

echo "=== [4/4] True S0i3 Acceptance Scorecard ==="
SLEEPS1="$(sysctl -n debug.ninpia_s0ix_sleeps 2>/dev/null || echo 0)"
GPUW1="$(sysctl -n debug.ninpia_deep_idle_wakes 2>/dev/null || echo 0)"
S0I3_ST="$(sysctl -n debug.ninpia_s0ix_s0i3_status 2>/dev/null || echo 0)"
S0I3_MS="$(sysctl -n debug.ninpia_s0ix_s0i3_last_ms 2>/dev/null || echo 0)"
BLOCKERS="$(sysctl -n debug.ninpia_s0ix_blockers 2>/dev/null || echo '?')"
WF="$(sysctl -n debug.ninpia_wake_flags 2>/dev/null || echo '?')"
WSTAGE="$(sysctl -n debug.ninpia_wake_stage 2>/dev/null || echo '?')"
VCN="$(sysctl -n debug.ninpia_vcn 2>/dev/null || echo 0)"
ZC="$(sysctl -n debug.ninpia_fb_zerocopy 2>/dev/null || echo 0)"
ZC_FLT="$(sysctl -n debug.ninpia_fb_zc_faults 2>/dev/null || echo '?')"
IOP1="$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)"
HANG_STR="$(sysctl -n debug.ninpia_hang_stat 2>/dev/null || echo '?')"
KILLS1="$(sed -n 's/.*kills=\([0-9]*\).*/\1/p' <<< "${HANG_STR}")"
KILLS1="${KILLS1:-0}"
GCFAULT_STR="$(sysctl -n debug.ninpia_gcfault_stat 2>/dev/null || echo '?')"
GCFAULT_ST="$(awk '/STATUS/{for(i=1;i<=NF;i++) if($i=="STATUS") print $(i+1)}' <<< "${GCFAULT_STR}")"
OTG0="$("${BIN}/ninpiactl" regs 0x5001 2>/dev/null | awk '/^0x/{print $2}')"
VID0="$("${BIN}/ninpiactl" regs 0x55cc 2>/dev/null | awk '/^0x/{print $2}')"
LINK0="$("${BIN}/ninpiactl" regs 0x55c8 2>/dev/null | awk '/^0x/{print $2}')"
BL0="$("${BIN}/ninpiactl" regs 0x63d4 2>/dev/null | awk '/^0x/{print $2}')"

echo "  sleeps     : ${SLEEPS0} -> ${SLEEPS1} (woke=${WOKE})"
echo "  gpu_wakes  : ${GPUW0} -> ${GPUW1} (wf=${WF}, stage=${WSTAGE})"
echo "  s0i3       : status=${S0I3_ST}, last_ms=${S0I3_MS} ms, blockers=${BLOCKERS}"
echo "  display    : OTG0=${OTG0:-?} VID0=${VID0:-?} LINK=${LINK0:-?} BL0=${BL0:-?} iop_ok=${IOP0}->${IOP1} zc=${ZC} zc_faults=${ZC_FLT}"
echo "  gpu_health : hang=[${HANG_STR}] gcfault=[${GCFAULT_STR}]"
echo "  vcn        : ${VCN} ($(sysctl -n debug.ninpia_vcn_stat 2>/dev/null || echo n/a))"
echo "  s0ix_stat  : $(sysctl -n debug.ninpia_s0ix_stat 2>/dev/null || echo n/a)"
echo "  -- Recent ninpias0ixd.log --"
tail -n 12 "${BASE}/ninpias0ixd.log" 2>/dev/null || true

PASS_ALL=1
[[ "${SLEEPS1}" -gt "${SLEEPS0}" ]] || PASS_ALL=0
[[ "${S0I3_ST}" == "1" ]] || PASS_ALL=0
[[ "${OTG0:-}" == "0x00011201" ]] || PASS_ALL=0
[[ "${BL0:-}" == "0x00030011" ]] || PASS_ALL=0
[[ -n "${LINK0:-}" && "${LINK0}" != "0x00000000" ]] || PASS_ALL=0
[[ "${ZC_FLT}" == "0" ]] || PASS_ALL=0
[[ "${IOP1}" -gt "${IOP0}" ]] || PASS_ALL=0
[[ "${KILLS1}" -eq "${KILLS0}" ]] || PASS_ALL=0
[[ "${GCFAULT_ST:-}" == "0x00000000" ]] || PASS_ALL=0

if [[ "${PASS_ALL}" -eq 1 ]]; then
    echo "PASS: True Hardware S0i3 sleep/wake + single-reveal display verified end-to-end!"
    exit 0
else
    echo "FAIL: True S0i3 check did not meet all criteria (see s0i3-edpon.log & ninpias0ixd.log)"
    tail -n 25 "${BASE}/s0i3-edpon.log" 2>/dev/null || true
    exit 1
fi
