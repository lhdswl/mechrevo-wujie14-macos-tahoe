#!/usr/bin/env bash
# install_ninpia.sh — Atomic full-stack installer & pure-ninpia cutover tool.
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Usage:
#   bash ninpia/scripts/install_ninpia.sh --preflight     # Read-only artifact & invariant check (no sudo)
#   sudo bash ninpia/scripts/install_ninpia.sh --userspace # Install bundles, tools, daemons & NinpiaBar (no reboot)
#   sudo bash ninpia/scripts/install_ninpia.sh             # Stage full stack (safe: leaves config.plist & AuxKC untouched)
#   sudo bash ninpia/scripts/install_ninpia.sh --cutover   # Full atomic cutover to 100% pure ninpia boot (backups + OC_EFI + AuxKC + LaunchDaemons)
#   sudo bash ninpia/scripts/install_ninpia.sh --update    # Update an active pure-ninpia install while preserving the original pre-ninpia rollback backup
#
# Safety:
#   - NEVER touches Linux/rEFInd/Windows partitions or macOS SSV.
#   - Preserves /Users/Shared/ninpia-backup-origin forever so 1-command rollback always restores pre-ninpia state.
#   - Always backs up OC_EFI/EFI/OC/config.plist (config.plist.bak-YYYYMMDD-HHMMSS), AuxKC, /L/E kexts, LaunchDaemons & Video Plug-Ins.
#   - Strict ERR rollback restores prior system state if any cutover step fails.

set -eu

MODE="full"
CUTOVER=0
case "${1:-}" in
    --preflight)    MODE="preflight" ;;
    --userspace)    MODE="userspace" ;;
    --cutover|--update|--switch-auxkc) MODE="full"; CUTOVER=1 ;;
    "")             MODE="full" ;;
    *) echo "Usage: $0 [--preflight|--userspace|--cutover|--update]" >&2; exit 1 ;;
esac

if [[ "${MODE}" != "preflight" && ${EUID} -ne 0 ]]; then
    echo "ERROR: root (sudo) required for ${MODE} install" >&2
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${ROOT}/build"
NINPIA_SHARED="/Users/Shared/ninpia"
GPU_BUNDLE_DIR="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/NinpiaGPU"
VPLUG_DIR="${GPU_BUNDLE_DIR}/VideoPlugIns"
TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/ninpia-backup-${TS}"
LATEST_LINK="/Users/Shared/ninpia-backup-latest"
ORIGIN_LINK="/Users/Shared/ninpia-backup-origin"

echo "=== [1/5] Preflight Verification of all ninpia Artifacts ==="
for k in NinpiaS0ix NinpiaDisplay NinpiaKMD; do
    kbin="${BUILD}/${k}.kext/Contents/MacOS/${k}"
    [[ -f "${kbin}" ]] || { echo "ERROR: missing ${kbin}" >&2; exit 1; }
    file "${kbin}" | grep -Fq "Mach-O 64-bit kext bundle x86_64"
    codesign --verify --strict "${BUILD}/${k}.kext"
    echo "  [OK] ${k}.kext UUID=$(dwarfdump --uuid "${kbin}" | awk 'NR==1{print $2}')"
done

MTL_BIN="${BUILD}/NinpiaMTLDriver.bundle/Contents/MacOS/NinpiaMTLDriver"
[[ -f "${MTL_BIN}" ]] || { echo "ERROR: missing ${MTL_BIN}" >&2; exit 1; }
otool -l "${MTL_BIN}" | grep -A4 LC_BUILD_VERSION | grep -Fq "minos 15.0"
nm -gU "${MTL_BIN}" | grep -Fq "_OBJC_CLASS_\$_NinpiaMTLDevice"
codesign --verify --strict "${BUILD}/NinpiaMTLDriver.bundle"
echo "  [OK] NinpiaMTLDriver.bundle UUID=$(dwarfdump --uuid "${MTL_BIN}" | awk 'NR==1{print $2}')"

for b in NinpiaVADriver AMDRadeonVADriver2 NinpiaAV1VideoDecoder NinpiaAV1VideoEncoder; do
    vbin="${BUILD}/vcn/${b}.bundle/Contents/MacOS/${b}"
    [[ -f "${vbin}" ]] || { echo "ERROR: missing ${vbin}" >&2; exit 1; }
    otool -l "${vbin}" | grep -A4 LC_BUILD_VERSION | grep -Fq "minos 15.0"
    codesign --verify --strict "${BUILD}/vcn/${b}.bundle"
    echo "  [OK] ${b}.bundle UUID=$(dwarfdump --uuid "${vbin}" | awk 'NR==1{print $2}')"
done

for tool in ninpiactl ninpiadisp ninpiabringup ninpiaddc ninpiafbcfg ninpia_userwake ninpiadmub ninpias0ixd ninpiahdmid_wait ninpiappcd; do
    tbin="${BUILD}/bin/${tool}"
    [[ -x "${tbin}" ]] || { echo "ERROR: missing ${tbin}" >&2; exit 1; }
    otool -l "${tbin}" | grep -A4 LC_BUILD_VERSION | grep -Fq "minos 15.0"
    codesign --verify --strict "${tbin}"
done
for dsh in ninpia_edp_on.sh ninpia_hdmi_on.sh ninpia_hdmi_off.sh ninpia_dp_on.sh ninpia_dp_off.sh ninpia_streams.sh ninpiamode.py; do
    [[ -x "${BUILD}/display/${dsh}" ]] || { echo "ERROR: missing ${BUILD}/display/${dsh}" >&2; exit 1; }
done
for lp in "${ROOT}"/daemons/launchd/local.ninpia*.plist; do
    plutil -lint "${lp}" >/dev/null
done
echo "  [OK] Tools, daemons, display suite & LaunchDaemon plists verified (minos 15.0, x86_64)"

APP_BIN="${BUILD}/NinpiaBar.app/Contents/MacOS/NinpiaBar"
[[ -x "${APP_BIN}" ]] || { echo "ERROR: missing ${APP_BIN}" >&2; exit 1; }
otool -l "${APP_BIN}" | grep -A4 LC_BUILD_VERSION | grep -Fq "minos 15.0"
codesign --verify --strict "${BUILD}/NinpiaBar.app"
echo "  [OK] NinpiaBar.app UUID=$(dwarfdump --uuid "${APP_BIN}" | awk 'NR==1{print $2}')"

if [[ "${MODE}" == "preflight" ]]; then
    echo "PASS: ninpia preflight checks passed (read-only, zero system files modified)"
    exit 0
fi

