#!/bin/bash
# install_phxs0ix_v21_5.sh — Deploy PhxS0ix.kext v21.5.0 + updated phxcppcd.sh + ctl/idle-cstate=auto
# to permanently fix intermittent post-S0i3 AC wake lockups (0xAC / 0xD0 / 0xD1 inside DarkWake 0->9):
#   1. Eliminate multi-core Bank 0 CMOS 0x70/0x71 race with AppleRTC (debug.phxs0ix_trace_awake=0,
#      debug.phx_wake_cmos=0; keep single-CPU IF=0 quiesce/halt/active trace only).
#   2. Preserve pristine BIOS AC SMU state on AC cold-boot & AC S0i3 (dc_dirty=0 -> skip 8-cmd
#      ALIB 54W/P3TA=150W/0x11 override unless restoring after Battery DC 28W/0x12).
#   3. Set runtime MachineIdle to auto (C1 HLT=0 on AC, Adaptive C2/CC6=3 on Battery) + bare
#      sti;hlt;cli fast-path during sleepHold.
#
# Safety:
#   - ONLY touches PhxS0ix.kext on OC_EFI (/dev/disk0s2), /Users/Shared/gpu/phxcppcd.sh,
#     and /Users/Shared/gpu/ctl/idle-cstate.
#   - NEVER touches config.plist entries (-v preserved), PhxBringup, PhxAccel, AuxKC,
#     or Linux/rEFInd/Windows partitions.
#   - Creates both APFS backup and FAT32 OC_EFI Ubuntu emergency recovery pack with auto-rollback.

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
KEXT_SRC="$REPO_ROOT/scripts/macos/build-out/phxs0ix/PhxS0ix.kext"
CPPCD_SRC="$REPO_ROOT/scripts/macos/phxcppcd.sh"
CPPCD_DST="/Users/Shared/gpu/phxcppcd.sh"
IDLE_CTL="/Users/Shared/gpu/ctl/idle-cstate"
TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/gpu/backup-pre-phxs0ix-v21_5-$TS"
LATEST_LINK="/Users/Shared/gpu/backup-pre-phxs0ix-v21_5-latest"
OC_DEV="/dev/disk0s2"
OC_MNT=""
NEED_UNMOUNT=0
COMMITTED=0
KEXT_SWAPPED=0
CPPCD_SWAPPED=0
IDLE_SWAPPED=0

