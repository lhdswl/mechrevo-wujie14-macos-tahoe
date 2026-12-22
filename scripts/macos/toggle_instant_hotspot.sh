#!/bin/bash
set -euo pipefail

# Safely toggle iPhone Instant Hotspot boot-args (-btleadvlocalkeys -btleadvirklist -btleadvnodupfilter)
# in OC_EFI (/dev/disk0s2) EFI/OC/config.plist for BTLEAdvFixup 0.9.11 + ForbiddenItlwm 0.7.0-beta.2 on Tahoe 26.7.3.
#
# Usage:
#   sudo bash scripts/macos/toggle_instant_hotspot.sh on    # default
#   sudo bash scripts/macos/toggle_instant_hotspot.sh off

MODE="${1:-on}"
case "${MODE}" in
  on|off) ;;
  -h|--help)
    echo "Usage: sudo bash $0 [on|off]"
    exit 0
    ;;
  *)
    echo "ERROR: 参数仅支持 on 或 off (收到: ${MODE})" >&2
    exit 1
    ;;
esac

if [[ ${EUID} -ne 0 ]]; then
  echo "请使用 sudo 运行: sudo bash $0 ${MODE}" >&2
  exit 1
fi

EFI_DEV="/dev/disk0s2"
MNT_DIR="/tmp/oc_efi_ih_$$"
PB="/usr/libexec/PlistBuddy"
NVRAM_GUID="7C436110-AB2A-4BBB-A880-FE41995C9F82"
DID_MOUNT=0
COMMITTED=0
BAK=""
CFG=""

cleanup() {
  local rc=$?
  if [[ ${COMMITTED} -eq 0 && -n "${BAK}" && -f "${BAK}" && -n "${CFG}" ]]; then
    echo "WARNING: 写入失败，自动恢复 ${CFG}" >&2
    cp -p "${BAK}" "${CFG}" || true
  fi
  if [[ ${DID_MOUNT} -eq 1 && -d "${MNT_DIR}" ]]; then
    diskutil unmount "${MNT_DIR}" >/dev/null 2>&1 || umount "${MNT_DIR}" >/dev/null 2>&1 || true
    rmdir "${MNT_DIR}" 2>/dev/null || true
  fi
  return ${rc}
}
trap cleanup EXIT

VOL_NAME="$(diskutil info "${EFI_DEV}" | awk -F: '/Volume Name:/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
if [[ "${VOL_NAME}" != "OC_EFI" ]]; then
  echo "ERROR: ${EFI_DEV} 卷标为 '${VOL_NAME}'（预期 OC_EFI），已中止！" >&2
  exit 1
fi

ALREADY_MOUNTED="$(diskutil info "${EFI_DEV}" | awk -F: '/Mount Point:/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
if [[ -n "${ALREADY_MOUNTED}" ]]; then
  MNT_DIR="${ALREADY_MOUNTED}"
else
  mkdir -p "${MNT_DIR}"
  mount -t msdos "${EFI_DEV}" "${MNT_DIR}"
  DID_MOUNT=1
fi

OC_DIR="${MNT_DIR}/EFI/OC"
CFG="${OC_DIR}/config.plist"
[[ -f "${CFG}" ]] || { echo "ERROR: 找不到 ${CFG}" >&2; exit 1; }

if [[ "${MODE}" == "on" ]]; then
  BT_PLIST="${OC_DIR}/Kexts/BTLEAdvFixup.kext/Contents/Info.plist"
  [[ -f "${BT_PLIST}" ]] || { echo "ERROR: OC_EFI 未安装 BTLEAdvFixup.kext" >&2; exit 1; }
  BT_VER="$($PB -c 'Print :CFBundleShortVersionString' "${BT_PLIST}" 2>/dev/null || echo '?')"
  if [[ "${BT_VER}" != "0.9.11" ]]; then
    echo "ERROR: OC_EFI 上的 BTLEAdvFixup 版本为 '${BT_VER}'（需要 0.9.11+）" >&2
    exit 1
  fi
fi

TS="$(date +%Y%m%d-%H%M%S)"
BAK="${OC_DIR}/config.plist.bak-ih-${TS}"
cp -p "${CFG}" "${BAK}"
echo "[OK] 已备份 config.plist -> ${BAK}"

CUR_ARGS="$($PB -c "Print :NVRAM:Add:${NVRAM_GUID}:boot-args" "${CFG}")"
echo "[OLD] boot-args: ${CUR_ARGS}"

# Strip existing Instant Hotspot flags first for idempotency
NEW_ARGS="$(printf '%s' "${CUR_ARGS}" | /usr/bin/perl -pe 's/(^|\s+)-btleadv(localkeys|irklist|nodupfilter)\b//g; s/^\s+//; s/\s+$//; s/\s+/ /g')"

if [[ "${MODE}" == "on" ]]; then
  if [[ " ${NEW_ARGS} " != *" -btleadv "* ]]; then
    echo "ERROR: 当前 boot-args 不含 -btleadv，请先启用 AirDrop" >&2
    exit 1
  fi
  NEW_ARGS="${NEW_ARGS} -btleadvnodupfilter -btleadvlocalkeys -btleadvirklist"
fi

# Verify -v is preserved
if [[ " ${NEW_ARGS} " != *" -v "* ]]; then
  echo "ERROR: 安全保护：检测到 boot-args 缺少 -v，已中止" >&2
  exit 1
fi

$PB -c "Set :NVRAM:Add:${NVRAM_GUID}:boot-args '${NEW_ARGS}'" "${CFG}"
plutil -lint "${CFG}"
sync
COMMITTED=1

echo "[NEW] boot-args: ${NEW_ARGS}"
echo ""
if [[ "${MODE}" == "on" ]]; then
  cat <<EOF
✅ 已启用 iPhone Instant Hotspot（个人热点直连）参数，请重启 macOS 生效！
重启后可用下面命令确认 BTLEAdvFixup 补丁生效（均应 > 0）：
  ioreg -l -w0 | grep -E '"BTLEAdv(PatchedPages|LocalKeys|IrkPatches|IrkAdds|NoDupFilter)"'

使用提示：
  1. iPhone 与 Mac 登录同一 Apple ID、开启蓝牙与「个人热点」。
  2. 需在系统设置 → 蓝牙里先将 iPhone 与本机配对一次（让本地钥匙串拿到配对密钥）。
  3. 之后直接在顶部 Wi-Fi 菜单即可看到并一键连接 iPhone 个人热点。

如需关闭这三个参数：
  sudo bash $0 off
如重启异常需在 Ubuntu 恢复：
  sudo mkdir -p /mnt/oc_efi && sudo mount /dev/nvme0n1p2 /mnt/oc_efi
  sudo cp -f /mnt/oc_efi/EFI/OC/$(basename "${BAK}") /mnt/oc_efi/EFI/OC/config.plist && sync
  sudo umount /mnt/oc_efi
EOF
else
  echo "✅ 已关闭 Instant Hotspot 参数（保留 -btleadv 正常 AirDrop），请重启生效。"
fi
