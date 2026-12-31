#!/usr/bin/env bash
# ninpia_diag.sh — Layer 4 Zero-Sudo Multi-Angle Stack Diagnostic & Anomaly Scanner.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BASE="/Users/Shared/ninpia"

echo "=== [1/5] Loaded Kexts vs Build UUIDs ==="
for k in NinpiaS0ix NinpiaKMD NinpiaDisplay; do
    live="$(kextstat 2>/dev/null | awk -v id="com.ninpia.${k}" '$6==id {print $8; exit}')"
    bin="${ROOT}/build/${k}.kext/Contents/MacOS/${k}"
    disk=""
    [[ -f "${bin}" ]] && disk="$(dwarfdump --uuid "${bin}" 2>/dev/null | awk 'NR==1{print $2}')"
    tag="IN-SYNC"
    if [[ -z "${live}" ]]; then tag="NOT-LOADED"
    elif [[ -n "${disk}" && "${live}" != "${disk}" ]]; then tag="STALE(needs reboot)"
    fi
    printf "  %-14s live=%-36s build=%-36s [%s]\n" "${k}" "${live:-NONE}" "${disk:-N/A}" "${tag}"
done

echo "=== [2/5] S0i3 CMOS Trace Decoder & Power Health ==="
python3 - <<'PY'
import subprocess
def g(k):
    try:
        return subprocess.check_output(["sysctl", "-n", k], text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return "?"
tr_map = {
    0xA5: "kTrBspHaltIn", 0xA6: "kTrBspHaltOut", 0xA7: "kTrActive(normal S0i3 exit)",
    0xA8: "kTrApWake", 0xA9: "kTrWakeOut", 0xAA: "kTrSetPwrWake",
    0xAC: "kTrSetPwrWakeDone", 0xAD: "kTrEcRestoreIn", 0xE2: "kTrHaltEnter",
}
pt = g("debug.ninpia_s0ix_prev_trace")
pt_s = f"{pt} (0x{int(pt):02x} {tr_map.get(int(pt), 'unknown')})" if pt.isdigit() else pt
ps = g("debug.ninpia_s0ix_prev_s0i3")
ps_s = f"{ps} (0x{int(ps):02x} valid={int(ps)>>7} vdd0={(int(ps)>>3)&1} s0i3={int(ps)&1})" if ps.isdigit() else ps
print(f"  prev_trace : {pt_s}")
print(f"  prev_s0i3  : {ps_s}  prev_pmrd={g('debug.ninpia_s0ix_prev_pmrd')}  prev_pmcap={g('debug.ninpia_s0ix_prev_pmcap')}")
print(f"  live_s0i3  : sleeps={g('debug.ninpia_s0ix_sleeps')} status={g('debug.ninpia_s0ix_s0i3_status')} last_ms={g('debug.ninpia_s0ix_s0i3_last_ms')} blockers={g('debug.ninpia_s0ix_blockers')}")
print(f"  s0ix_stat  : {g('debug.ninpia_s0ix_stat')}")
print(f"  ec_ram     : {g('debug.ninpia_s0ix_ec_ram')}")
print(f"  kmd_wake   : gpu_wakes={g('debug.ninpia_deep_idle_wakes')} wf={g('debug.ninpia_wake_flags')} stage={g('debug.ninpia_wake_stage')} fence={g('debug.ninpia_wake_fence_ok')} dcn_s0i3={g('debug.ninpia_pm_dcn_s0i3')}")
print(f"  gpu_pm     : gfxclk={g('debug.ninpia_pm_gfxclk')}MHz busy={g('debug.ninpia_pm_busy')}% gfxoff={g('debug.ninpia_pm_gfxoff_state')} sock={g('debug.ninpia_pm_socket_mw')}mW vdd={g('debug.ninpia_pm_vdd_mw')}mW cg={g('debug.ninpia_pm_cg_state')}")
print(f"  fb_drr_zc  : {g('debug.ninpia_fb_drr_stat')}")
print(f"  disp_pipe  : {g('debug.ninpia_disp_stat')}")
print(f"  vcn / irq  : vcn={g('debug.ninpia_vcn')} ({g('debug.ninpia_vcn_stat')}) | {g('debug.ninpia_irq_stat')}")
print(f"  faults/hng : {g('debug.ninpia_hang_stat')} | {g('debug.ninpia_gcfault_stat')}")
PY

echo "=== [3/5] Daemons & Power Assertions ==="
for b in ninpiactl ninpias0ixd ninpiadmub; do
    inst="${BASE}/bin/${b}"
    built="${ROOT}/build/bin/${b}"
    if [[ -x "${inst}" && -x "${built}" ]]; then
        if cmp -s "${inst}" "${built}"; then
            printf "  %-14s [IN-SYNC]\n" "${b}"
        else
            printf "  %-14s [STALE(needs --userspace)]\n" "${b}"
        fi
    fi
done
CHK_BIN=""
if [[ -x "${BASE}/bin/ninpias0ixd" ]] && strings "${BASE}/bin/ninpias0ixd" 2>/dev/null | grep -Fxq -- "--check-state"; then
    CHK_BIN="${BASE}/bin/ninpias0ixd"
elif [[ -x "${ROOT}/build/bin/ninpias0ixd" ]] && strings "${ROOT}/build/bin/ninpias0ixd" 2>/dev/null | grep -Fxq -- "--check-state"; then
    CHK_BIN="${ROOT}/build/bin/ninpias0ixd"
fi
if [[ -n "${CHK_BIN}" ]]; then
    echo "  ninpias0ixd : $("${CHK_BIN}" --check-state 2>/dev/null || echo err)"
fi
echo "  daemons     : $(pgrep -lf 'ninpias0ixd|ninpiappcd|ninpiahdmid|NinpiaBar' 2>/dev/null | tr '\n' ';' || echo none)"
echo "  clamshell   : $(ioreg -r -k AppleClamshellState 2>/dev/null | grep -E 'AppleClamshell(State|CausesSleep)' | tr '\n' ' ')"
echo "  sleep_assert: $(pmset -g assertions 2>/dev/null | grep -E 'PreventSystemSleep|PreventUserIdleSystemSleep|InternalPreventSleep' | tr '\n' ' ')"

echo "=== [4/5] Recent Sleep/Wake Events (pmset -g log) ==="
pmset -g log 2>/dev/null | grep -E "Entering Sleep|Wake from|darkwakelinger|timed out|slow\(" | tail -n 12 | sed 's/^/  /'

echo "=== [5/5] Automated Log Anomaly Scan ==="
ANOM=0
for lf in "${BASE}/ninpias0ixd.log" "${BASE}/s0i3-edpon.log"; do
    if [[ -f "${lf}" ]]; then
        hits="$(tail -n 120 "${lf}" | grep -Fv "status=0xdeadbeef" | grep -E "status=0x[1-9a-fA-F]|rc=[1-9]|FAILED|WARN|faulted|stalled|abortedSleepWatchdog|willNotSleep" || true)"
        if [[ -n "${hits}" ]]; then
            echo "  [ANOMALIES in $(basename "${lf}")]:"
            echo "${hits}" | tail -n 10 | sed 's/^/    /'
            ANOM=$((ANOM + 1))
        fi
    fi
done
if [[ "${ANOM}" -eq 0 ]]; then
    echo "  [CLEAN] No recent errors/warnings in ninpias0ixd.log or s0i3-edpon.log"
fi
