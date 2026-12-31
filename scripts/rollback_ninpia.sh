#!/usr/bin/env bash
# rollback_ninpia.sh — Atomic one-command full rollback from ninpia back to prior stack.
# SPDX-License-Identifier: MIT
set -euo pipefail

if [[ ${EUID} -ne 0 ]]; then
    echo "ERROR: root (sudo) required" >&2
    exit 1
fi

BACKUP="/Users/Shared/ninpia-backup-origin"
[[ -d "${BACKUP}" ]] || BACKUP="/Users/Shared/ninpia-backup-latest"
[[ -d "${BACKUP}" ]] || { echo "ERROR: no backup found at ${BACKUP}" >&2; exit 1; }

echo "=== Rolling back ninpia atomically from ${BACKUP} ==="
rm -rf /Library/GPUBundles/NinpiaMTLDriver.bundle /Library/GPUBundles/NinpiaVADriver.bundle \
       /Library/Video/Plug-Ins/NinpiaAV1VideoDecoder.bundle /Library/Video/Plug-Ins/NinpiaAV1VideoEncoder.bundle \
       /Library/Extensions/NinpiaDisplay.kext /Applications/NinpiaBar.app \
       /Library/LaunchDaemons/local.ninpia*.plist
if [[ -d /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/AMDRadeonVADriver2.bundle ]]; then
    ln -sfn /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/AMDRadeonVADriver2.bundle /Library/GPUBundles/AMDRadeonVADriver2.bundle
else
    rm -f /Library/GPUBundles/AMDRadeonVADriver2.bundle
fi

TARGET_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console 2>/dev/null || true)}"
if [[ -n "${TARGET_USER}" && "${TARGET_USER}" != "root" ]]; then
    TARGET_UID="$(id -u "${TARGET_USER}" 2>/dev/null || true)"
    TARGET_HOME="$(eval echo "~${TARGET_USER}")"
    LA_DIR="${TARGET_HOME}/Library/LaunchAgents"
    if [[ -n "${TARGET_UID}" && -d "${LA_DIR}" ]]; then
        launchctl bootout "gui/${TARGET_UID}/com.ninpia.ninpiabar" >/dev/null 2>&1 || true
        rm -f "${LA_DIR}/com.ninpia.ninpiabar.plist"
        if [[ -f "${BACKUP}/com.wujie14.wujiebar.plist" ]]; then
            install -m 0644 -o "${TARGET_USER}" -g staff "${BACKUP}/com.wujie14.wujiebar.plist" "${LA_DIR}/com.wujie14.wujiebar.plist"
            echo "  [OK] Restored legacy WujieBar LaunchAgent"
        fi
    fi
fi

if [[ -d "${BACKUP}/PhxAccel.kext" && ! -d "/Library/Extensions/PhxAccel.kext" ]]; then
    ditto "${BACKUP}/PhxAccel.kext" "/Library/Extensions/PhxAccel.kext"
    chown -R root:wheel "/Library/Extensions/PhxAccel.kext"
    echo "  [OK] Restored /Library/Extensions/PhxAccel.kext"
fi
for leg_vp in PhxAV1VideoDecoder.bundle PhxAV1VideoEncoder.bundle; do
    if [[ -L "${BACKUP}/${leg_vp}" || -e "${BACKUP}/${leg_vp}" ]]; then
        cp -a "${BACKUP}/${leg_vp}" "/Library/Video/Plug-Ins/${leg_vp}"
    fi
done
if [[ -d "${BACKUP}/LaunchDaemons" ]]; then
    for f in "${BACKUP}/LaunchDaemons/"*.plist; do
        [[ -f "${f}" ]] && install -m 0644 -o root -g wheel "${f}" "/Library/LaunchDaemons/$(basename "${f}")"
    done
    echo "  [OK] Restored prior LaunchDaemons"
