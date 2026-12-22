#!/bin/bash
# fix_bluetooth.sh — Recover Intel AX200 Bluetooth stuck in State: Off (Default power state : 0)
# after a bluetoothd crash / toggle race on macOS Tahoe 26.7.3 (no reboot required).
set -euo pipefail

if [[ ${EUID} -ne 0 ]]; then
    echo "请使用 sudo 运行: sudo bash $0" >&2
    exit 1
fi

bt_state() {
    system_profiler SPBluetoothDataType 2>/dev/null | awk -F': ' '/^[[:space:]]*State:/{print $2; exit}'
}

bt_addr() {
    system_profiler SPBluetoothDataType 2>/dev/null | awk -F': ' '/^[[:space:]]*Address:/{print $2; exit}'
}

wait_bt_on() {
    local tries="${1:-12}"
    for _ in $(seq 1 "$tries"); do
        if [[ "$(bt_state)" == "On" ]]; then
            return 0
        fi
        sleep 1
    done
    return 1
}

echo "=== [1/4] 检查当前蓝牙状态与 root 偏好设置 ==="
echo "当前状态: State=$(bt_state || echo unknown), Address=$(bt_addr || echo unknown)"

FOUND_PREFS=()
while IFS= read -r -d '' f; do
    FOUND_PREFS+=("$f")
done < <(find /var/root/Library/Preferences /Library/Preferences /var/db -maxdepth 3 -iname '*bluetooth*' -name '*.plist' -print0 2>/dev/null || true)

if [[ ${#FOUND_PREFS[@]} -gt 0 ]]; then
    echo "发现蓝牙 plist："
    for p in "${FOUND_PREFS[@]}"; do
        echo "  - $p"
        PL_TXT="$(plutil -p "$p" 2>/dev/null || true)"
        grep -iE 'defaultPoweredState|ControllerPowerState|PowerState' <<< "$PL_TXT" | sed 's/^/      /' || true
    done
fi

echo "=== [2/4] 尝试通过 IOBluetooth API 直接打开蓝牙 ==="
/usr/bin/python3 - <<'PYEOF' || true
import ctypes
bt = ctypes.CDLL("/System/Library/Frameworks/IOBluetooth.framework/IOBluetooth")
bt.IOBluetoothPreferenceGetControllerPowerState.restype = ctypes.c_int
bt.IOBluetoothPreferenceSetControllerPowerState.argtypes = [ctypes.c_int]
print("IOBluetooth before:", bt.IOBluetoothPreferenceGetControllerPowerState())
bt.IOBluetoothPreferenceSetControllerPowerState(1)
PYEOF

if wait_bt_on 4; then
    echo "  已直接拉起蓝牙！"
else
    echo "=== [3/4] 修正 defaultPoweredState=1 并干净重启 bluetoothd ==="
    TS="$(date +%Y%m%d-%H%M%S)"
    UPDATED=0
    BAK_DIR="/Users/Shared/gpu/backup-bt-prefs-${TS}"
    for p in "${FOUND_PREFS[@]}"; do
        PL_TXT="$(plutil -p "$p" 2>/dev/null || true)"
        if grep -qE '^[[:space:]]*"defaultPoweredState"[[:space:]]*=>' <<< "$PL_TXT"; then
            mkdir -p "$BAK_DIR"
            cp -p "$p" "${BAK_DIR}/$(basename "$p")" 2>/dev/null || true
            if HOME=/var/root defaults write "$p" defaultPoweredState -int 1 2>/dev/null; then
                echo "  已更新 defaultPoweredState=1: $p"
                UPDATED=1
            fi
        fi
        if grep -qE '^[[:space:]]*"ControllerPowerState"[[:space:]]*=>' <<< "$PL_TXT"; then
            mkdir -p "$BAK_DIR"
            cp -p "$p" "${BAK_DIR}/$(basename "$p")" 2>/dev/null || true
            if HOME=/var/root defaults write "$p" ControllerPowerState -int 1 2>/dev/null; then
                echo "  已更新 ControllerPowerState=1: $p"
                UPDATED=1
            fi
        fi
    done

    # Also check root user defaults domains managed via cfprefsd (with HOME=/var/root!)
    for dom in com.apple.Bluetooth com.apple.bluetoothd com.apple.MobileBluetooth com.apple.MobileBluetooth.SystemSettings com.apple.MobileBluetooth.services; do
        if HOME=/var/root defaults read "$dom" defaultPoweredState >/dev/null 2>&1; then
            HOME=/var/root defaults write "$dom" defaultPoweredState -int 1 2>/dev/null && {
                echo "  已通过 defaults 更新 root 域 $dom defaultPoweredState=1"
                UPDATED=1
            } || true
        fi
        if HOME=/var/root defaults -currentHost read "$dom" defaultPoweredState >/dev/null 2>&1; then
            HOME=/var/root defaults -currentHost write "$dom" defaultPoweredState -int 1 2>/dev/null && {
                echo "  已通过 defaults -currentHost 更新 root 域 $dom defaultPoweredState=1"
                UPDATED=1
            } || true
        fi
    done

    if [[ "$UPDATED" -eq 0 ]]; then
        echo "  未在已知 plist 看到 defaultPoweredState，写入 root 域 defaultPoweredState=1"
        HOME=/var/root defaults write com.apple.Bluetooth defaultPoweredState -int 1 || true
        HOME=/var/root defaults write com.apple.MobileBluetooth.SystemSettings defaultPoweredState -int 1 || true
    fi

    # Restart bluetoothd cleanly so launchd respawns it with defaultPoweredState=1
    pkill -x bluetoothd 2>/dev/null || true
    sleep 3

    # Also nudge IOBluetoothPreferenceSetControllerPowerState(1) once bluetoothd is up
    /usr/bin/python3 - <<'PYEOF' || true
import ctypes
bt = ctypes.CDLL("/System/Library/Frameworks/IOBluetooth.framework/IOBluetooth")
bt.IOBluetoothPreferenceSetControllerPowerState.argtypes = [ctypes.c_int]
bt.IOBluetoothPreferenceSetControllerPowerState(1)
PYEOF

    wait_bt_on 10 || true
fi

echo "=== [4/4] 刷新卡住的系统设置蓝牙面板并验证最终状态 ==="
pkill -x Bluetooth 2>/dev/null || true
sleep 1

FINAL_STATE="$(bt_state || echo unknown)"
FINAL_ADDR="$(bt_addr || echo unknown)"
echo "最终状态: State=${FINAL_STATE}, Address=${FINAL_ADDR}"
system_profiler SPBluetoothDataType 2>/dev/null | head -n 16

if [[ "${FINAL_STATE}" == "On" && "${FINAL_ADDR}" != "NULL" && -n "${FINAL_ADDR}" ]]; then
    echo ""
    echo "✅ 蓝牙已恢复正常开启！（无需重启）"
else
    echo ""
    echo "⚠️ 蓝牙仍未变为 On，请把上面输出贴给我，我继续定位 root 下的真实键位或用 CBController 拉起。" >&2
    exit 1
fi
