#!/bin/bash
# rollback_kernel_hardening_b68_v21_4.sh — Roll back Batch 3 kernel hardening kexts
# (PhxBringup + PhxS0ix + PhxCPPC on OC_EFI disk0s2, and /Library/Extensions/PhxAccel.kext + AuxKC).
#
# Usage:
#   sudo bash scripts/macos/rollback_kernel_hardening_b68_v21_4.sh [backup_dir]

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

BK="${1:-/Users/Shared/gpu/backup-pre-khardening-latest}"
[[ -L "$BK" ]] && BK="$(readlink "$BK")"
if [[ ! -d "$BK" ]]; then
    echo "ERROR: 未找到备份目录: $BK" >&2
    exit 1
fi

OC_DEV="/dev/disk0s2"
OC_MNT=""
NEED_UNMOUNT=0
KINST="/Users/Shared/gpu/kinst.sh"
ACCEL_DST="/Library/Extensions/PhxAccel.kext"

cleanup() {
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        sync
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

VOL_NAME="$(diskutil info "$OC_DEV" | awk -F: '/Volume Name/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
if [[ "$VOL_NAME" != "OC_EFI" ]]; then
    echo "ERROR: $OC_DEV 卷标为 '$VOL_NAME'，并非 OC_EFI，已中止！" >&2
    exit 1
fi
OC_MNT="$(diskutil info "$OC_DEV" | awk -F: '/Mount Point/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
if [[ -z "$OC_MNT" ]]; then
    diskutil mount "$OC_DEV" >/dev/null
    OC_MNT="$(diskutil info "$OC_DEV" | awk -F: '/Mount Point/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
    NEED_UNMOUNT=1
fi

echo "=== 正在从 $BK 回滚内核 Kext ==="
for k in PhxBringup.kext PhxS0ix.kext PhxCPPC.kext; do
    if [[ -d "$BK/$k" ]]; then
        rm -rf "$OC_MNT/EFI/OC/Kexts/$k"
        ditto "$BK/$k" "$OC_MNT/EFI/OC/Kexts/$k"
        echo "  [OK] 已恢复 OC_EFI $k"
    fi
done

if [[ -d "$BK/PhxAccel.kext" ]]; then
    rm -rf "$ACCEL_DST"
    ditto "$BK/PhxAccel.kext" "$ACCEL_DST"
    chown -R root:wheel "$ACCEL_DST"
    chmod -R go-w "$ACCEL_DST"
    echo "  [OK] 已恢复 $ACCEL_DST"
    if [[ -x "$KINST" ]]; then
        echo "  正在重建 AuxKC..."
        "$KINST"
    fi
fi

sync
echo "✅ 回滚完成！请重启生效: sudo shutdown -r now"
