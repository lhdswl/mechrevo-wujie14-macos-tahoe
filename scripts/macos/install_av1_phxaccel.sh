#!/usr/bin/env bash
# install_av1_phxaccel.sh — Deploy PhxAccel.kext (debug.phx_av1_cap / IOAVDAV1DecodeCapabilities)
# and updated phxcppcd.sh (kill-switch sync for AV1/VCN) so Safari (com.apple.WebKit.GPU) and
# bare CLI tools see VTIsHardwareDecodeSupported('av01') == YES on Call #1.
#
# Strict Red Lines (AGENTS.md):
#   - ONLY touches /Library/Extensions/PhxAccel.kext (+ AuxKC via /Users/Shared/gpu/kinst.sh)
#     and /Users/Shared/gpu/phxcppcd.sh.
#   - NEVER touches OC_EFI, config.plist, /System/ (SSV), Linux, rEFInd, or Windows.
#   - Automatic backup + automatic rollback on error + 1-command --rollback.
#
# Usage:
#   bash scripts/macos/install_av1_phxaccel.sh --preflight-only
#   sudo bash scripts/macos/install_av1_phxaccel.sh
#   sudo bash scripts/macos/install_av1_phxaccel.sh --rollback [BACKUP_DIR]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
ACCEL_SRC="$REPO_ROOT/scripts/macos/build-out/ext-display/PhxAccel.kext"
CPPC_SRC="$REPO_ROOT/scripts/macos/phxcppcd.sh"
ACCEL_DST="/Library/Extensions/PhxAccel.kext"
CPPC_DST="/Users/Shared/gpu/phxcppcd.sh"
KINST="/Users/Shared/gpu/kinst.sh"
BACKUP_LINK="/Users/Shared/gpu/backup-pre-av1-phxaccel-latest"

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
    echo "=== [1/4] 预检 PhxAccel.kext 与 phxcppcd.sh ==="
    [[ -x "$KINST" ]] || { echo "ERROR: 缺少 $KINST" >&2; exit 1; }
    [[ -d "$ACCEL_SRC" && -f "$ACCEL_SRC/Contents/MacOS/PhxAccel" && -f "$ACCEL_SRC/Contents/Info.plist" ]] || {
        echo "ERROR: 缺少有效 PhxAccel.kext: $ACCEL_SRC" >&2
        exit 1
    }
    [[ -f "$CPPC_SRC" ]] || { echo "ERROR: 缺少 $CPPC_SRC" >&2; exit 1; }

    local file_out nm_out str_out
    file_out="$(file "$ACCEL_SRC/Contents/MacOS/PhxAccel")"
    grep -Fq "Mach-O 64-bit kext bundle x86_64" <<< "$file_out" || {
        echo "ERROR: PhxAccel 架构异常: $file_out" >&2
        exit 1
    }
    codesign --verify --strict "$ACCEL_SRC"
    plutil -lint "$ACCEL_SRC/Contents/Info.plist" >/dev/null
    if [[ -n "$(find "$ACCEL_SRC" -name '*.bak*' -o -name '*.orig' -o -name '*.tmp')" ]]; then
        echo "ERROR: $ACCEL_SRC 内含残留临时/备份文件" >&2
        exit 1
    fi
    for key in 15bf1002 PhxVADriver IOGVAHEVCEncode IOGVAVP9Decode; do
        grep -Fq "$key" "$ACCEL_SRC/Contents/Info.plist" || {
            echo "ERROR: PhxAccel Info.plist 缺少关键字段: $key" >&2
            exit 1
        }
    done
    nm_out="$(nm "$ACCEL_SRC/Contents/MacOS/PhxAccel")"
    for sym in \
        sysctl__debug_phx_av1_cap \
        sysctl__debug_phx_hevc_boardid \
        sysctl__debug_phxfb_zerocopy \
        sysctl__debug_phxfb_async_flip \
        sysctl__debug_phxfb1_hw \
        sysctl__debug_phxfb1_config \
        sysctl__debug_phxfb2_config \
        sysctl__debug_phxfb3_config \
        sysctl__debug_phxfb_zc_flips_h3 \
        gIopAsyncFlipVblSeq; do
        grep -Fq "$sym" <<< "$nm_out" || {
            echo "ERROR: PhxAccel 缺少符号: $sym" >&2
            exit 1
        }
    done
    str_out="$(strings "$ACCEL_SRC/Contents/MacOS/PhxAccel")"
    grep -Fq "IOAVDAV1DecodeCapabilities" <<< "$str_out" || {
        echo "ERROR: PhxAccel 缺少 IOAVDAV1DecodeCapabilities 字符串" >&2
        exit 1
    }
    grep -Fq -- "-phx_no_av1_cap" <<< "$str_out" || {
        echo "ERROR: PhxAccel 缺少 -phx_no_av1_cap boot-arg 开关" >&2
        exit 1
    }

    bash -n "$CPPC_SRC"
    grep -Fq "debug.phx_av1_cap" "$CPPC_SRC" || {
        echo "ERROR: phxcppcd.sh 缺少 debug.phx_av1_cap 同步逻辑" >&2
        exit 1
    }
    local uuid
    uuid="$(otool -l "$ACCEL_SRC/Contents/MacOS/PhxAccel" | awk '/uuid /{print $2; exit}')"
    echo "  [OK] PhxAccel.kext (UUID=$uuid) 与 phxcppcd.sh 预检全部通过"
}

if [[ "$MODE" == "preflight" ]]; then
    preflight_artifacts
    exit 0
