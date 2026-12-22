#!/bin/bash
# install_security_hardening_hot.sh — Hot-deploy Batch 1 (security & daemon hardening)
# and Batch 2 (NVMTLDriver + PhxVA/AV1 codecs + WujieBar.app) WITHOUT rebooting.
#
# Usage:
#   sudo bash scripts/macos/install_security_hardening_hot.sh
#   sudo bash scripts/macos/install_security_hardening_hot.sh --rollback [backup_dir]
#
# Safety:
#   - Never touches EFI/OC, kernel kexts, AuxKC, or any other partition.
#   - Verifies arch (x86_64), minos (15.0), strict codesign, bash -n, and plutil -lint BEFORE swap.
#   - Creates a complete timestamped backup under /Users/Shared/gpu/backup-pre-hardening-<TS>
#     (+ symlink backup-pre-hardening-latest) with an automatic EXIT rollback trap on failure.

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GPU_DIR="/Users/Shared/gpu"
HDMI_DIR="$GPU_DIR/hdmi"
RUN_DIR="$GPU_DIR/.run"
CTL_DIR="$GPU_DIR/ctl"
HDMI_STATE_DIR="/Users/Shared/hdmi"
PHXGPU_DIR="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
CONSOLE_USER="$(stat -f%Su /dev/console 2>/dev/null || true)"
[[ -z "$CONSOLE_USER" || "$CONSOLE_USER" == "root" ]] && CONSOLE_USER="${SUDO_USER:-$(id -un 501 2>/dev/null || echo root)}"
CONSOLE_UID="$(id -u "$CONSOLE_USER" 2>/dev/null || echo 501)"

# ---- Rollback mode --------------------------------------------------------------------
if [[ "${1:-}" == "--rollback" ]]; then
    BK="${2:-$GPU_DIR/backup-pre-hardening-latest}"
    [[ -L "$BK" ]] && BK="$(readlink "$BK")"
    if [[ ! -d "$BK" ]]; then
        echo "ERROR: 未找到备份目录: $BK" >&2
        exit 1
    fi
    echo "=== 正在从 $BK 回滚 Batch 1+2 热更新 ==="
    launchctl bootout system/local.phxcppcd 2>/dev/null || true
    launchctl bootout system/local.hdmid 2>/dev/null || true
    launchctl bootout system/local.phxs0ixd 2>/dev/null || true

    for f in phxcppcd.sh phxboot.sh kinst.sh full.sh; do
        [[ -f "$BK/gpu/$f" ]] && cp -p "$BK/gpu/$f" "$GPU_DIR/$f"
    done
    [[ -f "$BK/LaunchDaemons/local.phxcppcd.plist" ]] && cp -p "$BK/LaunchDaemons/local.phxcppcd.plist" /Library/LaunchDaemons/local.phxcppcd.plist
    for f in dmubboot phxs0ixd edp-on.sh hdmid.sh dp-on.sh hdmi-on.sh; do
        [[ -f "$BK/hdmi/$f" ]] && cp -p "$BK/hdmi/$f" "$HDMI_DIR/$f"
    done
    for b in NVMTLDriver.bundle PhxVADriver.bundle AMDRadeonVADriver2.bundle; do
        if [[ -d "$BK/PhxGPU/$b" ]]; then
            rm -rf "$PHXGPU_DIR/$b"
            ditto "$BK/PhxGPU/$b" "$PHXGPU_DIR/$b"
        fi
    done
    if [[ -d "$BK/Applications/PhxMediaExtensions.app" ]]; then
        rm -rf /Applications/PhxMediaExtensions.app
        ditto "$BK/Applications/PhxMediaExtensions.app" /Applications/PhxMediaExtensions.app
    fi
    if [[ -d "$BK/Applications/WujieBar.app" ]]; then
        pkill -x WujieBar 2>/dev/null || true
        rm -rf /Applications/WujieBar.app
        ditto "$BK/Applications/WujieBar.app" /Applications/WujieBar.app
    fi

    launchctl bootstrap system /Library/LaunchDaemons/local.phxcppcd.plist 2>/dev/null || true
    launchctl bootstrap system /Library/LaunchDaemons/local.hdmid.plist 2>/dev/null || true
    launchctl bootstrap system /Library/LaunchDaemons/local.phxs0ixd.plist 2>/dev/null || true
    killall -9 VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
    if [[ -d /Applications/WujieBar.app ]]; then
        launchctl asuser "$CONSOLE_UID" /usr/bin/open -a /Applications/WujieBar.app 2>/dev/null || true
    fi
    echo "✅ 已完成回滚: $BK"
    exit 0
