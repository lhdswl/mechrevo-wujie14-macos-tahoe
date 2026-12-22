#!/usr/bin/env bash
# install_av1_hw_vt.sh — Build, preflight, atomically install, or rollback native
# system-wide macOS VideoToolbox 'av01' hardware decoding on MECHREVO WUJIE 14
# (Radeon 780M VCN 4.0.2):
#   1. PhxAV1VideoDecoder.bundle -> .../CoreTypes.bundle/Contents/Library/PhxGPU/VideoPlugIns/
#      (+ /Library/Video/Plug-Ins symlink)
#   2. NVMTLDriver.bundle -> registers PhxAV1VideoDecoder via VTRegisterVideoDecoderWithInfo('av01')
#      inside Metal/VideoToolbox processes (Safari WebKit.GPU, Chrome, QuickTime, AVFoundation, CLI)
#      while skipping WindowServer and honoring kill-switches.
#
# Zero SSV modifications, zero reboot required.
#
# Usage:
#   bash scripts/macos/install_av1_hw_vt.sh --build-only
#   sudo bash scripts/macos/install_av1_hw_vt.sh
#   sudo bash scripts/macos/install_av1_hw_vt.sh --rollback

set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
SRC_DIR="$REPO_DIR/scripts/macmini/phxva"
STAGE_DIR="$REPO_DIR/build-cache/phxav1-vt/build-$$"
trap 'rm -rf "$STAGE_DIR"' EXIT
BUNDLE_NAME="PhxAV1VideoDecoder.bundle"

PHXGPU_DIR="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
REAL_PARENT="$PHXGPU_DIR/VideoPlugIns"
REAL_BUNDLE="$REAL_PARENT/$BUNDLE_NAME"
LINK_PARENT="/Library/Video/Plug-Ins"
LINK_BUNDLE="$LINK_PARENT/$BUNDLE_NAME"

NVMTL_BUNDLE="$PHXGPU_DIR/NVMTLDriver.bundle"
NVMTL_TARGET="$NVMTL_BUNDLE/Contents/MacOS/NVMTLDriver"
NVMTL_SRC="$REPO_DIR/scripts/macos/build-out/nvmtl/NVMTLDriver.new"
NVMTL_BACKUP="/Users/Shared/gpu/backup-nvmtl-pre-av1/NVMTLDriver"

MODE="install"
for arg in "$@"; do
    case "$arg" in
        --build-only) MODE="build" ;;
        --rollback)   MODE="rollback" ;;
        -h|--help)
            echo "Usage: $0 [--build-only | --rollback]"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

restart_vt_xpc() {
    echo "=== Restarting VTDecoderXPCService instances ==="
    killall VTDecoderXPCService 2>/dev/null || true
}

swap_nvmtl_bundle() {
    local src="$1"
    local stage="${PHXGPU_DIR}/.NVMTLDriver.bundle.new.$$"
    local old="${PHXGPU_DIR}/.NVMTLDriver.bundle.old.$$"
    local swapped=0

    rm -rf "$stage" "$old"
    cp -a "$NVMTL_BUNDLE" "$stage"
    install -m 0755 -o root -g wheel "$src" "$stage/Contents/MacOS/NVMTLDriver"
    chown -R root:wheel "$stage"
    chmod -R go-w "$stage"
    codesign --force --sign - "$stage"
    codesign --verify --strict "$stage"

    if mv "$NVMTL_BUNDLE" "$old"; then
        swapped=1
        if mv "$stage" "$NVMTL_BUNDLE"; then
            codesign --verify --strict "$NVMTL_BUNDLE"
            rm -rf "$old"
        else
            echo "WARNING: NVMTLDriver swap failed; restoring backup..." >&2
            mv -f "$old" "$NVMTL_BUNDLE" 2>/dev/null || true
            rm -rf "$stage"
            return 1
        fi
    else
        rm -rf "$stage"
        return 1
    fi
}

