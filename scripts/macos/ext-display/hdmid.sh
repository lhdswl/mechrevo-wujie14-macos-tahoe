#!/bin/bash
# hdmid: keeps the external display ports and PhxAMDFB's extra heads in step with the monitors.
# Two ports: the HDMI port, and DisplayPort on the USB-C port (DP alt mode, e.g. a USB-C -> HDMI adapter).
#   phxfb2=1 alone: one monitor at a time (both ports use display pipe 1 and head 1); the port that has a monitor
#                   first keeps the head until its monitor goes.
#   with phxfb3=1:  a monitor on each. The HDMI port keeps pipe 1 / head 1, the USB-C port gets pipe 2 / head 2. This
#                   script then runs twice, once per port (the second copy is started with the argument "dp"); every
#                   register sequence is done under a lock, since both go through the one DMUB mailbox.
#   monitor plugged in (HPD) and the port dark   -> read the EDID, hdmi-on.sh / dp-on.sh, fb1cfg online
#   monitor gone                                 -> fb1cfg offline, hdmi-off.sh / dp-off.sh
#   macOS put the display to sleep for 6 s       -> port off (the monitor goes to standby); lit again on wake
# After a wake from hibernation the port is dark again (the display block was reset): same path as a plug.
# The state comes from the kext (sysctl debug.phxfb1_hw / _power), so polling does not wake the GPU.
# (The 780M's clock cap follows the monitor too: the cppcd service raises it while the port is lit.)
# LaunchDaemon local.hdmid; log /var/log/hdmid.log; `touch /Users/Shared/gpu/hdmi/off` pauses it.
D=/Users/Shared/gpu/hdmi; RUN_DIR=/Users/Shared/gpu/.run; LOCK_DIR="${RUN_DIR}/hdmid.lock"
cd "$D" || exit 1
mkdir -p "$RUN_DIR" && chmod 755 "$RUN_DIR" 2>/dev/null || true
[ -z "${1:-}" ] && [ "$(stat -f %z /var/log/hdmid.log 2>/dev/null || echo 0)" -gt 1048576 ] && mv /var/log/hdmid.log /var/log/hdmid.log.old   # at each start
exec >>/var/log/hdmid.log 2>&1
# FIX: the port this copy looks after ("" = both, sharing head 1). HEAD: its framebuffer head. X: suffix of its files.
FIX=""; HEAD=1; DP_PORT=2; X=""; TAG=""; CHILD_PIDS=""
if [ "${1:-}" = dp ]; then FIX=dp; HEAD=2; DP_PORT=2; X=-dp; TAG="[dp] "
elif [ "${1:-}" = dp2 ]; then FIX=dp2; HEAD=3; DP_PORT=3; X=-dp2; TAG="[dp2] "
else
  for i in $(seq 1 120); do hw=$(sysctl -n debug.phxfb1_hw 2>/dev/null); [ -n "$hw" ] && [ "$hw" -ge 0 ] && break; sleep 2; done
  pkill -f "hdmid.sh dp" 2>/dev/null || true      # clean up any dp / dp2 children left from before a restart
  if [ $(( ${hw:-0} & 128 )) != 0 ]; then FIX=hdmi; "$0" dp & CHILD_PIDS="$CHILD_PIDS $!"; fi
  if [ $(( ${hw:-0} & 2048 )) != 0 ]; then FIX=hdmi; "$0" dp2 & CHILD_PIDS="$CHILD_PIDS $!"; fi