fi

# ---- Artifact paths -------------------------------------------------------------------
SRC_DMUBBOOT="$REPO_ROOT/scripts/macos/ext-display/dmubboot"
SRC_PHXS0IXD="$REPO_ROOT/scripts/macos/ext-display/phxs0ixd"
SRC_NVMTL="$REPO_ROOT/scripts/macos/build-out/nvmtl/NVMTLDriver.new"
SRC_PHXVA="$REPO_ROOT/scripts/macos/build-out/phxva/PhxVADriver.bundle"
SRC_AMDVA="$REPO_ROOT/scripts/macos/build-out/phxva/AMDRadeonVADriver2.bundle"
SRC_AV1APP="$REPO_ROOT/apps/PhxMediaExtensions/PhxMediaExtensions.app"
SRC_WUJIEBAR="$REPO_ROOT/apps/WujieBar/WujieBar.app"

SRC_CPPCD="$REPO_ROOT/scripts/macos/phxcppcd.sh"
SRC_CPPCD_PLIST="$REPO_ROOT/scripts/macos/runtime/LaunchDaemons/local.phxcppcd.plist"
SRC_PHXBOOT="$REPO_ROOT/scripts/macos/runtime/phxboot.sh"
SRC_KINST="$REPO_ROOT/scripts/macos/runtime/kinst.sh"
SRC_FULL="$REPO_ROOT/scripts/macos/runtime/full.sh"
SRC_EDPON="$REPO_ROOT/scripts/macos/ext-display/edp-on.sh"
SRC_HDMID="$REPO_ROOT/scripts/macos/ext-display/hdmid.sh"
SRC_DPON="$REPO_ROOT/scripts/macos/ext-display/dp-on.sh"
SRC_HDMION="$REPO_ROOT/scripts/macos/ext-display/hdmi-on.sh"

TS="$(date +%Y%m%d-%H%M%S)"
BK_DIR="$GPU_DIR/backup-pre-hardening-$TS"
BK_LINK="$GPU_DIR/backup-pre-hardening-latest"
COMMITTED=0
SWAPPED_ANY=0

rollback_on_fail() {
    local rc=$?
    if [[ "$COMMITTED" -eq 0 && "$SWAPPED_ANY" -eq 1 && -d "$BK_DIR" ]]; then
        echo "WARNING: 热更新中途失败 (rc=$rc)，正在自动回滚至 $BK_DIR ..." >&2
        bash "$0" --rollback "$BK_DIR" >&2 || true
    fi
}
trap rollback_on_fail EXIT

check_bin() {
    local bin="$1"
    local label="$2"
    [[ -f "$bin" ]] || { echo "ERROR: 缺少 $label ($bin)" >&2; exit 1; }
    file "$bin" | grep -Fq "x86_64" || { echo "ERROR: $label 非 x86_64" >&2; exit 1; }
    otool -l "$bin" | grep -A4 LC_BUILD_VERSION | grep -Fq "minos 15.0" || {
        echo "ERROR: $label minos 不是 15.0" >&2
        otool -l "$bin" | grep -A5 LC_BUILD_VERSION >&2 || true
        exit 1
    }
}