cleanup() {
    local rc=$?
    if [[ "$COMMITTED" -eq 0 ]]; then
        echo "WARNING: 安装未完成 (rc=$rc)，正在自动回滚已改动项..." >&2
        if [[ "$KEXT_SWAPPED" -eq 1 && -n "$OC_MNT" && -d "$BACKUP_DIR/PhxS0ix.kext" ]]; then
            rm -rf "$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext" 2>/dev/null || true
            ditto "$BACKUP_DIR/PhxS0ix.kext" "$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext" 2>/dev/null || true
        fi
        if [[ "$CPPCD_SWAPPED" -eq 1 && -f "$BACKUP_DIR/phxcppcd.sh" ]]; then
            cp -p "$BACKUP_DIR/phxcppcd.sh" "$CPPCD_DST" 2>/dev/null || true
            chmod 755 "$CPPCD_DST" 2>/dev/null || true
            launchctl kickstart -k system/local.phxcppcd 2>/dev/null || true
        fi
        if [[ "$IDLE_SWAPPED" -eq 1 && -f "$BACKUP_DIR/idle-cstate" ]]; then
            cp -p "$BACKUP_DIR/idle-cstate" "$IDLE_CTL" 2>/dev/null || true
        fi
    fi
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        sync
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

echo "=== [1/5] 预检 PhxS0ix.kext v21.5.0 与 phxcppcd.sh ==="
if [[ ! -d "$KEXT_SRC" || ! -f "$KEXT_SRC/Contents/MacOS/PhxS0ix" ]]; then
    echo "ERROR: 未找到 $KEXT_SRC" >&2
    exit 1
fi
file "$KEXT_SRC/Contents/MacOS/PhxS0ix" | grep -F "Mach-O 64-bit kext bundle x86_64" >/dev/null
codesign --verify --strict "$KEXT_SRC"
VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$KEXT_SRC/Contents/Info.plist")"
if [[ "$VER" != "21.5.0" ]]; then
    echo "ERROR: 预期版本 21.5.0，实际为 $VER" >&2
    exit 1
fi
NM_OUT="$(nm "$KEXT_SRC/Contents/MacOS/PhxS0ix")"
for sym in \
    sysctl__debug_phxs0ix_trace_awake \
    sysctl__debug_phxs0ix_idle_cstate \
    sysctl__debug_phxs0ix_idle_hold_ms \
    sysctl__debug_phxs0ix_no_rtc_wake \
    sysctl__debug_phxs0ix_rsmu_auto \
    sysctl__debug_phxs0ix_rsmu_stat \
    sysctl__debug_phxs0ix_rsmu_send \
    gRsmuDcApplied \
    applyRsmuProfile \
    amdPmMachineIdle; do
    if ! grep -q "$sym" <<< "$NM_OUT"; then
        echo "ERROR: $KEXT_SRC 缺少符号 $sym" >&2
        exit 1
    fi
done
if [[ -n "$(find "$KEXT_SRC" -name '*.bak*')" ]]; then
    echo "ERROR: $KEXT_SRC 内存在 .bak* 残留文件" >&2
    exit 1
fi

bash -n "$CPPCD_SRC"
grep -q "debug.phxs0ix_trace_awake=0" "$CPPCD_SRC"
grep -q "debug.phx_wake_cmos=0" "$CPPCD_SRC"
grep -q "debug.phx_pm_dcn_s0i3=127" "$CPPCD_SRC"
grep -q "debug.phxs0ix_no_rtc_wake=1" "$CPPCD_SRC"
grep -q "auto) \[\[ \"\$src\" == \"batt\" \]\]" "$CPPCD_SRC"
echo "  [OK] 预检全部通过 (PhxS0ix $VER)。"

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
KEXT_DST="$OC_MNT/EFI/OC/Kexts/PhxS0ix.kext"
if [[ ! -f "$CFG" || ! -d "$KEXT_DST" ]]; then
    echo "ERROR: OC_EFI 缺少 $CFG 或 $KEXT_DST" >&2
    exit 1
fi

echo "=== [3/5] 备份当前 config.plist、PhxS0ix.kext、phxcppcd.sh 与 ctl/idle-cstate ==="
mkdir -p "$BACKUP_DIR"
cp -p "$CFG" "$OC_MNT/EFI/OC/config.plist.bak-v21_5-$TS"
cp -p "$CFG" "$BACKUP_DIR/config.plist"
ditto "$KEXT_DST" "$BACKUP_DIR/PhxS0ix.kext"
[[ -f "$CPPCD_DST" ]] && cp -p "$CPPCD_DST" "$BACKUP_DIR/phxcppcd.sh"
[[ -f "$IDLE_CTL" ]] && cp -p "$IDLE_CTL" "$BACKUP_DIR/idle-cstate"
ln -sfn "$BACKUP_DIR" "$LATEST_LINK"
echo "  APFS 备份: $BACKUP_DIR"
echo "  EFI 配置备份: $OC_MNT/EFI/OC/config.plist.bak-v21_5-$TS"

UBU_BAK_DIR="$OC_MNT/EFI/OC/Kexts-Backup-PreV21_5"
OC_FREE_KB="$(df -k "$OC_MNT" | awk 'NR==2 {print $4}')"
if [[ "${OC_FREE_KB:-0}" -ge 4096 ]]; then
    rm -rf "$UBU_BAK_DIR"
    mkdir -p "$UBU_BAK_DIR"
    cp -p "$CFG" "$UBU_BAK_DIR/config.plist"
    ditto "$KEXT_DST" "$UBU_BAK_DIR/PhxS0ix.kext"
    cat > "$UBU_BAK_DIR/restore_from_ubuntu.sh" <<'EOF'
#!/bin/bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OC_DIR="$(cd "$HERE/.." && pwd)"
rm -rf "$OC_DIR/Kexts/PhxS0ix.kext"
cp -a "$HERE/PhxS0ix.kext" "$OC_DIR/Kexts/PhxS0ix.kext"
sync
echo "Restored pre-v21.5 PhxS0ix.kext on OC_EFI."
EOF
    chmod 755 "$UBU_BAK_DIR/restore_from_ubuntu.sh"
    echo "  Ubuntu FAT32 应急恢复包: $UBU_BAK_DIR (剩余 ${OC_FREE_KB} KB)"
fi

echo "=== [4/5] 部署 PhxS0ix.kext v21.5.0 至 OC_EFI ==="
TMP_KEXT="$OC_MNT/EFI/OC/Kexts/.PhxS0ix.kext.new.$TS"
rm -rf "$TMP_KEXT"
ditto "$KEXT_SRC" "$TMP_KEXT"
rm -rf "$KEXT_DST"
mv "$TMP_KEXT" "$KEXT_DST"
KEXT_SWAPPED=1
codesign --verify --strict "$KEXT_DST"
sync

echo "=== [5/5] 部署 phxcppcd.sh 与 ctl/idle-cstate=auto ==="
TMP_CPPCD="/Users/Shared/gpu/.phxcppcd.sh.new.$TS"
install -m 0755 -o root -g wheel "$CPPCD_SRC" "$TMP_CPPCD"
mv -f "$TMP_CPPCD" "$CPPCD_DST"
CPPCD_SWAPPED=1

CTL_OWNER="$(stat -f '%Su' /dev/console 2>/dev/null || echo <user>)"
[[ -z "$CTL_OWNER" || "$CTL_OWNER" == "root" ]] && CTL_OWNER="<user>"
TMP_IDLE="/Users/Shared/gpu/.idle-cstate.new.$TS"
printf 'auto\n' > "$TMP_IDLE"
chmod 644 "$TMP_IDLE"
chown "${CTL_OWNER}:staff" "$TMP_IDLE" 2>/dev/null || true
mv -f "$TMP_IDLE" "$IDLE_CTL"
IDLE_SWAPPED=1

launchctl kickstart -k system/local.phxcppcd
COMMITTED=1

echo ""
echo "✅ PhxS0ix v21.5.0 + phxcppcd.sh 部署完成！"
echo "  - 备份目录: $BACKUP_DIR"
echo "  - 一键回滚: sudo bash $REPO_ROOT/scripts/macos/rollback_phxs0ix_v21_5.sh"
echo "  - 注意: 当前内存仍是旧版 v21.4 且保留 pmset -c sleep 0 保护；请先重启进入 v21.5.0，"
echo "          重启后再运行 verify_phxs0ix_v21_5.sh 并恢复插电休眠测试。"