fi
if [[ -f "${BACKUP}/AuxiliaryKernelExtensions.kc" ]]; then
    cp -p "${BACKUP}/AuxiliaryKernelExtensions.kc" "/Library/KernelCollections/AuxiliaryKernelExtensions.kc.rollback.$$"
    mv -f "/Library/KernelCollections/AuxiliaryKernelExtensions.kc.rollback.$$" "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
    echo "  [OK] Restored AuxiliaryKernelExtensions.kc"
elif [[ -f "${BACKUP}/no-prior-auxkc" ]]; then
    rm -f "/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
    echo "  [OK] Removed AuxiliaryKernelExtensions.kc (no prior AuxKC existed)"
fi

OC_DEV="${OC_EFI_DEV:-}"
if [[ -z "${OC_DEV}" && -f "${BACKUP}/oc_dev.txt" ]]; then
    OC_DEV="$(tr -d '[:space:]' < "${BACKUP}/oc_dev.txt")"
fi
OC_MNT=""
NEED_UNMOUNT=0
if [[ -n "${OC_DEV}" ]]; then
    OC_MNT="$(diskutil info "${OC_DEV}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
    if [[ -z "${OC_MNT}" ]]; then
        diskutil mount "${OC_DEV}" >/dev/null 2>&1 || true
        NEED_UNMOUNT=1
        OC_MNT="$(diskutil info "${OC_DEV}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
    fi
else
    # Fallback: auto-locate OpenCore ESP containing EFI/OC/config.plist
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
        if dev and (content == "EFI" or (content in ("Microsoft Basic Data", "DOS_FAT_32") and 0 < size <= 2 * 1024 * 1024 * 1024)):
            print(f"/dev/{dev}\t{mnt}")
PY
)"
    while IFS=$'\t' read -r dev mnt; do
        [[ -z "${dev}" ]] && continue
        did_ro=0
        if [[ -z "${mnt}" ]]; then
            if diskutil mount readOnly "${dev}" >/dev/null 2>&1; then
                did_ro=1
                mnt="$(diskutil info "${dev}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
            fi
        fi
        matched=0
        [[ -n "${mnt}" && -f "${mnt}/EFI/OC/config.plist" ]] && matched=1
        [[ "${did_ro}" -eq 1 ]] && diskutil unmount "${dev}" >/dev/null 2>&1 || true
        if [[ "${matched}" -eq 1 ]]; then
            OC_DEV="${dev}"
            if [[ "${did_ro}" -eq 1 ]]; then
                diskutil mount "${OC_DEV}" >/dev/null 2>&1 || true
                NEED_UNMOUNT=1
                OC_MNT="$(diskutil info "${OC_DEV}" 2>/dev/null | awk -F': +' '/Mount Point/{print $2}')"
            else
                OC_MNT="${mnt}"
                NEED_UNMOUNT=0
            fi
            break
        fi
    done <<< "${cand_lines}"
fi
if [[ -n "${OC_MNT}" && -d "${OC_MNT}/EFI/OC/Kexts" ]]; then
    rm -rf "${OC_MNT}/EFI/OC/Kexts/NinpiaS0ix.kext" "${OC_MNT}/EFI/OC/Kexts/NinpiaKMD.kext"
    if [[ -f "${BACKUP}/config.plist" ]]; then
        cp "${BACKUP}/config.plist" "${OC_MNT}/EFI/OC/config.plist"
        plutil -lint "${OC_MNT}/EFI/OC/config.plist" >/dev/null
        echo "  [OK] Restored ${OC_DEV} (${OC_MNT}/EFI/OC/config.plist)"
    fi
    sync
fi
[[ "${NEED_UNMOUNT}" -eq 1 && -n "${OC_DEV}" ]] && diskutil unmount "${OC_DEV}" >/dev/null 2>&1 || true
nvram -d ninpiafb-boot >/dev/null 2>&1 || true
echo "PASS: ninpia full rollback complete"
