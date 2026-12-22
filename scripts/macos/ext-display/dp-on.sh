#!/bin/bash
# dp-on.sh <edid.bin> [plans dir] [WxH[@Hz]]: light a DisplayPort sink on USB-C (DP_PORT=2: DIG2/DP2/HPD2 0x53e4; DP_PORT=3: DIG3/DP3/HPD3 0x53ec).
# PIPE=1/2/3 selects display pipe 1, 2 (Head 2), or 3 (Head 3). Preserves Pipe 0 eDP & all active external pipes on 0x176.
cd "$(dirname "$0")" || exit 1
P=/Users/Shared/gpu/phxctl/phxctl; L=/Users/Shared/gpu/dmubboot.log; RUN_DIR=/Users/Shared/gpu/.run
mkdir -p "$RUN_DIR" && chmod 755 "$RUN_DIR" 2>/dev/null || true
E="${1:-${RUN_DIR}/dp-edid.bin}"; PD="${2:-${RUN_DIR}/dp-plans}"; WANT="${3:-}"
PIPE=${PIPE:-1}
DP_PORT=${DP_PORT:-$([ "$PIPE" = 3 ] && echo 3 || echo 2)}
export DP_PORT
echo "=== $(date '+%F %T') dp-on (pipe $PIPE port $DP_PORT)" >> $L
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
./dmubboot aux hpd >/dev/null 2>&1 || { echo "no DP sink on USB-C port $DP_PORT"; exit 1; }
fw_st=$($P regs 0x36a3 | awk '/^0x/{print $2}')
fw_ver=$($P regs 0x36a4 | awk '/^0x/{print $2}')
if [ "$fw_st" != 0x00000003 ] || { [ "$fw_ver" != 0x08005600 ] && [ "$fw_ver" != 0x08005700 ]; }; then
  $P loadfw dcn_3_1_4_dmcub.bin 256 350880 51 0x900000 2>&1 | grep loadfw >> $L
  ./dmubboot start vbios.bin >/dev/null 2>&1 || { echo "DMUB did not start"; exit 2; }
fi
rm -f "$E"
for i in 1 2 3; do ./dmubboot aux edid "$E" >/dev/null 2>&1 && [ "$(stat -f %z "$E" 2>/dev/null || echo 0)" -ge 128 ] && break; sleep 1; done
if [ ! -f "$E" ] || [ "$(stat -f %z "$E" 2>/dev/null || echo 0)" -lt 128 ]; then
  echo "DP EDID read failed (port $DP_PORT)" | tee -a $L
  exit 5
fi
link=""
for dtry in 1 2 3; do
  link=$(./dmubboot dptrain 2>/dev/null | awk '/^link [0-9]/{print $2, $3}')
  [ -n "$link" ] && break
  [ "$dtry" -lt 3 ] && sleep 0.3
done
[ -n "$link" ] || { echo "link training failed (port $DP_PORT)"; ./dmubboot dpoff >/dev/null 2>&1; exit 4; }
./dmubboot dpoff >/dev/null 2>&1
rm -rf $PD
T=plan_dp; FMT=plan_fmt8.txt
if [ "$PIPE" = 2 ]; then T=plan_dp2; FMT=plan_fmt8_2.txt
elif [ "$PIPE" = 3 ]; then T=plan_dp3; FMT=plan_fmt8_3.txt
fi
if /usr/bin/python3 ./hdmimode.py $E $PD $WANT --dp $link --pipe $PIPE --dp-port $DP_PORT; then PRE=$PD/dp_pre.txt; POST=$PD/dp_post.txt; PL=$PD/dp_plane.txt
else echo "no plans for this EDID: the fixed 2560x1440@60"; PRE=${T}_pre.txt; POST=${T}_post.txt; PL=${T}_plane.txt; mkdir -p $PD; echo "2560 1440 244800 2720 2608 2640 1500 1443 1448 0" > $PD/mode.txt; fi
PMHZ=$(tr -dc '0-9' < "$PD/pclk_mhz.txt" 2>/dev/null || echo 0)
LRATE=$(echo "$link" | awk '{print $2}')
REQ_MHZ=${PMHZ:-0}
if [ "${LRATE:-0}" = "30" ] && [ "$REQ_MHZ" -lt 810 ]; then REQ_MHZ=810; fi
if [ "$REQ_MHZ" -gt 340 ]; then
  ./dmubboot hdmipclk "$REQ_MHZ" >> $L 2>&1 || true
