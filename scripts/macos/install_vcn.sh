#!/usr/bin/env bash
# install_vcn.sh — Complete one-click installer (and rollback) for VCN 4.0.2
# hardware video decode/encode on MECHREVO WUJIE 14 (Radeon 780M, macOS Tahoe):
#   1. Deploys AMD VCN 4.0.2 microcode -> /Users/Shared/gpu/fw/vcn_4_0_2.bin
#   2. Deploys VCN 4.0.2 bring-up suite (vcn_up.sh, vcnboot.sh, vcn0_area/ram.bin,
#      local.vcnboot.plist, diag/*) -> /Users/Shared/gpu/vcnup/
#   3. Atomically installs signed VideoToolbox bundles on the writable Data-volume
#      firmlink (ZERO SSV edits, Safari WebKit.GPU sandbox compatible):
#        - PhxVADriver.bundle         (H.264 / HEVC 8&10-bit / VP9 8&10-bit)
#        - AMDRadeonVADriver2.bundle  (AppleGVA / VideoToolbox codec bridge)
#        - PhxAV1VideoDecoder.bundle  (system-wide native 'av01' 8&10-bit HW decode)
#      plus symlinks in /Library/GPUBundles/ and /Library/Video/Plug-Ins/
#   4. Installs local.vcnboot LaunchDaemon (with /var/db/vcnboot.pending safety net)
#      and brings VCN 4.0.2 online immediately if PhxBringup is active.
#
# Usage:
#   sudo bash scripts/macos/install_vcn.sh                 # full install + autoboot + live bring-up
#   sudo bash scripts/macos/install_vcn.sh --no-autoboot   # stage files & bundles only (no LaunchDaemon)
#   sudo bash scripts/macos/install_vcn.sh --rollback      # disable VCN autoboot & restore previous bundles

set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "ERROR: Please run with sudo: sudo bash $0" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

FW_SRC="$REPO_ROOT/hardware-profile/linux-firmware-wujie14/vcn_4_0_2.bin"
VCNUP_SRC="$REPO_ROOT/scripts/macos/runtime/vcnup"
PHXVA_SRC="$REPO_ROOT/scripts/macos/build-out/phxva"

G="/Users/Shared/gpu"
FW_DST="$G/fw/vcn_4_0_2.bin"
VCNUP_DST="$G/vcnup"
PHXGPU_DIR="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
VPLUG_DIR="$PHXGPU_DIR/VideoPlugIns"
PLIST_DST="/Library/LaunchDaemons/local.vcnboot.plist"
BAK_DIR="$G/backup-pre-vcn-install"

EXPECTED_FW_SHA256="0312642f73717256299524f9ace75320ceb098b43609c07ce90ba24b47e7c6a5"
EXPECTED_AREA_MD5="289bb833c90bec845d349b9272d4405d"
EXPECTED_RAM_MD5="769bfa036ad9a7df4e2893260c40f36a"

MODE="install"
ENABLE_AUTOBOOT=1
for arg in "$@"; do
    case "$arg" in
        --no-autoboot) ENABLE_AUTOBOOT=0 ;;
        --rollback)    MODE="rollback" ;;
        -h|--help)
            echo "Usage: sudo bash $0 [--no-autoboot | --rollback]"
            exit 0
            ;;
        *)
            echo "ERROR: Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

atomic_install_bundle() {
    local src="$1"
    local dst="$2"
    local link_path="$3"
    local parent
    parent="$(dirname "$dst")"
    local base
    base="$(basename "$dst")"
    local stage="${parent}/.${base}.new.$$"
    local old="${parent}/.${base}.old.$$"

    mkdir -p "$parent" "$(dirname "$link_path")"
    rm -rf "$stage" "$old"
    ditto --noqtn "$src" "$stage"
    chown -R root:wheel "$stage"
    chmod -R go-w "$stage"
    codesign --force --sign - "$stage" >/dev/null
    codesign --verify --strict "$stage"

    if [[ -e "$dst" ]]; then
        mv "$dst" "$old"
    fi
    if mv "$stage" "$dst"; then
        rm -rf "$old"
    else
        [[ -e "$old" ]] && mv -f "$old" "$dst" || true
        rm -rf "$stage"
        echo "ERROR: Failed to swap bundle $dst" >&2
        return 1
    fi
    codesign --verify --strict "$dst"

    if [[ -L "$link_path" || ! -e "$link_path" ]]; then
        local tmp_link
        tmp_link="$(mktemp "$(dirname "$link_path")/.vcn_lnk.XXXXXX")"
        rm -f "$tmp_link"
        ln -s "$dst" "$tmp_link"
        mv -fh "$tmp_link" "$link_path"
    else
        echo "WARN: $link_path exists and is not a symlink; leaving untouched." >&2
    fi
}

