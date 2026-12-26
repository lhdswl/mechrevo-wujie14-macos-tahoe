#!/usr/bin/env bash
# install_phxbringup_b70.sh — Deploy PhxBringup.kext Build 70 to OC_EFI (/dev/disk0s2)
# Fixes multi-client GFX ring wedge + WindowServer 40s watchdog freeze (ToDesk remote-in / >8 GPU clients):
#   1. GFX ring (gq[1]) in-ring VM flush: pipeline_sync + WRITE_DATA(PFP|WR_CONFIRM) CTX_BASE +
#      WAIT_REG_MEM(PFP, ENG0) + PACKET3_PFP_SYNC_ME + ACQUIRE_MEM (debug.phx_gfx_ringflush=7).
#   2. Lock-dropping bounded waits in gpuSubmit / gpuSubmitVcn / vmBindTryLocked (eliminates 3s gpuLock convoy).
#   3. Per-queue HwVmid::lastSeq[3] & vmidFree(qmask) (isolates GFX/Compute/VCN VMID eviction).
#   4. vmFlushTlb ENG17 stops spuriously invalidating VMID 0 (MES/ring GART) on user vmMap/vmUnmap.
#
# Safety (AGENTS.md red lines):
#   - ONLY updates OC_EFI/EFI/OC/Kexts/PhxBringup.kext (NEVER touches config.plist, Linux p1,
#     rEFInd p5, Windows p6/p7, or /System/ SSV).
#   - Backs up OC_EFI config.plist (config.plist.bak-YYYYMMDD-HHMMSS) + old PhxBringup.kext
#     to both /Users/Shared/gpu/backup-pre-b70-* and OC_EFI/EFI/OC/Kexts-Backup-PreB70/ (Ubuntu rescue).
#
# Usage:
#   bash $(cd "$(dirname "$0")/../.." && pwd)/scripts/macos/install_phxbringup_b70.sh --preflight-only
#   sudo bash $(cd "$(dirname "$0")/../.." && pwd)/scripts/macos/install_phxbringup_b70.sh
#   sudo bash $(cd "$(dirname "$0")/../.." && pwd)/scripts/macos/install_phxbringup_b70.sh --rollback [BACKUP_DIR]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BR_SRC="$REPO_ROOT/scripts/macos/build-out/phxs0ix/PhxBringup.kext"
OC_DEV="/dev/disk0s2"
BACKUP_LINK="/Users/Shared/gpu/backup-pre-b70-latest"

