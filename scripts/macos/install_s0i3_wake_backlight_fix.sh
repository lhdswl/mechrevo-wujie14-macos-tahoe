#!/usr/bin/env bash
# install_s0i3_wake_backlight_fix.sh — Deploy Bug 2 (S0i3 wake GFXHUB/queue hardening)
# + Bug 3 (Tahoe CoreDisplay brightness-probe slider fix):
#   1. PhxBringup.kext Build 69 (OC_EFI/EFI/OC/Kexts/PhxBringup.kext):
#      - Wires gcS0i3RestoreIfReset() (incl. GCMC_VM_MX_L1_TLB_CNTL & CP_DEBUG checks)
#        into setPowerState(1) BEFORE queue probes & VMID TLB flushes.
#      - Unconditionally runs 8-DW RELEASE_MEM queue liveness probe on gq[1] (GFX) &
#        gq[0] (Compute) even on stage=0/1 (debug.phx_wake_fence_ok bitmask bit0/bit1).
#      - Clears BOTH gq[0].seenCtx and gq[1].seenCtx on active-VMID rebind.
#   2. PhxAccel.kext (/Library/Extensions/PhxAccel.kext + AuxKC via /Users/Shared/gpu/kinst.sh):
#      - Adds brightness-probe / linear-brightness-probe parameters to PhxBacklight so
#        CoreDisplay::Display::GetUserBrightness() no longer errors (0xe00002c7) -> 1.0 max.
#      - Syncs brightness/linear-brightness/usable-linear-brightness & guards 16-bit PWM wrap.
#   3. /Users/Shared/gpu/hdmi/{phxs0ixd,edp-on.sh}:
#      - phxs0ixd logs lvl=X/1024 alongside PWM duty.
#      - edp-on.sh records HEALTH[pre-ws / ws-stalled / post-wake] snapshots to s0i3-edpon.log.
#
# Safety (AGENTS.md red lines):
#   - ONLY updates OC_EFI/EFI/OC/Kexts/PhxBringup.kext (NEVER touches config.plist, Linux,
#     rEFInd, Windows, or /System/ SSV), /Library/Extensions/PhxAccel.kext, and
#     /Users/Shared/gpu/hdmi/{phxs0ixd,edp-on.sh}.
#   - Backs up OC_EFI config.plist + old PhxBringup.kext (APFS + FAT32 Ubuntu rescue script),
#     plus old PhxAccel.kext, phxs0ixd, and edp-on.sh, with automatic trap rollback.
#
# Usage:
#   bash scripts/macos/install_s0i3_wake_backlight_fix.sh --preflight-only
#   sudo bash scripts/macos/install_s0i3_wake_backlight_fix.sh
#   sudo bash scripts/macos/install_s0i3_wake_backlight_fix.sh --rollback [BACKUP_DIR]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BR_SRC="$REPO_ROOT/scripts/macos/build-out/phxs0ix/PhxBringup.kext"
ACCEL_SRC="$REPO_ROOT/scripts/macos/build-out/ext-display/PhxAccel.kext"
DAEMON_SRC="$REPO_ROOT/scripts/macos/ext-display/phxs0ixd"
EDPON_SRC="$REPO_ROOT/scripts/macos/ext-display/edp-on.sh"

OC_DEV="/dev/disk0s2"
ACCEL_DST="/Library/Extensions/PhxAccel.kext"
HDMI_DST="/Users/Shared/gpu/hdmi"
KINST="/Users/Shared/gpu/kinst.sh"
BACKUP_LINK="/Users/Shared/gpu/backup-pre-b69-blprobe-latest"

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

