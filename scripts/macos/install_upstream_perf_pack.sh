#!/usr/bin/env bash
# install_upstream_perf_pack.sh — Hot-swap BOTH upstream performance upgrades on WUJIE 14
# (ZERO reboot required, ZERO SSV edits, automatic backup & --rollback):
#   1. PR #67: Stripped libvulkan_radeon.dylib (6,601 flat-namespace weak-import binds removed -> ~99x faster cold dlopen!)
#   2. PR #68 + #73 + #74 + #75(P2) integrated into NVMTLDriver.bundle:
#        - PR #68: LLVM DCE specialization of air.static_init function constants (50x faster / 38x smaller SPIR-V; kill-switch NVMTL_NO_FC_DCE=1)
#        - PR #73: Fix dead nvmtl_air_state & visible-link cache on immutable __NSCFString
#        - PR #74: UMA VRAM headroom=0 & res2 migration thrashing default OFF on integrated GPUs
#        - PR #75(P2): Async in-command-buffer IOSurface host-page upload (eliminates sync fence stall)
#      While preserving ALL existing WUJIE 14 patches (AV1 HW auto-reg, SPIR-V barrier fix, PSO cache, MP-host, surfkeep).
#
# Usage:
#   bash scripts/macos/install_upstream_perf_pack.sh --preflight-only
#   sudo bash scripts/macos/install_upstream_perf_pack.sh
#   sudo bash scripts/macos/install_upstream_perf_pack.sh --rollback

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PHX_DIR="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
BUNDLE="${PHX_DIR}/NVMTLDriver.bundle"
NVMTL_TARGET="${BUNDLE}/Contents/MacOS/NVMTLDriver"
RADV_TARGET="${PHX_DIR}/nvmtl/libvulkan_radeon.dylib"

SRC_NVMTL="${REPO_ROOT}/scripts/macos/build-out/nvmtl/NVMTLDriver.new"
SRC_RADV="${REPO_ROOT}/scripts/macos/build-out/nvmtl/libvulkan_radeon.stripped.dylib"
STRIP_PY="${REPO_ROOT}/scripts/macos/strip_radv_flat_binds.py"
GEN_RADV=""

BK_DIR="/Users/Shared/gpu/backup-pre-perfpack"
BK_NVMTL="${BK_DIR}/NVMTLDriver"
BK_RADV="${BK_DIR}/libvulkan_radeon.dylib"

MODE="install"
case "${1:-}" in
    --preflight-only) MODE="preflight" ;;
    --rollback)       MODE="rollback" ;;
    "")               MODE="install" ;;
    -h|--help)
        echo "Usage: $0 [--preflight-only | --rollback]"
        exit 0
        ;;
    *)
        echo "Unknown option: $1" >&2
        exit 1
        ;;
esac