if [[ "$MODE" == "rollback" ]]; then
    if [[ $EUID -ne 0 ]]; then
        echo "ERROR: --rollback requires root (sudo)." >&2
        exit 1
    fi
    echo "=== Rolling back $BUNDLE_NAME + NVMTLDriver.bundle ==="
    rm -rf "$LINK_BUNDLE" "$REAL_BUNDLE"
    rmdir "$REAL_PARENT" 2>/dev/null || true
    if [[ -f "$NVMTL_BACKUP" ]]; then
        echo "  Restoring NVMTLDriver from $NVMTL_BACKUP..."
        swap_nvmtl_bundle "$NVMTL_BACKUP"
    else
        echo "  Note: $NVMTL_BACKUP not present (NVMTLDriver unchanged)."
    fi
    restart_vt_xpc
    echo "=== DONE: AV1 HW VideoToolbox plugin & NVMTLDriver rollback complete ==="
    exit 0
fi

echo "=== [1/4] Compiling $BUNDLE_NAME (x86_64, minos 15.0) ==="
mkdir -p "$STAGE_DIR/$BUNDLE_NAME/Contents/MacOS"
clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra \
    -bundle -fvisibility=hidden \
    -I"$SRC_DIR" \
    "$SRC_DIR/phx_av1_vt_decoder.c" \
    -o "$STAGE_DIR/$BUNDLE_NAME/Contents/MacOS/PhxAV1VideoDecoder" \
    -framework CoreFoundation \
    -framework CoreMedia \
    -framework CoreVideo \
    -framework VideoToolbox \
    -framework IOSurface \
    -framework IOKit

cp "$SRC_DIR/PhxAV1VideoDecoder_Info.plist" "$STAGE_DIR/$BUNDLE_NAME/Contents/Info.plist"
plutil -lint "$STAGE_DIR/$BUNDLE_NAME/Contents/Info.plist"

echo "=== [2/4] Preflight verification ($BUNDLE_NAME + NVMTLDriver.new) ==="
BIN="$STAGE_DIR/$BUNDLE_NAME/Contents/MacOS/PhxAV1VideoDecoder"
file "$BIN"
MINOS="$(otool -l "$BIN" | awk '/LC_BUILD_VERSION/{f=1} f && /minos/{print $2; exit}')"
if [[ "$MINOS" != "15.0" ]]; then
    echo "ERROR: Expected PhxAV1VideoDecoder minos 15.0, got '$MINOS'" >&2
    exit 1
fi
echo "  [OK] PhxAV1VideoDecoder minos = $MINOS"
nm -gU "$BIN" | grep -q '_PhxAV1_VTDecoder_CreateInstance' || {
    echo "ERROR: Exported factory _PhxAV1_VTDecoder_CreateInstance missing!" >&2
    exit 1
}
echo "  [OK] Exported symbol _PhxAV1_VTDecoder_CreateInstance present"
codesign --force --sign - "$STAGE_DIR/$BUNDLE_NAME"
codesign --verify --strict --verbose=2 "$STAGE_DIR/$BUNDLE_NAME"

if [[ ! -f "$NVMTL_SRC" ]]; then
    echo "ERROR: Missing $NVMTL_SRC — compile NVMTLDriver.new first." >&2
    exit 1
fi
file "$NVMTL_SRC" | grep -Fq "Mach-O 64-bit bundle x86_64"
NV_MINOS="$(otool -l "$NVMTL_SRC" | awk '/LC_BUILD_VERSION/{f=1} f && /minos/{print $2; exit}')"
if [[ "$NV_MINOS" != "15.0" ]]; then
    echo "ERROR: Expected NVMTLDriver.new minos 15.0, got '$NV_MINOS'" >&2
    exit 1
