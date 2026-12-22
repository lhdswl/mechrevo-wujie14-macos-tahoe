#!/bin/bash
# hdmi-off.sh: switch the HDMI port off (plane blanked, transmitter, OTG1 and its PLL off). hdmi-on.sh lights it again.
cd "$(dirname "$0")"; P=/Users/Shared/gpu/phxctl/phxctl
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
./ddcbb wr 0x54 0x20 0x00 >/dev/null 2>&1 || true
./dmubboot run plan_off.txt >/dev/null 2>&1 || { echo "plan_off failed"; exit 3; }
./streams.sh                             # GPINT: the streams still running
echo "HDMI off: BE_EN $($P regs 0x5672 | awk '/^0x/{print $2}')"