preflight_artifacts() {
    echo "=== [1/5] 预检 PhxBringup Build 69 / PhxAccel / phxs0ixd / edp-on.sh ==="
    [[ -x "$KINST" ]] || { echo "ERROR: 缺少 $KINST" >&2; exit 1; }
    for kspec in \
        "$BR_SRC:Contents/MacOS/PhxBringup" \
        "$ACCEL_SRC:Contents/MacOS/PhxAccel"; do
        IFS=':' read -r kdir kbin <<< "$kspec"
        [[ -d "$kdir" && -f "$kdir/$kbin" && -f "$kdir/Contents/Info.plist" ]] || {
            echo "ERROR: 缺少有效 kext: $kdir" >&2; exit 1
        }
        file "$kdir/$kbin" | grep -Fq "Mach-O 64-bit kext bundle x86_64" || {
            echo "ERROR: kext 架构异常: $kdir/$kbin" >&2; exit 1
        }
        codesign --verify --strict "$kdir"
        plutil -lint "$kdir/Contents/Info.plist" >/dev/null
        if [[ -n "$(find "$kdir" -name '*.bak*' -o -name '*.orig' -o -name '*.tmp')" ]]; then
            echo "ERROR: $kdir 内含残留备份/临时文件" >&2; exit 1
        fi
    done

    local br_nm br_str accel_nm accel_str minos_out
    br_nm="$(nm "$BR_SRC/Contents/MacOS/PhxBringup")"
    for sym in \
        gcS0i3RestoreIfReset \
        sysctl__debug_phx_wake_fence_ok \
        sysctl__debug_phx_pm_gc_s0i3_restores \
        sysctl__debug_phx_compute_acquire \
        sysctl__debug_phx_irq_stat \
        sysctl__debug_phx_vm_diag \
        ihEnableHwLocked \
        killWavesBurst; do
        grep -Fq "$sym" <<< "$br_nm" || { echo "ERROR: PhxBringup 缺少符号: $sym" >&2; exit 1; }
    done
    br_str="$(strings "$BR_SRC/Contents/MacOS/PhxBringup")"
    grep -Fq "bit0=gfx, bit1=compute" <<< "$br_str" || {
        echo "ERROR: PhxBringup 缺少 Build 69 wakeFenceOk 双队列活检" >&2; exit 1
    }

    accel_nm="$(nm "$ACCEL_SRC/Contents/MacOS/PhxAccel")"
    for sym in \
        sysctl__debug_phxfb_bl_dark \
        sysctl__debug_phxfb_wake \
        sysctl__debug_phx_av1_cap \
        sysctl__debug_phx_hevc_boardid \
        sysctl__debug_phxfb_zerocopy \
        sysctl__debug_phxfb_wake_deflash \
        sysctl__debug_phxfb_async_flip \
        sysctl__debug_phxfb3_config \
        gIopAsyncFlipVblSeq; do
        grep -Fq "$sym" <<< "$accel_nm" || { echo "ERROR: PhxAccel 缺少符号: $sym" >&2; exit 1; }
    done
    accel_str="$(strings "$ACCEL_SRC/Contents/MacOS/PhxAccel")"
    grep -Fq "brightness-probe" <<< "$accel_str" || { echo "ERROR: PhxAccel 缺少 brightness-probe" >&2; exit 1; }
    grep -Fq "linear-brightness-probe" <<< "$accel_str" || { echo "ERROR: PhxAccel 缺少 linear-brightness-probe" >&2; exit 1; }
    if nm -u "$ACCEL_SRC/Contents/MacOS/PhxAccel" | grep -q "ProbeKey"; then
        echo "ERROR: PhxAccel 不应引入外部 ProbeKey KPI 符号依赖" >&2; exit 1
    fi

    [[ -x "$DAEMON_SRC" ]] || { echo "ERROR: 缺少有效 phxs0ixd: $DAEMON_SRC" >&2; exit 1; }
    file "$DAEMON_SRC" | grep -Fq "Mach-O 64-bit executable x86_64" || { echo "ERROR: phxs0ixd 非 x86_64" >&2; exit 1; }
    minos_out="$(otool -l "$DAEMON_SRC" | grep -A4 LC_BUILD_VERSION)"
    grep -Fq "minos 15.0" <<< "$minos_out" || { echo "ERROR: phxs0ixd minos 不是 15.0" >&2; exit 1; }
    "$DAEMON_SRC" --check-gpu-sleeping | grep -Fq "gpu_is_sleeping=0"

    bash -n "$EDPON_SRC"
    grep -Fq "log_wake_health" "$EDPON_SRC" || { echo "ERROR: edp-on.sh 缺少 log_wake_health" >&2; exit 1; }

    local br_uuid accel_uuid
    br_uuid="$(otool -l "$BR_SRC/Contents/MacOS/PhxBringup" | awk '/uuid /{print $2; exit}')"
    accel_uuid="$(otool -l "$ACCEL_SRC/Contents/MacOS/PhxAccel" | awk '/uuid /{print $2; exit}')"
    echo "  [OK] PhxBringup B69 (UUID=$br_uuid) + PhxAccel (UUID=$accel_uuid) + phxs0ixd (minos 15.0) + edp-on.sh 预检全部通过"
}