preflight() {
    echo "==> [1/4] 预检 NVMTLDriver.new 与 RADV 去绑定组件..."
    [[ -f "${SRC_NVMTL}" ]] || { echo "ERROR: Missing ${SRC_NVMTL}" >&2; exit 1; }

    # 1. NVMTLDriver.new checks (existing + new)
    local f_out o_out s_out n_out
    f_out="$(file "${SRC_NVMTL}")"
    grep -Fq "Mach-O 64-bit bundle x86_64" <<< "${f_out}" || { echo "ERROR: Bad arch: ${f_out}" >&2; exit 1; }
    o_out="$(otool -l "${SRC_NVMTL}")"
    grep -A4 LC_BUILD_VERSION <<< "${o_out}" | grep -Fq "minos 15.0" || { echo "ERROR: minos != 15.0" >&2; exit 1; }

    s_out="$(strings "${SRC_NVMTL}")"
    for m in \
        "matched AMD Phoenix family accelerator" \
        "multi-plane surface host-import OFF" \
        "pso cache: HIT" \
        "fc fast-memo: HIT" \
        "vk: VkPipelineCache" \
        "phx-av1: AV1 HW decoder" \
        "PhxAV1_VTDecoder_CreateInstance" \
        "vk: barrier fix: promoted" \
        "NVMTL_NO_BARRIER_FIX" \
        "fc dce: pruned" \
        "NVMTL_NO_FC_DCE" \
        "integrated UMA default OFF" \
        "G13 surface-in async"; do
        grep -Fq "$m" <<< "${s_out}" || { echo "ERROR: NVMTLDriver.new missing marker: $m" >&2; exit 1; }
    done

    n_out="$(nm "${SRC_NVMTL}")"
    for sym in \
        "_nvmtl_surface_prune" \
        "_nvmtl_compute_pso_cache_key" \
        "_nvmtl_fc_fast_key" \
        "_nvmtl_phx_av1_register" \
        "_nvmtl_spirv_fix_wg_dev_barrier" \
        "_nvmtl_fc_dce_air" \
        "_nvmtl_vk_is_integrated" \
        "_nvmtl_vk_cmd_image_host_upload"; do
        grep -Fq "$sym" <<< "${n_out}" || { echo "ERROR: NVMTLDriver.new missing symbol: $sym" >&2; exit 1; }
    done

    # 2. Stripped RADV check (pre-staged binary OR on-the-fly strip_radv_flat_binds.py)
    if [[ -f "${SRC_RADV}" ]]; then
        codesign --verify --strict "${SRC_RADV}" || { echo "ERROR: codesign failed on ${SRC_RADV}" >&2; exit 1; }
        local flat_cnt
        flat_cnt="$(dyld_info -fixups "${SRC_RADV}" 2>/dev/null | grep -c "flat-namespace" || true)"
        if [[ "${flat_cnt}" -ne 0 ]]; then
            echo "ERROR: ${SRC_RADV} still has ${flat_cnt} flat-namespace binds!" >&2
            exit 1
        fi
        echo "  [OK] NVMTLDriver.new (minos 15.0 + 全部旧补丁 + PR #68/#73/#74/#75)"
        echo "  [OK] libvulkan_radeon.stripped.dylib (0 flat-namespace binds, codesign OK)"
    else
        [[ -f "${STRIP_PY}" ]]    || { echo "ERROR: Missing ${SRC_RADV} and ${STRIP_PY}" >&2; exit 1; }
        [[ -f "${RADV_TARGET}" ]] || { echo "ERROR: Missing live ${RADV_TARGET}" >&2; exit 1; }
        python3 -m py_compile "${STRIP_PY}" || { echo "ERROR: py_compile failed on ${STRIP_PY}" >&2; exit 1; }
        local r_out
        r_out="$(file "${RADV_TARGET}")"
        grep -Fq "Mach-O 64-bit dynamically linked shared library x86_64" <<< "${r_out}" || { echo "ERROR: Bad live RADV arch: ${r_out}" >&2; exit 1; }
        echo "  [OK] NVMTLDriver.new (minos 15.0 + 全部旧补丁 + PR #68/#73/#74/#75)"
        echo "  [OK] 将在部署时使用 strip_radv_flat_binds.py 对本机 libvulkan_radeon.dylib 就地去绑定"
    fi
}

if [[ "$MODE" == "preflight" ]]; then
    preflight
    exit 0
fi

