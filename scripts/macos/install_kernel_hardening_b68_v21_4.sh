#!/bin/bash
# install_kernel_hardening_b68_v21_4.sh — Consolidated Batch 3 kernel hardening deployment:
#   1. PhxBringup.kext Build 68 (clientClose DMA UAF fix, stop() IH teardown order,
#      queueFence VCN wrap underflow guard, 64-bit BO/VA/IB bounds, setPowerState drain,
#      vmidFree dynamic chunk reclamation, rlcLock/smuLock/sysctl clamping)
#   2. PhxAccel.kext (IOAccelNMXNativeProxy UAF lock, nvAccelIopAsyncRun/Start lifetime
#      & drain, zcFlip rollback/gpuSleeping/0xFFFFFFFF guard, getDDCBlock overflow fix,
#      resumeDisplay signed nest guard, nvSurfGpuEscape UID check, PhxAGDC locking)
#   3. PhxS0ix.kext v21.4.0 (no runtime IOAPIC IOREGSEL writes, multi-core CMOS spinlock,
#      atomic gPmrdMask, validated phxs0ix_cstate 0..4, stack buffers & RSMU allowlist,
#      PCIe r6.0 §5.5.4 ASPM/L1SS wake order, pciSleep d3Set clear on all slots)
#   4. PhxCPPC.kext v1.0.3 (handleDump IOMalloc NULL-check + snprintf clamp + stop() gLock free)
#
# Strict Red Lines (AGENTS.md):
#   - ONLY touches OC_EFI (/dev/disk0s2, verified by Volume Name == "OC_EFI") and
#     /Library/Extensions/PhxAccel.kext (+ AuxKC via /Users/Shared/gpu/kinst.sh).
#   - NEVER touches Linux (disk0s1), rEFInd (disk0s5), or Windows (disk0s6/disk0s7).
#   - NEVER modifies config.plist boot-args (-v stays enabled).
#   - Backs up config.plist + all 4 kexts to APFS AND mirrors EFI kexts + Ubuntu recovery
#     script onto FAT32 OC_EFI/EFI/OC/Kexts-Backup-PreHardening/.

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BR_SRC="$REPO_ROOT/scripts/macos/build-out/phxs0ix/PhxBringup.kext"
S0IX_SRC="$REPO_ROOT/scripts/macos/build-out/phxs0ix/PhxS0ix.kext"
CPPC_SRC="$REPO_ROOT/scripts/macos/build-out/phxcppc/PhxCPPC.kext"
ACCEL_SRC="$REPO_ROOT/scripts/macos/build-out/ext-display/PhxAccel.kext"
KINST="/Users/Shared/gpu/kinst.sh"
ACCEL_DST="/Library/Extensions/PhxAccel.kext"

TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/gpu/backup-pre-khardening-$TS"
BACKUP_LINK="/Users/Shared/gpu/backup-pre-khardening-latest"
OC_DEV="/dev/disk0s2"
OC_MNT=""
NEED_UNMOUNT=0
COMMITTED=0
BR_SWAPPED=0
S0IX_SWAPPED=0
CPPC_SWAPPED=0
ACCEL_SWAPPED=0

