#!/bin/bash
# rollback_phxs0ix_v21_5.sh — One-command rollback from PhxS0ix v21.5.0 to pre-v21.5 backup.
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

BACKUP_DIR="${1:-/Users/Shared/gpu/backup-pre-phxs0ix-v21_5-latest}"
if [[ ! -d "$BACKUP_DIR" || ! -d "$BACKUP_DIR/PhxS0ix.kext" ]]; then
    echo "ERROR: 未找到有效备份目录: $BACKUP_DIR" >&2
    exit 1
fi

OC_DEV="/dev/disk0s2"
VOL_NAME="$(diskutil info "$OC_DEV" | awk -F: '/Volume Name/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
if [[ "$VOL_NAME" != "OC_EFI" ]]; then
    echo "ERROR: $OC_DEV 卷标为 '$VOL_NAME'，并非 OC_EFI，已中止！" >&2
    exit 1
fi

OC_MNT="$(diskutil info "$OC_DEV" | awk -F: '/Mount Point/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
NEED_UNMOUNT=0
if [[ -z "$OC_MNT" ]]; then
    diskutil mount "$OC_DEV" >/dev/null
    OC_MNT="$(diskutil info "$OC_DEV" | awk -F: '/Mount Point/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
    NEED_UNMOUNT=1
fi
trap 'if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then sync; diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true; fi' EXIT

echo "=== 正在从 $BACKUP_DIR 回滚 PhxS0ix.kext、phxcppcd.sh 与 ctl/idle-cstate ==="
KEXT_DST="$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext"
rm -rf "$KEXT_DST"
ditto "$BACKUP_DIR/PhxS0ix.kext" "$KEXT_DST"
codesign --verify --strict "$KEXT_DST"
sync

if [[ -f "$BACKUP_DIR/phxcppcd.sh" ]]; then
    install -m 0755 -o root -g wheel "$BACKUP_DIR/phxcppcd.sh" /Users/Shared/gpu/phxcppcd.sh
fi
if [[ -f "$BACKUP_DIR/idle-cstate" ]]; then
    cp -p "$BACKUP_DIR/idle-cstate" /Users/Shared/gpu/ctl/idle-cstate
fi
launchctl kickstart -k system/local.phxcppcd

echo "✅ 已回滚至 $(basename "$(readlink "$BACKUP_DIR" 2>/dev/null || echo "$BACKUP_DIR")")，重启后恢复旧版 PhxS0ix.kext。"