if [[ "${EUID}" -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行: sudo bash $0" >&2
    exit 1
fi

STAGE_BUNDLE="${PHX_DIR}/.NVMTLDriver.bundle.new.$$"
OLD_BUNDLE="${PHX_DIR}/.NVMTLDriver.bundle.old.$$"
STAGE_RADV="${PHX_DIR}/nvmtl/.libvulkan_radeon.dylib.new.$$"
SWAPPED_BUNDLE=0

cleanup() {
    local rc=$?
    if [[ "$SWAPPED_BUNDLE" -eq 1 && "$rc" -ne 0 && -d "$OLD_BUNDLE" ]]; then
        echo "WARNING: 部署失败 (rc=$rc)，正在自动回滚 NVMTLDriver.bundle..." >&2
        rm -rf "${BUNDLE}" 2>/dev/null || true
        mv -f "$OLD_BUNDLE" "${BUNDLE}" 2>/dev/null || true
    fi
    rm -rf "$STAGE_BUNDLE" "$OLD_BUNDLE" "$STAGE_RADV" 2>/dev/null || true
    [[ -n "${GEN_RADV}" ]] && rm -f "${GEN_RADV}" 2>/dev/null || true
}
trap cleanup EXIT

if [[ "$MODE" == "rollback" ]]; then
    [[ -f "${BK_NVMTL}" && -f "${BK_RADV}" ]] || { echo "ERROR: 未找到完整备份 ${BK_DIR}" >&2; exit 1; }
    SRC_NVMTL="${BK_NVMTL}"
    SRC_RADV="${BK_RADV}"
    echo "==> 正在从 ${BK_DIR} 回滚 NVMTLDriver.bundle 与 libvulkan_radeon.dylib..."
else
    preflight
    if [[ ! -f "${BK_NVMTL}" || ! -f "${BK_RADV}" ]]; then
        echo "==> [2/4] 备份当前生产版 NVMTLDriver 与 libvulkan_radeon.dylib 至 ${BK_DIR}..."
        mkdir -p "${BK_DIR}"
        [[ ! -f "${BK_NVMTL}" ]] && cp -p "${NVMTL_TARGET}" "${BK_NVMTL}"
        [[ ! -f "${BK_RADV}" ]]  && cp -p "${RADV_TARGET}" "${BK_RADV}"
    else
        echo "==> [2/4] 保留已有备份 ${BK_DIR}"
    fi
    if [[ ! -f "${SRC_RADV}" ]]; then
        echo "==> [2b/4] 正在对本机 libvulkan_radeon.dylib 就地剥离 flat-namespace 弱绑定..."
        GEN_RADV="/tmp/libvulkan_radeon.stripped.$$.dylib"
        cp -p "${RADV_TARGET}" "${GEN_RADV}"
        python3 "${STRIP_PY}" "${GEN_RADV}"
        codesign --force --sign - "${GEN_RADV}"
        gen_flat="$(dyld_info -fixups "${GEN_RADV}" 2>/dev/null | grep -c "flat-namespace" || true)"
        if [[ "${gen_flat}" -ne 0 ]]; then
            echo "ERROR: generated ${GEN_RADV} still has ${gen_flat} flat-namespace binds!" >&2
            exit 1
        fi
        SRC_RADV="${GEN_RADV}"
    fi
fi

echo "==> [3/4] 签名并原子热替换 libvulkan_radeon.dylib 与 NVMTLDriver.bundle..."
# 3a. Atomic swap RADV dylib
install -m 0755 -o root -g wheel "${SRC_RADV}" "${STAGE_RADV}"
codesign --force --sign - "${STAGE_RADV}"
codesign --verify --strict "${STAGE_RADV}"
mv -f "${STAGE_RADV}" "${RADV_TARGET}"
codesign --verify --strict "${RADV_TARGET}"

# 3b. Atomic swap NVMTLDriver.bundle
cp -a "${BUNDLE}" "${STAGE_BUNDLE}"
install -m 0755 -o root -g wheel "${SRC_NVMTL}" "${STAGE_BUNDLE}/Contents/MacOS/NVMTLDriver"
chown -R root:wheel "${STAGE_BUNDLE}"
chmod -R go-w "${STAGE_BUNDLE}"
codesign --force --sign - "${STAGE_BUNDLE}"
codesign --verify --strict "${STAGE_BUNDLE}"

mv "${BUNDLE}" "${OLD_BUNDLE}"
SWAPPED_BUNDLE=1
mv "${STAGE_BUNDLE}" "${BUNDLE}"
codesign --verify --strict "${BUNDLE}"
rm -rf "${OLD_BUNDLE}"
SWAPPED_BUNDLE=0
echo "  [OK] 两个组件均已完成原子热替换并通过严格签名校验！"

echo "==> [4/4] 重启 VideoToolbox XPC、测量 RADV dlopen 耗时并验证 mtlprobe..."
pkill -x VTDecoderXPCService 2>/dev/null || true
pkill -x VTEncoderXPCService 2>/dev/null || true
python3 -c "import ctypes, time; t0=time.perf_counter(); ctypes.CDLL('${RADV_TARGET}'); print(f'  [OK] Live cold dlopen(libvulkan_radeon.dylib): {(time.perf_counter()-t0)*1000:.2f} ms')"
/Users/Shared/gpu/phxctl/mtlprobe
/Users/Shared/gpu/phxctl/mtlprobe render

echo ""
echo "✅ 上游性能包 (PR #67 + #68 + #73 + #74 + #75 P2) 免重启热更新完成！"
echo "  - 临时关闭 PR #68 LLVM DCE: NVMTL_NO_FC_DCE=1"
echo "  - 一键回滚: sudo bash ${REPO_ROOT}/scripts/macos/install_upstream_perf_pack.sh --rollback"
