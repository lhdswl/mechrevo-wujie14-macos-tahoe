#!/bin/bash
set -euo pipefail

# Opt-in A/B switcher for WUJIE 14 Metal plugin:
#   - Stock RADV bundle remains UNTOUCHED at:
#       /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle
#   - PhxNativeMetal drop-in bundle is staged at:
#       /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/Native/NVMTLDriver.bundle
#   - Active driver is selected atomically by repointing:
#       /Library/GPUBundles/NVMTLDriver.bundle
#
# Subcommands:
#   --status              Show active driver, signatures, safety flags, GPU health
#   --install             Verify & stage PhxNativeMetal drop-in bundle (does NOT activate)
#   --upgrade             Safe atomic upgrade (stage -> activate -> clear icon cache -> refresh XPC helpers)
#   --upgrade-ws          Same as --upgrade and also enable WindowServer native opt-in
#   --native              Atomically switch to PhxNativeMetal (apps-only; WindowServer stays off)
#   --radv                Atomically restore stock RADV and clear WindowServer opt-in flag
#   --native-windowserver Explicitly opt-in WindowServer (ONLY when already in --native mode)

PHXGPU_DIR="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
RADV_BUNDLE="${PHXGPU_DIR}/NVMTLDriver.bundle"
NATIVE_DIR="${PHXGPU_DIR}/Native"
NATIVE_BUNDLE="${NATIVE_DIR}/NVMTLDriver.bundle"
LINK_PATH="/Library/GPUBundles/NVMTLDriver.bundle"
WS_FLAG="/Users/Shared/gpu/phx-native-windowserver"
KILL_FLAG="/Users/Shared/gpu/phx-native-off"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_BUNDLE="${REPO_ROOT}/native-metal/build/NVMTLDriver.bundle"
if [[ ! -d "${BUILD_BUNDLE}" && -d "${REPO_ROOT}/scripts/macos/build-out/native-metal/NVMTLDriver.bundle" ]]; then
    BUILD_BUNDLE="${REPO_ROOT}/scripts/macos/build-out/native-metal/NVMTLDriver.bundle"
fi

die() { echo "ERROR: $*" >&2; exit 1; }

require_root() {
    if [[ "$(id -u)" -ne 0 ]]; then
        die "This subcommand requires root (run with sudo)."
    fi
}

verify_bundle_hygiene() {
    local b="$1"
    local bin="${b}/Contents/MacOS/NVMTLDriver"
    local plist="${b}/Contents/Info.plist"
    [[ ! -L "${b}" ]] || die "Bundle must not be a symlink: ${b}"
    [[ -d "${b}" ]] || die "Bundle missing: ${b}"
    [[ ! -L "${bin}" ]] || die "Binary must not be a symlink: ${bin}"
    [[ -f "${bin}" ]] || die "Binary missing: ${bin}"
    [[ ! -L "${plist}" && -f "${plist}" ]] || die "Info.plist missing or symlink: ${plist}"
    local pc exe
    pc="$(/usr/libexec/PlistBuddy -c 'Print :NSPrincipalClass' "${plist}")"
    exe="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "${plist}")"
    [[ "${pc}" == "NVMTLDevice" ]] || die "Unexpected NSPrincipalClass in ${plist}: ${pc}"
    [[ "${exe}" == "NVMTLDriver" ]] || die "Unexpected CFBundleExecutable in ${plist}: ${exe}"
    local build_ver libs syms expected
    build_ver="$(otool -l "${bin}")" || die "otool -l failed: ${bin}"
    echo "${build_ver}" | grep -A4 LC_BUILD_VERSION | grep -q "minos 15.0" \
        || die "Binary ${bin} does not target minos 15.0"
    libs="$(otool -L "${bin}")" || die "otool -L failed: ${bin}"
    if echo "${libs}" | grep -qE "libvulkan|libLLVM|libnvmtl_translate"; then
        die "Binary ${bin} links forbidden library (Vulkan/LLVM/translator)"
    fi
    codesign --verify --strict "${b}" || die "Signature verification failed: ${b}"
    syms="$(nm -gU "${bin}" | awk '{print $3}' | grep -v '^$' | sort)" \
        || die "nm -gU failed: ${bin}"
    expected="$(printf "_OBJC_CLASS_\$_NVMTLDevice\n_OBJC_METACLASS_\$_NVMTLDevice")"
    if [[ "${syms}" != "${expected}" ]]; then
        die "Unexpected exported symbols in ${bin}: ${syms}"
    fi
}

