#!/bin/bash
# ninpiahdmid.sh — Clean-room 4-head external display hotplug daemon (0.0% idle CPU, <10ms SIGTERM).
#
# Manages Head 1 (HDMI 2.0 + SCDC), Head 2 (USB-C DP #1), and Head 3 (USB-C DP #2).
# Kill-switch / S0i3 pause file: /Users/Shared/ninpia/display/off
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors

set -u

BASE="/Users/Shared/ninpia"
BIN="${BASE}/bin"
DISP="${BASE}/display"
RUN_DIR="${BASE}/.run"
LOCK_DIR="${RUN_DIR}/hdmid.lock"
LOG="/var/log/ninpiahdmid.log"

mkdir -p "${RUN_DIR}" "${DISP}"
if [ -z "${1:-}" ] && [ "$(stat -f %z "${LOG}" 2>/dev/null || echo 0)" -gt 1048576 ]; then
    mv -f "${LOG}" "${LOG}.old" 2>/dev/null || true
fi
exec >> "${LOG}" 2>&1

FIX="hdmi"; HEAD=1; DP_PORT=2; X=""; TAG="[hdmi] "; HB=1; LB=8
CHILD_PIDS=""
if [ "${1:-}" = "dp" ]; then
    FIX="dp"; HEAD=2; DP_PORT=2; X="-dp"; TAG="[dp1] "; HB=2; LB=16
elif [ "${1:-}" = "dp2" ]; then
    FIX="dp2"; HEAD=3; DP_PORT=3; X="-dp2"; TAG="[dp2] "; HB=4; LB=32
else
    # Clean any stale hdmid.lock left behind by a prior crash/reboot before spawning watchers
    if [ -d "${LOCK_DIR}" ]; then
        stale_pid=""
        [ -f "${LOCK_DIR}/pid" ] && read -r stale_pid < "${LOCK_DIR}/pid" 2>/dev/null || stale_pid=""
        if ! [[ "${stale_pid}" =~ ^[0-9]+$ ]] || ! kill -0 "${stale_pid}" 2>/dev/null; then
            rm -rf "${LOCK_DIR}" 2>/dev/null || true
        fi
    fi
    # Wait for all external heads (Head 1..3) to register before spawning dp/dp2 watchers
    hw=0
    for i in $(seq 1 120); do
        hw="$(sysctl -n debug.ninpia_fb1_hw 2>/dev/null || echo -1)"
        if [ -n "${hw}" ] && [ "${hw}" -ge 0 ]; then
            if [ $(( hw & 2176 )) -eq 2176 ] || [ "$i" -ge 10 ]; then
                break
            fi
        fi
        sleep 1
    done
    pkill -f "ninpiahdmid.sh dp" 2>/dev/null || true
    if [ $(( ${hw:-0} & 128 )) -ne 0 ]; then
        "$0" dp & CHILD_PIDS="${CHILD_PIDS} $!"
    fi
    if [ $(( ${hw:-0} & 2048 )) -ne 0 ]; then
        "$0" dp2 & CHILD_PIDS="${CHILD_PIDS} $!"
    fi
fi
export FB_HEAD="${HEAD}" DP_PORT="${DP_PORT}"

is_dp() { [ "${FIX}" = "dp" ] || [ "${FIX}" = "dp2" ]; }
say() { echo "$(date '+%F %T') ${TAG}$*"; }

HELD_LOCK=0
SLEEP_PID=""
EXITING=0

