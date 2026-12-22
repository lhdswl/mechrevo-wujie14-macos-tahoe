#!/bin/bash
# dp-off.sh: switch USB-C DisplayPort output off (PIPE=1/2/3, DP_PORT=2/3). Preserves other pipes on 0x176.
cd "$(dirname "$0")"; P=/Users/Shared/gpu/phxctl/phxctl
PIPE=${PIPE:-1}
DP_PORT=${DP_PORT:-$([ "$PIPE" = 3 ] && echo 3 || echo 2)}
export DP_PORT
GFXOFF_WAS=$(sysctl -n debug.phx_pm_gfxoff 2>/dev/null || echo 0)
restore_gfxoff() {
  [ "$GFXOFF_WAS" = 1 ] && sysctl -w debug.phx_pm_gfxoff=1 >/dev/null 2>&1 || true
}
trap restore_gfxoff EXIT
if [ "$GFXOFF_WAS" = 1 ]; then
  sysctl -w debug.phx_pm_gfxoff=0 >/dev/null 2>&1 || true
  $P smu 0x1a 0 >/dev/null 2>&1 || true
  sleep 0.05
fi
T=plan_dp; [ "$PIPE" = 2 ] && T=plan_dp2; [ "$PIPE" = 3 ] && T=plan_dp3
./dmubboot run ${T}_off1.txt >/dev/null 2>&1
./dmubboot dpoff >/dev/null 2>&1          # sink to D3 when it is still there, transmitter DISABLE
./dmubboot run ${T}_off2.txt >/dev/null 2>&1
if [ "$PIPE" = 2 ]; then
  $P wreg 0x176 $(printf 0x%x $(( $($P regs 0x176 | awk '/^0x/{print $2}') & ~0x100 ))) >/dev/null
elif [ "$PIPE" = 3 ]; then
  $P wreg 0x176 $(printf 0x%x $(( $($P regs 0x176 | awk '/^0x/{print $2}') & ~0x1000 ))) >/dev/null
fi
./streams.sh                              # GPINT: the streams still running
BE_REG=0x5772; [ "$DP_PORT" = 3 ] && BE_REG=0x5872
echo "DP off (pipe $PIPE, port $DP_PORT): BE_EN $($P regs $BE_REG | awk '/^0x/{print $2}')"
