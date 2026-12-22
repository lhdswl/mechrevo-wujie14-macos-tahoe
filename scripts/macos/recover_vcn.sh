#!/usr/bin/env bash
# recover_vcn.sh — Safe live VCN 4.0.2 hardware recovery on WUJIE 14 (Phoenix / Radeon 780M)
# Recovers VCN after a firmware hang (debug.phxvcn_stat: stuck 1, UVD_STATUS != 0xdeadbeef) without rebooting.
# Usage: sudo bash scripts/macos/recover_vcn.sh [--force]
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: Please run with sudo: sudo bash $0" >&2
  exit 1
fi

FORCE=0
if [[ "${1:-}" == "--force" ]]; then
  FORCE=1
fi

P="/Users/Shared/gpu/phxctl/phxctl"
VCN_UP="/Users/Shared/gpu/vcnup/vcn_up.sh"
LOG="/Users/Shared/gpu/vcnup/recover.log"

if [[ ! -x "$P" || ! -f "$VCN_UP" ]]; then
  echo "ERROR: Missing $P or $VCN_UP" >&2
  exit 1
fi
if [[ -e /Users/Shared/gpu/vcnup/off ]]; then
  echo "ERROR: /Users/Shared/gpu/vcnup/off kill-switch is present; remove it first." >&2
  exit 1
fi

STAT="$(sysctl -n debug.phxvcn_stat 2>/dev/null || true)"
echo "=== Pre-recovery VCN status ==="
echo "$STAT"
sysctl -n debug.phxmmvm_stat 2>/dev/null || true

if [[ "$FORCE" -eq 0 ]] && grep -q '^vcn 1 stuck 0 ' <<<"$STAT"; then
  echo "VCN is already healthy (vcn 1 stuck 0). Pass --force to power-cycle anyway."
  exit 0
fi

GFXOFF_WAS="$(sysctl -n debug.phx_pm_gfxoff 2>/dev/null || echo 1)"
MMVM_WAS="$(sysctl -n debug.phxmmvm 2>/dev/null || echo 1)"
RUN_DIR="/Users/Shared/gpu/.run"
LOCK_DIR="${RUN_DIR}/hdmid.lock"
mkdir -p "$RUN_DIR" && chmod 755 "$RUN_DIR" 2>/dev/null || true
LOCK_HELD=0
RECOVERED=0

cleanup() {
  if [[ "$RECOVERED" -eq 0 && "$MMVM_WAS" == "1" ]]; then
    sysctl -w debug.phxmmvm=1 >/dev/null 2>&1 || true
  fi
  if [[ "$GFXOFF_WAS" == "1" ]]; then
    sysctl -w debug.phx_pm_gfxoff=1 >/dev/null 2>&1 || true
  fi
  if [[ "$LOCK_HELD" -eq 1 ]]; then
    rm -rf "$LOCK_DIR" 2>/dev/null || true
    LOCK_HELD=0
  fi
}
trap cleanup EXIT

for ((li=0; li<200; li++)); do
  if mkdir "$LOCK_DIR" 2>/dev/null; then
    LOCK_HELD=1
    break
  fi
  sleep 0.05
done
if [[ "$LOCK_HELD" -ne 1 ]]; then
  echo "ERROR: Timed out waiting for DMUB/display lock ($LOCK_DIR)" >&2
  exit 1
fi

echo "=== Step 1: Pausing GFXOFF (was $GFXOFF_WAS) and waking GC/SMU ==="
if [[ "$GFXOFF_WAS" == "1" ]]; then
  sysctl -w debug.phx_pm_gfxoff=0 >/dev/null
fi
"$P" smu 0x1a 0 >/dev/null

# Pre-flight: ensure PSP sOS is idle and SMU last response == OK before touching VCN
PSP64="$("$P" regs 0x16080 | awk '/^0x/{print $2}')"
SMUR="$("$P" regs 0x1629A | awk '/^0x/{print $2}')"
echo "Pre-flight: PSP_C2PMSG_64=${PSP64:-?} SMU_RESP=${SMUR:-?}"
if [[ -z "$PSP64" ]] || (( (PSP64 >> 31) != 1 )); then
  echo "ERROR: PSP sOS is not idle ($PSP64); aborting recovery to protect desktop." >&2
  exit 1
fi
if [[ -z "$SMUR" ]] || (( SMUR != 1 )); then
  echo "ERROR: SMU response register is not OK ($SMUR); aborting recovery." >&2
  exit 1