atomic_relink() {
    local target="$1"
    local link_dir tmp_link
    if [[ -e "${LINK_PATH}" && ! -L "${LINK_PATH}" ]]; then
        die "Refusing to replace non-symlink path: ${LINK_PATH}"
    fi
    link_dir="$(dirname "${LINK_PATH}")"
    tmp_link="$(mktemp "${link_dir}/.nvmtl_link.XXXXXX")"
    rm -f "${tmp_link}"
    ln -s "${target}" "${tmp_link}"
    mv -fh "${tmp_link}" "${LINK_PATH}"
}

cmd_status() {
    local cur="(missing)"
    local mode="UNKNOWN"
    if [[ -L "${LINK_PATH}" ]]; then
        cur="$(readlink "${LINK_PATH}")"
        if [[ "${cur}" == "${RADV_BUNDLE}" ]]; then
            mode="RADV (stock)"
        elif [[ "${cur}" == "${NATIVE_BUNDLE}" ]]; then
            mode="PhxNativeMetal (ZERO Vulkan)"
        fi
    elif [[ -e "${LINK_PATH}" ]]; then
        cur="(not a symlink)"
    fi
    echo "Active link : ${LINK_PATH} -> ${cur}"
    echo "Active mode : ${mode}"
    echo "RADV bundle : $(codesign --verify --strict "${RADV_BUNDLE}" 2>/dev/null && echo OK || echo MISSING/INVALID) (${RADV_BUNDLE})"
    echo "Native stage: $(codesign --verify --strict "${NATIVE_BUNDLE}" 2>/dev/null && echo OK || echo NOT_STAGED) (${NATIVE_BUNDLE})"
    echo "WS opt-in   : $([[ -f "${WS_FLAG}" ]] && echo ENABLED || echo OFF) (${WS_FLAG})"
    echo "Kill-switch : $([[ -f "${KILL_FLAG}" ]] && echo ACTIVE || echo OFF) (${KILL_FLAG})"
    sysctl debug.phx_hang_stat debug.phx_gcfault_stat 2>/dev/null || true
}

cmd_install() {
    require_root
    [[ -d "${RADV_BUNDLE}" ]] || die "Stock RADV bundle missing at ${RADV_BUNDLE}"
    codesign --verify --strict "${RADV_BUNDLE}" || die "Stock RADV bundle signature invalid"
    if [[ -L "${LINK_PATH}" && "$(readlink "${LINK_PATH}")" == "${NATIVE_BUNDLE}" ]]; then
        die "Refusing --install while --native is active; switch to --radv first."
    fi
    [[ ! -L "${BUILD_BUNDLE}" && -d "${BUILD_BUNDLE}" ]] || die "Build bundle missing or symlink: ${BUILD_BUNDLE}"

    mkdir -p "${NATIVE_DIR}"
    [[ ! -L "${NATIVE_DIR}" ]] || die "Native dir must not be a symlink: ${NATIVE_DIR}"
    chmod 0755 "${NATIVE_DIR}"
    chown root:wheel "${NATIVE_DIR}"

    local tmp_bundle="${NATIVE_DIR}/.NVMTLDriver.bundle.new.$$"
    local old_bundle="${NATIVE_DIR}/.NVMTLDriver.bundle.old.$$"
    local swapped_old=0
    cleanup_install() {
        if [[ "${swapped_old}" -eq 1 && ! -e "${NATIVE_BUNDLE}" && -d "${old_bundle}" ]]; then
            mv "${old_bundle}" "${NATIVE_BUNDLE}" || true
        fi
        rm -rf "${tmp_bundle}" "${old_bundle}"
    }
    trap cleanup_install EXIT

    rm -rf "${tmp_bundle}" "${old_bundle}"
    ditto --noqtn "${BUILD_BUNDLE}" "${tmp_bundle}"
    chown -R root:wheel "${tmp_bundle}"
    chmod 0755 "${tmp_bundle}" "${tmp_bundle}/Contents" "${tmp_bundle}/Contents/MacOS"
    chmod 0755 "${tmp_bundle}/Contents/MacOS/NVMTLDriver"
    chmod 0644 "${tmp_bundle}/Contents/Info.plist"
    codesign --force --sign - "${tmp_bundle}"
    # Verify AFTER copying into root-owned staging dir to eliminate TOCTOU.
    verify_bundle_hygiene "${tmp_bundle}"

    if [[ -d "${NATIVE_BUNDLE}" ]]; then
        mv "${NATIVE_BUNDLE}" "${old_bundle}"
        swapped_old=1
    fi
    mv "${tmp_bundle}" "${NATIVE_BUNDLE}"
    swapped_old=0
    rm -rf "${old_bundle}"
    trap - EXIT

    echo "OK: staged ${NATIVE_BUNDLE} (stock RADV untouched; active link unchanged)."
}

