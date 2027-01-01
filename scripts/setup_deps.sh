#!/usr/bin/env bash
# setup_deps.sh — Automated standalone dependency setup for ninpia:
#   - Acidanthera MacKernelSDK (BSD-3-Clause)
#   - Mesa 26.2 static NIR / ACO / Addrlib (MIT, pinned commit 85fda3b3 + macOS patch)
#   - Unmodified AMD Phoenix microcode from upstream linux-firmware/amdgpu (AMD license)
#   - Host ACPI VFCT VBIOS extraction (vbios.bin, optional for S0i3/HDMI/DP)
#
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 ninpia Contributors
#
# Usage:
#   bash scripts/setup_deps.sh [--all|--macksdk|--mesa|--firmware|--vbios]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
THIRD_PARTY="${ROOT}/third_party"
MKSDK_DIR="${THIRD_PARTY}/MacKernelSDK"
MESA_DIR="${THIRD_PARTY}/mesa-aco"
FW_DIR="${ROOT}/firmware"

MESA_COMMIT="85fda3b36405bcaea8bffc64aa4f2651dc90770d"
MESA_REPO="${MESA_REPO:-https://gitlab.freedesktop.org/mesa/mesa.git}"
MKSDK_REPO="${MKSDK_REPO:-https://github.com/acidanthera/MacKernelSDK.git}"
LINUX_FW_BASE_URL="${LINUX_FW_BASE_URL:-https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/amdgpu}"

DO_MKSDK=0
DO_MESA=0
DO_FW=0
DO_VBIOS=0

if [[ $# -eq 0 ]]; then
    DO_MKSDK=1; DO_MESA=1; DO_FW=1; DO_VBIOS=1
else
    for arg in "$@"; do
        case "${arg}" in
            --all)      DO_MKSDK=1; DO_MESA=1; DO_FW=1; DO_VBIOS=1 ;;
            --macksdk)  DO_MKSDK=1 ;;
            --mesa)     DO_MESA=1 ;;
            --firmware) DO_FW=1 ;;
            --vbios)    DO_VBIOS=1 ;;
            -h|--help)
                echo "Usage: $0 [--all|--macksdk|--mesa|--firmware|--vbios]"
                exit 0
                ;;
            *)
                echo "ERROR: unknown option '${arg}'" >&2
                echo "Usage: $0 [--all|--macksdk|--mesa|--firmware|--vbios]" >&2
                exit 1
                ;;
        esac
    done
fi

setup_macksdk() {
    echo "=== [deps] Acidanthera MacKernelSDK -> ${MKSDK_DIR} ==="
    if [[ -d "${MKSDK_DIR}/Headers" ]]; then
        echo "  [OK] MacKernelSDK already present at ${MKSDK_DIR}"
        return 0
    fi
    mkdir -p "${THIRD_PARTY}"
    git clone --depth 1 "${MKSDK_REPO}" "${MKSDK_DIR}"
    echo "  [OK] Cloned MacKernelSDK"
}