fi

echo "=== Step 2: Stopping VideoToolbox XPC services & unadopting MMHUB/VCN ==="
killall -9 VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
sleep 0.1
sysctl -w debug.phxmmvm=0
sysctl -w debug.phxvcn=0

echo "=== Step 3: Resetting VCN 4.0.2 hardware ==="
VPS="$("$P" regs 0x7e02 | awk '/^0x/{print $2}')"
VST="$("$P" regs 0x7f43 | awk '/^0x/{print $2}')"
echo "Before reset: UVD_POWER_STATUS=${VPS:-?} UVD_STATUS=${VST:-?}"

if [[ -z "$VPS" || "$VPS" == "0xffffffff" ]]; then
  FROM=1
  echo "VCN is already powered off -> running full vcn_up.sh FROM=1"
else
  # Stop RB1 fetch & clear PG_MODE (matching Linux vcn_v4_0_stop_dpg_mode) before SMU PowerDownVcn
  "$P" wreg 0x7e85 0x000001fb >/dev/null 2>&1 || true
  VPS_NOPG="$(printf '0x%08x' $(( VPS & ~4 )))"
  "$P" wreg 0x7e02 "$VPS_NOPG" >/dev/null 2>&1 || true

  echo "Sending SMU PowerDownVcn (0x06)..."
  OUT_DN="$("$P" smu 0x06 0)"
  echo "  $OUT_DN"
  if ! grep -q '(OK)' <<<"$OUT_DN"; then
    echo "ERROR: SMU PowerDownVcn (0x06) failed: $OUT_DN" >&2
    exit 1
  fi
  sleep 0.1

  VPS_DN="$("$P" regs 0x7e02 | awk '/^0x/{print $2}')"
  echo "After PowerDownVcn: UVD_POWER_STATUS=${VPS_DN:-?}"

  echo "Sending SMU PowerUpVcn (0x07)..."
  OUT_UP="$("$P" smu 0x07 0)"
  echo "  $OUT_UP"
  if ! grep -q '(OK)' <<<"$OUT_UP"; then
    echo "ERROR: SMU PowerUpVcn (0x07) failed: $OUT_UP" >&2
    exit 1
  fi
  sleep 0.05

  VPS_UP="$("$P" regs 0x7e02 | awk '/^0x/{print $2}')"
  echo "After PowerUpVcn: UVD_POWER_STATUS=${VPS_UP:-?}"
  if [[ -z "$VPS_UP" || "$VPS_UP" == "0xffffffff" ]]; then
    echo "ERROR: VCN did not power up (UVD_POWER_STATUS=${VPS_UP:-?})" >&2
    exit 1
  fi
  if (( (VPS_UP & 3) != 1 )); then
    "$P" wreg 0x7e02 "$(printf '0x%08x' $(( (VPS_UP & ~7) | 1 )))" >/dev/null 2>&1 || true
  fi
  # Zero RPTR/WPTR while RB1_EN is off, then restore VCN_RB_ENABLE=0x1ff so vcn_up.sh step 6 expect_rd matches
  "$P" wreg 0x7eac 0x00000000 >/dev/null 2>&1 || true
  "$P" wreg 0x7ead 0x00000000 >/dev/null 2>&1 || true
  "$P" wreg 0x7e85 0x000001ff >/dev/null 2>&1 || true
  FROM=3
fi

echo "=== Step 4: Running vcn_up.sh --run (FROM=$FROM) ==="
if LC_ALL=C VCN_BOOT=1 FROM="$FROM" bash "$VCN_UP" --run > "$LOG" 2>&1 && grep -q '^M1 PASS' "$LOG"; then
  tail -n 5 "$LOG"
else
  echo "ERROR: vcn_up.sh FROM=$FROM failed; tail of $LOG:" >&2
  tail -n 25 "$LOG" >&2 || true
  exit 1
fi

echo "=== Step 5: Re-adopting VCN & MMHUB 3.0.1 in PhxBringup ==="
sysctl -w debug.phxvcn=1 debug.phxmmvm=1
RECOVERED=1
killall -9 VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true

echo "=== Post-recovery status ==="
sysctl debug.phxvcn debug.phxmmvm debug.phxvcn_stat debug.phxmmvm_stat
echo "=== DONE: VCN 4.0.2 recovered cleanly ==="