fi
export FB_HEAD=$HEAD DP_PORT=$DP_PORT
is_dp() { [ "$act" = dp ] || [ "$act" = dp2 ]; }
say() { echo "$(date '+%F %T') $TAG$*"; }
HELD_LOCK=0
# one register sequence at a time (a lock older than a minute is a leftover)
lock() {
  local i=0
  until mkdir "$LOCK_DIR" 2>/dev/null; do
    i=$(( i + 1 ))
    if [ "$i" -gt 600 ]; then rm -rf "$LOCK_DIR" 2>/dev/null || true; i=0; fi
    sleep 0.1
  done
  HELD_LOCK=1
}
unlock() {
  if [ "$HELD_LOCK" -eq 1 ]; then rm -rf "$LOCK_DIR" 2>/dev/null || true; HELD_LOCK=0; fi
}
cleanup_hdmid() {
  unlock
  for cp in $CHILD_PIDS; do kill "$cp" 2>/dev/null || true; done
}
trap cleanup_hdmid EXIT INT TERM
# a bring-up is running, or the GPU is still in its power-on state after a wake from hibernation (GRBM_STATUS 0)
# (at boot the accelerator's heads are armed once the bring-up is over: the check on nvaccel_heads_piped below; waiting
# for phxboot's last line cost another minute and a half)
busy() { pgrep -qf '/(phxwake|full|bringup5)\.sh(\s|$)' ||
         [ "$(/Users/Shared/gpu/phxctl/phxctl regs 0x2004 | awk '/^0x/{print $2}')" = 0x00000000 ]; }