echo "=== [1/6] 预检全部 Batch 1+2 产物 (x86_64 / minos 15.0 / 签名 / 语法) ==="
check_bin "$SRC_DMUBBOOT" "dmubboot"
check_bin "$SRC_PHXS0IXD" "phxs0ixd"
check_bin "$SRC_NVMTL"    "NVMTLDriver.new"
check_bin "$SRC_PHXVA/Contents/MacOS/PhxVADriver" "PhxVADriver"
check_bin "$SRC_AMDVA/Contents/MacOS/AMDRadeonVADriver2" "AMDRadeonVADriver2"
check_bin "$SRC_AV1APP/Contents/Extensions/PhxAV1Decoder.appex/Contents/MacOS/PhxAV1Decoder" "PhxAV1Decoder"
check_bin "$SRC_WUJIEBAR/Contents/MacOS/WujieBar" "WujieBar"

for target in "$SRC_DMUBBOOT" "$SRC_PHXS0IXD" "$SRC_NVMTL" "$SRC_PHXVA" "$SRC_AMDVA" "$SRC_AV1APP" "$SRC_WUJIEBAR"; do
    codesign --verify --strict "$target"
done
codesign --verify --deep --strict "$SRC_AV1APP"
codesign --verify --deep --strict "$SRC_WUJIEBAR"

nm -gU "$SRC_PHXVA/Contents/MacOS/PhxVADriver" | grep -Fq "_AVD_CreateAVDAccelerator"
nm -gU "$SRC_AMDVA/Contents/MacOS/AMDRadeonVADriver2" | grep -Fq "_AVD_CreateAVDAccelerator"

for sh in "$SRC_CPPCD" "$SRC_PHXBOOT" "$SRC_KINST" "$SRC_FULL" "$SRC_EDPON" "$SRC_HDMID" "$SRC_DPON" "$SRC_HDMION"; do
    [[ -f "$sh" ]] || { echo "ERROR: 缺少脚本 $sh" >&2; exit 1; }
    bash -n "$sh"
done
plutil -lint "$SRC_CPPCD_PLIST" >/dev/null
echo "  [OK] 全部预检通过 (console_user=$CONSOLE_USER uid=$CONSOLE_UID)"

echo "=== [2/6] 创建完整备份 -> $BK_DIR ==="
mkdir -p "$BK_DIR/gpu" "$BK_DIR/LaunchDaemons" "$BK_DIR/hdmi" "$BK_DIR/PhxGPU" "$BK_DIR/Applications"
for f in phxcppcd.sh phxboot.sh kinst.sh full.sh; do
    [[ -f "$GPU_DIR/$f" ]] && cp -p "$GPU_DIR/$f" "$BK_DIR/gpu/$f"
done
[[ -f /Library/LaunchDaemons/local.phxcppcd.plist ]] && cp -p /Library/LaunchDaemons/local.phxcppcd.plist "$BK_DIR/LaunchDaemons/"
for f in dmubboot phxs0ixd edp-on.sh hdmid.sh dp-on.sh hdmi-on.sh; do
    [[ -f "$HDMI_DIR/$f" ]] && cp -p "$HDMI_DIR/$f" "$BK_DIR/hdmi/$f"
done
for b in NVMTLDriver.bundle PhxVADriver.bundle AMDRadeonVADriver2.bundle; do
    [[ -d "$PHXGPU_DIR/$b" ]] && ditto "$PHXGPU_DIR/$b" "$BK_DIR/PhxGPU/$b"
done
[[ -d /Applications/PhxMediaExtensions.app ]] && ditto /Applications/PhxMediaExtensions.app "$BK_DIR/Applications/PhxMediaExtensions.app"
[[ -d /Applications/WujieBar.app ]] && ditto /Applications/WujieBar.app "$BK_DIR/Applications/WujieBar.app"
ln -sfn "$BK_DIR" "$BK_LINK"
echo "  [OK] 备份完成 (软链: $BK_LINK)"