cmd_native() {
    require_root
    codesign --verify --strict "${RADV_BUNDLE}" || die "Stock RADV bundle missing or invalid"
    verify_bundle_hygiene "${NATIVE_BUNDLE}"
    mkdir -p /Users/Shared/gpu
    rm -f "${WS_FLAG}" "${KILL_FLAG}"
    atomic_relink "${NATIVE_BUNDLE}"
    echo "OK: switched to PhxNativeMetal (apps-only safe mode; WindowServer stays off)."
    echo "Instant rollback: sudo bash $0 --radv"
}

cmd_radv() {
    require_root
    codesign --verify --strict "${RADV_BUNDLE}" || die "Stock RADV bundle missing or invalid"
    rm -f "${WS_FLAG}"
    atomic_relink "${RADV_BUNDLE}"
    echo "OK: restored stock RADV (${RADV_BUNDLE})."
}

cmd_native_ws() {
    require_root
    if [[ ! -L "${LINK_PATH}" ]] || [[ "$(readlink "${LINK_PATH}")" != "${NATIVE_BUNDLE}" ]]; then
        die "Must already be in --native mode before enabling WindowServer opt-in."
    fi
    verify_bundle_hygiene "${NATIVE_BUNDLE}"
    mkdir -p /Users/Shared/gpu
    [[ ! -L "/Users/Shared/gpu" ]] || die "/Users/Shared/gpu must not be a symlink"
    [[ ! -L "${WS_FLAG}" ]] || die "Refusing to modify symlinked flag: ${WS_FLAG}"
    install -m 0644 -o root -g wheel /dev/null "${WS_FLAG}"
    echo "WARNING: WindowServer opt-in ENABLED (${WS_FLAG})."
    echo "Recovery from SSH/Ubuntu:"
    echo "  rm -f ${WS_FLAG}   # disable WindowServer only"
    echo "  touch ${KILL_FLAG} # emergency kill-switch for all processes"
    echo "  sudo bash $0 --radv"
}

cmd_upgrade() {
    local want_ws="${1:-0}"
    require_root
    if [[ "$want_ws" -eq 0 && -e "${WS_FLAG}" ]]; then
        want_ws=1
    fi
    cmd_radv
    cmd_install
    cmd_native
    if [[ "$want_ws" -eq 1 ]]; then
        cmd_native_ws
    fi
    local uuid
    uuid="$(dwarfdump --uuid "${NATIVE_BUNDLE}/Contents/MacOS/NVMTLDriver" 2>/dev/null | awk '{print $2}' | head -n 1 || true)"
    echo "Active Native UUID: ${uuid:-unknown}"

    # Clear IconServices caches and gently recycle stale GPU/decoder/icon XPC helpers
    # (NEVER touches WindowServer and never closes Safari tabs).
    rm -rf /Library/Caches/com.apple.iconservices.store 2>/dev/null || true
    find /var/folders -maxdepth 4 \( -name "com.apple.iconservices" -o -name "com.apple.dock.iconcache" \) \
        -exec rm -rf {} + 2>/dev/null || true
    killall -9 iconservicesagent iconservicesd com.apple.dock.extra Dock 2>/dev/null || true
    killall com.apple.WebKit.GPU VTDecoderXPCService VTEncoderXPCService 2>/dev/null || true
    echo "OK: upgraded PhxNativeMetal and refreshed icon/video XPC services (no reboot needed)."
}

case "${1:-}" in
    --status)              cmd_status ;;
    --install)             cmd_install ;;
    --native)              cmd_native ;;
    --radv)                cmd_radv ;;
    --native-windowserver) cmd_native_ws ;;
    --upgrade)             cmd_upgrade 0 ;;
    --upgrade-ws)          cmd_upgrade 1 ;;
    *)
        echo "Usage: $0 {--status|--install|--native|--radv|--native-windowserver|--upgrade|--upgrade-ws}" >&2
        exit 2
        ;;
esac
