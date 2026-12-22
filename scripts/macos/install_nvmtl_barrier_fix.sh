#!/usr/bin/env bash
# install_nvmtl_barrier_fix.sh — Atomically hot-swap NVMTLDriver.bundle (NO REBOOT!)
# Adds nvmtl_spirv_fix_wg_dev_barrier() in nvmtl_vk_wujie14.c to fix libnvmtl_translate.dylib
# dropping UniformMemory (0x40) on wrapped global-memory workgroup barriers (e.g. Geekbench 7
# Metal Feature Matching `sort_keypoints`, `face_descriptors`, `find_min_and_max`) on RDNA3,
# while preserving all existing WUJIE 14 fixes (AV1 HW auto-reg, PSO cache, MP-host, surfkeep).
#
# Usage:
#   bash scripts/macos/install_nvmtl_barrier_fix.sh --preflight-only
#   sudo bash scripts/macos/install_nvmtl_barrier_fix.sh
#   sudo bash scripts/macos/install_nvmtl_barrier_fix.sh --rollback
#
# Instant kill-switch (no reinstall needed):
#   NVMTL_NO_BARRIER_FIX=1   (or sudo touch /Users/Shared/gpu/nvmtl-no-barrier-fix)

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUNDLE="/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle"
PARENT_DIR="$(dirname "${BUNDLE}")"
TARGET="${BUNDLE}/Contents/MacOS/NVMTLDriver"
BACKUP="/Users/Shared/gpu/backup-nvmtl-pre-barrierfix/NVMTLDriver"
SRC="${REPO_ROOT}/scripts/macos/build-out/nvmtl/NVMTLDriver.new"

MODE="install"
case "${1:-}" in
    --preflight-only) MODE="preflight" ;;
    --rollback)       MODE="rollback" ;;
    "" )              MODE="install" ;;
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
    echo "==> [1/4] 校验 NVMTLDriver.new 架构、minos 15.0 与全部功能标记..."
    [[ -f "${SRC}" ]] || { echo "ERROR: 未找到 ${SRC}" >&2; exit 1; }
    local file_out otool_out str_out nm_out
    file_out="$(file "${SRC}")"
    grep -Fq "Mach-O 64-bit bundle x86_64" <<< "${file_out}" || { echo "ERROR: 架构异常: ${file_out}" >&2; exit 1; }
    otool_out="$(otool -l "${SRC}")"
    grep -A4 LC_BUILD_VERSION <<< "${otool_out}" | grep -Fq "minos 15.0" || { echo "ERROR: minos 不是 15.0" >&2; exit 1; }
    str_out="$(strings "${SRC}")"
    for m in \
        "matched AMD Phoenix family accelerator" \
        "multi-plane surface host-import OFF" \
        "pso cache: HIT" \
        "fc fast-memo: HIT" \
        "vk: VkPipelineCache" \
        "phx-av1: AV1 HW decoder" \
        "PhxAV1_VTDecoder_CreateInstance" \
        "vk: barrier fix: promoted" \
        "NVMTL_NO_BARRIER_FIX"; do
        grep -Fq "$m" <<< "${str_out}" || { echo "ERROR: 缺少标记: $m" >&2; exit 1; }
    done
    nm_out="$(nm "${SRC}")"
    for sym in \
        "_nvmtl_surface_prune" \
        "_nvmtl_compute_pso_cache_key" \
        "_nvmtl_fc_fast_key" \
        "_nvmtl_phx_av1_register" \
        "_nvmtl_spirv_fix_wg_dev_barrier"; do
        grep -Fq "$sym" <<< "${nm_out}" || { echo "ERROR: 缺少符号: $sym" >&2; exit 1; }
    done
    echo "  [OK] NVMTLDriver.new 预检全部通过 (minos 15.0 + AV1 + PSO Cache + Barrier Fix)"
}

if [[ "$MODE" == "preflight" ]]; then
    preflight
    exit 0
fi

if [[ "${EUID}" -ne 0 ]]; then
    echo "ERROR: 请使用 sudo 运行: sudo bash $0" >&2
    exit 1
fi

STAGE="${PARENT_DIR}/.NVMTLDriver.bundle.new.$$"
OLD="${PARENT_DIR}/.NVMTLDriver.bundle.old.$$"
SWAPPED=0

cleanup() {
    local rc=$?
    if [[ "$SWAPPED" -eq 1 && "$rc" -ne 0 && -d "$OLD" ]]; then
        echo "WARNING: 部署失败 (rc=$rc)，正在自动回滚 ${BUNDLE}..." >&2
        rm -rf "${BUNDLE}" 2>/dev/null || true
        mv -f "$OLD" "${BUNDLE}" 2>/dev/null || true
    fi
    rm -rf "$STAGE" "$OLD" 2>/dev/null || true
}
trap cleanup EXIT

if [[ "$MODE" == "rollback" ]]; then
    [[ -f "${BACKUP}" ]] || { echo "ERROR: 未找到备份 ${BACKUP}" >&2; exit 1; }
    SRC="${BACKUP}"
    echo "==> 正在从 ${BACKUP} 回滚 NVMTLDriver.bundle..."
else
    preflight
    if [[ ! -f "${BACKUP}" ]]; then
        echo "==> [2/4] 备份当前 NVMTLDriver 至 ${BACKUP}..."
        mkdir -p "$(dirname "${BACKUP}")"
        cp -p "${TARGET}" "${BACKUP}"
    else
        echo "==> [2/4] 保留已有备份 ${BACKUP}"
    fi
fi

echo "==> [3/4] 暂存、严格签名并原子替换 ${BUNDLE}..."
cp -a "${BUNDLE}" "${STAGE}"
install -m 0755 -o root -g wheel "${SRC}" "${STAGE}/Contents/MacOS/NVMTLDriver"
chown -R root:wheel "${STAGE}"
chmod -R go-w "${STAGE}"
codesign --force --sign - "${STAGE}"
codesign --verify --strict "${STAGE}"

mv "${BUNDLE}" "${OLD}"
SWAPPED=1
mv "${STAGE}" "${BUNDLE}"
codesign --verify --strict "${BUNDLE}"
rm -rf "${OLD}"
SWAPPED=0
echo "  [OK] NVMTLDriver.bundle 原子热更新完成！"

echo "==> [4/4] 重启 VideoToolbox XPC 并验证 mtlprobe..."
pkill -x VTDecoderXPCService 2>/dev/null || true
pkill -x VTEncoderXPCService 2>/dev/null || true
/Users/Shared/gpu/phxctl/mtlprobe
/Users/Shared/gpu/phxctl/mtlprobe render

echo ""
echo "✅ NVMTLDriver.bundle (SPIR-V 全局屏障修复 + AV1 + PSO 缓存) 免重启热更新完成！"
echo "  - 急停开关: NVMTL_NO_BARRIER_FIX=1 或 sudo touch /Users/Shared/gpu/nvmtl-no-barrier-fix"
echo "  - 一键回滚: sudo bash ${REPO_ROOT}/scripts/macos/install_nvmtl_barrier_fix.sh --rollback"