echo "=== [3/6] 收紧运行目录与控制桥安全边界 ==="
mkdir -p "$RUN_DIR" "$CTL_DIR" "$HDMI_STATE_DIR"
chown root:wheel "$RUN_DIR" "$HDMI_STATE_DIR"
chmod 0755 "$RUN_DIR" "$HDMI_STATE_DIR"
chown "$CONSOLE_USER:staff" "$CTL_DIR"
chmod 0750 "$CTL_DIR"
# 清理可能残留的符号链接（防预置 symlink 攻击）
find "$CTL_DIR" "$HDMI_STATE_DIR" "$RUN_DIR" -maxdepth 1 -type l -delete 2>/dev/null || true
echo "  [OK] $RUN_DIR (0755 root:wheel), $HDMI_STATE_DIR (0755 root:wheel), $CTL_DIR (0750 $CONSOLE_USER:staff)"

echo "=== [4/6] 更新系统守护进程、运行时脚本与 LaunchDaemon ==="
SWAPPED_ANY=1
launchctl bootout system/local.phxcppcd 2>/dev/null || true
launchctl bootout system/local.hdmid 2>/dev/null || true
launchctl bootout system/local.phxs0ixd 2>/dev/null || true
sleep 0.5

install -m 0755 -o root -g wheel "$SRC_CPPCD"   "$GPU_DIR/phxcppcd.sh"
install -m 0755 -o root -g wheel "$SRC_PHXBOOT" "$GPU_DIR/phxboot.sh"
install -m 0755 -o root -g wheel "$SRC_KINST"   "$GPU_DIR/kinst.sh"
install -m 0755 -o root -g wheel "$SRC_FULL"    "$GPU_DIR/full.sh"
install -m 0644 -o root -g wheel "$SRC_CPPCD_PLIST" /Library/LaunchDaemons/local.phxcppcd.plist

install -m 0755 -o root -g wheel "$SRC_DMUBBOOT" "$HDMI_DIR/dmubboot"
install -m 0755 -o root -g wheel "$SRC_PHXS0IXD" "$HDMI_DIR/phxs0ixd"
install -m 0755 -o root -g wheel "$SRC_EDPON"    "$HDMI_DIR/edp-on.sh"
install -m 0755 -o root -g wheel "$SRC_HDMID"    "$HDMI_DIR/hdmid.sh"
install -m 0755 -o root -g wheel "$SRC_DPON"     "$HDMI_DIR/dp-on.sh"
install -m 0755 -o root -g wheel "$SRC_HDMION"   "$HDMI_DIR/hdmi-on.sh"

# 同步安装 wujielidd / phxwaked（仅当系统已有对应文件时覆盖，不强行新建未启用守护）
if [[ -f "$GPU_DIR/wujielidd" && -f "$REPO_ROOT/scripts/macos/build-out/wujielidd" ]]; then
    install -m 0755 -o root -g wheel "$REPO_ROOT/scripts/macos/build-out/wujielidd" "$GPU_DIR/wujielidd"
fi
if [[ -f "$GPU_DIR/phxwaked" && -f "$REPO_ROOT/scripts/macos/build-out/phxwaked" ]]; then
    install -m 0755 -o root -g wheel "$REPO_ROOT/scripts/macos/build-out/phxwaked" "$GPU_DIR/phxwaked"
fi

echo "=== [5/6] 原子热替换 NVMTLDriver / PhxVA / AV1 MediaExtension / WujieBar ==="
# 5a. NVMTLDriver.bundle (先落盘签名校验再原子 mv)
NVMTL_DST="$PHXGPU_DIR/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
NVMTL_STAGE="${NVMTL_DST}.stage-$TS"
cp -f "$SRC_NVMTL" "$NVMTL_STAGE"
chown root:wheel "$NVMTL_STAGE"
chmod 0755 "$NVMTL_STAGE"
codesign --force --sign - "$NVMTL_STAGE"
codesign --verify --strict "$NVMTL_STAGE"
mv -f "$NVMTL_STAGE" "$NVMTL_DST"
codesign --force --sign - "$PHXGPU_DIR/NVMTLDriver.bundle"
codesign --verify --strict "$PHXGPU_DIR/NVMTLDriver.bundle"