if [[ "$MODE" == "preflight" ]]; then
    preflight_artifacts
    exit 0
fi

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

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

OC_MNT=""
NEED_UNMOUNT=0
COMMITTED=0
BR_SWAPPED=0
ACCEL_SWAPPED=0
USR_SWAPPED=0

if [[ "$MODE" == "rollback" ]]; then
    [[ -n "$ROLLBACK_DIR" ]] || ROLLBACK_DIR="$BACKUP_LINK"
    [[ -d "$ROLLBACK_DIR/PhxBringup.kext" && -d "$ROLLBACK_DIR/PhxAccel.kext" ]] || {
        echo "ERROR: 找不到有效备份目录: $ROLLBACK_DIR" >&2; exit 1
    }
    mount_oc_efi
    echo "=== 正在从 $ROLLBACK_DIR 回滚 ==="
    rm -rf "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
    ditto "$ROLLBACK_DIR/PhxBringup.kext" "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
    codesign --verify --strict "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
    if [[ -f "$ROLLBACK_DIR/edp-on.sh" ]]; then
        install -m 0755 -o root -g wheel "$ROLLBACK_DIR/edp-on.sh" "$HDMI_DST/edp-on.sh"
    fi
    if [[ -f "$ROLLBACK_DIR/phxs0ixd" ]]; then
        install -m 0755 -o root -g wheel "$ROLLBACK_DIR/phxs0ixd" "$HDMI_DST/phxs0ixd"
        launchctl kickstart -k system/local.phxs0ixd 2>/dev/null || true
    fi
    rm -rf "$ACCEL_DST"
    ditto "$ROLLBACK_DIR/PhxAccel.kext" "$ACCEL_DST"
    chown -R root:wheel "$ACCEL_DST"
    chmod -R go-w "$ACCEL_DST"
    codesign --verify --strict "$ACCEL_DST"
    "$KINST"
    sync
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
    echo "✅ 回滚完成！请重启生效：sudo shutdown -r now"
    exit 0
fi

preflight_artifacts

TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/gpu/backup-pre-b69-blprobe-$TS"

cleanup() {
    local rc=$?
    if [[ $COMMITTED -eq 0 ]]; then
        echo "WARNING: 安装中断 (rc=$rc)，正在自动回滚..." >&2
        if [[ $BR_SWAPPED -eq 1 && -n "$OC_MNT" && -d "$BACKUP_DIR/PhxBringup.kext" ]]; then
            rm -rf "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext" || true
            ditto "$BACKUP_DIR/PhxBringup.kext" "$OC_MNT/EFI/OC/Kexts/PhxBringup.kext" || true
        fi
        if [[ $USR_SWAPPED -eq 1 ]]; then
            [[ -f "$BACKUP_DIR/edp-on.sh" ]] && install -m 0755 -o root -g wheel "$BACKUP_DIR/edp-on.sh" "$HDMI_DST/edp-on.sh" || true
            [[ -f "$BACKUP_DIR/phxs0ixd" ]] && install -m 0755 -o root -g wheel "$BACKUP_DIR/phxs0ixd" "$HDMI_DST/phxs0ixd" || true
            launchctl kickstart -k system/local.phxs0ixd 2>/dev/null || true
        fi
        if [[ $ACCEL_SWAPPED -eq 1 && -d "$BACKUP_DIR/PhxAccel.kext" ]]; then
            rm -rf "$ACCEL_DST"
            ditto "$BACKUP_DIR/PhxAccel.kext" "$ACCEL_DST"
            chown -R root:wheel "$ACCEL_DST" || true
            chmod -R go-w "$ACCEL_DST" || true
        fi
    fi
    if [[ "$NEED_UNMOUNT" -eq 1 && -n "$OC_MNT" ]]; then
        sync || true
        diskutil unmount "$OC_DEV" >/dev/null 2>&1 || true
    fi
    return "$rc"
}
trap cleanup EXIT

