#!/bin/bash
# One-command full rollback of WUJIE 14 External Display Suite:
#   - Stops and removes local.hdmid
#   - Restores /Users/Shared/gpu/backup-pre-extdisp/PhxAccel.kext & rebuilds AuxKC
#   - Removes phxfb2=1 / phxfb3=1 from OC_EFI/EFI/OC/config.plist & NVRAM boot-args
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: 请使用 sudo 运行: sudo bash $0" >&2
  exit 1
fi

DST_KEXT="/Library/Extensions/PhxAccel.kext"
BK_DIR="/Users/Shared/gpu/backup-pre-extdisp"
BK_KEXT="${BK_DIR}/PhxAccel.kext"
PLIST_DST="/Library/LaunchDaemons/local.hdmid.plist"
KINST="/Users/Shared/gpu/kinst.sh"
EFI_DEV="/dev/disk0s2"
MNT_DIR="/tmp/oc_efi_extdisp_rb_$$"
PB="/usr/libexec/PlistBuddy"
NVRAM_GUID="7C436110-AB2A-4BBB-A880-FE41995C9F82"
DID_MOUNT=0

cleanup() {
  if [[ "${DID_MOUNT}" -eq 1 ]]; then
    umount "${MNT_DIR}" 2>/dev/null || diskutil unmount "${EFI_DEV}" 2>/dev/null || true
    rmdir "${MNT_DIR}" 2>/dev/null || true
  fi
}
trap cleanup EXIT

echo "[1/3] 停止并移除 local.hdmid..."
mkdir -p /Users/Shared/gpu/hdmi
touch /Users/Shared/gpu/hdmi/off
launchctl bootout system/local.hdmid 2>/dev/null || true
rm -f "${PLIST_DST}"
pkill -f "/Users/Shared/gpu/hdmi/hdmid.sh" 2>/dev/null || true

echo "[2/3] 移除 OC_EFI/EFI/OC/config.plist 中的 phxfb2=1 / phxfb3=1..."
VOL_NAME="$(diskutil info "${EFI_DEV}" | awk -F: '/Volume Name:/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
if [[ "${VOL_NAME}" != "OC_EFI" ]]; then
  echo "ERROR: ${EFI_DEV} 卷标为 '${VOL_NAME}' 而非 'OC_EFI'，已中止！" >&2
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
OC_CFG="${MNT_DIR}/EFI/OC/config.plist"
cp -p "${OC_CFG}" "${MNT_DIR}/EFI/OC/config.plist.bak-rb-$(date +%Y%m%d-%H%M%S)"
CUR_ARGS="$("${PB}" -c "Print :NVRAM:Add:${NVRAM_GUID}:boot-args" "${OC_CFG}" 2>/dev/null || true)"
if [[ -n "${CUR_ARGS}" ]]; then
  NEW_ARGS="$(printf '%s' "${CUR_ARGS}" | /usr/bin/perl -pe 's/(^|\s+)phxfb[23]=\S+//g; s/^\s+//; s/\s+$//; s/\s+/ /g')"
  "${PB}" -c "Set :NVRAM:Add:${NVRAM_GUID}:boot-args '${NEW_ARGS}'" "${OC_CFG}"
  plutil -lint "${OC_CFG}"
  nvram boot-args="${NEW_ARGS}" 2>/dev/null || true
  echo "  [OK] 还原后 boot-args: ${NEW_ARGS}"
fi

echo "[3/3] 还原原版 PhxAccel.kext 并重建 AuxKC..."
if [[ -d "${BK_KEXT}" ]]; then
  rm -rf "${DST_KEXT}"
  ditto "${BK_KEXT}" "${DST_KEXT}"
  chown -R root:wheel "${DST_KEXT}"
  chmod -R u=rwX,go=rX "${DST_KEXT}"
  codesign --verify --strict "${DST_KEXT}"
  "${KINST}"
  echo "  [OK] 已还原 PhxAccel.kext 并重建 AuxKC"
else
  echo "  [WARN] 未找到 ${BK_KEXT}，跳过 kext 还原（去掉 phxfb2/phxfb3 后新 kext 与单屏行为完全一致）"
fi

echo "[OK] 回滚完成，请重启生效。"