fi

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行本脚本" >&2
    exit 1
fi

if [[ "$MODE" == "rollback" ]]; then
    if [[ -z "$ROLLBACK_DIR" ]]; then
        ROLLBACK_DIR="$BACKUP_LINK"
    fi
    if [[ ! -d "$ROLLBACK_DIR" || ! -d "$ROLLBACK_DIR/PhxAccel.kext" ]]; then
        echo "ERROR: 找不到有效备份目录: $ROLLBACK_DIR" >&2
        exit 1
    fi
    echo "=== 正在从 $ROLLBACK_DIR 回滚 PhxAccel.kext 与 phxcppcd.sh ==="
    if [[ -f "$ROLLBACK_DIR/phxcppcd.sh" ]]; then
        install -m 0755 -o root -g wheel "$ROLLBACK_DIR/phxcppcd.sh" "$CPPC_DST"
        launchctl kickstart -k system/local.phxcppcd 2>/dev/null || true
        echo "  [OK] 已恢复 phxcppcd.sh 并重启 local.phxcppcd"
    fi
    rm -rf "$ACCEL_DST"
    ditto "$ROLLBACK_DIR/PhxAccel.kext" "$ACCEL_DST"
    chown -R root:wheel "$ACCEL_DST"
    chmod -R go-w "$ACCEL_DST"
    codesign --verify --strict "$ACCEL_DST"
    echo "  正在调用 $KINST 重建 AuxKC..."
    "$KINST"
    sync
    echo "✅ 回滚完成！请重启生效：sudo shutdown -r now"
    exit 0
fi

preflight_artifacts

TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/gpu/backup-pre-av1-phxaccel-$TS"
COMMITTED=0
CPPC_SWAPPED=0
ACCEL_SWAPPED=0

cleanup() {
    local rc=$?
    if [[ "$COMMITTED" -eq 0 ]]; then
        echo "WARNING: 安装未完成 (rc=$rc)，正在自动回滚..." >&2
        if [[ "$CPPC_SWAPPED" -eq 1 && -f "$BACKUP_DIR/phxcppcd.sh" ]]; then
            install -m 0755 -o root -g wheel "$BACKUP_DIR/phxcppcd.sh" "$CPPC_DST" 2>/dev/null || true
            launchctl kickstart -k system/local.phxcppcd 2>/dev/null || true
        fi
        if [[ "$ACCEL_SWAPPED" -eq 1 && -d "$BACKUP_DIR/PhxAccel.kext" ]]; then
            rm -rf "$ACCEL_DST" 2>/dev/null || true
            ditto "$BACKUP_DIR/PhxAccel.kext" "$ACCEL_DST" 2>/dev/null || true
            chown -R root:wheel "$ACCEL_DST" 2>/dev/null || true
            chmod -R go-w "$ACCEL_DST" 2>/dev/null || true
            "$KINST" >/dev/null 2>&1 || true
        fi
    fi
}
trap cleanup EXIT

echo "=== [2/4] 备份当前 PhxAccel.kext 与 phxcppcd.sh ==="
mkdir -p "$BACKUP_DIR"
ditto "$ACCEL_DST" "$BACKUP_DIR/PhxAccel.kext"
cp -p "$CPPC_DST" "$BACKUP_DIR/phxcppcd.sh"
ln -sfn "$BACKUP_DIR" "$BACKUP_LINK"
echo "  备份目录: $BACKUP_DIR (软链: $BACKUP_LINK)"

echo "=== [3/4] 部署 phxcppcd.sh（同步 AV1/VCN kill-switch -> debug.phx_av1_cap）==="
CPPC_SWAPPED=1
install -m 0755 -o root -g wheel "$CPPC_SRC" "$CPPC_DST"
launchctl kickstart -k system/local.phxcppcd 2>/dev/null || true
echo "  [OK] phxcppcd.sh 已更新并重启 local.phxcppcd"

echo "=== [4/4] 部署 /Library/Extensions/PhxAccel.kext 并重建 AuxKC ==="
ACCEL_SWAPPED=1
rm -rf "$ACCEL_DST"
ditto "$ACCEL_SRC" "$ACCEL_DST"
chown -R root:wheel "$ACCEL_DST"
chmod -R go-w "$ACCEL_DST"
codesign --verify --strict "$ACCEL_DST"
ACCEL_UUID="$(otool -l "$ACCEL_DST/Contents/MacOS/PhxAccel" | awk '/uuid /{print $2; exit}')"

echo "  正在调用 $KINST 重建 AuxKC（请稍候）..."
if ! "$KINST"; then
    echo "ERROR: $KINST 失败，/var/log/phx-kmutil.log 尾部：" >&2
    tail -n 20 /var/log/phx-kmutil.log >&2 2>/dev/null || true
    exit 1
fi

sync
COMMITTED=1

echo ""
echo "✅ PhxAccel.kext (UUID=$ACCEL_UUID, 含 debug.phx_av1_cap) 与 phxcppcd.sh 部署并重建 AuxKC 完成！"
echo "   （未修改 OC_EFI / config.plist / -v / SSV）"
echo ""
echo "请重启使新 AuxKC 生效："
echo "   sudo shutdown -r now"
echo ""
echo "应急关闭开关："
echo "   运行时:   touch /Users/Shared/gpu/av1-hw-off  (或 sudo sysctl -w debug.phx_av1_cap=0)"
echo "   启动参数: -phx_no_av1_cap"
echo "   一键回滚: sudo bash $REPO_ROOT/scripts/macos/install_av1_phxaccel.sh --rollback"