lock() {
    local i=0 owner=""
    until mkdir "${LOCK_DIR}" 2>/dev/null; do
        [ "${EXITING}" -eq 1 ] && return 1
        if [ -f "${LOCK_DIR}/pid" ]; then
            read -r owner < "${LOCK_DIR}/pid" 2>/dev/null || owner=""
            if [[ "${owner}" =~ ^[0-9]+$ ]] && ! kill -0 "${owner}" 2>/dev/null; then
                rm -rf "${LOCK_DIR}" 2>/dev/null || true
                continue
            fi
        elif [ "$i" -ge 10 ]; then
            rm -rf "${LOCK_DIR}" 2>/dev/null || true
            i=0
            continue
        fi
        i=$((i + 1))
        [ "$i" -gt 300 ] && { rm -rf "${LOCK_DIR}" 2>/dev/null || true; i=0; }
        sleep 0.1
    done
    printf '%s\n' "$$" > "${LOCK_DIR}/pid" 2>/dev/null || true
    HELD_LOCK=1
}
unlock() {
    if [ "${HELD_LOCK}" -eq 1 ]; then
        rm -rf "${LOCK_DIR}" 2>/dev/null || true
        HELD_LOCK=0
    fi
}
sleep_int() {
    [ "${EXITING}" -eq 1 ] && return 0
    sleep "$1" &
    SLEEP_PID=$!
    wait "${SLEEP_PID}" 2>/dev/null || true
    SLEEP_PID=""
}
wait_idle_port() {
    local mask="$1"
    [ "${EXITING}" -eq 1 ] && return 0
    if [ -x "${BIN}/ninpiahdmid_wait" ]; then
        "${BIN}/ninpiahdmid_wait" "${HEAD}" "${mask}" "${DISP}/off" 2500 &
        SLEEP_PID=$!
        wait "${SLEEP_PID}" 2>/dev/null || true
        SLEEP_PID=""
    else
        sleep_int 3
    fi
}
cleanup() {
    EXITING=1
    [ -n "${SLEEP_PID}" ] && kill "${SLEEP_PID}" 2>/dev/null || true
    unlock
    for cp in ${CHILD_PIDS}; do kill "${cp}" 2>/dev/null || true; done
}
on_term() { cleanup; exit 0; }
trap cleanup EXIT
trap on_term INT TERM

online_hw() { "${BIN}/ninpiafbcfg" show 2>/dev/null | grep -q '^online 1'; }

E="${RUN_DIR}/hdmid-edid${X}.bin"
PD="${RUN_DIR}/hdmid-plans${X}"
CACHED_ONLINE=0
LAST_MODE_SIG=""
online_hw && CACHED_ONLINE=1

mode_sig() {
    local ed_ck="" md_txt=""
    [ -f "$E" ] && ed_ck="$(cksum "$E" 2>/dev/null | awk '{print $1":"$2}')"
    [ -f "$PD/mode.txt" ] && read -r md_txt < "$PD/mode.txt" 2>/dev/null || md_txt=""
    printf '%s|%s' "${ed_ck}" "${md_txt}"
}