if [[ "$MODE" == "rollback" ]]; then
    echo "=== Rolling back VCN 4.0.2 autoboot & VideoToolbox bundles ==="
    launchctl bootout system/local.vcnboot 2>/dev/null || true
    rm -f "$PLIST_DST"
    mkdir -p "$VCNUP_DST"
    touch "$VCNUP_DST/off"
    sysctl -w debug.phxmmvm=0 debug.phxvcn=0 debug.phx_av1_cap=0 2>/dev/null || true

    for b in PhxVADriver.bundle AMDRadeonVADriver2.bundle; do
        if [[ -d "$BAK_DIR/$b" ]]; then
            atomic_install_bundle "$BAK_DIR/$b" "$PHXGPU_DIR/$b" "/Library/GPUBundles/$b"
            echo "  [OK] Restored $b from $BAK_DIR"
        else
            rm -f "/Library/GPUBundles/$b"
            rm -rf "$PHXGPU_DIR/$b"
            echo "  [OK] Removed $b"
        fi
    done
    rm -f "/Library/Video/Plug-Ins/PhxAV1VideoDecoder.bundle"
    rm -rf "$VPLUG_DIR/PhxAV1VideoDecoder.bundle"
    killall -9 VTDecoderXPCService VTEncoderXPCService com.apple.WebKit.GPU 2>/dev/null || true
    echo "=== DONE: VCN 4.0.2 rollback complete ==="
    exit 0
fi

echo "=== [1/5] Verifying VCN 4.0.2 source files & checksums ==="
for req in \
    "$FW_SRC" \
    "$VCNUP_SRC/vcn_up.sh" \
    "$VCNUP_SRC/vcnboot.sh" \
    "$VCNUP_SRC/local.vcnboot.plist" \
    "$VCNUP_SRC/vcn/vcn0_area.bin" \
    "$VCNUP_SRC/vcn/vcn0_ram.bin" \
    "$PHXVA_SRC/PhxVADriver.bundle/Contents/MacOS/PhxVADriver" \
    "$PHXVA_SRC/AMDRadeonVADriver2.bundle/Contents/MacOS/AMDRadeonVADriver2" \
    "$PHXVA_SRC/PhxAV1VideoDecoder.bundle/Contents/MacOS/PhxAV1VideoDecoder"; do
    [[ -f "$req" ]] || { echo "ERROR: Missing required file: $req" >&2; exit 1; }
done

ACTUAL_FW_SHA256="$(shasum -a 256 "$FW_SRC" | awk '{print $1}')"
[[ "$ACTUAL_FW_SHA256" == "$EXPECTED_FW_SHA256" ]] || {
    echo "ERROR: vcn_4_0_2.bin SHA-256 mismatch (got $ACTUAL_FW_SHA256)" >&2
    exit 1
}
[[ "$(md5 -q "$VCNUP_SRC/vcn/vcn0_area.bin")" == "$EXPECTED_AREA_MD5" ]] || {
    echo "ERROR: vcn0_area.bin MD5 mismatch" >&2
    exit 1
}
[[ "$(md5 -q "$VCNUP_SRC/vcn/vcn0_ram.bin")" == "$EXPECTED_RAM_MD5" ]] || {
    echo "ERROR: vcn0_ram.bin MD5 mismatch" >&2
    exit 1
}
echo "  [OK] vcn_4_0_2.bin SHA-256 & VCN0 layout blobs verified"

echo "=== [2/5] Installing VCN 4.0.2 firmware & /Users/Shared/gpu/vcnup/ ==="
mkdir -p "$G/fw" "$VCNUP_DST"
install -m 0644 -o root -g wheel "$FW_SRC" "$FW_DST"
xattr -cr "$FW_DST" 2>/dev/null || true

# Preserve existing runtime logs while updating scripts & VCN0 data
ditto --noqtn "$VCNUP_SRC" "$VCNUP_DST"
chown -R root:wheel "$VCNUP_DST"
chmod +x "$VCNUP_DST/"*.sh "$VCNUP_DST/diag/"*.sh 2>/dev/null || true
chmod 0644 "$VCNUP_DST/local.vcnboot.plist"
xattr -cr "$VCNUP_DST" 2>/dev/null || true
echo "  [OK] Staged $FW_DST and $VCNUP_DST/"

echo "=== [3/5] Installing VideoToolbox VCN bundles (zero SSV edits) ==="
mkdir -p "$BAK_DIR"
for b in PhxVADriver.bundle AMDRadeonVADriver2.bundle; do
    if [[ -d "$PHXGPU_DIR/$b" && ! -d "$BAK_DIR/$b" ]]; then
        ditto --noqtn "$PHXGPU_DIR/$b" "$BAK_DIR/$b"
    fi
    atomic_install_bundle "$PHXVA_SRC/$b" "$PHXGPU_DIR/$b" "/Library/GPUBundles/$b"
    echo "  [OK] Installed $PHXGPU_DIR/$b (+ /Library/GPUBundles/$b)"