setup_mesa() {
    echo "=== [deps] Mesa 26.2 static NIR/ACO/Addrlib (${MESA_COMMIT:0:12}) -> ${MESA_DIR} ==="
    local src="${MESA_DIR}/src"
    local bld="${MESA_DIR}/build"
    local venv="${MESA_DIR}/venv"
    local mk="${MESA_DIR}/mesa_aco.mk"
    local patch="${ROOT}/patches/mesa-26.2-macos-aco.patch"

    [[ -f "${patch}" ]] || { echo "ERROR: missing ${patch}" >&2; exit 1; }
    mkdir -p "${MESA_DIR}"

    if [[ ! -d "${src}/.git" ]]; then
        mkdir -p "${src}"
        git -C "${src}" init -q
        git -C "${src}" remote add origin "${MESA_REPO}"
        echo "  Fetching pinned Mesa commit ${MESA_COMMIT} (shallow)..."
        git -C "${src}" fetch --depth 1 origin "${MESA_COMMIT}"
        git -C "${src}" checkout -q FETCH_HEAD
    fi

    if git -C "${src}" apply --check "${patch}" >/dev/null 2>&1; then
        echo "  Applying patches/mesa-26.2-macos-aco.patch..."
        git -C "${src}" apply "${patch}"
    elif git -C "${src}" apply --reverse --check "${patch}" >/dev/null 2>&1; then
        echo "  [OK] mesa-26.2-macos-aco.patch already applied"
    else
        echo "ERROR: ${src} has unexpected modifications; remove ${src} and re-run." >&2
        exit 1
    fi

    if [[ ! -x "${venv}/bin/meson" || ! -x "${venv}/bin/ninja" ]]; then
        echo "  Setting up local Python build venv (meson, ninja, mako, pyyaml, packaging)..."
        python3 -m venv "${venv}"
        "${venv}/bin/pip" install --quiet --upgrade pip
        "${venv}/bin/pip" install --quiet meson ninja mako pyyaml packaging
    fi

    if [[ ! -f "${bld}/build.ninja" ]]; then
        echo "  Configuring Meson (x86_64 macOS 15.0, static NIR/ACO/Addrlib only)..."
        "${venv}/bin/meson" setup "${bld}" "${src}" \
            -Dbuildtype=release \
            -Dllvm=disabled \
            -Damd-use-llvm=false \
            -Dglx=disabled \
            -Degl=disabled \
            -Dplatforms= \
            -Dgallium-drivers= \
            -Dvulkan-drivers= \
            '-Dtools=[]' \
            -Dzstd=disabled \
            -Dlibunwind=disabled \
            -Dvalgrind=disabled \
            -Dshader-cache=disabled \
            -Dbuild-tests=false \
            -Dvideo-codecs= \
            '-Dc_args=-arch x86_64 -mmacosx-version-min=15.0 -DHAVE_FUNC_ATTRIBUTE_PACKED=1' \
            '-Dcpp_args=-arch x86_64 -mmacosx-version-min=15.0 -DHAVE_FUNC_ATTRIBUTE_PACKED=1' \
            '-Dc_link_args=-arch x86_64 -mmacosx-version-min=15.0' \
            '-Dcpp_link_args=-arch x86_64 -mmacosx-version-min=15.0'
    fi

    echo "  Building static ACO / NIR / Addrlib archives..."
    "${venv}/bin/ninja" -C "${bld}" -j"$(sysctl -n hw.ncpu)" \
        src/amd/compiler/libaco.a \
        src/amd/common/libamd_common.a \
        src/amd/addrlib/libaddrlib.a \
        src/compiler/nir/libnir.a \
        src/compiler/libcompiler.a \
        src/util/libmesa_util.a \
        src/util/libmesa_util_simd.a \
        src/util/libmesa_util_clflush.a \
        src/util/libmesa_util_clflushopt.a \
        src/util/blake3/libblake3.a \
        src/c11/impl/libmesa_util_c11.a

    cat > "${mk}" <<'MKEOF'
# Auto-generated by ninpia/scripts/setup_deps.sh
# Pinned Mesa commit: 85fda3b36405bcaea8bffc64aa4f2651dc90770d
# Target: x86_64-apple-darwin, minos 15.0, static NIR/ACO/Addrlib only

MESA_ACO_ROOT  := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
MESA_ACO_SRC   := $(MESA_ACO_ROOT)/src
MESA_ACO_BUILD := $(MESA_ACO_ROOT)/build

MESA_ACO_INCLUDES := \
  -I$(MESA_ACO_SRC)/include \
  -I$(MESA_ACO_SRC)/src \
  -I$(MESA_ACO_SRC)/src/compiler \
  -I$(MESA_ACO_SRC)/src/compiler/nir \
  -I$(MESA_ACO_SRC)/src/amd \
  -I$(MESA_ACO_SRC)/src/amd/common \
  -I$(MESA_ACO_SRC)/src/amd/common/nir \
  -I$(MESA_ACO_SRC)/src/amd/compiler \
  -I$(MESA_ACO_SRC)/src/amd/addrlib/inc \
  -I$(MESA_ACO_BUILD)/include \
  -I$(MESA_ACO_BUILD)/src \
  -I$(MESA_ACO_BUILD)/src/util \
  -I$(MESA_ACO_BUILD)/src/util/format \
  -I$(MESA_ACO_BUILD)/src/compiler \
  -I$(MESA_ACO_BUILD)/src/compiler/nir \
  -I$(MESA_ACO_BUILD)/src/amd/common \
  -I$(MESA_ACO_BUILD)/src/amd/compiler

MESA_ACO_CFLAGS := \
  -DHAVE_FUNC_ATTRIBUTE_PACKED=1 \
  -DHAVE_TSERVER \
  -DHAVE_GFX_COMPUTE \
  -DHAVE_STRUCT_TIMESPEC=1 \
  -DHAVE_PTHREAD=1 \
  -DAMD_LLVM_AVAILABLE=0 \
  -DMESA_DEBUG=0 \
  -DNDEBUG \
  -DUTIL_ARCH_LITTLE_ENDIAN=1 \
  -DUTIL_ARCH_BIG_ENDIAN=0

MESA_ACO_LIBS := \
  $(MESA_ACO_BUILD)/src/amd/compiler/libaco.a \
  $(MESA_ACO_BUILD)/src/amd/common/libamd_common.a \
  $(MESA_ACO_BUILD)/src/amd/addrlib/libaddrlib.a \
  $(MESA_ACO_BUILD)/src/compiler/nir/libnir.a \
  $(MESA_ACO_BUILD)/src/compiler/libcompiler.a \
  $(MESA_ACO_BUILD)/src/util/libmesa_util.a \
  $(MESA_ACO_BUILD)/src/util/libmesa_util_simd.a \
  $(MESA_ACO_BUILD)/src/util/libmesa_util_clflush.a \
  $(MESA_ACO_BUILD)/src/util/libmesa_util_clflushopt.a \
  $(MESA_ACO_BUILD)/src/util/blake3/libblake3.a \
  $(MESA_ACO_BUILD)/src/c11/impl/libmesa_util_c11.a \
  -lz -lm -lc++
MKEOF
    echo "  [OK] Built static Mesa 26.2 ACO/NIR/Addrlib and wrote ${mk}"
}