echo "=== [2/5] 挂载 OC_EFI 并备份 config.plist / 旧版 kext / 守护程序 ==="
mount_oc_efi
CFG="$OC_MNT/EFI/OC/config.plist"
BR_DST="$OC_MNT/EFI/OC/Kexts/PhxBringup.kext"
[[ -f "$CFG" && -d "$BR_DST" ]] || { echo "ERROR: OC_EFI 缺少 $CFG 或 $BR_DST" >&2; exit 1; }

mkdir -p "$BACKUP_DIR"
cp -p "$CFG" "$OC_MNT/EFI/OC/config.plist.bak-$TS"
cp -p "$CFG" "$BACKUP_DIR/config.plist"
ditto "$BR_DST" "$BACKUP_DIR/PhxBringup.kext"
ditto "$ACCEL_DST" "$BACKUP_DIR/PhxAccel.kext"
cp -p "$HDMI_DST/phxs0ixd" "$BACKUP_DIR/phxs0ixd"
cp -p "$HDMI_DST/edp-on.sh" "$BACKUP_DIR/edp-on.sh"
ln -sfn "$BACKUP_DIR" "$BACKUP_LINK"

UBU_BAK_DIR="$OC_MNT/EFI/OC/Kexts-Backup-PreB69"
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
echo "✅ OC_EFI PhxBringup.kext 已恢复，请卸载后重启。"
UBUEOF
    chmod +x "$UBU_BAK_DIR/restore_from_ubuntu.sh" 2>/dev/null || true
    echo "  Ubuntu FAT32 应急恢复包: EFI/OC/Kexts-Backup-PreB69/"
fi

echo "=== [3/5] 部署 PhxBringup.kext Build 69 至 OC_EFI ==="
BR_SWAPPED=1
rm -rf "$BR_DST"
ditto "$BR_SRC" "$BR_DST"
codesign --verify --strict "$BR_DST"

echo "=== [4/5] 更新 phxs0ixd 与 edp-on.sh ==="
install -m 0755 -o root -g wheel "$EDPON_SRC" "$HDMI_DST/edp-on.sh"
install -m 0755 -o root -g wheel "$DAEMON_SRC" "$HDMI_DST/phxs0ixd"
USR_SWAPPED=1
launchctl kickstart -k system/local.phxs0ixd

echo "=== [5/5] 安装 PhxAccel.kext 并重建 AuxKC ==="
rm -rf "$ACCEL_DST"
ditto "$ACCEL_SRC" "$ACCEL_DST"
chown -R root:wheel "$ACCEL_DST"
chmod -R go-w "$ACCEL_DST"
codesign --verify --strict "$ACCEL_DST"
ACCEL_SWAPPED=1
"$KINST"
sync
COMMITTED=1

cat <<EOF

✅ PhxBringup Build 69 + PhxAccel 背光探针修复 + phxs0ixd/edp-on.sh 已全部部署！
- 备份目录：$BACKUP_DIR
- phxs0ixd 与 edp-on.sh 已即时生效；PhxBringup Build 69 与新版 PhxAccel.kext 重启后生效。
- 如需一键回滚：sudo bash $REPO_ROOT/scripts/macos/install_s0i3_wake_backlight_fix.sh --rollback
EOF
