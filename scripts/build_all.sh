#!/usr/bin/env bash
# build_all.sh — Full clean-room build of the entire ninpia stack.
# SPDX-License-Identifier: MIT
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if [[ -n "${MAC_KERNEL_SDK:-}" ]]; then
    MKSDK="${MAC_KERNEL_SDK}"
elif [[ -d "${ROOT}/third_party/MacKernelSDK/Headers" ]]; then
    MKSDK="${ROOT}/third_party/MacKernelSDK"
else
    MKSDK="${ROOT}/../build-cache/MacKernelSDK"
fi
[[ -d "${MKSDK}/Headers" ]] || {
    echo "ERROR: MacKernelSDK not found at ${MKSDK}." >&2
    echo "Run 'make deps' (or 'bash scripts/setup_deps.sh --macksdk') or set MAC_KERNEL_SDK." >&2
    exit 1
}

if [[ -n "${MESA_ACO_MK:-}" ]]; then
    MESA_MK="${MESA_ACO_MK}"
elif [[ -f "${ROOT}/third_party/mesa-aco/mesa_aco.mk" ]]; then
    MESA_MK="${ROOT}/third_party/mesa-aco/mesa_aco.mk"
else
    MESA_MK="${ROOT}/../build-cache/mesa-aco/mesa_aco.mk"
fi
[[ -f "${MESA_MK}" ]] || {
    echo "ERROR: Mesa 26.2 static ACO/NIR makefile not found at ${MESA_MK}." >&2
    echo "Run 'make deps' (or 'bash scripts/setup_deps.sh --mesa') or set MESA_ACO_MK." >&2
    exit 1
}

echo "=== [1/7] Generate Apple Tahoe KPI ABI headers from local KernelCollections ==="
python3 "${ROOT}/scripts/gen_tahoe_abi.py"

echo "=== [2/7] Build NinpiaS0ix.kext (S0i3 + CLPC + Virtual E-Core + Embedded CPPC) ==="
sh "${ROOT}/kexts/NinpiaS0ix/build.sh" "${MKSDK}"

echo "=== [3/7] Build NinpiaDisplay.kext (Clean-room IOFramebuffer + IOAccel + AGDC) ==="
sh "${ROOT}/kexts/NinpiaDisplay/build.sh" "${MKSDK}"

echo "=== [4/7] Build NinpiaKMD.kext (Clean-room AMD Phoenix GPU KMD) ==="
sh "${ROOT}/kexts/NinpiaKMD/build.sh" "${MKSDK}"

echo "=== [5/7] Build ninpiactl, ninpiadisp, and zero-wakeup daemons ==="
sh "${ROOT}/tools/build.sh"
sh "${ROOT}/daemons/build.sh"

echo "=== [6/7] Build NinpiaVCN 4.0.2 Zero-Copy v2.1 bundles ==="
sh "${ROOT}/vcn/build.sh"

echo "=== [7/7] Build NinpiaMTLDriver.bundle (Metal 3) & NinpiaBar.app ==="
make -C "${ROOT}/metal" -j"$(sysctl -n hw.ncpu)" bundle
sh "${ROOT}/apps/NinpiaBar/build.sh"

echo ""
echo "PASS: All ninpia kexts, bundles, tools, daemons, and NinpiaBar.app built cleanly in ${ROOT}/build"