detect_gpu_family() {
    if [[ -n "${NINPIA_GPU_FAMILY:-}" ]]; then
        printf '%s\n' "${NINPIA_GPU_FAMILY}"
        return 0
    fi
    local has_p2
    has_p2="$(ioreg -l -w 0 -r -c IOPCIDevice 2>/dev/null | grep -E '"device-id" = <c8150000>' | head -n 1 || true)"
    if [[ -n "${has_p2}" ]]; then
        printf 'phoenix2\n'
    else
        printf 'phoenix1\n'
    fi
}

setup_firmware() {
    local fam
    fam="$(detect_gpu_family)"
    echo "=== [deps] AMD Phoenix microcode (${fam}, .bin from linux-firmware/amdgpu) -> ${FW_DIR} ==="
    mkdir -p "${FW_DIR}"
    local files=()
    if [[ "${fam}" == "phoenix2" ]]; then
        files=(
            psp_13_0_11_toc.bin
            gc_11_0_4_pfp.bin
            gc_11_0_4_me.bin
            gc_11_0_4_mec.bin
            sdma_6_0_1.bin
            gc_11_0_4_mes_2.bin
            gc_11_0_4_mes1.bin
            gc_11_0_4_imu.bin
            gc_11_0_4_rlc.bin
            vcn_4_0_2.bin
            dcn_3_1_4_dmcub.bin
        )
    else
        files=(
            psp_13_0_4_toc.bin
            gc_11_0_1_pfp.bin
            gc_11_0_1_me.bin
            gc_11_0_1_mec.bin
            sdma_6_0_1.bin
            gc_11_0_1_mes_2.bin
            gc_11_0_1_mes1.bin
            gc_11_0_1_imu.bin
            gc_11_0_1_rlc.bin
            vcn_4_0_2.bin
            dcn_3_1_4_dmcub.bin
        )
    fi
    for f in "${files[@]}"; do
        local dst="${FW_DIR}/${f}"
        if [[ -s "${dst}" ]]; then
            echo "  [OK] ${f} already present ($(stat -f%z "${dst}") B)"
            continue
        fi
        echo "  Downloading ${f}..."
        curl -fL --retry 3 --connect-timeout 15 -o "${dst}.tmp" "${LINUX_FW_BASE_URL}/${f}"
        mv -f "${dst}.tmp" "${dst}"
    done

    python3 - "${FW_DIR}" "${files[@]}" <<'PY'
import struct, sys
from pathlib import Path

fw_dir = Path(sys.argv[1])
req = sys.argv[2:]
for fn in req:
    b = (fw_dir / fn).read_bytes()
    if len(b) < 256:
        raise SystemExit(f"ERROR: {fn} truncated ({len(b)} B)")
    sz_bytes, _hdr_sz, _hmaj, _hmin, _imaj, _imin, _uver, usz, uoff = struct.unpack_from("<IIHHHHIII", b, 0)
    if uoff < 32 or uoff >= len(b) or usz == 0 or uoff + usz > len(b):
        raise SystemExit(f"ERROR: {fn} invalid AMD ucode header (len={len(b)} uoff={uoff} usz={usz})")
print(f"  [OK] Verified all {len(req)} AMD Phoenix firmware headers in {fw_dir}")
PY
}