cleanup() {
    local rc=$?
    if [[ "$COMMITTED" -eq 0 ]]; then
        echo "WARNING: 内核加固安装未完成 (rc=$rc)，正在自动回滚已改动项..." >&2
        if [[ "$BR_SWAPPED" -eq 1 && -n "$OC_MNT" && -d "$BACKUP_DIR/PhxBringup.kext" ]]; then
            rm -rf "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext" 2>/dev/null || true
            ditto "$BACKUP_DIR/PhxBringup.kext" "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext" 2>/dev/null || true
        fi
        if [[ "$S0IX_SWAPPED" -eq 1 && -n "$OC_MNT" && -d "$BACKUP_DIR/PhxS0ix.kext" ]]; then
            rm -rf "$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext" 2>/dev/null || true
            ditto "$BACKUP_DIR/PhxS0ix.kext" "$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext" 2>/dev/null || true
        fi
        if [[ "$CPPC_SWAPPED" -eq 1 && -n "$OC_MNT" && -d "$BACKUP_DIR/PhxCPPC.kext" ]]; then
            rm -rf "$OC_MNT/EFI/OC/Kexts/PhxCPPC.kext" 2>/dev/null || true
            ditto "$BACKUP_DIR/PhxCPPC.kext" "$OC_MNT/EFI/OC/Kexts/PhxCPPC.kext" 2>/dev/null || true
        fi
        if [[ "$ACCEL_SWAPPED" -eq 1 && -d "$BACKUP_DIR/PhxAccel.kext" ]]; then
            rm -rf "$ACCEL_DST" 2>/dev/null || true
            ditto "$BACKUP_DIR/PhxAccel.kext" "$ACCEL_DST" 2>/dev/null || true
            chown -R root:wheel "$ACCEL_DST" 2>/dev/null || true
            [[ -x "$KINST" ]] && "$KINST" >/dev/null 2>&1 || true
        fi
    fi
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        sync
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

echo "=== [1/5] 预检 4 个内核 Kext (架构 / 签名 / 符号 / Info.plist / 洁净度) ==="
[[ -x "$KINST" ]] || { echo "ERROR: 缺少 $KINST" >&2; exit 1; }
for kspec in \
    "$BR_SRC:Contents/MacOS/PhxBringup" \
    "$S0IX_SRC:Contents/MacOS/PhxS0ix" \
    "$CPPC_SRC:Contents/MacOS/PhxCPPC" \
    "$ACCEL_SRC:Contents/MacOS/PhxAccel"; do
    IFS=':' read -r kdir kbin <<< "$kspec"
    if [[ ! -d "$kdir" || ! -f "$kdir/$kbin" || ! -f "$kdir/Contents/Info.plist" ]]; then
        echo "ERROR: 缺少有效 kext: $kdir" >&2
        exit 1
    fi
    file "$kdir/$kbin" | grep -Fq "Mach-O 64-bit kext bundle x86_64"
    codesign --verify --strict "$kdir"
    plutil -lint "$kdir/Contents/Info.plist" >/dev/null
    if [[ -n "$(find "$kdir" -name '*.bak*' -o -name '*.orig' -o -name '*.tmp')" ]]; then
        echo "ERROR: $kdir 内含残留备份文件" >&2
        exit 1
    fi
done

# 关键版本与符号核验
[[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$S0IX_SRC/Contents/Info.plist")" == "21.4.0" ]]
[[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$CPPC_SRC/Contents/Info.plist")" == "1.0.3" ]]
strings "$S0IX_SRC/Contents/MacOS/PhxS0ix" | grep -Fq "irq7_q="
strings "$S0IX_SRC/Contents/MacOS/PhxS0ix" | grep -Fq -- "-phxs0ix_no_idle"

BR_NM="$(nm "$BR_SRC/Contents/MacOS/PhxBringup")"
for sym in sysctl__debug_phx_prev_wake_diag sysctl__debug_phx_compute_acquire sysctl__debug_phx_irq_stat sysctl__debug_phx_vm_diag ihEnableHwLocked killWavesBurst; do
    grep -Fq "$sym" <<< "$BR_NM" || { echo "ERROR: PhxBringup 缺少符号 $sym" >&2; exit 1; }
done

for key in 15bf1002 PhxVADriver IOGVAHEVCEncode IOGVAVP9Decode; do
    grep -Fq "$key" "$ACCEL_SRC/Contents/Info.plist" || { echo "ERROR: PhxAccel Info.plist 缺少 $key" >&2; exit 1; }
done
ACCEL_NM="$(nm "$ACCEL_SRC/Contents/MacOS/PhxAccel")"
for sym in sysctl__debug_phxfb_zerocopy sysctl__debug_phxfb1_hw sysctl__debug_phxfb1_config sysctl__debug_phxfb2_config sysctl__debug_phxfb3_config sysctl__debug_phxfb_zc_flips_h3 sysctl__debug_phx_hevc_boardid; do
    grep -Fq "$sym" <<< "$ACCEL_NM" || { echo "ERROR: PhxAccel 缺少符号 $sym" >&2; exit 1; }
done
echo "  [OK] 全部 4 个 Kext 预检通过"

echo "=== [2/5] 验证并挂载 OC_EFI ($OC_DEV) ==="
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

CFG="$OC_MNT/EFI/OC/config.plist"
BR_DST="$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
S0IX_DST="$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext"
CPPC_DST="$OC_MNT/EFI/OC/Kexts/PhxCPPC.kext"
for p in "$CFG" "$BR_DST" "$S0IX_DST" "$CPPC_DST" "$ACCEL_DST"; do
    [[ -e "$p" ]] || { echo "ERROR: 缺少目标路径: $p" >&2; exit 1; }
done
echo "  [OK] OC_EFI 已挂载于 $OC_MNT"

echo "=== [3/5] 备份当前 config.plist 与全部 4 个 Kext ==="
mkdir -p "$BACKUP_DIR"
cp -p "$CFG" "$OC_MNT/EFI/OC/config.plist.bak-khardening-$TS"
cp -p "$CFG" "$BACKUP_DIR/config.plist"
ditto "$BR_DST"    "$BACKUP_DIR/PhxBringup.kext"
ditto "$S0IX_DST"  "$BACKUP_DIR/PhxS0ix.kext"
ditto "$CPPC_DST"  "$BACKUP_DIR/PhxCPPC.kext"
ditto "$ACCEL_DST" "$BACKUP_DIR/PhxAccel.kext"
ln -sfn "$BACKUP_DIR" "$BACKUP_LINK"
echo "  APFS 备份: $BACKUP_DIR (软链: $BACKUP_LINK)"
echo "  EFI 配置备份: $OC_MNT/EFI/OC/config.plist.bak-khardening-$TS"

UBU_BAK_DIR="$OC_MNT/EFI/OC/Kexts-Backup-PreHardening"
OC_FREE_KB="$(df -k "$OC_MNT" | awk 'NR==2 {print $4}')"
UBU_BAK_OK=0
if [[ "${OC_FREE_KB:-0}" -ge 4096 ]]; then
    rm -rf "$UBU_BAK_DIR"
    mkdir -p "$UBU_BAK_DIR"
    cp -p "$CFG" "$UBU_BAK_DIR/config.plist"
    ditto "$BR_DST"   "$UBU_BAK_DIR/PhxBringup.kext"
    ditto "$S0IX_DST" "$UBU_BAK_DIR/PhxS0ix.kext"
    ditto "$CPPC_DST" "$UBU_BAK_DIR/PhxCPPC.kext"
    cat > "$UBU_BAK_DIR/restore_from_ubuntu.sh" <<'UBUEOF'
#!/bin/bash
set -euo pipefail
# Run from Ubuntu after mounting OC_EFI (/dev/nvme0n1p2):
#   sudo mkdir -p /mnt/oc_efi && sudo mount /dev/nvme0n1p2 /mnt/oc_efi
#   sudo bash /mnt/oc_efi/EFI/OC/Kexts-Backup-PreHardening/restore_from_ubuntu.sh
#   sudo umount /mnt/oc_efi
BAK_DIR="$(cd "$(dirname "$0")" && pwd)"
OC_DIR="$(cd "${BAK_DIR}/.." && pwd)"
KEXTS_DIR="${OC_DIR}/Kexts"
if [[ ! -f "${OC_DIR}/config.plist" || ! -d "${KEXTS_DIR}" ]]; then
    echo "ERROR: 目录校验失败（预期在 OC_EFI/EFI/OC/Kexts-Backup-PreHardening 下运行）" >&2
    exit 1
fi
echo "=== 正在从 ${BAK_DIR} 恢复 OC_EFI (PhxBringup + PhxS0ix + PhxCPPC) ==="
for k in PhxBringup.kext PhxS0ix.kext PhxCPPC.kext; do
    if [[ -d "${BAK_DIR}/${k}" ]]; then
        rm -rf "${KEXTS_DIR}/${k}"
        cp -a "${BAK_DIR}/${k}" "${KEXTS_DIR}/${k}"
        echo "[OK] 已恢复 ${k}"
    fi
done
if [[ -f "${BAK_DIR}/config.plist" ]]; then
    cp -f "${BAK_DIR}/config.plist" "${OC_DIR}/config.plist"
    echo "[OK] 已恢复 config.plist"
fi
sync
echo "✅ OC_EFI 已恢复完成！请卸载分区并重启进 macOS。"
UBUEOF
    chmod +x "$UBU_BAK_DIR/restore_from_ubuntu.sh" 2>/dev/null || true
    UBU_BAK_OK=1
    echo "  Ubuntu FAT32 应急恢复包: EFI/OC/Kexts-Backup-PreHardening/ (剩余 ${OC_FREE_KB} KB)"
else
    echo "  WARNING: OC_EFI 剩余空间不足 4 MB (${OC_FREE_KB:-0} KB)，跳过 FAT32 镜像备份"
fi

echo "=== [4/5] 部署 PhxBringup B68 / PhxS0ix v21.4 / PhxCPPC v1.0.3 至 OC_EFI ==="
BR_SWAPPED=1
rm -rf "$BR_DST"
ditto "$BR_SRC" "$BR_DST"
codesign --verify --strict "$BR_DST"
BR_UUID="$(otool -l "$BR_DST/Contents/MacOS/PhxBringup" | awk '/uuid /{print $2; exit}')"

S0IX_SWAPPED=1
rm -rf "$S0IX_DST"
ditto "$S0IX_SRC" "$S0IX_DST"
codesign --verify --strict "$S0IX_DST"
S0IX_UUID="$(otool -l "$S0IX_DST/Contents/MacOS/PhxS0ix" | awk '/uuid /{print $2; exit}')"

CPPC_SWAPPED=1
rm -rf "$CPPC_DST"
ditto "$CPPC_SRC" "$CPPC_DST"
codesign --verify --strict "$CPPC_DST"
CPPC_UUID="$(otool -l "$CPPC_DST/Contents/MacOS/PhxCPPC" | awk '/uuid /{print $2; exit}')"

echo "=== [5/5] 部署 /Library/Extensions/PhxAccel.kext 并重建 AuxKC ==="
ACCEL_SWAPPED=1
rm -rf "$ACCEL_DST"
ditto "$ACCEL_SRC" "$ACCEL_DST"
chown -R root:wheel "$ACCEL_DST"
chmod -R go-w "$ACCEL_DST"
codesign --verify --strict "$ACCEL_DST"
ACCEL_UUID="$(otool -l "$ACCEL_DST/Contents/MacOS/PhxAccel" | awk '/uuid /{print $2; exit}')"

echo "  正在同步 $REPO_ROOT/scripts/macos/runtime/kinst.sh -> $KINST 并重建 AuxKC（请稍候）..."
install -m 0755 -o root -g wheel "$REPO_ROOT/scripts/macos/runtime/kinst.sh" "$KINST"
if ! "$KINST"; then
    echo "ERROR: $KINST 失败，/var/log/phx-kmutil.log 尾部：" >&2
    tail -n 20 /var/log/phx-kmutil.log >&2 2>/dev/null || true
    exit 1
fi

sync
COMMITTED=1

echo ""
echo "✅ 全部 4 个加固版内核 Kext 已部署并重建 AuxKC 完成（config.plist / -v 未修改）："
echo "   - PhxBringup.kext Build 68 (UUID=$BR_UUID)"
echo "   - PhxS0ix.kext    v21.4.0  (UUID=$S0IX_UUID)"
echo "   - PhxCPPC.kext    v1.0.3   (UUID=$CPPC_UUID)"
echo "   - PhxAccel.kext   hardened (UUID=$ACCEL_UUID)"
echo ""
echo "请重启一次性验收："
echo "   sudo shutdown -r now"
echo ""
echo "如需 macOS 内一键回滚："
echo "   sudo bash $REPO_ROOT/scripts/macos/rollback_kernel_hardening_b68_v21_4.sh \"$BACKUP_DIR\" && sudo shutdown -r now"
if [[ "$UBU_BAK_OK" -eq 1 ]]; then
    echo "如需 Ubuntu 应急恢复 OC_EFI："
    echo "   sudo mkdir -p /mnt/oc_efi && sudo mount /dev/nvme0n1p2 /mnt/oc_efi && sudo bash /mnt/oc_efi/EFI/OC/Kexts-Backup-PreHardening/restore_from_ubuntu.sh && sudo umount /mnt/oc_efi"
fi
