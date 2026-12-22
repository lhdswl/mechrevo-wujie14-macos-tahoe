#!/bin/bash
# hdmi-on.sh: light the HDMI port under macOS at the mode hdmimode.py chose (including HDMI 2.0 > 340 MHz via SCDC).
# The second display pipe scans the buffer of PhxAMDFB's second head (VRAM offset 0x6000000, boot-arg phxfb2=1);
# MIRROR=1 scans the panel's own frame buffer instead. Run as root after the desktop is up (phxboot done).
cd "$(dirname "$0")" || exit 1
P=/Users/Shared/gpu/phxctl/phxctl; L=/Users/Shared/gpu/dmubboot.log; RUN_DIR=/Users/Shared/gpu/.run
mkdir -p "$RUN_DIR" && chmod 755 "$RUN_DIR" 2>/dev/null || true
echo "=== $(date '+%F %T') hdmi-on" >> $L
hpd=$($P regs 0x53dc | awk '/^0x/{print $2}'); [ $(( hpd & 0x10 )) -ne 0 ] || { echo "no monitor on HDMI (HPD 0x53dc = $hpd)"; exit 1; }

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

fw_st=$($P regs 0x36a3 | awk '/^0x/{print $2}')
fw_ver=$($P regs 0x36a4 | awk '/^0x/{print $2}')
if [ "$fw_st" != 0x00000003 ] || { [ "$fw_ver" != 0x08005600 ] && [ "$fw_ver" != 0x08005700 ]; }; then
  $P loadfw dcn_3_1_4_dmcub.bin 256 350880 51 0x900000 2>&1 | grep loadfw >> $L
  ./dmubboot start vbios.bin >/dev/null 2>&1 || { echo "DMUB did not start"; exit 2; }
fi

# PLANS=<dir>: the plans hdmimode.py generated for the monitor's mode
SIG=plan_signal.txt; PL=plan_plane6.txt; AUD=plan_audio.txt
[ "${MIRROR:-0}" = 1 ] && PL=plan_plane.txt
[ -n "${PLANS:-}" ] && [ -f "$PLANS/plane.txt" ] && { SIG=$PLANS/signal.txt; PL=$PLANS/plane.txt; AUD=$PLANS/audio.txt; }

if [ -n "${PLANS:-}" ] && [ -f "$PLANS/pclk_mhz.txt" ]; then
  PMHZ=$(tr -dc '0-9' < "$PLANS/pclk_mhz.txt")
  if [ "${PMHZ:-0}" -gt 340 ]; then
    ./dmubboot hdmipclk "$PMHZ" >> $L 2>&1 || true
  fi
fi

# Keep Pipe 0 (eDP bit 0) and active Pipe 2/3 (0x100/0x1000) intact on 0x176 (DPPCLK_DTO_CTRL)
cur176=$($P regs 0x176 | awk '/^0x/{print $NF}'); cur176=${cur176:-0}
otg0=$($P regs 0x5001 | awk '/^0x/{print $NF}'); otg0=$(( ${otg0:-0} & 1 ))
otg2=$($P regs 0x5101 | awk '/^0x/{print $NF}'); otg2=$(( ${otg2:-0} & 1 ))
otg3=$($P regs 0x5181 | awk '/^0x/{print $NF}'); otg3=$(( ${otg3:-0} & 1 ))
dpp176=$(printf '%x' $(( (cur176 & 1) | otg0 | 0x10 | (otg2 << 8) | (otg3 << 12) )))
run() { if grep -q '^w 176 ' "$1"; then sed -E "s/^w 176 [0-9a-fA-F]+ /w 176 ${dpp176} /" "$1" > "${RUN_DIR}/hdmi-on-plan.txt"; ./dmubboot run "${RUN_DIR}/hdmi-on-plan.txt"; else ./dmubboot run "$1"; fi; }

for p in plan_init_off.txt $AUD; do run $p >/dev/null 2>&1 || { echo "$p failed"; exit 3; }; done

SCDC_CFG=""
if [ -n "${PLANS:-}" ] && [ -f "$PLANS/signal_pre.txt" ] && [ -f "$PLANS/signal_link.txt" ]; then
  run "$PLANS/signal_pre.txt" >/dev/null 2>&1 || { echo "signal_pre.txt failed"; exit 3; }
  if [ -f "$PLANS/scdc.txt" ]; then
    SCDC_CFG=$(tr -dc '0-9' < "$PLANS/scdc.txt")
    sv=$(./ddcbb rd 0x54 0x01 1 2>/dev/null | tail -1 | awk '{print $NF}')
    if [ "$sv" = "01" ]; then
      ./ddcbb wr 0x54 0x02 0x01 >> $L 2>&1 || true
    fi
    scdc_ok=0
    for try in 1 2 3; do
      if ./ddcbb wr 0x54 0x20 "0x0${SCDC_CFG}" >> $L 2>&1; then
        scdc_ok=1
        break
      fi
      sleep 0.05
    done
    echo "SCDC TMDS_CONFIG=0x0${SCDC_CFG} sink_ver=${sv:-?} ok=${scdc_ok}" >> $L
    if [ "$SCDC_CFG" = "3" ] && [ $scdc_ok = 0 ]; then
      echo "SCDC TMDS_CONFIG=0x03 write failed after 3 tries" | tee -a $L
      exit 5
    fi
    sleep 0.02
  fi
  run "$PLANS/signal_link.txt" >/dev/null 2>&1 || { echo "signal_link.txt failed"; exit 3; }
