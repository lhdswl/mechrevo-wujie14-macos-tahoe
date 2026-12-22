#!/bin/bash
# Install WUJIE 14 External Display Suite (HDMI + USB-C DP Alt Mode, 3-head: panel + HDMI + USB-C DP):
#   1. Multi-head PhxAccel.kext (head 0 = panel w/ HiDPI DSCL0 + 120Hz/60Hz + DCN 3.1.4 Zero-Copy + VCN Info.plist,
#      head 1 = HDMI @ VRAM +0x6000000 via phxfb2=1, head 2 = USB-C DP @ VRAM +0xA000000 via phxfb3=1)
#   2. Rebuild AuxiliaryKernelExtensions.kc via /Users/Shared/gpu/kinst.sh
#   3. Add phxfb2=1 phxfb3=1 to OC_EFI/EFI/OC/config.plist (keeping -v and phxdebug=1, strict backup first)
#   4. Install /Users/Shared/gpu/hdmi/ tools (dmubboot, ddcbb, fb1cfg, hdmimode.py, plans, WUJIE 14 dcn_3_1_4_dmcub.bin & vbios.bin)
#      and root LaunchDaemon local.hdmid (pause anytime with: touch /Users/Shared/gpu/hdmi/off)
#
# Strict safety: ONLY touches OC_EFI (disk0s2), /Library/Extensions/PhxAccel.kext, /Users/Shared/gpu/hdmi, /Library/LaunchDaemons/local.hdmid.plist.
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  echo "ERROR: 请使用 sudo 运行: sudo bash $0" >&2
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_KEXT="${SCRIPT_DIR}/build-out/ext-display/PhxAccel.kext"
SRC_HDMI="${SCRIPT_DIR}/ext-display"
DST_KEXT="/Library/Extensions/PhxAccel.kext"
DST_HDMI="/Users/Shared/gpu/hdmi"
PLIST_DST="/Library/LaunchDaemons/local.hdmid.plist"
BK_DIR="/Users/Shared/gpu/backup-pre-extdisp"
BK_KEXT="${BK_DIR}/PhxAccel.kext"
KINST="/Users/Shared/gpu/kinst.sh"
EFI_DEV="/dev/disk0s2"
MNT_DIR="/tmp/oc_efi_extdisp_$$"
PB="/usr/libexec/PlistBuddy"
NVRAM_GUID="7C436110-AB2A-4BBB-A880-FE41995C9F82"
TS="$(date +%Y%m%d-%H%M%S)"
DID_MOUNT=0
KEXT_SWAPPED=0
CFG_SWAPPED=0
COMMITTED=0
OC_CFG=""
OC_BAK=""

cleanup_and_rollback() {
  local rc=$?
  if [[ "${COMMITTED}" -eq 0 ]]; then
    if [[ "${CFG_SWAPPED}" -eq 1 && -n "${OC_BAK}" && -f "${OC_BAK}" && -n "${OC_CFG}" ]]; then
      echo "WARNING: 安装中断，正在自动还原 config.plist..." >&2
      cp -p "${OC_BAK}" "${OC_CFG}" || true
    fi
    if [[ "${KEXT_SWAPPED}" -eq 1 && -d "${BK_KEXT}" ]]; then
      echo "WARNING: 安装中断，正在自动还原原版 PhxAccel.kext..." >&2
      rm -rf "${DST_KEXT}"
      ditto "${BK_KEXT}" "${DST_KEXT}"
      chown -R root:wheel "${DST_KEXT}"
    fi
  fi
  if [[ "${DID_MOUNT}" -eq 1 ]]; then
    umount "${MNT_DIR}" 2>/dev/null || diskutil unmount "${EFI_DEV}" 2>/dev/null || true
    rmdir "${MNT_DIR}" 2>/dev/null || true
  fi
  exit "${rc}"
}
trap cleanup_and_rollback EXIT

echo "[1/7] 校验本地产物（PhxAccel.kext + HDMI/DP 工具 + 固件）..."
[[ -d "${SRC_KEXT}" ]] || { echo "ERROR: 找不到 ${SRC_KEXT}" >&2; exit 1; }
[[ -x "${KINST}" ]] || { echo "ERROR: 找不到 ${KINST}" >&2; exit 1; }
for f in dmubboot ddcbb fb1cfg hdmi-on.sh hdmi-off.sh dp-on.sh dp-off.sh streams.sh hdmid.sh hdmimode.py local.hdmid.plist dcn_3_1_4_dmcub.bin vbios.bin; do
  [[ -f "${SRC_HDMI}/${f}" ]] || { echo "ERROR: 缺少 ${SRC_HDMI}/${f}" >&2; exit 1; }
done
codesign --verify --strict "${SRC_KEXT}"
grep -F "15bf1002" "${SRC_KEXT}/Contents/Info.plist" >/dev/null
grep -F "PhxVADriver" "${SRC_KEXT}/Contents/Info.plist" >/dev/null
grep -F "IOGVAHEVCEncode" "${SRC_KEXT}/Contents/Info.plist" >/dev/null
grep -F "IOGVAVP9Decode" "${SRC_KEXT}/Contents/Info.plist" >/dev/null
nm "${SRC_KEXT}/Contents/MacOS/PhxAccel" | grep -F "sysctl__debug_phxfb_zerocopy" >/dev/null
nm "${SRC_KEXT}/Contents/MacOS/PhxAccel" | grep -F "sysctl__debug_phxfb1_hw" >/dev/null
nm "${SRC_KEXT}/Contents/MacOS/PhxAccel" | grep -F "sysctl__debug_phxfb1_config" >/dev/null
nm "${SRC_KEXT}/Contents/MacOS/PhxAccel" | grep -F "sysctl__debug_phxfb2_config" >/dev/null
nm "${SRC_KEXT}/Contents/MacOS/PhxAccel" | grep -F "sysctl__debug_phx_hevc_boardid" >/dev/null
echo "  [OK] PhxAccel.kext（三屏 + 零拷贝 + HiDPI/120Hz + VCN 全键）校验通过"