MODE="install"
ROLLBACK_DIR=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --preflight-only) MODE="preflight"; shift ;;
        --rollback)
            MODE="rollback"
            shift
            if [[ $# -gt 0 && "$1" != -* ]]; then
                ROLLBACK_DIR="$1"
                shift
            fi
            ;;
        -h|--help)
            echo "Usage: $0 [--preflight-only | --rollback [BACKUP_DIR]]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

preflight() {
    echo "=== [1/3] 预检 PhxBringup.kext Build 70 ==="
    [[ -d "$BR_SRC" && -f "$BR_SRC/Contents/MacOS/PhxBringup" && -f "$BR_SRC/Contents/Info.plist" ]] || {
        echo "ERROR: 缺少有效 kext: $BR_SRC" >&2; exit 1
    }
    file "$BR_SRC/Contents/MacOS/PhxBringup" | grep -Fq "Mach-O 64-bit kext bundle x86_64" || {
        echo "ERROR: PhxBringup 架构异常" >&2; exit 1
    }
    codesign --verify --strict "$BR_SRC"
    plutil -lint "$BR_SRC/Contents/Info.plist" >/dev/null
    if [[ -n "$(find "$BR_SRC" -name '*.bak*' -o -name '*.orig' -o -name '*.tmp')" ]]; then
        echo "ERROR: $BR_SRC 内含残留临时文件" >&2; exit 1
    fi

    local br_nm br_str br_uuid
    br_nm="$(nm "$BR_SRC/Contents/MacOS/PhxBringup")"
    for sym in \
        sysctl__debug_phx_gfx_ringflush \
        vmBindTryLocked \
        gcS0i3RestoreIfReset \
        sysctl__debug_phx_wake_fence_ok \
        sysctl__debug_phx_compute_acquire \
        sysctl__debug_phx_irq_stat \
        sysctl__debug_phx_vm_diag \
        killWavesBurst; do
        grep -Fq "$sym" <<< "$br_nm" || { echo "ERROR: 缺少符号 $sym" >&2; exit 1; }
    done
    br_str="$(strings "$BR_SRC/Contents/MacOS/PhxBringup")"
    grep -Fq "ring flushes %d gfx %d; waits ring" <<< "$br_str" || {
        echo "ERROR: PhxBringup 缺少 Build 70 gfx ring flush / waits 诊断" >&2; exit 1
    }
    br_uuid="$(otool -l "$BR_SRC/Contents/MacOS/PhxBringup" | awk '/uuid /{print $2; exit}')"
    echo "  [OK] PhxBringup Build 70 (UUID=$br_uuid) 签名/架构/符号预检全部通过"
}

if [[ "$MODE" == "preflight" ]]; then
    preflight
    exit 0
fi

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

OC_MNT=""
NEED_UNMOUNT=0
COMMITTED=0
BR_SWAPPED=0

mount_oc_efi() {
    local vol
    vol="$(diskutil info "$OC_DEV" | awk -F: '/Volume Name/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
    if [[ "$vol" != "OC_EFI" ]]; then
        echo "ERROR: $OC_DEV 卷标为 '$vol'，并非 OC_EFI，已中止！" >&2
        exit 1
    fi
    OC_MNT="$(diskutil info "$OC_DEV" | awk -F: '/Mount Point/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
    if [[ -z "$OC_MNT" ]]; then
        diskutil mount "$OC_DEV" >/dev/null
        OC_MNT="$(diskutil info "$OC_DEV" | awk -F: '/Mount Point/ {gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2}')"
        NEED_UNMOUNT=1
    fi
}

if [[ "$MODE" == "rollback" ]]; then
    [[ -n "$ROLLBACK_DIR" ]] || ROLLBACK_DIR="$BACKUP_LINK"
    [[ -d "$ROLLBACK_DIR/PhxBringup.kext" ]] || {
        echo "ERROR: 找不到有效备份目录: $ROLLBACK_DIR" >&2; exit 1
    }
    mount_oc_efi
    echo "=== 正在从 $ROLLBACK_DIR 回滚 PhxBringup.kext ==="
    rm -rf "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
    ditto "$ROLLBACK_DIR/PhxBringup.kext" "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
    codesign --verify --strict "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
    sync
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
    echo "✅ 回滚完成！请重启生效：sudo shutdown -r now"
    exit 0
fi

preflight

TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/gpu/backup-pre-b70-$TS"

cleanup() {
    local rc=$?
    if [[ $COMMITTED -eq 0 ]]; then
        echo "WARNING: 安装中断 (rc=$rc)，正在自动回滚..." >&2
        if [[ $BR_SWAPPED -eq 1 && -n "$OC_MNT" && -d "$BACKUP_DIR/PhxBringup.kext" ]]; then
            rm -rf "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext" || true
            ditto "$BACKUP_DIR/PhxBringup.kext" "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext" || true
        fi
    fi
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        sync || true
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
    return "$rc"
}
trap cleanup EXIT

echo "=== [2/3] 挂载 OC_EFI 并备份 config.plist 与旧版 PhxBringup.kext ==="
mount_oc_efi
CFG="$OC_MNT/EFI/OC/config.plist"
BR_DST="$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
[[ -f "$CFG" && -d "$BR_DST" ]] || { echo "ERROR: OC_EFI 缺少 $CFG 或 $BR_DST" >&2; exit 1; }

mkdir -p "$BACKUP_DIR"
cp -p "$CFG" "$OC_MNT/EFI/OC/config.plist.bak-$TS"
cp -p "$CFG" "$BACKUP_DIR/config.plist"
ditto "$BR_DST" "$BACKUP_DIR/PhxBringup.kext"
ln -sfn "$BACKUP_DIR" "$BACKUP_LINK"

UBU_BAK_DIR="$OC_MNT/EFI/OC/Kexts-Backup-PreB70"
OC_FREE_KB="$(df -k "$OC_MNT" | awk 'NR==2 {print $4}')"
if [[ "${OC_FREE_KB:-0}" -ge 4096 ]]; then
    rm -rf "$UBU_BAK_DIR"
    mkdir -p "$UBU_BAK_DIR"
    cp -p "$CFG" "$UBU_BAK_DIR/config.plist"
    ditto "$BR_DST" "$UBU_BAK_DIR/PhxBringup.kext"
    cat > "$UBU_BAK_DIR/restore_from_ubuntu.sh" <<'UBUEOF'
#!/bin/bash
set -euo pipefail
BAK_DIR="$(cd "$(dirname "$0")" && pwd)"
OC_DIR="$(cd "${BAK_DIR}/.." && pwd)"
rm -rf "${OC_DIR}/Kexts/PhxBringup.kext"
cp -a "${BAK_DIR}/PhxBringup.kext" "${OC_DIR}/Kexts/PhxBringup.kext"
cp -f "${BAK_DIR}/config.plist" "${OC_DIR}/config.plist"
sync
echo "✅ OC_EFI PhxBringup.kext 已恢复至 Build 69，请卸载后重启。"
UBUEOF
    chmod +x "$UBU_BAK_DIR/restore_from_ubuntu.sh" 2>/dev/null || true
    echo "  Ubuntu FAT32 应急恢复包: EFI/OC/Kexts-Backup-PreB70/"
fi

echo "=== [3/3] 部署 PhxBringup.kext Build 70 至 OC_EFI ==="
BR_SWAPPED=1
rm -rf "$BR_DST"
ditto "$BR_SRC" "$BR_DST"
codesign --verify --strict "$BR_DST"
sync
COMMITTED=1

cat <<EOF

✅ PhxBringup.kext Build 70 已部署到 OC_EFI！
- 备份目录：$BACKUP_DIR
- 请手动重启后生效（不会自动重启）：sudo shutdown -r now
- 如需一键回滚：sudo bash $REPO_ROOT/scripts/macos/install_phxbringup_b70.sh --rollback
EOF
