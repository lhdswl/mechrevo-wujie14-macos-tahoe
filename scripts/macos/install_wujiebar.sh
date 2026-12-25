#!/bin/bash
set -euo pipefail

# Install WujieBar.app (native x86_64 menu-bar control center for WUJIE 14) and update
# /Users/Shared/gpu/phxcppcd.sh with the zero-password /Users/Shared/gpu/ctl/ bridge.
# Takes effect immediately — NO REBOOT REQUIRED!

if [[ $EUID -ne 0 ]]; then
  echo "请使用 sudo 运行: sudo bash $0" >&2
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
APP_SRC="${REPO_ROOT}/apps/WujieBar/WujieBar.app"
DAEMON_SRC="${SCRIPT_DIR}/phxcppcd.sh"
APP_DST="/Applications/WujieBar.app"
G="/Users/Shared/gpu"
CTL="${G}/ctl"
DAEMON_PLIST="/Library/LaunchDaemons/local.phxcppcd.plist"
TARGET_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console 2>/dev/null || id -un 501 2>/dev/null || echo root)}"
TARGET_HOME="$(dscl . -read "/Users/${TARGET_USER}" NFSHomeDirectory | awk '{print $2}')"
TARGET_UID="$(id -u "$TARGET_USER")"
AGENT_DST="${TARGET_HOME}/Library/LaunchAgents/com.wujie14.wujiebar.plist"

if [[ ! -d "$APP_SRC" || ! -f "${APP_SRC}/Contents/MacOS/WujieBar" ]]; then
  echo "ERROR: 找不到编译好的应用: ${APP_SRC}" >&2
  exit 1
fi
if [[ ! -f "$DAEMON_SRC" ]]; then
  echo "ERROR: 找不到守护脚本: ${DAEMON_SRC}" >&2
  exit 1
fi

# Step 1: Quit any existing WujieBar instance
pkill -x WujieBar 2>/dev/null || true

# Step 2: Install updated phxcppcd.sh + /Users/Shared/gpu/ctl/ and reload local.phxcppcd (no reboot!)
mkdir -p "$CTL"
chmod 777 "$CTL"
cp -p "$DAEMON_SRC" "${G}/phxcppcd.sh"
chmod 755 "${G}/phxcppcd.sh"
xattr -cr "${G}/phxcppcd.sh" 2>/dev/null || true
if [[ -f "${SCRIPT_DIR}/verify_native_metal_release.sh" ]]; then
  cp -p "${SCRIPT_DIR}/verify_native_metal_release.sh" "${G}/verify_native_metal_release.sh"
  chmod 755 "${G}/verify_native_metal_release.sh"
  xattr -cr "${G}/verify_native_metal_release.sh" 2>/dev/null || true
fi

if [[ -f "$DAEMON_PLIST" ]]; then
  launchctl bootout system/local.phxcppcd 2>/dev/null || true
  pkill -f '/Users/Shared/gpu/phxcppcd.sh' 2>/dev/null || true
  sleep 1
  launchctl bootstrap system "$DAEMON_PLIST" 2>/dev/null || launchctl load -w "$DAEMON_PLIST" 2>/dev/null || true
  echo "[OK] 已热更新并重启免密控制服务 local.phxcppcd（监听 ${CTL}）"
else
  echo "[WARN] 未检测到 ${DAEMON_PLIST}，请确认已安装 PhxCPPC。"
fi

# Step 3: Install /Applications/WujieBar.app
rm -rf "$APP_DST"
cp -R "$APP_SRC" "$APP_DST"
xattr -cr "$APP_DST" 2>/dev/null || true
codesign --force --sign - "$APP_DST" >/dev/null 2>&1
codesign --verify --strict "$APP_DST"
touch "$APP_DST"
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$APP_DST" 2>/dev/null || true
echo "[OK] 已安装并签名 ${APP_DST}"

# Step 4: Install per-user LaunchAgent so WujieBar starts automatically at login
mkdir -p "${TARGET_HOME}/Library/LaunchAgents"
cat > "$AGENT_DST" <<'PLISTEOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.wujie14.wujiebar</string>
	<key>ProgramArguments</key>
	<array>
		<string>/Applications/WujieBar.app/Contents/MacOS/WujieBar</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<false/>
</dict>
</plist>
PLISTEOF
chown "${TARGET_USER}:staff" "$AGENT_DST"
chmod 644 "$AGENT_DST"
plutil -lint "$AGENT_DST" >/dev/null
echo "[OK] 已启用开机自启 -> ${AGENT_DST}"

# Step 5: Launch WujieBar.app immediately inside the user's GUI session
sudo -u "$TARGET_USER" open -a "$APP_DST" 2>/dev/null || launchctl asuser "$TARGET_UID" open -a "$APP_DST" 2>/dev/null || true
sleep 1
if pgrep -x WujieBar >/dev/null 2>&1; then
  echo "[OK] WujieBar 已在顶部菜单栏启动！（PID $(pgrep -x WujieBar)）"
else
  echo "[INFO] 请手动双击或运行: open -a /Applications/WujieBar.app"
fi

echo ""
echo "[OK] 安装完成（无需重启）！现在可以直接点击屏幕右上角顶部菜单栏的功耗图标体验一键查看与免密切换。"