echo "[2/7] 校验并挂载 OC_EFI (${EFI_DEV})..."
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
[[ -f "${OC_CFG}" ]] || { echo "ERROR: 找不到 ${OC_CFG}" >&2; exit 1; }

echo "[3/7] 备份当前 PhxAccel.kext 与 OC_EFI/EFI/OC/config.plist..."
mkdir -p "${BK_DIR}"
if [[ ! -d "${BK_KEXT}" && -d "${DST_KEXT}" ]]; then
  ditto "${DST_KEXT}" "${BK_KEXT}"
  echo "  [OK] 已保存首次基线 PhxAccel.kext -> ${BK_KEXT}"
else
  echo "  [INFO] 保留已有基线 ${BK_KEXT}"
fi
OC_BAK="${MNT_DIR}/EFI/OC/config.plist.bak-${TS}"
cp -p "${OC_CFG}" "${OC_BAK}"
cp -p "${OC_CFG}" "${BK_DIR}/config.plist.bak-${TS}"
echo "  [OK] 已备份 config.plist -> ${OC_BAK} & ${BK_DIR}/config.plist.bak-${TS}"

echo "[4/7] 安装多头 PhxAccel.kext 并重建 AuxiliaryKernelExtensions.kc..."
rm -rf "${DST_KEXT}"
ditto "${SRC_KEXT}" "${DST_KEXT}"
chown -R root:wheel "${DST_KEXT}"
chmod -R u=rwX,go=rX "${DST_KEXT}"
codesign --verify --strict "${DST_KEXT}"
KEXT_SWAPPED=1
"${KINST}"
echo "  [OK] AuxKC 重建与校验通过"

echo "[5/7] 更新 OC_EFI/EFI/OC/config.plist boot-args（添加 phxfb2=1 phxfb3=1，保留 -v 与 phxdebug=1）..."
CUR_ARGS="$("${PB}" -c "Print :NVRAM:Add:${NVRAM_GUID}:boot-args" "${OC_CFG}" 2>/dev/null || true)"
[[ -n "${CUR_ARGS}" ]] || { echo "ERROR: 无法读取 config.plist boot-args！" >&2; exit 1; }
NEW_ARGS="$(printf '%s' "${CUR_ARGS}" | /usr/bin/perl -pe 's/(^|\s+)phxfb[23]=\S+//g; s/^\s+//; s/\s+$//; s/\s+/ /g')"
[[ " ${NEW_ARGS} " == *" -v "* ]] || NEW_ARGS="-v ${NEW_ARGS}"
[[ " ${NEW_ARGS} " == *" phxdebug=1 "* ]] || NEW_ARGS="${NEW_ARGS} phxdebug=1"
NEW_ARGS="${NEW_ARGS} phxfb2=1 phxfb3=1"
"${PB}" -c "Set :NVRAM:Add:${NVRAM_GUID}:boot-args '${NEW_ARGS}'" "${OC_CFG}"
CFG_SWAPPED=1
plutil -lint "${OC_CFG}"
nvram boot-args="${NEW_ARGS}" 2>/dev/null || true
echo "  [OK] 新 boot-args: ${NEW_ARGS}"

echo "[6/7] 部署 /Users/Shared/gpu/hdmi/ 工具集与固件（含无界 14 VBIOS 与 dcn_3_1_4_dmcub 0x08005700）..."
mkdir -p "${DST_HDMI}"
for f in dmubboot ddcbb fb1cfg hdmi-on.sh hdmi-off.sh dp-on.sh dp-off.sh streams.sh hdmid.sh hdmimode.py; do
  install -m 755 -o root -g wheel "${SRC_HDMI}/${f}" "${DST_HDMI}/${f}"
done
for f in "${SRC_HDMI}"/plan_*.txt; do
  install -m 644 -o root -g wheel "${f}" "${DST_HDMI}/$(basename "${f}")"
done
install -m 644 -o root -g wheel "${SRC_HDMI}/dcn_3_1_4_dmcub.bin" "${DST_HDMI}/dcn_3_1_4_dmcub.bin"
install -m 644 -o root -g wheel "${SRC_HDMI}/vbios.bin" "${DST_HDMI}/vbios.bin"
rm -f "${DST_HDMI}/off"

echo "[7/7] 注册并启动根守护进程 local.hdmid..."
install -m 644 -o root -g wheel "${SRC_HDMI}/local.hdmid.plist" "${PLIST_DST}"
launchctl bootout system/local.hdmid 2>/dev/null || true
launchctl bootstrap system "${PLIST_DST}"

COMMITTED=1
echo ""
echo "=== 部署完成！ ==="
echo "  - PhxBringup.kext build 48 已内置 selector 108 no-readback，无需改动"
echo "  - PhxAccel.kext 已升级三屏支持（保留 HiDPI/120Hz、DCN 零拷贝、VCN 全格式）"
echo "  - /Users/Shared/gpu/hdmi/ 与 local.hdmid 已就绪（暂停开关：touch /Users/Shared/gpu/hdmi/off）"
echo "  - 请重启一次使 phxfb2=1 phxfb3=1 与新 AuxKC 生效，重启后运行验收脚本："
echo "      bash ${SCRIPT_DIR}/verify_ext_display.sh"
echo "  - 随时一键完全回滚："
echo "      sudo bash ${SCRIPT_DIR}/rollback_ext_display.sh"