fi
otg0=$($P regs 0x5001 | awk '/^0x/{print $NF}'); otg0=$(( ${otg0:-0} & 1 ))
otg1=$($P regs 0x5081 | awk '/^0x/{print $NF}'); otg1=$(( ${otg1:-0} & 1 ))
otg2=$($P regs 0x5101 | awk '/^0x/{print $NF}'); otg2=$(( ${otg2:-0} & 1 ))
otg3=$($P regs 0x5181 | awk '/^0x/{print $NF}'); otg3=$(( ${otg3:-0} & 1 ))
if { [ "$PIPE" = 2 ] && [ "$otg1" = 1 ]; } || { [ "$PIPE" = 3 ] && { [ "$otg1" = 1 ] || [ "$otg2" = 1 ]; }; }; then
  rm -f $PD/dp_audio.txt $PD/dp_audio_on.txt
fi
cur176=$($P regs 0x176 | awk '/^0x/{print $NF}'); cur176=${cur176:-0}
mybit=0x10; [ "$PIPE" = 2 ] && mybit=0x100; [ "$PIPE" = 3 ] && mybit=0x1000
dpp176=$(printf '%x' $(( (cur176 & 1) | otg0 | (otg1 << 4) | (otg2 << 8) | (otg3 << 12) | mybit )))
run_plan() {
  if grep -q '^w 176 ' "$1"; then
    local plan_tmp="${RUN_DIR}/dp-on-plan-${PIPE}.txt"
    sed -E "s/^w 176 [0-9a-fA-F]+ /w 176 ${dpp176} /" "$1" > "$plan_tmp"
    ./dmubboot run "$plan_tmp"
  else
    ./dmubboot run "$1"
  fi
}
run_plan "$PRE" >/dev/null 2>&1 || { echo "$PRE failed"; exit 3; }
[ -f $PD/dp_audio.txt ] && ./dmubboot run $PD/dp_audio.txt >/dev/null 2>&1
LINK_REG=0x57c8; VID_REG=0x57cc
[ "$DP_PORT" = 3 ] && { LINK_REG=0x58c8; VID_REG=0x58cc; }
link_up=0
for dtry in 1 2 3; do
  ./dmubboot dptrain $link 2>/dev/null | grep -E "LINK UP|failed"
  lval="$($P regs "$LINK_REG" 2>/dev/null | awk '/^0x/{print $2}')"
  if [ -n "$lval" ] && [ $(( lval & 0x10 )) = 16 ]; then
    link_up=1
    break
  fi
  [ "$dtry" -lt 3 ] && sleep 0.3
done
[ "$link_up" = 1 ] || { echo "link not up (port $DP_PORT)"; exit 4; }
for p in "$POST" "$PL" "$FMT"; do run_plan "$p" >/dev/null 2>&1 || { echo "$p failed"; exit 3; }; done
D124="$($P regs 0x124 2>/dev/null | awk '/^0x/{print $2}')"
[ -n "$D124" ] && $P wreg 0x124 "$D124" >/dev/null      # DIO FIFO resync
./streams.sh                                                            # GPINT: the streams that run
[ -f $PD/dp_audio_on.txt ] && ./dmubboot run $PD/dp_audio_on.txt >/dev/null 2>&1
echo "DP on (pipe $PIPE, port $DP_PORT): link $link, video $($P regs $VID_REG | awk '/^0x/{print $2}'), sink $(./dmubboot aux rd 0x202 4 | tail -1)" | tee -a $L