setup_vbios() {
    echo "=== [deps] Host ACPI VFCT VBIOS -> ${FW_DIR}/vbios.bin ==="
    mkdir -p "${FW_DIR}"
    local dst="${FW_DIR}/vbios.bin"
    if [[ -s "${dst}" ]]; then
        echo "  [OK] vbios.bin already present ($(stat -f%z "${dst}") B)"
        return 0
    fi
    if [[ ${EUID} -ne 0 ]]; then
        echo "  [NOTE] Extracting host ACPI VFCT VBIOS on macOS requires root:"
        echo "         sudo bash scripts/setup_deps.sh --vbios"
        echo "         (Or copy from Linux: sudo cp /sys/kernel/debug/dri/0/amdgpu_vbios ${dst})"
        echo "         Note: install_ninpia.sh also attempts automatic VFCT extraction under sudo."
        return 0
    fi
    python3 - "${dst}" <<'PY'
import plistlib, struct, subprocess, sys
from pathlib import Path

dst = Path(sys.argv[1])
raw = subprocess.check_output(["ioreg", "-a", "-l", "-r", "-c", "AppleACPIPlatformExpert", "-d", "1"])
objs = plistlib.loads(raw)
vfct = None
for o in objs:
    tbls = o.get("ACPI Tables")
    if isinstance(tbls, dict) and isinstance(tbls.get("VFCT"), (bytes, bytearray)):
        vfct = bytes(tbls["VFCT"])
        break
if not vfct or len(vfct) < 128 or vfct[:4] != b"VFCT":
    print("  [WARN] ACPI VFCT table not exposed via AppleACPIPlatformExpert; copy vbios.bin manually from Linux (/sys/kernel/debug/dri/0/amdgpu_vbios).")
    sys.exit(0)

# ACPI VFCT header (amdgpu_bios.c): VBIOSImageOffset at +52 (u32), followed by GOP_VBIOS_CONTENT
# containing 48-byte vfct_image_header (ImageLength u32 at header+20) + raw 0x55AA VBIOS bytes.
off = struct.unpack_from("<I", vfct, 52)[0]
img = None
if 44 <= off and off + 48 <= len(vfct):
    img_len = struct.unpack_from("<I", vfct, off + 20)[0]
    cand_off = off + 48
    if img_len >= 4096 and cand_off + img_len <= len(vfct) and vfct[cand_off:cand_off+2] == b"\x55\xaa":
        img = vfct[cand_off:cand_off + img_len]
if img is None:
    sig = vfct.find(b"\x55\xaa")
    if sig >= 0 and len(vfct) - sig >= 4096:
        img = vfct[sig:]
if img is None:
    print("  [WARN] Could not locate 0x55AA VBIOS payload inside ACPI VFCT.")
    sys.exit(0)
dst.write_bytes(img)
print(f"  [OK] Extracted host ACPI VFCT VBIOS -> {dst} ({len(img)} B)")
PY
}

[[ "${DO_MKSDK}" -eq 1 ]] && setup_macksdk
[[ "${DO_MESA}"  -eq 1 ]] && setup_mesa
[[ "${DO_FW}"    -eq 1 ]] && setup_firmware
[[ "${DO_VBIOS}" -eq 1 ]] && setup_vbios

echo ""
echo "PASS: ninpia dependency setup complete."