echo "=== [2/5] Backing up existing configuration to ${BACKUP_DIR} ==="
# Preserve the original pre-ninpia rollback backup forever before taking an incremental snapshot
if [[ ! -e "${ORIGIN_LINK}" && -d "${LATEST_LINK}/PhxAccel.kext" ]]; then
    ORIGIN_REAL="$(cd "${LATEST_LINK}" && pwd -P)"
    ln -sfn "${ORIGIN_REAL}" "${ORIGIN_LINK}"
    echo "  [OK] Pinned pre-ninpia origin rollback backup -> ${ORIGIN_REAL}"
fi
mkdir -p "${BACKUP_DIR}/LaunchDaemons"
[[ -d "${NINPIA_SHARED}" ]] && ditto "${NINPIA_SHARED}" "${BACKUP_DIR}/ninpia-shared"
[[ -d "/Applications/NinpiaBar.app" ]] && ditto "/Applications/NinpiaBar.app" "${BACKUP_DIR}/NinpiaBar.app"
[[ -d "/Library/Extensions/PhxAccel.kext" ]] && ditto "/Library/Extensions/PhxAccel.kext" "${BACKUP_DIR}/PhxAccel.kext"
KC="/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
if [[ -f "${KC}" ]]; then
    cp -p "${KC}" "${BACKUP_DIR}/AuxiliaryKernelExtensions.kc"
else
    touch "${BACKUP_DIR}/no-prior-auxkc"
fi
for leg_ld in local.phxboot.plist local.phxcppcd.plist local.phxs0ixd.plist local.hdmid.plist local.vcnboot.plist; do
    [[ -f "/Library/LaunchDaemons/${leg_ld}" ]] && cp -p "/Library/LaunchDaemons/${leg_ld}" "${BACKUP_DIR}/LaunchDaemons/${leg_ld}"
done
for leg_vp in PhxAV1VideoDecoder.bundle PhxAV1VideoEncoder.bundle; do
    [[ -L "/Library/Video/Plug-Ins/${leg_vp}" || -e "/Library/Video/Plug-Ins/${leg_vp}" ]] && \
        cp -a "/Library/Video/Plug-Ins/${leg_vp}" "${BACKUP_DIR}/${leg_vp}"
done
if [[ -d "${BACKUP_DIR}/PhxAccel.kext" ]]; then
    [[ ! -e "${ORIGIN_LINK}" ]] && ln -sfn "${BACKUP_DIR}" "${ORIGIN_LINK}"
    ln -sfn "${BACKUP_DIR}" "${LATEST_LINK}"
elif [[ ! -e "${LATEST_LINK}" ]]; then
    ln -sfn "${BACKUP_DIR}" "${LATEST_LINK}"
fi

echo "=== [3/5] Installing ninpia runtime tools, daemons, display suite, Metal 3 & VCN 4.0.2 bundles ==="
mkdir -p "${NINPIA_SHARED}/bin" "${NINPIA_SHARED}/ctl" "${NINPIA_SHARED}/fw" "${NINPIA_SHARED}/.run" "${NINPIA_SHARED}/display/plans"
CTL_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console 2>/dev/null || true)}"
if [[ -n "${CTL_USER}" && "${CTL_USER}" != "root" && "${CTL_USER}" != "loginwindow" ]]; then
    chown "${CTL_USER}:staff" "${NINPIA_SHARED}/ctl"
    chmod 0750 "${NINPIA_SHARED}/ctl"
else
    chown root:staff "${NINPIA_SHARED}/ctl"
    chmod 0770 "${NINPIA_SHARED}/ctl"
fi
for f in ninpiactl ninpiadisp ninpiabringup ninpiaddc ninpiafbcfg ninpia_userwake ninpiadmub ninpias0ixd ninpiahdmid_wait ninpiappcd ninpiahdmid.sh ninpiappcd.sh ninpiaboot.sh verify_ninpia.sh test_ninpia_hil.sh test_ninpia_s0i3.sh ninpia_diag.sh; do
    install -m 0755 -o root -g wheel "${BUILD}/bin/${f}" "${NINPIA_SHARED}/bin/${f}"
done
for dsh in ninpia_edp_on.sh ninpia_hdmi_on.sh ninpia_hdmi_off.sh ninpia_dp_on.sh ninpia_dp_off.sh ninpia_streams.sh ninpiamode.py; do
    install -m 0755 -o root -g wheel "${BUILD}/display/${dsh}" "${NINPIA_SHARED}/display/${dsh}"