light1() {
    local sig=""
    if is_dp; then
        PIPE="${HEAD}" DP_PORT="${DP_PORT}" "${DISP}/ninpia_dp_on.sh" "$E" "$PD" $(cat "${DISP}/mode${X}" 2>/dev/null || true) || return 1
        sig="$(mode_sig)"
        if [ "${CACHED_ONLINE}" -eq 0 ] || [ "${sig}" != "${LAST_MODE_SIG}" ] || ! online_hw; then
            if ! "${BIN}/ninpiafbcfg" online "$E" mode $(cat "$PD/mode.txt"); then
                PIPE="${HEAD}" DP_PORT="${DP_PORT}" "${DISP}/ninpia_dp_off.sh" >/dev/null 2>&1 || true
                CACHED_ONLINE=0; LAST_MODE_SIG=""
                return 1
            fi
            CACHED_ONLINE=1; LAST_MODE_SIG="${sig}"
        fi
        return 0
    fi

    rm -f "$E"
    for _ in 1 2 3; do
        "${BIN}/ninpiaddc" edid "$E" >/dev/null 2>&1 && [ "$(stat -f %z "$E" 2>/dev/null || echo 0)" -ge 128 ] && break
        sleep 1
    done
    [ -f "$E" ] && [ "$(stat -f %z "$E" 2>/dev/null || echo 0)" -ge 128 ] || { say "HDMI EDID read failed"; return 1; }

    rm -rf "$PD"
    EXTRA_ARG=""; [ -e "${DISP}/no-hdmi20" ] && EXTRA_ARG="--maxclk 340000"
    if /usr/bin/python3 "${DISP}/ninpiamode.py" "$E" "$PD" $(cat "${DISP}/mode" 2>/dev/null || true) ${EXTRA_ARG}; then
        PCLK="$(awk '{print $3}' "$PD/mode.txt" 2>/dev/null || echo 0)"
        if ! PLANS="$PD" "${DISP}/ninpia_hdmi_on.sh"; then
            if [ "${PCLK:-0}" -gt 340000 ] && [ ! -e "${DISP}/no-hdmi20" ]; then
                say "HDMI 2.0 (${PCLK} kHz) failed, falling back <=340MHz"
                rm -rf "$PD"
                /usr/bin/python3 "${DISP}/ninpiamode.py" "$E" "$PD" $(cat "${DISP}/mode" 2>/dev/null || true) --maxclk 340000 || return 1
                PLANS="$PD" "${DISP}/ninpia_hdmi_on.sh" || return 1
            else
                return 1
            fi
        fi
        sig="$(mode_sig)"
        if [ "${CACHED_ONLINE}" -eq 0 ] || [ "${sig}" != "${LAST_MODE_SIG}" ] || ! online_hw; then
            if ! "${BIN}/ninpiafbcfg" online "$E" mode $(cat "$PD/mode.txt"); then
                "${DISP}/ninpia_hdmi_off.sh" >/dev/null 2>&1 || true
                CACHED_ONLINE=0; LAST_MODE_SIG=""
                return 1
            fi
            CACHED_ONLINE=1; LAST_MODE_SIG="${sig}"
        fi
    else
        "${DISP}/ninpia_hdmi_on.sh" || return 1
        if [ "${CACHED_ONLINE}" -eq 0 ] || [ "${LAST_MODE_SIG}" != "1440p" ] || ! online_hw; then
            "${BIN}/ninpiafbcfg" online "$E" 1440p || { "${DISP}/ninpia_hdmi_off.sh" >/dev/null 2>&1 || true; CACHED_ONLINE=0; LAST_MODE_SIG=""; return 1; }
            CACHED_ONLINE=1; LAST_MODE_SIG="1440p"
        fi
    fi
}

light() { lock || return 1; light1; local r=$?; unlock; return $r; }
dark_port() { lock || return 1; if is_dp; then PIPE="${HEAD}" DP_PORT="${DP_PORT}" "${DISP}/ninpia_dp_off.sh"; else "${DISP}/ninpia_hdmi_off.sh"; fi; unlock; }

say "ninpiahdmid started (port=${FIX}, head=${HEAD})"
dark=0; n=0; fails=0; lastfail=0; linkbad=0; prev_hpd=0

