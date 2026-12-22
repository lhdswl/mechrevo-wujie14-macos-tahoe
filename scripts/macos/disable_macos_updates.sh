#!/bin/bash
set -euo pipefail

if [[ ${EUID} -ne 0 ]]; then
  echo "请使用 sudo 运行: sudo bash $0" >&2
  exit 1
fi

PLIST="/Library/Preferences/com.apple.SoftwareUpdate"
COMMERCE="/Library/Preferences/com.apple.commerce"
BAK="/Users/Shared/gpu/backup-softwareupdate-$(date +%Y%m%d-%H%M%S).plist"

if [[ -f "${PLIST}.plist" ]]; then
  mkdir -p /Users/Shared/gpu
  cp -p "${PLIST}.plist" "${BAK}"
  echo "已备份原配置到: ${BAK}"
fi

echo "=== [1/3] 关闭 macOS 自动检查、自动下载、自动安装与快速安全响应 ==="
softwareupdate --schedule off
defaults write "${PLIST}" AutomaticCheckEnabled -bool false
defaults write "${PLIST}" AutomaticDownload -bool false
defaults write "${PLIST}" AutomaticallyInstallMacOSUpdates -bool false
defaults write "${PLIST}" CriticalUpdateInstall -bool false
defaults write "${PLIST}" ConfigDataInstall -bool false
defaults write "${PLIST}" SplatEnabled -bool false
defaults write "${COMMERCE}" AutoUpdateRestartRequired -bool false

echo "=== [2/3] 刷新偏好缓存与 softwareupdated ==="
killall cfprefsd 2>/dev/null || true
launchctl kickstart -k system/com.apple.softwareupdated 2>/dev/null || true

echo "=== [3/3] 验证当前状态 ==="
softwareupdate --schedule
defaults read "${PLIST}" | grep -E "AutomaticCheckEnabled|AutomaticDownload|AutomaticallyInstallMacOSUpdates|CriticalUpdateInstall|ConfigDataInstall|SplatEnabled"

cat <<EOF

✅ macOS 自动系统升级（OTA / 快速安全响应）已全部关闭！
- App Store 正常安装和更新应用不受影响；
- 以后如需重新开启：
  sudo bash $(cd "$(dirname "$0")" && pwd)/enable_macos_updates.sh
EOF