done
atomic_install_bundle "$PHXVA_SRC/PhxAV1VideoDecoder.bundle" \
    "$VPLUG_DIR/PhxAV1VideoDecoder.bundle" \
    "/Library/Video/Plug-Ins/PhxAV1VideoDecoder.bundle"
echo "  [OK] Installed $VPLUG_DIR/PhxAV1VideoDecoder.bundle (+ /Library/Video/Plug-Ins symlink)"

# Also stage phx_av1 CLI if available
if [[ -f "$REPO_ROOT/scripts/macos/runtime/phxctl/phx_av1" ]]; then
    mkdir -p "$G/phxctl"
    install -m 0755 -o root -g wheel "$REPO_ROOT/scripts/macos/runtime/phxctl/phx_av1" "$G/phxctl/phx_av1"
    echo "  [OK] Staged $G/phxctl/phx_av1 CLI"
fi

echo "=== [4/5] Configuring local.vcnboot LaunchDaemon ==="
rm -f "$VCNUP_DST/off" /var/db/vcnboot.pending /Library/GPUBundles/phxva-off /Library/GPUBundles/phxav1-off "$G/av1-hw-off"
if [[ "$ENABLE_AUTOBOOT" -eq 1 ]]; then
    install -m 0644 -o root -g wheel "$VCNUP_DST/local.vcnboot.plist" "$PLIST_DST"
    launchctl bootout system/local.vcnboot 2>/dev/null || true
    launchctl bootstrap system "$PLIST_DST" 2>/dev/null || launchctl load -w "$PLIST_DST" 2>/dev/null || true
    echo "  [OK] Enabled $PLIST_DST (auto-boot on startup)"
else
    echo "  [INFO] --no-autoboot specified; LaunchDaemon not installed."
fi

echo "=== [5/5] Live VCN 4.0.2 status & VideoToolbox refresh ==="
CUR_VCN="$(sysctl -n debug.phxvcn 2>/dev/null || echo "")"
if [[ "$CUR_VCN" == "1" ]]; then
    echo "  [OK] VCN 4.0.2 is already online (debug.phxvcn=1)"
    sysctl -w debug.phx_hevc_boardid=1 debug.phx_av1_cap=1 >/dev/null 2>&1 || true
elif [[ -n "$CUR_VCN" && -x "$G/phxctl/phxctl" ]]; then
    echo "  [INFO] PhxBringup VCN sysctl detected (debug.phxvcn=$CUR_VCN); running live vcn_up.sh --run ..."
    GFXOFF_WAS="$(sysctl -n debug.phx_pm_gfxoff 2>/dev/null || echo 0)"
    [[ "$GFXOFF_WAS" == "1" ]] && sysctl -w debug.phx_pm_gfxoff=0 >/dev/null 2>&1 || true
    if LC_ALL=C VCN_BOOT=1 bash "$VCNUP_DST/vcn_up.sh" --run > "$VCNUP_DST/install.log" 2>&1 && grep -q '^M1 PASS' "$VCNUP_DST/install.log"; then
        sysctl -w debug.phxvcn=1 debug.phxmmvm=1 debug.phx_hevc_boardid=1 debug.phx_av1_cap=1 >/dev/null 2>&1 || true
        echo "  [OK] VCN 4.0.2 brought online live (M1 PASS)"
    else
        echo "  [WARN] Live vcn_up.sh did not reach M1 PASS yet (see $VCNUP_DST/install.log); it will auto-run after reboot once PhxBringup Build 47+ & phxboot are active." >&2
    fi
    [[ "$GFXOFF_WAS" == "1" ]] && sysctl -w debug.phx_pm_gfxoff=1 >/dev/null 2>&1 || true
else
    echo "  [INFO] PhxBringup VCN interface not active yet; files staged for next boot."
fi

killall VTDecoderXPCService VTEncoderXPCService com.apple.WebKit.GPU 2>/dev/null || true
sysctl debug.phxvcn debug.phxmmvm debug.phxvcn_stat debug.phx_hevc_boardid debug.phx_av1_cap 2>/dev/null || true

echo ""
echo "=== DONE: VCN 4.0.2 full hardware codec stack installed ==="
echo "  Kill-switches (zero reboot):"
echo "    touch /Users/Shared/gpu/vcnup/off           # disable VCN boot"
echo "    sudo touch /Library/GPUBundles/phxva-off    # disable H.264/HEVC/VP9 HW"
echo "    sudo touch /Users/Shared/gpu/av1-hw-off     # disable AV1 HW"
echo "  Rollback: sudo bash $0 --rollback"