else
  run $SIG >/dev/null 2>&1 || { echo "$SIG failed"; exit 3; }
fi

for p in $PL plan_fmt8.txt; do run $p >/dev/null 2>&1 || { echo "$p failed"; exit 3; }; done
$P wreg 0x5d28 0x80 >/dev/null; $P wreg 0x565c 0 >/dev/null
D124="$($P regs 0x124 2>/dev/null | awk '/^0x/{print $2}')"
[ -n "$D124" ] && $P wreg 0x124 "$D124" >/dev/null      # dccg314_trigger_dio_fifo_resync
./streams.sh                                                            # GPINT: the streams that run
[ -n "${PLANS:-}" ] && [ -f "$PLANS/audio_on.txt" ] && ./dmubboot run $PLANS/audio_on.txt >/dev/null 2>&1    # audio endpoint on

if [ "${SCDC_CFG:-}" = "3" ]; then
  scdc_write_03() {
    ./ddcbb wr 0x54 0x02 0x01 >> $L 2>&1 || true
    ./ddcbb wr 0x54 0x20 0x03 >> $L 2>&1 || true
  }
  scdc_read_20_21() {
    local line
    line=$(./ddcbb rd 0x54 0x20 2 2>/dev/null | tail -1)
    set -- $line
    if [ $# -eq 2 ] && [ "${#1}" = 2 ] && [ "${#2}" = 2 ] && [[ "$1$2" =~ ^[0-9a-fA-F]{4}$ ]]; then
      s20="$1"; s21="$2"; return 0
    fi
    s20="??"; s21="??"; return 1
  }
  s20="??"; s21="??"; scdc_rewrote=0
  sleep 0.15
  for try in 1 2 3; do
    scdc_read_20_21 || true
    if [ "$s20" = "03" ]; then
      break
    fi
    echo "SCDC post-link dropped (try=${try} 0x20=${s20} 0x21=${s21}): rewriting 0x03" >> $L
    scdc_write_03
    scdc_rewrote=1
    sleep 0.25
  done
  # Second settle check (+0.4s): some sinks reset SCDC 200-500 ms after waking from standby
  sleep 0.4
  scdc_read_20_21 || true
  if [ "$s20" != "03" ]; then
    echo "SCDC settle dropped (0x20=${s20} 0x21=${s21}): rewriting 0x03" >> $L
    scdc_write_03
    scdc_rewrote=1
    sleep 0.25
    scdc_read_20_21 || true
  fi
  # If SCDC had dropped and sink scrambler status (0x21 bit 0) still isn't locked, re-pulse link once while 0x20=03
  if [ "$scdc_rewrote" = "1" ] && [ "$s20" = "03" ] && [ "$s21" != "??" ] && [ $(( 0x$s21 & 1 )) = 0 ] && [ -n "${PLANS:-}" ] && [ -f "$PLANS/signal_link.txt" ]; then
    echo "SCDC rewritten but scrambler unlocked (0x21=${s21}): re-pulsing signal_link" >> $L
    run "$PLANS/signal_link.txt" >/dev/null 2>&1 || true
    $P wreg 0x5d28 0x80 >/dev/null; $P wreg 0x565c 0 >/dev/null
    $P wreg 0x124 $($P regs 0x124 | awk '/^0x/{print $2}') >/dev/null
    ./streams.sh >/dev/null 2>&1 || true
    sleep 0.25
    scdc_read_20_21 || true
    if [ "$s20" != "03" ]; then
      scdc_write_03
      sleep 0.2
      scdc_read_20_21 || true
    fi
  fi
  s40=$(./ddcbb rd 0x54 0x40 3 2>/dev/null | tail -1)
  echo "SCDC verify: 0x20=[${s20}] 0x21=[${s21}] 0x40..42=[${s40}] rewrote=${scdc_rewrote}" >> $L
fi

echo "HDMI on: BE_EN $($P regs 0x5672 | awk '/^0x/{print $2}') FE $($P regs 0x564b | awk '/^0x/{print $2}') FIFO $($P regs 0x5652 | awk '/^0x/{print $2}') HDMI_CTL $($P regs 0x5654 | awk '/^0x/{print $2}') OTG1 $($P regs 0x5081 | awk '/^0x/{print $2}')" | tee -a $L