online() { ./fb1cfg show 2>/dev/null | grep -q '^online 1'; }
# The mode is the EDID's preferred timing (hdmimode.py); a line like 1920x1080 in $D/mode asks for another one.
E="${RUN_DIR}/hdmid-edid${X}.bin"; PD="${RUN_DIR}/hdmid-plans${X}"
light() { lock; light1; local r=$?; unlock; return $r; }
light1() {
  if is_dp; then
    PIPE=$HEAD DP_PORT=$DP_PORT ./dp-on.sh $E $PD $(cat $D/mode$X 2>/dev/null) || return 1
    if ! online; then
      if ! ./fb1cfg online $E mode $(cat $PD/mode.txt); then
        say "fb1cfg online (DP) failed: turning DP off to prevent color screen"
        PIPE=$HEAD DP_PORT=$DP_PORT ./dp-off.sh >/dev/null 2>&1 || true
        return 1
      fi
    fi
    return
  fi
  rm -f $E
  for i in 1 2 3; do
    edid_out=$(./ddcbb edid $E 2>&1) && [ "$(stat -f %z $E 2>/dev/null || echo 0)" -ge 128 ] && break
    say "HDMI EDID try $i failed: $(printf '%s' "$edid_out" | tr '\n' ' ')"
    sleep 1
  done
  if [ ! -f $E ] || [ "$(stat -f %z $E 2>/dev/null || echo 0)" -lt 128 ]; then
    say "EDID read failed: skipping hdmi-on to prevent color screen"
    return 1
  fi
  rm -rf $PD
  EXTRA_ARG=""; [ -e $D/no-hdmi20 ] && EXTRA_ARG="--maxclk 340000"
  if /usr/bin/python3 ./hdmimode.py $E $PD $(cat $D/mode 2>/dev/null) $EXTRA_ARG; then
    PCLK=$(awk '{print $3}' $PD/mode.txt 2>/dev/null || echo 0)
    if ! PLANS=$PD ./hdmi-on.sh; then
      if [ "${PCLK:-0}" -gt 340000 ] && [ ! -e $D/no-hdmi20 ]; then
        say "HDMI 2.0 (${PCLK} kHz) failed, falling back to <=340MHz"
        rm -rf $PD
        /usr/bin/python3 ./hdmimode.py $E $PD $(cat $D/mode 2>/dev/null) --maxclk 340000 || return 1
        PLANS=$PD ./hdmi-on.sh || return 1
      else
        return 1
      fi
    fi
    if ! online; then
      if ! ./fb1cfg online $E mode $(cat $PD/mode.txt); then
        say "fb1cfg online failed: turning HDMI off to prevent color screen"
        ./hdmi-off.sh >/dev/null 2>&1 || true
        return 1
      fi
    fi
  else
    say "no plans for this EDID: the fixed 2560x1440"
    ./hdmi-on.sh || return 1
    if ! online; then
      if ! ./fb1cfg online $E 1440p; then
        say "fb1cfg online 1440p failed: turning HDMI off"
        ./hdmi-off.sh >/dev/null 2>&1 || true
        return 1
      fi
    fi
  fi
}
dark_port() { lock; if is_dp; then PIPE=$HEAD DP_PORT=$DP_PORT ./dp-off.sh; else ./hdmi-off.sh; fi; unlock; }
# DDC/CI: bit-banged on the HDMI port's DDC pads, I2C-over-AUX on the DisplayPort side
vcp() { lock; if is_dp; then ./dmubboot aux vcp "$@"; else ./ddcbb vcp "$@"; fi; local r=$?; unlock; return $r; }
# The monitor's own brightness and speaker volume (DDC/CI, VCP 0x10 and 0x62): $S/state holds "<brightness> <max>
# <volume> <max>" while a monitor answers, and a number written to $S/brightness or $S/volume (0-100 %, by the
# powerbar menu) is applied. HDMI audio is digital: the Mac's own volume control does not act on it. Checked every half second; the port's
# state every two.
# With a head per port the USB-C port's files carry the suffix -dp (state-dp, brightness-dp, volume-dp), and name /
# name-dp hold the monitor's name from its EDID for the menu.
S=/Users/Shared/hdmi; mkdir -p "$S"
HDMI_OWNER="$(stat -f '%Su' /dev/console 2>/dev/null || true)"
[[ -z "$HDMI_OWNER" || "$HDMI_OWNER" == "root" ]] && HDMI_OWNER="$(id -un 501 2>/dev/null || echo root)"
if id "$HDMI_OWNER" >/dev/null 2>&1; then chown "${HDMI_OWNER}:staff" "$S" 2>/dev/null || true; chmod 750 "$S" 2>/dev/null || true
else chmod 1770 "$S" 2>/dev/null || true; fi
rm -f "$S/state$X" "$S/brightness$X" "$S/volume$X" "$S/name$X"
write_hdmi_file() {
  local dst="$1" val="$2" tmp
  tmp="$(mktemp "${RUN_DIR}/.hdmi.XXXXXX")" || return 1
  printf '%s\n' "$val" > "$tmp"
  chmod 644 "$tmp" 2>/dev/null || true
  mv -f "$tmp" "$dst"
}
edid_name() { /usr/bin/python3 -c 'import sys
e=open(sys.argv[1],"rb").read()
for o in range(54,126,18):
    if e[o:o+3]==b"\0\0\0" and e[o+3]==0xfc: print(e[o+5:o+18].split(b"\n")[0].decode("ascii","replace").strip())' "$E" 2>/dev/null | head -1; }
vmax=0; cur=0; amax=0; acur=0       # brightness (VCP 0x10) and speaker volume (VCP 0x62); max 0 = the monitor has no such control
vcp_read() { vcp $1 2>/dev/null | awk '/^vcp 0x[0-9a-f]+ =/{print $4, $6}'; }
put_state() { if [ $vmax -gt 0 ]; then write_hdmi_file "$S/state$X" "$cur $vmax $acur $amax"; else rm -f "$S/state$X"; fi; }
bright_state() {
  out=$(vcp_read 0x10)
  if [ -n "$out" ]; then cur=${out% *}; vmax=${out#* }; else vmax=0; fi
  out=$(vcp_read 0x62)
  if [ -n "$out" ]; then acur=${out% *}; amax=${out#* }; else amax=0; fi
  put_state
}
# apply <file> <vcp code> <max>: a percentage written by the powerbar menu
apply() {
  [ -f "$S/$1$X" ] && [ ! -L "$S/$1$X" ] || return 1
  pct=$(tr -dc '0-9' < "$S/$1$X" | cut -c1-3); rm -f "$S/$1$X"
  [ -n "$pct" ] && [ "$3" -gt 0 ] || return 1
  pct=$((10#$pct))
  [ "$pct" -gt 100 ] && pct=100
  v=$(( (pct * $3 + 50) / 100 ))
  vcp $2 $v >/dev/null 2>&1 || return 1
  hot=100                 # a slider is in use: look again every 0.1 s for the next ten seconds
}
bright_apply() {
  apply brightness 0x10 $vmax && { cur=$v; put_state; }
  apply volume 0x62 $amax && { acur=$v; put_state; }
}
say "hdmid start${FIX:+ (port $FIX, head $HEAD)}"
dark=0; n=0; bs=0; hot=0; act="$FIX"; fails=0; lastfail=0; linkbad=0; was_off=0
while :; do
  if [ -e $D/off ]; then was_off=1; sleep 0.2; continue; fi
  if [ "$was_off" = 1 ]; then was_off=0; n=0; fails=0; fi
  [ -n "$act" ] && bright_apply
  if [ $hot -gt 0 ]; then hot=$(( hot - 1 )); sleep 0.1; [ $(( hot % 20 )) = 0 ] || continue
  else n=$(( n + 1 )); if [ $(( n % 4 )) != 1 ]; then sleep 0.5; continue; fi; fi
  [ -e $D/off ] && { was_off=1; sleep 0.2; continue; }
  hw=$(sysctl -n debug.phxfb1_hw 2>/dev/null); pw=$(sysctl -n debug.phxfb${HEAD}_power 2>/dev/null)
  if [ -z "$hw" ] || [ "$hw" -lt 0 ]; then sleep 1; continue; fi
  # bits: 0..3 HDMI, 4..7 USB-C #1 (DIG2/HPD2), 8..11 USB-C #2 (DIG3/HPD3)
  fw=$(( (hw >> 2) & 1 ))
  if [ -z "$act" ]; then      # which port owns the head: one that is lit already (the daemon restarted), else one with a monitor
    if [ $fw = 1 ] && [ $(( hw & 2 )) != 0 ]; then act=hdmi; elif [ $fw = 1 ] && [ $(( hw & 32 )) != 0 ]; then act=dp
    elif [ $(( hw & 1 )) != 0 ]; then act=hdmi; elif [ $(( hw & 16 )) != 0 ]; then act=dp
    else online && { say "head online with no monitor: offline"; ./fb1cfg offline >/dev/null; }; sleep 2; continue; fi
  fi
  if [ "$act" = dp ]; then hb=16; lb=32; elif [ "$act" = dp2 ]; then hb=256; lb=512; else hb=1; lb=2; fi
  hpd=$(( (hw & hb) != 0 )); lit=$(( fw == 1 && (hw & lb) != 0 ))
  if [ $hpd = 1 ] && [ "${prev_hpd:-0}" = 0 ]; then fails=0; fi
  prev_hpd=$hpd
  [ "$pw" = 0 ] && dark=$(( dark + 1 )) || dark=0
  # a monitor may take a few seconds after the link comes up before it answers DDC/CI: up to five tries
  if [ $hpd = 1 ] && [ $lit = 1 ] && [ $dark = 0 ] && [ $vmax = 0 ] && [ $bs -lt 5 ]; then bright_state; bs=$(( bs + 1 )); fi
  # DisplayPort link check every ~6 s: a monitor switched off and on (or an adapter that lost the link) keeps HPD up
  # but the link drops; the sink's lane status (DPCD 0x202 lanes 0-1 locked = 0x77, 0x204 bit 0 = lanes aligned) shows
  # it. Two bad reads in a row: the port is lit again. An AUX read that fails (sink gone) is not counted.
  if is_dp && [ $hpd = 1 ] && [ $lit = 1 ] && [ $dark = 0 ] && [ $(( n % 12 )) = 1 ] && ! busy; then
    lock; ls=$(./dmubboot aux rd 0x202 3 2>/dev/null | tail -1); unlock
    set -- $ls
    if [ $# -eq 3 ] && [ "${#1}" = 2 ] && [[ "$3" =~ ^[0-9a-fA-F]{2}$ ]]; then
      if [ "$1" = 77 ] && [ $(( 0x$3 & 1 )) = 1 ]; then linkbad=0; else linkbad=$(( linkbad + 1 )); fi
      if [ $linkbad -ge 2 ]; then
        say "DP link lost (lane status $ls): lighting again"; linkbad=0
        ./fb1cfg offline >/dev/null; dark_port; sleep 1; light; say "-> hw $(sysctl -n debug.phxfb1_hw), $(./fb1cfg show)"
      fi
    fi
  fi
  # HDMI 2.0 SCDC check every ~6 s: a monitor waking slowly from standby or switched off/on keeps HPD up
  # while resetting SCDC TMDS_Config (0x20) back to 0x00. First drop restores 0x03 in-place (no blank);
  # a second consecutive drop triggers a clean re-light. Failed I2C reads (sink gone/busy) are not counted.
  if [ "$act" = hdmi ] && [ $hpd = 1 ] && [ $lit = 1 ] && [ $dark = 0 ] && [ $(( n % 12 )) = 1 ] && [ -f "$PD/scdc.txt" ] && [ "$(tr -dc '0-9' < "$PD/scdc.txt" 2>/dev/null)" = "3" ] && ! busy; then
    lock; sc=$(./ddcbb rd 0x54 0x20 2 2>/dev/null | tail -1); unlock
    set -- $sc
    if [ $# -eq 2 ] && [ "${#1}" = 2 ] && [ "${#2}" = 2 ] && [[ "$1$2" =~ ^[0-9a-fA-F]{4}$ ]]; then
      if [ "$1" = "03" ]; then
        linkbad=0
      else
        linkbad=$(( linkbad + 1 ))
        if [ $linkbad -eq 1 ]; then
          say "HDMI 2.0 SCDC 0x20 dropped ($1 $2): restoring 0x03"
          lock
          ./ddcbb wr 0x54 0x02 0x01 >/dev/null 2>&1 || true
          ./ddcbb wr 0x54 0x20 0x03 >/dev/null 2>&1 || true
          unlock
        else
          say "HDMI 2.0 SCDC still dropped ($1 $2): lighting again"; linkbad=0
          ./fb1cfg offline >/dev/null; dark_port; sleep 1; light; say "-> hw $(sysctl -n debug.phxfb1_hw), $(./fb1cfg show)"
        fi
      fi
    fi
  fi
  # the monitor's name for the menu, also for a port that was lit before this copy started
  if [ $hpd = 1 ] && [ $lit = 1 ] && [ ! -s "$S/name$X" ]; then
    [ -s "$E" ] || { lock; if is_dp; then ./dmubboot aux edid "$E"; else ./ddcbb edid "$E"; fi >/dev/null 2>&1; unlock; }
    write_hdmi_file "$S/name$X" "$(edid_name)"
  fi
  if [ $hpd = 1 ] && [ $dark = 0 ] && { [ $lit = 0 ] || ! online; }; then
    # the GPU must be up and WindowServer on the accelerator (boot, or the bring-up after a wake)
    if busy || [ $(( $(sysctl -n debug.nvaccel_heads_piped 2>/dev/null || echo 0) & (1 << HEAD) )) = 0 ]; then sleep 0.5; continue; fi
    if ! online; then sleep 1; hw_chk=$(sysctl -n debug.phxfb1_hw 2>/dev/null || echo 0); [ $(( ${hw_chk:-0} & hb )) != 0 ] || continue; fi
    # progressive backoff after failed tries: 2s -> 4s -> 8s -> 15s (reset immediately on HPD edge)
    backoff=0
    [ $fails -eq 1 ] && backoff=2
    [ $fails -eq 2 ] && backoff=4
    [ $fails -eq 3 ] && backoff=8
    [ $fails -ge 4 ] && backoff=15
    if [ $fails -ge 1 ] && [ $(( $(date +%s) - lastfail )) -lt $backoff ]; then sleep 1; continue; fi
    say "monitor on the $act port (hw $hw): lighting"; light; say "-> hw $(sysctl -n debug.phxfb1_hw), $(./fb1cfg show)"
    if online; then fails=0; else fails=$(( fails + 1 )); lastfail=$(date +%s); fi
    bs=0; write_hdmi_file "$S/name$X" "$(edid_name)"
  elif [ $hpd = 0 ]; then
    if [ $lit = 1 ] || online; then
      sleep 1; hw_chk=$(sysctl -n debug.phxfb1_hw 2>/dev/null || echo 0); [ $(( ${hw_chk:-0} & hb )) = 0 ] || continue
      say "monitor gone from the $act port (hw $hw)"; ./fb1cfg offline >/dev/null; dark_port
      rm -f $S/state$X $S/name$X; vmax=0; amax=0; bs=0; act="$FIX"; fails=0; linkbad=0
    else
      rm -f $S/state$X $S/name$X; vmax=0; amax=0; bs=0; act="$FIX"; fails=0; linkbad=0
      sleep 2; continue
    fi
  elif [ $lit = 1 ] && [ $dark = 3 ]; then
    say "display sleep: $act port off"; dark_port; linkbad=0
  fi
  if [ $hpd = 0 ] && [ $lit = 0 ]; then sleep 2; else sleep 0.5; fi
done