fi
echo "  [OK] NVMTLDriver.new minos = $NV_MINOS"
NV_STR="$(strings "$NVMTL_SRC")"
for marker in \
    "matched AMD Phoenix family accelerator" \
    "multi-plane surface host-import OFF" \
    "pso cache: HIT" \
    "fc fast-memo: HIT" \
    "vk: VkPipelineCache" \
    "phx-av1: AV1 HW decoder" \
    "PhxAV1_VTDecoder_CreateInstance"; do
    grep -Fq "$marker" <<< "$NV_STR" || {
        echo "ERROR: NVMTLDriver.new missing expected marker: $marker" >&2
        exit 1
    }
done
NV_NM="$(nm "$NVMTL_SRC")"
for sym in "_nvmtl_surface_prune" "_nvmtl_compute_pso_cache_key" "_nvmtl_fc_fast_key" "_nvmtl_phx_av1_register"; do
    grep -Fq "$sym" <<< "$NV_NM" || {
        echo "ERROR: NVMTLDriver.new missing expected symbol: $sym" >&2
        exit 1
    }
done
echo "  [OK] NVMTLDriver.new symbols & markers verified (PSO cache + MP host + surfkeep + phx-av1)"

if [[ "$MODE" == "build" ]]; then
    echo "=== Build-only complete: $STAGE_DIR/$BUNDLE_NAME + $NVMTL_SRC ==="
    exit 0
fi

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: Install requires root (sudo)." >&2
    exit 1
fi

echo "=== [3/4] Installing $BUNDLE_NAME atomically to PhxGPU/VideoPlugIns + /Library/Video/Plug-Ins ==="
mkdir -p "$REAL_PARENT" "$LINK_PARENT"
chown root:wheel "$REAL_PARENT"
chmod 755 "$REAL_PARENT"

TMP_DST="$REAL_PARENT/.${BUNDLE_NAME}.new.$$"
rm -rf "$TMP_DST"
cp -R "$STAGE_DIR/$BUNDLE_NAME" "$TMP_DST"
chown -R root:wheel "$TMP_DST"
chmod -R a+rX,go-w "$TMP_DST"
chmod 755 "$TMP_DST/Contents/MacOS/PhxAV1VideoDecoder"
codesign --force --sign - "$TMP_DST"
codesign --verify --strict "$TMP_DST"

OLD_DST="$REAL_PARENT/.${BUNDLE_NAME}.old.$$"
rm -rf "$OLD_DST"
if [[ -e "$REAL_BUNDLE" ]]; then
    mv "$REAL_BUNDLE" "$OLD_DST"
fi
mv "$TMP_DST" "$REAL_BUNDLE"
rm -rf "$OLD_DST"

ln -sfn "$REAL_BUNDLE" "$LINK_BUNDLE"

echo "=== [4/4] Backing up and atomically updating NVMTLDriver.bundle ==="
if [[ ! -f "$NVMTL_BACKUP" ]]; then
    mkdir -p "$(dirname "$NVMTL_BACKUP")"
    cp -p "$NVMTL_TARGET" "$NVMTL_BACKUP"
    echo "  Backed up NVMTLDriver -> $NVMTL_BACKUP"
else
    echo "  Preserved existing backup -> $NVMTL_BACKUP"
fi
swap_nvmtl_bundle "$NVMTL_SRC"

echo "=== Installed layout ==="
ls -la "$LINK_BUNDLE" "$REAL_BUNDLE/Contents/MacOS/PhxAV1VideoDecoder" "$NVMTL_TARGET"
codesign --verify --strict "$REAL_BUNDLE"
codesign --verify --strict "$NVMTL_BUNDLE"
restart_vt_xpc

echo ""
echo "✅ 系统级 AV1 硬件解码（PhxAV1VideoDecoder + NVMTLDriver）热更新部署完成（无需重启）！"
echo "   Kill-switch: touch /Users/Shared/gpu/av1-hw-off  (或 /Library/GPUBundles/phxav1-off)"
echo "   一键回滚:    sudo bash $REPO_DIR/scripts/macos/install_av1_hw_vt.sh --rollback"