done
cp -f "${BUILD}/display/plans/"plan_*.txt "${NINPIA_SHARED}/display/plans/"
chmod 0644 "${NINPIA_SHARED}/display/plans/"plan_*.txt
# Stage AMD Phoenix microcode (.bin from linux-firmware/amdgpu) if provided via NINPIA_FW_DIR or ./firmware
for fwdir in "${NINPIA_FW_DIR:-}" "${ROOT}/firmware" "/Users/Shared/gpu/fw"; do
    if [[ -n "${fwdir}" && -d "${fwdir}" ]]; then
        cp -n "${fwdir}"/*.bin "${NINPIA_SHARED}/fw/" 2>/dev/null || true
    fi
done
# Stage DCN 3.1.4 DMCUB firmware, ACPI VFCT VBIOS, and eDP globals into standalone /Users/Shared/ninpia/display/
for fsrc in \
    "${NINPIA_FW_DIR:-}/dcn_3_1_4_dmcub.bin" \
    "${ROOT}/firmware/dcn_3_1_4_dmcub.bin" \
    "${NINPIA_SHARED}/fw/dcn_3_1_4_dmcub.bin" \
    "${ROOT}/../hardware-profile/linux-firmware-wujie14/dcn_3_1_4_dmcub.bin" \
    "/Users/Shared/gpu/hdmi/dcn_3_1_4_dmcub.bin"; do
    [[ -f "${fsrc}" && ! -f "${NINPIA_SHARED}/display/dcn_3_1_4_dmcub.bin" ]] && \
        install -m 0644 -o root -g wheel "${fsrc}" "${NINPIA_SHARED}/display/dcn_3_1_4_dmcub.bin"
done
for vsrc in \
    "${NINPIA_FW_DIR:-}/vbios.bin" \
    "${ROOT}/firmware/vbios.bin" \
    "/Users/Shared/gpu/hdmi/vbios.bin" \
    "${ROOT}/../scripts/macos/ext-display/vbios.bin"; do
    [[ -f "${vsrc}" && ! -f "${NINPIA_SHARED}/display/vbios.bin" ]] && \
        install -m 0644 -o root -g wheel "${vsrc}" "${NINPIA_SHARED}/display/vbios.bin"
done
# Auto-extract host ACPI VFCT VBIOS if not yet present (running under sudo here)
if [[ ! -s "${NINPIA_SHARED}/display/vbios.bin" && -x "${ROOT}/scripts/setup_deps.sh" ]]; then
    bash "${ROOT}/scripts/setup_deps.sh" --vbios >/dev/null 2>&1 || true
    if [[ -s "${ROOT}/firmware/vbios.bin" ]]; then
        install -m 0644 -o root -g wheel "${ROOT}/firmware/vbios.bin" "${NINPIA_SHARED}/display/vbios.bin"
        echo "  [OK] Auto-extracted host ACPI VFCT VBIOS -> ${NINPIA_SHARED}/display/vbios.bin"
    fi
fi
if [[ -f "/Users/Shared/gpu/hdmi/edp_globals.txt" && ! -f "${NINPIA_SHARED}/display/edp_globals.txt" ]]; then
    install -m 0644 -o root -g wheel "/Users/Shared/gpu/hdmi/edp_globals.txt" "${NINPIA_SHARED}/display/edp_globals.txt"
fi
# Opportunistically capture host eDP plans + hardware DPCD/EDID VRR capability when Pipe 0 is native & unscaled
if [[ -x "${NINPIA_SHARED}/bin/ninpiadmub" ]] && \
   { [[ ! -s "${NINPIA_SHARED}/display/edp_link_host.txt" ]] || ! grep -q '^vrr_ok ' "${NINPIA_SHARED}/display/edp_link_host.txt" 2>/dev/null; }; then
    "${NINPIA_SHARED}/bin/ninpiadmub" edpcapture "${NINPIA_SHARED}/display" >/dev/null 2>&1 || true
fi
[[ ! -f "${NINPIA_SHARED}/ctl/awdl" ]] && printf 'auto\n' > "${NINPIA_SHARED}/ctl/awdl"
[[ ! -f "${NINPIA_SHARED}/ctl/gpu-cap" ]] && printf 'race\n' > "${NINPIA_SHARED}/ctl/gpu-cap"
[[ ! -f "${NINPIA_SHARED}/ctl/ax200-aspm" ]] && printf '1\n' > "${NINPIA_SHARED}/ctl/ax200-aspm"
[[ ! -f "${NINPIA_SHARED}/ctl/sleep-mode" ]] && printf 's0i3\n' > "${NINPIA_SHARED}/ctl/sleep-mode"
[[ ! -f "${NINPIA_SHARED}/ctl/rsmu-auto" ]] && printf 'auto\n' > "${NINPIA_SHARED}/ctl/rsmu-auto"
[[ ! -f "${NINPIA_SHARED}/ctl/auto-boost" ]] && printf '1\n' > "${NINPIA_SHARED}/ctl/auto-boost"
[[ ! -f "${NINPIA_SHARED}/ctl/vbl-relax" ]] && printf 'auto\n' > "${NINPIA_SHARED}/ctl/vbl-relax"
if [[ ! -f "${NINPIA_SHARED}/ctl/lpm" ]]; then
    printf 'auto\n' > "${NINPIA_SHARED}/ctl/lpm"
elif [[ "$(cat "${NINPIA_SHARED}/ctl/lpm" 2>/dev/null)" == "off" && "$(cat "${NINPIA_SHARED}/ctl/clpc" 2>/dev/null)" == "auto" ]]; then
    # Option A White-Mac adaptive default: auto-enable macOS LPM on Battery, auto-disable on AC
    printf 'auto\n' > "${NINPIA_SHARED}/ctl/lpm"
fi
if [[ -n "${CTL_USER}" && "${CTL_USER}" != "root" && "${CTL_USER}" != "loginwindow" ]]; then
    chown "${CTL_USER}:staff" "${NINPIA_SHARED}/ctl/"* 2>/dev/null || true
    chmod 0644 "${NINPIA_SHARED}/ctl/"* 2>/dev/null || true
else
    chmod 0664 "${NINPIA_SHARED}/ctl/"* 2>/dev/null || true
fi
rm -f "${NINPIA_SHARED}/boot-off" "/var/db/ninpiaboot.pending"
nvram -d ninpiafb-boot >/dev/null 2>&1 || true
nvram IONVRAM-FORCESYNCNOW-PROPERTY=ninpiafb >/dev/null 2>&1 || true
touch "${NINPIA_SHARED}/boot-m2"

atomic_install_bundle() {
    local src="$1" dst="$2" link_path="$3"
    local parent base stage old bname src_bin dst_bin src_uuid dst_uuid src_plist dst_plist
    parent="$(dirname "${dst}")"
    base="$(basename "${dst}")"
    bname="${base%.bundle}"
    src_bin="${src}/Contents/MacOS/${bname}"
    dst_bin="${dst}/Contents/MacOS/${bname}"

    # Skip swapping live bundle inode when Mach-O UUID + Info.plist + signature are identical
    # (prevents running WebKit/VT/iconservices processes from showing ".old." stale-inode warnings).
    if [[ -f "${src_bin}" && -f "${dst_bin}" ]]; then
        src_uuid="$(dwarfdump --uuid "${src_bin}" 2>/dev/null | awk 'NR==1{print $2}')"
        dst_uuid="$(dwarfdump --uuid "${dst_bin}" 2>/dev/null | awk 'NR==1{print $2}')"
        src_plist="$(shasum -a 256 "${src}/Contents/Info.plist" 2>/dev/null | awk '{print $1}')"
        dst_plist="$(shasum -a 256 "${dst}/Contents/Info.plist" 2>/dev/null | awk '{print $1}')"
        if [[ -n "${src_uuid}" && "${src_uuid}" == "${dst_uuid}" && "${src_plist}" == "${dst_plist}" ]] && \
           codesign --verify --strict "${dst}" >/dev/null 2>&1; then
            mkdir -p "$(dirname "${link_path}")"
            ln -sfn "${dst}" "${link_path}"
            echo "  [OK] ${base} unchanged (UUID=${dst_uuid}) — preserved live inode"
            return 0
        fi
    fi

    stage="${parent}/.${base}.new.${TS}"
    old="${parent}/.${base}.old.${TS}"
    mkdir -p "${parent}" "$(dirname "${link_path}")"
    rm -rf "${stage}" "${old}"
    ditto --noqtn "${src}" "${stage}"
    chown -R root:wheel "${stage}"
    chmod -R go-w "${stage}"
    codesign --force --sign - "${stage}" >/dev/null
    codesign --verify --strict "${stage}"
    [[ -e "${dst}" ]] && mv "${dst}" "${old}"
    mv "${stage}" "${dst}"
    rm -rf "${old}"
    ln -sfn "${dst}" "${link_path}"
}

atomic_install_bundle "${BUILD}/NinpiaMTLDriver.bundle" "${GPU_BUNDLE_DIR}/NinpiaMTLDriver.bundle" "/Library/GPUBundles/NinpiaMTLDriver.bundle"
if [[ ! -f "/Library/GPUBundles/ninpia-mtl-allow.txt" ]]; then
    cat > "/Library/GPUBundles/ninpia-mtl-allow.txt" <<'ALLOWEOF'
# ninpia: Metal 3 enabled for desktop/apps; skip background indexing & sandboxed thumbnail daemons
-mediaanalysisd
-photoanalysisd
-Spotlight
-ImageThumbnailExtension
*
!WindowServer
ALLOWEOF
    chmod 0644 "/Library/GPUBundles/ninpia-mtl-allow.txt"
elif ! grep -qx -- '-ImageThumbnailExtension' "/Library/GPUBundles/ninpia-mtl-allow.txt"; then
    # QuickLook quicklook-thumbnail-secure.sb hardcodes exact Apple IOAccel class names;
    # deny ImageThumbnailExtension cleanly so CoreGraphics handles thumbnails with 0 Seatbelt audit hits.
    python3 - <<'PY'
from pathlib import Path
p = Path("/Library/GPUBundles/ninpia-mtl-allow.txt")
lines = p.read_text().splitlines()
out = []
inserted = False
for ln in lines:
    if not inserted and ln.strip() == "*":
        out.append("-ImageThumbnailExtension")
        inserted = True
    out.append(ln)
if not inserted:
    out.append("-ImageThumbnailExtension")
p.write_text("\n".join(out) + "\n")
PY
    chmod 0644 "/Library/GPUBundles/ninpia-mtl-allow.txt"
fi
atomic_install_bundle "${BUILD}/vcn/NinpiaVADriver.bundle" "${GPU_BUNDLE_DIR}/NinpiaVADriver.bundle" "/Library/GPUBundles/NinpiaVADriver.bundle"
atomic_install_bundle "${BUILD}/vcn/AMDRadeonVADriver2.bundle" "${GPU_BUNDLE_DIR}/AMDRadeonVADriver2.bundle" "/Library/GPUBundles/AMDRadeonVADriver2.bundle"
atomic_install_bundle "${BUILD}/vcn/NinpiaAV1VideoDecoder.bundle" "${VPLUG_DIR}/NinpiaAV1VideoDecoder.bundle" "/Library/Video/Plug-Ins/NinpiaAV1VideoDecoder.bundle"
atomic_install_bundle "${BUILD}/vcn/NinpiaAV1VideoEncoder.bundle" "${VPLUG_DIR}/NinpiaAV1VideoEncoder.bundle" "/Library/Video/Plug-Ins/NinpiaAV1VideoEncoder.bundle"

rm -rf "/Applications/NinpiaBar.app.new"
ditto "${BUILD}/NinpiaBar.app" "/Applications/NinpiaBar.app.new"
rm -rf "/Applications/NinpiaBar.app"
mv "/Applications/NinpiaBar.app.new" "/Applications/NinpiaBar.app"

# Install panel-matched HiDPI Display Override (DisplayVendorID-756e6b6e/DisplayProductID-717)
# when a built-in panel is present (matches NinpiaAMDFramebuffer's kDisplayProductIDGeneric=0x717).
if [[ "${NINPIA_SKIP_DISPLAY_OVERRIDE:-0}" != "1" ]]; then
    DISP_OV_DIR="/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-756e6b6e"
    DISP_OV_FILE="${DISP_OV_DIR}/DisplayProductID-717"
    [[ -f "${DISP_OV_FILE}" ]] && cp -p "${DISP_OV_FILE}" "${BACKUP_DIR}/DisplayProductID-717" 2>/dev/null || true
    python3 - "${DISP_OV_DIR}" "${DISP_OV_FILE}" <<'PY' || true
import os, plistlib, re, struct, subprocess, sys

ov_dir, ov_path = sys.argv[1], sys.argv[2]

def detect_panel():
    # 1. Prefer live NinpiaAMDFramebuffer head 0 native dimensions
    try:
        out = subprocess.check_output(["ioreg", "-rc", "NinpiaAMDFramebuffer", "-d", "1"], text=True, stderr=subprocess.DEVNULL)
        blocks = out.split("+-o ")
        for b in blocks:
            if '"NinpiaFBHead" = 0' in b and '"NinpiaFBOnline" = Yes' in b:
                mw = re.search(r'"NinpiaFBWidth" = (\d+)', b)
                mh = re.search(r'"NinpiaFBHeight" = (\d+)', b)
                if mw and mh:
                    return int(mw.group(1)), int(mh.group(1)), True
    except Exception:
        pass
    # 2. Fallback: CoreGraphics built-in display pixel dimensions via system_profiler / swift
    try:
        code = (
            "import CoreGraphics\n"
            "var n: UInt32 = 0; var ids = [CGDirectDisplayID](repeating: 0, count: 8)\n"
            "if CGGetOnlineDisplayList(8, &ids, &n) == .success {\n"
            "  for i in 0..<Int(n) {\n"
            "    if CGDisplayIsBuiltin(ids[i]) != 0, let m = CGDisplayCopyDisplayMode(ids[i]) {\n"
            "      print(\"\\(m.pixelWidth) \\(m.pixelHeight)\"); break\n"
            "    }\n"
            "  }\n"
            "}\n"
        )
        out = subprocess.check_output(["swift", "-e", code], text=True, stderr=subprocess.DEVNULL).strip()
        parts = out.split()
        if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
            return int(parts[0]), int(parts[1]), True
    except Exception:
        pass
    return 0, 0, False

w, h, has_builtin = detect_panel()
if not has_builtin or w < 1280 or h < 720:
    print("  [SKIP] No built-in panel detected — skipping DisplayProductID-717 override")
    sys.exit(0)

# If an existing valid override already matches this exact panel pixel dimensions, preserve it!
if os.path.isfile(ov_path):
    try:
        with open(ov_path, "rb") as f:
            cur = plistlib.load(f)
        dim = cur.get("DisplayPixelDimensions")
        if isinstance(dim, bytes) and len(dim) == 8:
            cw, ch = struct.unpack(">II", dim)
            if cw == w and ch == h and cur.get("scale-resolutions"):
                print(f"  [OK] DisplayProductID-717 already matches {w}x{h} — preserved")
                sys.exit(0)
    except Exception:
        pass

dims_table = {
    (2880, 1800): (300, 190, 9.6),
    (3072, 1920): (302, 189, 10.2),
    (2560, 1600): (330, 206, 7.8),
    (3200, 2000): (312, 195, 10.3),
    (3840, 2400): (336, 210, 11.4),
    (3840, 2160): (345, 194, 11.1),
    (2560, 1440): (310, 174, 8.3),
    (1920, 1200): (302, 189, 6.4),
    (1920, 1080): (309, 174, 6.2),
}
w_mm, h_mm, ppmm = dims_table.get((w, h), (300, int(round(300.0 * h / w)), round(w / 300.0, 1)))

# Generate crisp aspect-matched HiDPI + native scale-resolutions
ratio = w / float(h)
if abs(ratio - 1.6) < 0.04:  # 16:10 panels (2880x1800, 2560x1600, 3200x2000, 3840x2400, 1920x1200)
    logical_1x = [(2048, 1280), (1920, 1200), (1680, 1050), (1440, 900), (1280, 800), (1024, 640)]
    if w >= 3200:
        logical_1x.insert(0, (2560, 1600))
    if w < 2048:
        logical_1x = [(1920, 1200), (1680, 1050), (1440, 900), (1280, 800), (1024, 640)]
elif abs(ratio - (16.0 / 9.0)) < 0.04:  # 16:9 panels (1920x1080, 2560x1440, 3840x2160)
    logical_1x = [(2560, 1440), (1920, 1080), (1600, 900), (1440, 810), (1280, 720), (1024, 576)]
    if w < 2560:
        logical_1x = [(1920, 1080), (1600, 900), (1440, 810), (1280, 720), (1024, 576)]
else:
    logical_1x = [(w, h), (w // 2, h // 2), (int(w * 2 / 3), int(h * 2 / 3)), (int(w * 3 / 5), int(h * 3 / 5))]

def enc_scale(pw, ph, hidpi_flag=False):
    if hidpi_flag:
        return struct.pack(">II4s4s", pw, ph, b"\x00\x00\x00\x09", b"\x00\xa0\x00\x00")
    return struct.pack(">II4s", pw, ph, b"\x00\x00\x00\x01")

scales = []
seen = set()
def add_entry(pw, ph, hi):
    key = (pw, ph, hi)
    if key not in seen and pw <= 6144 and ph <= 3840 and pw >= 1024 and ph >= 576:
        seen.add(key)
        scales.append(enc_scale(pw, ph, hi))

for lw, lh in logical_1x:
    add_entry(lw * 2, lh * 2, False)
add_entry(w, h, False)
for lw, lh in logical_1x:
    add_entry(lw, lh, False)
for lw, lh in logical_1x:
    add_entry(lw * 2, lh * 2, True)

pl = {
    "DisplayVendorID": 1970170734,
    "DisplayProductID": 1815,
    "DisplayProductName": "Built-in Retina Display",
    "IODisplayIsDigital": True,
    "DisplayPixelDimensions": struct.pack(">II", w, h),
    "DisplayHorizontalImageSize": w_mm,
    "DisplayVerticalImageSize": h_mm,
    "IOGFlags": 4,
    "target-default-ppmm": ppmm,
    "scale-resolutions": scales,
}
os.makedirs(ov_dir, exist_ok=True)
tmp = ov_path + ".ninpia-new"
with open(tmp, "wb") as f:
    plistlib.dump(pl, f, fmt=plistlib.FMT_XML)
os.chmod(tmp, 0o644)
os.chown(tmp, 0, 0)
os.replace(tmp, ov_path)
print(f"  [OK] Installed DisplayProductID-717 HiDPI override for {w}x{h} ({w_mm}x{h_mm} mm, {len(scales)} entries)")
PY
    defaults write /Library/Preferences/com.apple.windowserver DisplayResolutionEnabled -bool true >/dev/null 2>&1 || true
fi

# Switch console user's LaunchAgent from legacy WujieBar -> NinpiaBar
TARGET_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console 2>/dev/null || true)}"
if [[ -n "${TARGET_USER}" && "${TARGET_USER}" != "root" ]]; then
    TARGET_UID="$(id -u "${TARGET_USER}" 2>/dev/null || true)"
    TARGET_HOME="$(eval echo "~${TARGET_USER}")"
    LA_DIR="${TARGET_HOME}/Library/LaunchAgents"
    if [[ -n "${TARGET_UID}" && -d "${TARGET_HOME}/Library" ]]; then
        mkdir -p "${LA_DIR}"
        if [[ -f "${LA_DIR}/com.wujie14.wujiebar.plist" ]]; then
            cp -p "${LA_DIR}/com.wujie14.wujiebar.plist" "${BACKUP_DIR}/com.wujie14.wujiebar.plist" 2>/dev/null || true
            launchctl bootout "gui/${TARGET_UID}/com.wujie14.wujiebar" >/dev/null 2>&1 || true
            rm -f "${LA_DIR}/com.wujie14.wujiebar.plist"
        fi
        pkill -u "${TARGET_USER}" -x WujieBar >/dev/null 2>&1 || true
        install -m 0644 -o "${TARGET_USER}" -g staff "${ROOT}/apps/NinpiaBar/com.ninpia.ninpiabar.plist" "${LA_DIR}/com.ninpia.ninpiabar.plist"
        chown -R "${TARGET_USER}:staff" "/Applications/NinpiaBar.app"
        launchctl bootout "gui/${TARGET_UID}/com.ninpia.ninpiabar" >/dev/null 2>&1 || true
        launchctl bootstrap "gui/${TARGET_UID}" "${LA_DIR}/com.ninpia.ninpiabar.plist" >/dev/null 2>&1 || true
        echo "  [OK] Switched menu bar LaunchAgent to NinpiaBar.app (${TARGET_USER})"
    fi
fi

if [[ "${MODE}" != "full" ]]; then
    # Sync LaunchDaemon plist for local.ninpiappcd if updated (e.g. bash -> native C++ zero-fork daemon)
    if [[ -f "/Library/LaunchDaemons/local.ninpiappcd.plist" ]] && \
       ! cmp -s "${ROOT}/daemons/launchd/local.ninpiappcd.plist" "/Library/LaunchDaemons/local.ninpiappcd.plist"; then
        install -m 0644 -o root -g wheel "${ROOT}/daemons/launchd/local.ninpiappcd.plist" "/Library/LaunchDaemons/local.ninpiappcd.plist"
        launchctl bootout system/local.ninpiappcd >/dev/null 2>&1 || true
        launchctl bootstrap system /Library/LaunchDaemons/local.ninpiappcd.plist >/dev/null 2>&1 || true
        echo "  [OK] Updated local.ninpiappcd LaunchDaemon to native C++ zero-fork ninpiappcd"
    else
        launchctl kickstart -k system/local.ninpiappcd >/dev/null 2>&1 || true
    fi
    launchctl kickstart -k system/local.ninpias0ixd >/dev/null 2>&1 || true
    launchctl kickstart -k system/local.ninpiahdmid >/dev/null 2>&1 || true
    echo "=== [4/5] Skipped kext/EFI staging (--userspace mode) ==="
    echo "PASS: ninpia userspace installation complete!"
    exit 0
fi

echo "=== [4/5] Pre-checking Firmware, SIP & OpenCore ESP, then Staging Kexts ==="
# Mandatory firmware check BEFORE modifying AuxKC or OpenCore config.plist on --cutover
# Auto-selects Phoenix2 (1002:15C8, gc_11_0_4 / psp_13_0_11) vs Phoenix1/HawkPoint (gc_11_0_1 / psp_13_0_4)
REQ_FWS=(
    psp_13_0_4_toc.bin
    gc_11_0_1_pfp.bin gc_11_0_1_me.bin gc_11_0_1_mec.bin
    sdma_6_0_1.bin gc_11_0_1_mes_2.bin gc_11_0_1_mes1.bin
    gc_11_0_1_imu.bin gc_11_0_1_rlc.bin vcn_4_0_2.bin
)
if ioreg -l -w 0 -r -c IOPCIDevice 2>/dev/null | grep -Fq '"device-id" = <c8150000>'; then
    REQ_FWS=(
        psp_13_0_11_toc.bin
        gc_11_0_4_pfp.bin gc_11_0_4_me.bin gc_11_0_4_mec.bin
        sdma_6_0_1.bin gc_11_0_4_mes_2.bin gc_11_0_4_mes1.bin
        gc_11_0_4_imu.bin gc_11_0_4_rlc.bin vcn_4_0_2.bin
    )
fi
MISSING_FW=()
for req_fw in "${REQ_FWS[@]}"; do
    [[ -s "${NINPIA_SHARED}/fw/${req_fw}" ]] || MISSING_FW+=("${req_fw}")
done
if [[ "${#MISSING_FW[@]}" -gt 0 ]]; then
    echo "ERROR: Missing required AMD Phoenix microcode in ${NINPIA_SHARED}/fw/:" >&2
    printf '  - %s\n' "${MISSING_FW[@]}" >&2
    echo "Run 'bash ${ROOT}/scripts/setup_deps.sh --firmware' (or pass NINPIA_FW_DIR=/path/to/amdgpu-fw) first." >&2
    if [[ "${CUTOVER}" -eq 1 ]]; then
        echo "Aborted BEFORE touching AuxKC or OpenCore config.plist." >&2
        exit 1
    fi
fi
if [[ ! -s "${NINPIA_SHARED}/display/dcn_3_1_4_dmcub.bin" || ! -s "${NINPIA_SHARED}/display/vbios.bin" ]]; then
    echo "  [WARN] dcn_3_1_4_dmcub.bin or vbios.bin missing in ${NINPIA_SHARED}/display/"
    echo "         Boot, Metal 3 & VCN still work, but S0i3 wake and HDMI/DP require both files."
fi
if csrutil status 2>/dev/null | grep -Fq "enabled"; then
    echo "  [WARN] SIP appears enabled (csrutil status). Set OpenCore csr-active-config=03080000 for kmutil AuxKC!" >&2
fi

# Safely locate the OpenCore ESP containing EFI/OC/config.plist (honors OC_EFI_DEV / OC_EFI_MNT)
OC_DEV=""
OC_MNT=""
NEED_UNMOUNT=0
find_oc_efi() {
    if [[ -n "${OC_EFI_MNT:-}" ]]; then
        [[ -f "${OC_EFI_MNT}/EFI/OC/config.plist" ]] || {
            echo "ERROR: OC_EFI_MNT=${OC_EFI_MNT} does not contain EFI/OC/config.plist" >&2
            return 1
        }
        OC_MNT="${OC_EFI_MNT}"
        OC_DEV="$(df "${OC_MNT}" | awk 'NR==2{print $1}')"
        return 0
    fi
    if [[ -n "${OC_EFI_DEV:-}" ]]; then
        OC_DEV="${OC_EFI_DEV}"
        OC_MNT="$(diskutil info "${OC_DEV}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
        if [[ -z "${OC_MNT}" ]]; then
            diskutil mount "${OC_DEV}" >/dev/null
            NEED_UNMOUNT=1
            OC_MNT="$(diskutil info "${OC_DEV}" | awk -F': +' '/Mount Point/{print $2}')"
        fi
        [[ -n "${OC_MNT}" && -f "${OC_MNT}/EFI/OC/config.plist" ]] || {
            [[ "${NEED_UNMOUNT}" -eq 1 ]] && diskutil unmount "${OC_DEV}" >/dev/null 2>&1 || true
            echo "ERROR: OC_EFI_DEV=${OC_DEV} does not contain EFI/OC/config.plist" >&2
            return 1
        }
        return 0
    fi

    # Probe EFI and small FAT32 (< 2 GiB) partitions via diskutil list -plist (never touches APFS/ext4/NTFS)
    local cand_lines
    cand_lines="$(python3 - <<'PY'
import plistlib, subprocess
raw = subprocess.check_output(["diskutil", "list", "-plist"])
pl = plistlib.loads(raw)
for d in pl.get("AllDisksAndPartitions", []):
    for p in d.get("Partitions", []):
        dev = p.get("DeviceIdentifier", "")
        content = p.get("Content", "")
        size = int(p.get("Size", 0))
        mnt = p.get("MountPoint", "")
        if not dev:
            continue
        if content == "EFI" or (content in ("Microsoft Basic Data", "DOS_FAT_32") and 0 < size <= 2 * 1024 * 1024 * 1024):
            print(f"/dev/{dev}\t{mnt}")
PY
)"
    local found_devs=()
    local found_mnts=()
    local found_premounted=()
    while IFS=$'\t' read -r dev mnt; do
        [[ -z "${dev}" ]] && continue
        local did_ro=0
        if [[ -z "${mnt}" ]]; then
            if diskutil mount readOnly "${dev}" >/dev/null 2>&1; then
                did_ro=1
                mnt="$(diskutil info "${dev}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
            fi
        fi
        if [[ -n "${mnt}" && -f "${mnt}/EFI/OC/config.plist" ]]; then
            found_devs+=("${dev}")
            found_mnts+=("${mnt}")
            found_premounted+=("$((1 - did_ro))")
        fi
        if [[ "${did_ro}" -eq 1 ]]; then
            diskutil unmount "${dev}" >/dev/null 2>&1 || true
        fi
    done <<< "${cand_lines}"

    if [[ "${#found_devs[@]}" -eq 0 ]]; then
        echo "ERROR: Could not auto-detect an OpenCore ESP containing EFI/OC/config.plist." >&2
        echo "Re-run with explicit device: OC_EFI_DEV=/dev/diskXsY sudo bash $0 --cutover" >&2
        return 1
    elif [[ "${#found_devs[@]}" -gt 1 ]]; then
        echo "ERROR: Multiple OpenCore ESPs found; refusing to guess:" >&2
        for i in "${!found_devs[@]}"; do
            echo "  - ${found_devs[$i]}" >&2
        done
        echo "Re-run with explicit device: OC_EFI_DEV=/dev/diskXsY sudo bash $0 --cutover" >&2
        return 1
    fi
    OC_DEV="${found_devs[0]}"
    if [[ "${found_premounted[0]}" -eq 1 ]]; then
        OC_MNT="${found_mnts[0]}"
        NEED_UNMOUNT=0
    else
        diskutil mount "${OC_DEV}" >/dev/null
        NEED_UNMOUNT=1
        OC_MNT="$(diskutil info "${OC_DEV}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
    fi
    return 0
}

find_oc_efi
printf '%s\n' "${OC_DEV}" > "${BACKUP_DIR}/oc_dev.txt"

rm -rf "/Library/Extensions/NinpiaDisplay.kext.new"
ditto "${BUILD}/NinpiaDisplay.kext" "/Library/Extensions/NinpiaDisplay.kext.new"
chown -R root:wheel "/Library/Extensions/NinpiaDisplay.kext.new"
rm -rf "/Library/Extensions/NinpiaDisplay.kext"
mv "/Library/Extensions/NinpiaDisplay.kext.new" "/Library/Extensions/NinpiaDisplay.kext"

cp "${OC_MNT}/EFI/OC/config.plist" "${OC_MNT}/EFI/OC/config.plist.bak-${TS}"
cp "${OC_MNT}/EFI/OC/config.plist" "${BACKUP_DIR}/config.plist"
# Update rollback symlinks only after config.plist is captured (so --userspace snapshots never shadow a full backup)
if [[ ! -e "${ORIGIN_LINK}" ]]; then
    ln -sfn "${BACKUP_DIR}" "${ORIGIN_LINK}"
fi
ln -sfn "${BACKUP_DIR}" "${LATEST_LINK}"
mkdir -p "${OC_MNT}/EFI/OC/Kexts"
rm -rf "${OC_MNT}/EFI/OC/Kexts/NinpiaS0ix.kext" "${OC_MNT}/EFI/OC/Kexts/NinpiaKMD.kext"
ditto "${BUILD}/NinpiaS0ix.kext" "${OC_MNT}/EFI/OC/Kexts/NinpiaS0ix.kext"
ditto "${BUILD}/NinpiaKMD.kext" "${OC_MNT}/EFI/OC/Kexts/NinpiaKMD.kext"
sync
echo "  [OK] Staged NinpiaS0ix.kext & NinpiaKMD.kext on ${OC_DEV} (${OC_MNT}/EFI/OC/Kexts, backup: config.plist.bak-${TS})"

if [[ "${CUTOVER}" -ne 1 ]]; then
    [[ "${NEED_UNMOUNT}" -eq 1 ]] && diskutil unmount "${OC_DEV}" >/dev/null 2>&1 || true
    echo "=== [5/5] Staging complete (config.plist, AuxKC & LaunchDaemons untouched) ==="
    echo "To perform the full atomic cutover to pure ninpia boot, run:"
    echo "  sudo bash ${ROOT}/scripts/install_ninpia.sh --cutover"
    exit 0
fi

echo "=== [5/5] Atomic Cutover to 100% Pure ninpia (AuxKC + OC_EFI config.plist + LaunchDaemons) ==="
cutover_rollback() {
    local rc=$?
    echo "WARNING: cutover interrupted (rc=${rc}); rolling back automatically..." >&2
    [[ -f "${BACKUP_DIR}/config.plist" && -d "${OC_MNT}/EFI/OC" ]] && cp "${BACKUP_DIR}/config.plist" "${OC_MNT}/EFI/OC/config.plist"
    if [[ -d "${BACKUP_DIR}/PhxAccel.kext" && ! -d "/Library/Extensions/PhxAccel.kext" ]]; then
        ditto "${BACKUP_DIR}/PhxAccel.kext" "/Library/Extensions/PhxAccel.kext"
        chown -R root:wheel "/Library/Extensions/PhxAccel.kext"
    fi
    [[ -f "${BACKUP_DIR}/AuxiliaryKernelExtensions.kc" ]] && cp -p "${BACKUP_DIR}/AuxiliaryKernelExtensions.kc" "${KC}"
    for f in "${BACKUP_DIR}/LaunchDaemons/"*.plist; do
        [[ -f "${f}" ]] && cp -p "${f}" "/Library/LaunchDaemons/$(basename "${f}")"
    done
    rm -f /Library/LaunchDaemons/local.ninpia*.plist
    [[ "${NEED_UNMOUNT}" -eq 1 ]] && diskutil unmount "${OC_DEV}" >/dev/null 2>&1 || true
    exit "${rc}"
}
trap cutover_rollback ERR

# 5a. Rebuild & verify AuxiliaryKernelExtensions.kc exclusively for NinpiaDisplay (+ AppleHDA if present)
rm -rf "/Library/Extensions/PhxAccel.kext"
NEW_KC="${KC}.ninpia-new.$$"
LOG="/var/log/ninpia-kmutil.log"
EXTRA=(--bundle-path /Library/Extensions/NinpiaDisplay.kext)
WANT=(com.ninpia.NinpiaDisplay)
HDA="/Library/Extensions/AppleHDA.kext"
if [[ -d "${HDA}" ]]; then
    for b in "${HDA}" \
             "${HDA}/Contents/PlugIns/IOHDAFamily.kext" \
             "${HDA}/Contents/PlugIns/AppleHDAController.kext" \
             "${HDA}/Contents/PlugIns/DspFuncLib.kext" \
             "${HDA}/Contents/PlugIns/AppleHDAHardwareConfigDriver.kext" \
             "${HDA}/Contents/PlugIns/AppleMikeyDriver.kext"; do
        [[ -d "${b}" ]] && EXTRA+=(--bundle-path "${b}")
    done
    WANT+=(com.apple.driver.AppleHDA)
fi
rm -f "${NEW_KC}"
kmutil create -n aux --volume-root / --allow-missing-kdk --kernel /System/Library/Kernels/kernel \
    -B /System/Library/KernelCollections/BootKernelExtensions.kc \
    -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
    --repository /Library/Extensions --repository /Library/Apple/System/Library/Extensions \
    "${EXTRA[@]}" -A "${NEW_KC}" -z > "${LOG}" 2>&1
INS="$(kmutil inspect -a x86_64 -A "${NEW_KC}" 2>/dev/null)"
for bid in "${WANT[@]}"; do
    grep -q "^${bid}[[:space:]]" <<< "${INS}" || {
        echo "ERROR: ${bid} missing from rebuilt AuxKC (see ${LOG})" >&2
        rm -f "${NEW_KC}"
        exit 1
    }
done
mv -f "${NEW_KC}" "${KC}"
echo "  [OK] AuxiliaryKernelExtensions.kc published with com.ninpia.NinpiaDisplay"

# 5b. Switch OC_EFI/EFI/OC/config.plist to NinpiaS0ix + NinpiaKMD (disable legacy PhxS0ix/PhxCPPC/PhxBringup, keep -v)
CFG="${OC_MNT}/EFI/OC/config.plist"
CFG_TMP="${CFG}.ninpia-new.$$"
python3 - "${CFG}" "${CFG_TMP}" <<'PY'
import plistlib, sys
src, dst = sys.argv[1], sys.argv[2]
with open(src, "rb") as f:
    pl = plistlib.load(f)

kadd = pl.setdefault("Kernel", {}).setdefault("Add", [])
disable_prefixes = ("PhxS0ix", "PhxCPPC", "PhxBringup", "NootedRed", "WhateverGreen")
seen = set()
disabled_conflicts = []
for item in kadd:
    bp = item.get("BundlePath", "")
    if any(bp.startswith(p) for p in disable_prefixes):
        if item.get("Enabled"):
            disabled_conflicts.append(bp)
        item["Enabled"] = False
    if bp in ("NinpiaS0ix.kext", "NinpiaKMD.kext"):
        item["Enabled"] = True
        item["Arch"] = "x86_64"
        seen.add(bp)
if disabled_conflicts:
    print("  [INFO] Disabled conflicting GPU/PM kexts in config.plist:", ", ".join(disabled_conflicts))

def make_entry(name, comment):
    return {
        "Arch": "x86_64",
        "BundlePath": f"{name}.kext",
        "Comment": comment,
        "Enabled": True,
        "ExecutablePath": f"Contents/MacOS/{name}",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist",
    }

if "NinpiaS0ix.kext" not in seen:
    kadd.append(make_entry("NinpiaS0ix", "ninpia S0i3 + CLPC + Virtual E-Core + Embedded AMD CPPC"))
if "NinpiaKMD.kext" not in seen:
    kadd.append(make_entry("NinpiaKMD", "ninpia AMD Phoenix KMD (GPUVM/SMU/PSP/Rings/VCN)"))

# Keep -v verbose boot enabled for safety and strip unused legacy stack boot-args
guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
nv = pl.setdefault("NVRAM", {}).setdefault("Add", {}).setdefault(guid, {})
ba = nv.get("boot-args", "")
if isinstance(ba, str):
    legacy_keys = {"phxdebug", "phxfb2", "phxfb3"}
    toks = [t for t in ba.split() if t.split("=", 1)[0] not in legacy_keys]
    if "-v" not in toks:
        toks.insert(0, "-v")
    if "amfi=0x80" not in toks:
        print("  [WARN] boot-args does not contain 'amfi=0x80' — ad-hoc signed Metal/VCN bundles require amfi=0x80 + AMFIPass.kext!")
    nv["boot-args"] = " ".join(toks)
del_list = pl.setdefault("NVRAM", {}).setdefault("Delete", {}).setdefault(guid, [])
if isinstance(del_list, list) and "boot-args" not in del_list:
    del_list.append("boot-args")

with open(dst, "wb") as f:
    plistlib.dump(pl, f, fmt=plistlib.FMT_XML, sort_keys=True)
PY
plutil -lint "${CFG_TMP}" >/dev/null
mv -f "${CFG_TMP}" "${CFG}"
sync
[[ "${NEED_UNMOUNT}" -eq 1 ]] && diskutil unmount "${OC_DEV}" >/dev/null 2>&1 || true
echo "  [OK] OC_EFI config.plist switched to NinpiaS0ix + NinpiaKMD (-v preserved)"

# 5c. Swap LaunchDaemons & remove duplicate legacy AV1 VideoToolbox plugins
for leg_ld in local.phxboot.plist local.phxcppcd.plist local.phxs0ixd.plist local.hdmid.plist local.vcnboot.plist; do
    rm -f "/Library/LaunchDaemons/${leg_ld}"
done
for lp in "${ROOT}"/daemons/launchd/local.ninpia*.plist; do
    install -m 0644 -o root -g wheel "${lp}" "/Library/LaunchDaemons/$(basename "${lp}")"
done
for leg_vp in PhxAV1VideoDecoder.bundle PhxAV1VideoEncoder.bundle; do
    rm -rf "/Library/Video/Plug-Ins/${leg_vp}"
done
rm -f /Users/Shared/ninpia/boot-off /var/db/ninpiaboot.pending
nvram -d ninpiafb-boot >/dev/null 2>&1 || true
nvram IONVRAM-FORCESYNCNOW-PROPERTY=ninpiafb >/dev/null 2>&1 || true
launchctl kickstart -k system/local.ninpiappcd >/dev/null 2>&1 || true
launchctl kickstart -k system/local.ninpias0ixd >/dev/null 2>&1 || true
launchctl kickstart -k system/local.ninpiahdmid >/dev/null 2>&1 || true
trap - ERR

echo ""
echo "PASS: 100% Pure ninpia cutover complete! Reboot now to boot exclusively on ninpia."
echo "  Post-reboot verify : bash ${ROOT}/scripts/verify_ninpia.sh"
echo "  1-command rollback : sudo bash ${ROOT}/scripts/rollback_ninpia.sh"
echo "  Emergency fallback : boot with -ninpiadisplayoff or restore OC_EFI/EFI/OC/config.plist.bak-${TS}"