while [ "${EXITING}" -eq 0 ]; do
    if [ -e "${DISP}/off" ]; then sleep_int 2; continue; fi
    hw="$(sysctl -n "debug.ninpia_fb${HEAD}_hw" 2>/dev/null || echo -1)"
    pw="$(sysctl -n "debug.ninpia_fb${HEAD}_power" 2>/dev/null || echo 1)"
    if [ -z "${hw}" ] || [ "${hw}" -lt 0 ]; then sleep_int 2; continue; fi

    hpd=$(( (hw & HB) != 0 ))
    lit=$(( (hw & LB) != 0 ))
    if [ "${hpd}" -eq 1 ] && [ "${prev_hpd}" -eq 0 ]; then fails=0; fi
    prev_hpd="${hpd}"
    [ "${pw}" = "0" ] && dark=$((dark + 1)) || dark=0
    n=$((n + 1))

    # Periodic DP lane-status & HDMI 2.0 SCDC link-drop self-heal every ~6s
    if [ "${hpd}" -eq 1 ] && [ "${lit}" -eq 1 ] && [ "${dark}" -eq 0 ] && [ $((n % 12)) -eq 1 ]; then
        if is_dp; then
            lock
            ls_out="$("${BIN}/ninpiadmub" aux rd 0x202 3 2>/dev/null | tail -1 || true)"
            unlock
            set -- $ls_out
            if [ $# -eq 3 ] && [ "${#1}" -eq 2 ] && [[ "$3" =~ ^[0-9a-fA-F]{2}$ ]]; then
                if [ "$1" = "77" ] && [ $(( 0x$3 & 1 )) -eq 1 ]; then linkbad=0; else linkbad=$((linkbad + 1)); fi
                if [ "${linkbad}" -ge 2 ]; then
                    say "DP link lost (${ls_out}): re-lighting"; linkbad=0
                    "${BIN}/ninpiafbcfg" offline >/dev/null 2>&1 || true; CACHED_ONLINE=0; LAST_MODE_SIG=""; dark_port; sleep 1; light
                fi
            fi
        elif [ -f "${PD}/scdc.txt" ] && [ "$(tr -dc '0-9' < "${PD}/scdc.txt" 2>/dev/null || echo 0)" = "3" ]; then
            lock
            sc_out="$("${BIN}/ninpiaddc" rd 0x54 0x20 2 2>/dev/null | tail -1 || true)"
            unlock
            set -- $sc_out
            if [ $# -ge 2 ] && [[ "$1" =~ ^[0-9a-fA-F]{2}$ ]] && [[ "$2" =~ ^[0-9a-fA-F]{2}$ ]]; then
                if [ $(( 0x$1 & 3 )) -eq 3 ] && [ $(( 0x$2 & 1 )) -eq 1 ]; then
                    linkbad=0
                else
                    linkbad=$((linkbad + 1))
                    if [ "${linkbad}" -eq 1 ]; then
                        say "HDMI 2.0 SCDC dropped (${sc_out}): re-enabling scrambling"
                        lock
                        "${BIN}/ninpiaddc" wr 0x54 0x02 0x01 >/dev/null 2>&1 || true
                        "${BIN}/ninpiaddc" wr 0x54 0x20 0x03 >/dev/null 2>&1 || true
                        unlock
                    elif [ "${linkbad}" -ge 2 ]; then
                        say "HDMI 2.0 SCDC lost (${sc_out}): re-lighting"; linkbad=0
                        "${BIN}/ninpiafbcfg" offline >/dev/null 2>&1 || true; CACHED_ONLINE=0; LAST_MODE_SIG=""; dark_port; sleep 1; light
                    fi
                fi
            fi
        fi
    fi

    if [ "${hpd}" -eq 1 ] && [ "${dark}" -eq 0 ] && { [ "${lit}" -eq 0 ] || [ "${CACHED_ONLINE}" -eq 0 ]; }; then
        if [ -e /var/db/ninpiaboot.pending ] || [ "$(sysctl -n debug.ninpia_disp_iop_ok 2>/dev/null || echo 0)" -le 0 ]; then
            sleep_int 0.5; continue
        fi
        backoff=0
        [ "${fails}" -eq 1 ] && backoff=2
        [ "${fails}" -eq 2 ] && backoff=4
        [ "${fails}" -eq 3 ] && backoff=8
        [ "${fails}" -ge 4 ] && backoff=15
        if [ "${fails}" -ge 1 ] && [ $(( $(date +%s) - lastfail )) -lt "${backoff}" ]; then
            sleep_int 1; continue
        fi
        say "monitor attached (hw=${hw}): lighting ${FIX}"
        if light && online_hw; then
            CACHED_ONLINE=1
            fails=0
        else
            fails=$((fails + 1)); lastfail="$(date +%s)"
        fi
    elif [ "${hpd}" -eq 0 ]; then
        if [ "${lit}" -eq 1 ] || [ "${CACHED_ONLINE}" -eq 1 ]; then
            sleep_int 1
            hw_chk="$(sysctl -n "debug.ninpia_fb${HEAD}_hw" 2>/dev/null || echo 0)"
            [ $(( ${hw_chk:-0} & HB )) -eq 0 ] || continue
            say "monitor unplugged (hw=${hw}): turning ${FIX} off"
            "${BIN}/ninpiafbcfg" offline >/dev/null 2>&1 || true
            CACHED_ONLINE=0; LAST_MODE_SIG=""
            dark_port
            fails=0; linkbad=0
        else
            fails=0; linkbad=0
            wait_idle_port $(( HB | LB ))
            continue
        fi
    elif [ "${lit}" -eq 1 ] && [ "${dark}" -eq 3 ]; then
        say "display sleep: turning ${FIX} off"
        dark_port; linkbad=0
    fi

    if [ "${hpd}" -eq 0 ] && [ "${lit}" -eq 0 ]; then sleep_int 3; else sleep_int 1; fi
done
