#!/bin/bash
set -euo pipefail

if [[ ${EUID} -ne 0 ]]; then
  echo "请使用 sudo 运行: sudo bash $0" >&2
  exit 1
fi

PLIST="/Library/Preferences/com.apple.SoftwareUpdate"
COMMERCE="/Library/Preferences/com.apple.commerce"

echo "=== 恢复 macOS 软件更新检查（默认不自动安装） ==="
softwareupdate --schedule on
defaults write "${PLIST}" AutomaticCheckEnabled -bool true
defaults write "${PLIST}" AutomaticDownload -bool false
defaults write "${PLIST}" AutomaticallyInstallMacOSUpdates -bool false
defaults write "${PLIST}" CriticalUpdateInstall -bool true
defaults write "${PLIST}" ConfigDataInstall -bool true
defaults write "${PLIST}" SplatEnabled -bool true
defaults write "${COMMERCE}" AutoUpdateRestartRequired -bool false

killall cfprefsd 2>/dev/null || true
launchctl kickstart -k system/com.apple.softwareupdated 2>/dev/null || true

softwareupdate --schedule
echo "✅ 已恢复检查更新（仍保持自动下载/自动安装关闭，OTA 升级前记得先跑 rollback_airdrop.sh）。"