# 5b. PhxVADriver.bundle & AMDRadeonVADriver2.bundle (原子目录交换)
for pair in \
    "$SRC_PHXVA:$PHXGPU_DIR/PhxVADriver.bundle" \
    "$SRC_AMDVA:$PHXGPU_DIR/AMDRadeonVADriver2.bundle"; do
    IFS=':' read -r src dst <<< "$pair"
    stg="${dst}.stage-$TS"
    rm -rf "$stg"
    ditto "$src" "$stg"
    chown -R root:wheel "$stg"
    codesign --force --sign - "$stg"
    codesign --verify --strict "$stg"
    rm -rf "${dst}.old-$TS"
    [[ -d "$dst" ]] && mv "$dst" "${dst}.old-$TS"
    mv "$stg" "$dst"
    rm -rf "${dst}.old-$TS"
done

# 5c. PhxMediaExtensions.app (AV1 MediaExtension)
rm -rf /Applications/PhxMediaExtensions.app.stage-"$TS"
ditto "$SRC_AV1APP" /Applications/PhxMediaExtensions.app.stage-"$TS"
chown -R "$CONSOLE_USER:admin" /Applications/PhxMediaExtensions.app.stage-"$TS"
codesign --verify --deep --strict /Applications/PhxMediaExtensions.app.stage-"$TS"
rm -rf /Applications/PhxMediaExtensions.app
mv /Applications/PhxMediaExtensions.app.stage-"$TS" /Applications/PhxMediaExtensions.app
launchctl asuser "$CONSOLE_UID" /usr/bin/pluginkit -a /Applications/PhxMediaExtensions.app/Contents/Extensions/PhxAV1Decoder.appex 2>/dev/null || true
launchctl asuser "$CONSOLE_UID" /usr/bin/pluginkit -e use -i com.wujie14.PhxMediaExtensions.AV1Decoder 2>/dev/null || true

# 5d. WujieBar.app
pkill -x WujieBar 2>/dev/null || true
sleep 0.3
rm -rf /Applications/WujieBar.app.stage-"$TS"
ditto "$SRC_WUJIEBAR" /Applications/WujieBar.app.stage-"$TS"
chown -R root:admin /Applications/WujieBar.app.stage-"$TS"
codesign --verify --deep --strict /Applications/WujieBar.app.stage-"$TS"
rm -rf /Applications/WujieBar.app
mv /Applications/WujieBar.app.stage-"$TS" /Applications/WujieBar.app

echo "=== [6/6] 重载守护进程、刷新 VCN XPC 服务并执行冒烟验证 ==="
launchctl bootstrap system /Library/LaunchDaemons/local.phxcppcd.plist
launchctl bootstrap system /Library/LaunchDaemons/local.hdmid.plist
launchctl bootstrap system /Library/LaunchDaemons/local.phxs0ixd.plist
killall -9 VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
launchctl asuser "$CONSOLE_UID" /usr/bin/open -a /Applications/WujieBar.app 2>/dev/null || true
sleep 1.5

COMMITTED=1

echo "--- 守护进程与服务状态 ---"
for svc in local.phxcppcd local.hdmid local.phxs0ixd; do
    pid="$(launchctl print "system/$svc" 2>/dev/null | awk '/pid =/{print $3; exit}')"
    echo "  $svc: pid=${pid:-UNKNOWN}"
done
pgrep -x WujieBar >/dev/null && echo "  WujieBar.app: running (pid $(pgrep -x WujieBar | tr '\n' ' '))" || echo "  WARNING: WujieBar 未检测到运行，请手动打开 /Applications/WujieBar.app"

if [[ -x "$GPU_DIR/mtlprobe" ]]; then
    echo "--- Metal 3 冒烟验证 (mtlprobe) ---"
    launchctl asuser "$CONSOLE_UID" "$GPU_DIR/mtlprobe" 2>&1 | tail -n 12 || true
fi

echo ""
echo "✅ Batch 1 + Batch 2 热更新部署完成（无需重启）！"
echo "   备份目录: $BK_DIR"
echo "   如需一键回滚:"
echo "   sudo bash $REPO_ROOT/scripts/macos/install_security_hardening_hot.sh --rollback \"$BK_DIR\""
