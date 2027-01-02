/*
 * NinpiaMTLDevice.mm — NinpiaMTLDevice (MTLIOAccelDevice subclass) and safe
 *                   asynchronous VCN 4.0.2 AV1 decoder auto-registration.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO legacy_translator. ZERO legacy_llvm.
 */

#import "NinpiaMTLInternal.h"
#include "../compiler/ninpia_cache_dir_policy.h"
#include "ninpia_metal/ninpia_io_policy.h"

#import <IOKit/IOKitLib.h>
#import <dispatch/dispatch.h>
#import <mach-o/dyld.h>
#import <mach-o/loader.h>
#import <mach/mach.h>
#import <mach/mach_vm.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <dlfcn.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <vector>

namespace {

constexpr NSUInteger kNinpiaMaxBufferLength = 1024ULL << 20;     /* 1024 MiB */
constexpr uint64_t   kNinpiaMaxWorkingSet   = 2ULL << 30;        /* 2 GiB */
constexpr NSUInteger kNinpiaMaxTGMemLength  = 65536u;            /* 64 KiB LDS */
constexpr uint32_t   kNinpiaFourCCAV1       = 0x61763031u;       /* 'av01' */

constexpr const char *kNinpiaAv1DecoderPath =
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/NinpiaGPU/"
    "VideoPlugIns/NinpiaAV1VideoDecoder.bundle/Contents/MacOS/NinpiaAV1VideoDecoder";
constexpr const char *kNinpiaAv1EncoderPath =
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/NinpiaGPU/"
    "VideoPlugIns/NinpiaAV1VideoEncoder.bundle/Contents/MacOS/NinpiaAV1VideoEncoder";

static const char kNinpiaReaperQueueTag = 0;

/* Note: once _dyld_register_func_for_add_image installs ninpia_av1_on_image_add,
 * this bundle is permanently resident for the lifetime of the process (macOS
 * does not support unregistering dyld add-image callbacks). */
std::atomic<int> g_av1_reg_state{0};     /* -1 = failed, 0 = idle, 1 = registering, 2 = registered */
std::atomic<int> g_av1_enc_reg_state{0}; /* -1 = failed, 0 = idle, 1 = registering, 2 = registered */
std::atomic<int> g_av1_dyld_hooked{0};   /* 0 = not hooked, 1 = hooked */

bool ninpia_av1_enc_killswitch_active(void)
{
    const char *env = getenv("NINPIA_AV1_ENC_OFF");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) {
        return true;
    }
    return (access("/Library/GPUBundles/ninpiava-no-enc", F_OK) == 0);
}

bool ninpia_av1_killswitch_active(void)
{
    const char *env = getenv("NINPIA_AV1_HW_OFF");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) {
        return true;
    }
    return (access("/Library/GPUBundles/ninpiaav1-off", F_OK) == 0 ||
            access("/Users/Shared/ninpia/av1-hw-off", F_OK) == 0 ||
            access("/Library/GPUBundles/ninpiava-off", F_OK) == 0);
}

bool ninpia_av1_validate_root_only_path(const char *path)
{
    if (!path || path[0] != '/') {
        return false;
    }

    struct stat st{};
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return false;
    }

    char dir[PATH_MAX];
    if (strlcpy(dir, path, sizeof(dir)) >= sizeof(dir)) {
        return false;
    }

    /* Validate every parent directory up to '/' via lstat (no symlinks, root-only). */
    for (;;) {
        char *sl = strrchr(dir, '/');
        if (!sl) {
            return false;
        }
        if (sl == dir) {
            struct stat rs{};
            if (lstat("/", &rs) != 0 || !S_ISDIR(rs.st_mode)) {
                return false;
            }
            if (rs.st_uid != 0 || (rs.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
                return false;
            }
            break;
        }
        *sl = '\0';
        struct stat ds{};
        if (lstat(dir, &ds) != 0 || !S_ISDIR(ds.st_mode)) {
            return false;
        }
        if (ds.st_uid != 0 || (ds.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
            return false;
        }
    }
    return true;
}

void ninpia_av1_on_image_add(const struct mach_header *mh, intptr_t slide)
{
    (void)slide;
    if (!mh || g_av1_reg_state.load(std::memory_order_acquire) == 2) {
        return;
    }
    if (mh->magic != MH_MAGIC_64) {
        return;
    }

    const struct mach_header_64 *mh64 = reinterpret_cast<const struct mach_header_64 *>(mh);
    const uint8_t *base = reinterpret_cast<const uint8_t *>(mh64 + 1);
    uint32_t offset = 0;

    for (uint32_t i = 0; i < mh64->ncmds; ++i) {
        if (offset > mh64->sizeofcmds ||
            mh64->sizeofcmds - offset < sizeof(struct load_command)) {
            break;
        }
        const struct load_command *lc =
            reinterpret_cast<const struct load_command *>(base + offset);
        if (lc->cmdsize < sizeof(struct load_command) ||
            lc->cmdsize > mh64->sizeofcmds - offset) {
            break;
        }
        if (lc->cmd == LC_ID_DYLIB && lc->cmdsize >= sizeof(struct dylib_command)) {
            const struct dylib_command *dc =
                reinterpret_cast<const struct dylib_command *>(lc);
            if (dc->dylib.name.offset < lc->cmdsize) {
                const char *name =
                    reinterpret_cast<const char *>(lc) + dc->dylib.name.offset;
                const size_t max_len = lc->cmdsize - dc->dylib.name.offset;
                if (strnlen(name, max_len) < max_len &&
                    strstr(name, "/VideoToolbox.framework/") != nullptr) {
                    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                        ninpia_av1_auto_register();
                    });
                }
            }
            break;
        }
        offset += lc->cmdsize;
    }
}

bool ninpia_probe_host_readable(const void *ptr, size_t len)
{
    if (!ptr || len == 0u) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr > UINTPTR_MAX - len) {
        return false;
    }
    const uintptr_t last = addr + len - 1u;

    uint8_t probe_byte = 0u;
    mach_vm_size_t got = 0u;
    kern_return_t kr = mach_vm_read_overwrite(
        mach_task_self(),
        static_cast<mach_vm_address_t>(addr),
        1u,
        static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(&probe_byte)),
        &got);
    if (kr != KERN_SUCCESS || got != 1u) {
        return false;
    }

    if ((last & ~static_cast<uintptr_t>(0xFFFu)) !=
        (addr & ~static_cast<uintptr_t>(0xFFFu))) {
        got = 0u;
        kr = mach_vm_read_overwrite(
            mach_task_self(),
            static_cast<mach_vm_address_t>(last),
            1u,
            static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(&probe_byte)),
            &got);
        if (kr != KERN_SUCCESS || got != 1u) {
            return false;
        }
    }
    return true;
}

bool ninpia_safe_copy_from_host(void *dst, const void *src, size_t len)
{
    if (!dst || !src || len == 0u) {
        return false;
    }
    mach_vm_size_t got = 0u;
    kern_return_t kr = mach_vm_read_overwrite(
        mach_task_self(),
        static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(src)),
        static_cast<mach_vm_size_t>(len),
        static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(dst)),
        &got);
    return kr == KERN_SUCCESS && got == static_cast<mach_vm_size_t>(len);
}

} /* namespace */

extern "C" void ninpia_av1_auto_register(void)
{
    const int curDecState = g_av1_reg_state.load(std::memory_order_acquire);
    const int curEncState = g_av1_enc_reg_state.load(std::memory_order_acquire);
    if ((curDecState == 2 || curDecState == -1) && (curEncState == 2 || curEncState == -1)) {
        return;
    }

    const char *me = getprogname();
    if (!me || strcmp(me, "WindowServer") == 0) {
        return;
    }
    if (ninpia_av1_killswitch_active()) {
        return;
    }

    typedef int32_t (*VTRegFn)(uint32_t, CFDictionaryRef, void *);
    VTRegFn regDec = reinterpret_cast<VTRegFn>(
        dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo"));
    VTRegFn regEnc = reinterpret_cast<VTRegFn>(
        dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo"));
    if (!regDec && !regEnc) {
        if (g_av1_dyld_hooked.exchange(1, std::memory_order_acq_rel) == 0) {
            _dyld_register_func_for_add_image(ninpia_av1_on_image_add);
        }
        return;
    }

    if (regDec && curDecState == 0) {
        int expected = 0;
        if (g_av1_reg_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            if (!ninpia_av1_validate_root_only_path(kNinpiaAv1DecoderPath)) {
                g_av1_reg_state.store(0, std::memory_order_release);
            } else {
                void *handle = dlopen(kNinpiaAv1DecoderPath, RTLD_NOW | RTLD_LOCAL);
                void *factory = handle ? dlsym(handle, "NinpiaAV1_VTDecoder_CreateInstance") : nullptr;
                if (!handle || !factory) {
                    if (handle) dlclose(handle);
                    g_av1_reg_state.store(0, std::memory_order_release);
                } else {
                    int32_t st = -1;
                    @autoreleasepool {
                        NSDictionary *info = @{
                            @"CMClassImplementationID": @"com.ninpia.videotoolbox.videodecoder.av1",
                            @"CMClassImplementationName": @"Radeon 780M VCN AV1 HW Decoder",
                            @"VTRating": @1000,
                            @"VTIsHardwareAccelerated": @YES,
                        };
                        st = regDec(kNinpiaFourCCAV1, (__bridge CFDictionaryRef)info, factory);
                    }
                    if (st == 0) {
                        g_av1_reg_state.store(2, std::memory_order_release);
                    } else {
                        dlclose(handle);
                        g_av1_reg_state.store(-1, std::memory_order_release);
                    }
                }
            }
        }
    }

    if (regEnc && curEncState == 0 && !ninpia_av1_enc_killswitch_active()) {
        int expected = 0;
        if (g_av1_enc_reg_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            if (!ninpia_av1_validate_root_only_path(kNinpiaAv1EncoderPath)) {
                g_av1_enc_reg_state.store(0, std::memory_order_release);
            } else {
                void *handle = dlopen(kNinpiaAv1EncoderPath, RTLD_NOW | RTLD_LOCAL);
                void *factory = handle ? dlsym(handle, "NinpiaAV1_VTEncoder_CreateInstance") : nullptr;
                if (!handle || !factory) {
                    if (handle) dlclose(handle);
                    g_av1_enc_reg_state.store(0, std::memory_order_release);
                } else {
                    int32_t st = -1;
                    @autoreleasepool {
                        NSDictionary *info = @{
                            @"CMClassImplementationID": @"com.ninpia.videotoolbox.videoencoder.av1",
                            @"CMClassImplementationName": @"Radeon 780M VCN AV1 HW Encoder",
                            @"VTCodecName": @"AV1",
                            @"VTEncoderName": @"Radeon 780M VCN AV1 HW Encoder",
                            @"VTRating": @1000,
                            @"VTIsHardwareAccelerated": @YES,
                        };
                        st = regEnc(kNinpiaFourCCAV1, (__bridge CFDictionaryRef)info, factory);
                    }
                    if (st == 0) {
                        g_av1_enc_reg_state.store(2, std::memory_order_release);
                    } else {
                        dlclose(handle);
                        g_av1_enc_reg_state.store(-1, std::memory_order_release);
                    }
                }
            }
        }
    }
}

extern "C" int ninpia_diag_level(void)
{
    static int g_level = 0;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        const char *env = getenv("NINPIA_NATIVE_DIAG");
        if (env && env[0] != '\0') {
            int v = atoi(env);
            if (v > 0) {
                g_level = v;
            }
        }
    });
    return g_level;
}

extern "C" void ninpia_diag_log(const char *fmt, ...)
{
    if (!fmt || ninpia_diag_level() <= 0) {
        return;
    }
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    fprintf(stderr, "[NinpiaDiag] %s\n", buf);
}

extern "C" bool ninpia_diag3_budget_take(void)
{
    static uint64_t g_diag3_limit = 4000ull;
    static std::atomic<uint64_t> g_diag3_count{0ull};
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *env = getenv("NINPIA_NATIVE_DIAG_LIMIT");
        if (env && env[0] != '\0' && env[0] != '-') {
            char *end = nullptr;
            unsigned long long v = strtoull(env, &end, 10);
            if (end && end != env && *end == '\0') {
                g_diag3_limit = static_cast<uint64_t>(v);
            }
        }
    });
    if (g_diag3_limit == 0ull) {
        return true;
    }
    if (g_diag3_count.load(std::memory_order_relaxed) >= g_diag3_limit) {
        return false;
    }
    return g_diag3_count.fetch_add(1ull, std::memory_order_relaxed) < g_diag3_limit;
}

static std::atomic<uint32_t> g_bo_alloc_fail_logs{0u};

static int ninpia_alloc_mtl_bo_raw(ninpia_dev_t *dev,
                                uint64_t size,
                                uint64_t align,
                                MTLStorageMode storageMode,
                                uint32_t extraAllocFlags,
                                bool needZero,
                                ninpia_bo_t **outBo)
{
    if (!dev || !outBo || size == 0ull || size > UINT64_MAX - 4095ull) {
        return EINVAL;
    }
    *outBo = nullptr;
    const uint64_t boSize = (size + 4095ull) & ~4095ull;
    const uint64_t effAlign = align ? align : 4096ull;
    const bool needCpuMap = (extraAllocFlags & NINPIA_BO_CPU_MAP) != 0u;
    ninpia_bo_t *bo = nullptr;
    int rc = ENOMEM;

    if (ninpia_storage_is_gpu_only(storageMode)) {
        if (!needCpuMap) {
            /* M10A/v75 Unified Memory: skip IOConnectMapMemory64 on Private & Memoryless BOs
             * (zero CPU VA overhead; Memoryless is strictly GPU-only per Metal spec).
             * Prefer the large snooped GTT unified pool -> VRAM hi (no-CPU-map) -> VRAM vis. */
            rc = ninpia_bo_alloc(dev, boSize, effAlign,
                              NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                              0u,
                              extraAllocFlags, 0u, &bo);
            if (rc == ENOMEM) {
                rc = ninpia_bo_alloc(dev, boSize, effAlign,
                                  NINPIA_AMDGPU_GEM_DOMAIN_VRAM,
                                  NINPIA_AMDGPU_GEM_CREATE_NO_CPU_ACCESS,
                                  extraAllocFlags, 0u, &bo);
            }
            if (rc == ENOMEM) {
                rc = ninpia_bo_alloc(dev, boSize, effAlign,
                                  NINPIA_AMDGPU_GEM_DOMAIN_VRAM,
                                  0u,
                                  extraAllocFlags, 0u, &bo);
            }
        } else {
            /* Caller explicitly requested CPU mapping (e.g. DCC metadata init). */
            rc = ninpia_bo_alloc(dev, boSize, effAlign,
                              NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                              NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              NINPIA_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
            if (rc == ENOMEM) {
                rc = ninpia_bo_alloc(dev, boSize, effAlign,
                                  NINPIA_AMDGPU_GEM_DOMAIN_VRAM,
                                  NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                                  NINPIA_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
            }
        }
    } else {
        /* Shared/Managed: try GTT (unified pool) -> VRAM visible. */
        rc = ninpia_bo_alloc(dev, boSize, effAlign,
                          NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          NINPIA_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
        if (rc == ENOMEM) {
            rc = ninpia_bo_alloc(dev, boSize, effAlign,
                              NINPIA_AMDGPU_GEM_DOMAIN_VRAM,
                              NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              NINPIA_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
        }
    }

    if (rc == 0 && bo) {
        if (needZero && (bo->placed_bits & NINPIAN_PLACED_ZEROED) == 0u && bo->cpu_ptr != nullptr) {
            memset(bo->cpu_ptr, 0, static_cast<size_t>(bo->size));
        }
        *outBo = bo;
        return 0;
    }

    if (bo) {
        ninpia_bo_free(dev, bo);
    }
    const uint32_t idx = g_bo_alloc_fail_logs.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 8u) {
        fprintf(stderr, "[NinpiaMetal] bo alloc failed rc=%d size=%llu mode=%lu live=%llu\n",
                rc,
                static_cast<unsigned long long>(boSize),
                static_cast<unsigned long>(storageMode),
                static_cast<unsigned long long>(ninpia_dev_live_bo_bytes(dev)));
    }
    return rc;
}

int ninpia_alloc_mtl_bo(ninpia_dev_t *dev,
                     uint64_t size,
                     uint64_t align,
                     MTLStorageMode storageMode,
                     uint32_t extraAllocFlags,
                     ninpia_bo_t **outBo)
{
    return ninpia_alloc_mtl_bo_raw(dev, size, align, storageMode, extraAllocFlags,
                                /*needZero=*/true, outBo);
}

int ninpia_alloc_mtl_bo_for_device(NinpiaMTLDevice *mtlDev,
                                uint64_t size,
                                uint64_t align,
                                MTLStorageMode storageMode,
                                uint32_t extraAllocFlags,
                                bool needZero,
                                ninpia_bo_t **outBo)
{
    if (!mtlDev || !mtlDev->_dev || !outBo || size == 0ull || size > UINT64_MAX - 4095ull) {
        return EINVAL;
    }
    *outBo = nullptr;
    const uint64_t boSize = (size + 4095ull) & ~4095ull;
    const uint64_t effAlign = align ? align : 4096ull;
    const bool gpuZeroOk = (extraAllocFlags & NINPIA_BO_GPU_ZERO_OK) != 0u;
    const uint32_t rawAllocFlags = extraAllocFlags & ~NINPIA_BO_GPU_ZERO_OK;
    const bool needCpuMap = (rawAllocFlags & NINPIA_BO_CPU_MAP) != 0u;
    const bool isGpuOnly = ninpia_storage_is_gpu_only(storageMode);
    const bool bypassCache = ninpia_mem_bo_cache_bypass_ex(
        isGpuOnly,
        needZero,
        needCpuMap,
        gpuZeroOk,
        (rawAllocFlags & (NINPIA_BO_EXEC | NINPIA_BO_LOW_VA)) != 0u,
        boSize,
        &mtlDev->_memPolicy);

    if (!bypassCache && mtlDev->_lockInit) {
        ninpia_bo_t *hit = nullptr;
        const bool wantVram = isGpuOnly;
        const bool requireCpu =
            needCpuMap || (needZero && !gpuZeroOk) || !isGpuOnly;
        static const bool sAllowBestFit = []() {
            const char *e = getenv("NINPIA_NO_BESTFIT_BO_CACHE");
            return !(e && e[0] == '1' && e[1] == '\0');
        }();

        pthread_mutex_lock(&mtlDev->_lock);
        int bestIdx = -1;
        uint64_t bestSize = UINT64_MAX;
        bool bestVram = false;
        bool bestHasCpu = false;
        for (int i = static_cast<int>(mtlDev->_boCacheCount) - 1; i >= 0; --i) {
            const ninpia_cached_bo_t &e = mtlDev->_boCache[i];
            if (!e.bo) {
                continue;
            }
            const bool sizeOk = sAllowBestFit
                ? ninpia_mem_bo_cache_size_fits_ex(e.bo->size, boSize, isGpuOnly && !requireCpu)
                : (e.bo->size == boSize);
            if (!sizeOk) {
                continue;
            }
            if ((e.bo->gpu_va & (effAlign - 1ull)) != 0ull) {
                continue;
            }
            const bool candHasCpu = (e.bo->cpu_ptr != nullptr);
            if (requireCpu && !candHasCpu) {
                continue;
            }
            if (bestIdx < 0 ||
                ninpia_mem_bo_cache_prefer_ex(e.bo->size, e.isVram, candHasCpu,
                                           bestSize, bestVram, bestHasCpu,
                                           wantVram, requireCpu)) {
                bestIdx = i;
                bestSize = e.bo->size;
                bestVram = e.isVram;
                bestHasCpu = candHasCpu;
                if (bestSize == boSize && bestVram == wantVram && bestHasCpu == requireCpu) {
                    break;
                }
            }
        }
        if (bestIdx >= 0) {
            hit = mtlDev->_boCache[bestIdx].bo;
            if (mtlDev->_boCacheBytes >= hit->size) {
                mtlDev->_boCacheBytes -= hit->size;
            } else {
                mtlDev->_boCacheBytes = 0u;
            }
            const uint32_t last = mtlDev->_boCacheCount - 1u;
            if (static_cast<uint32_t>(bestIdx) < last) {
                memmove(&mtlDev->_boCache[bestIdx],
                        &mtlDev->_boCache[bestIdx + 1],
                        static_cast<size_t>(last - static_cast<uint32_t>(bestIdx)) *
                            sizeof(ninpia_cached_bo_t));
            }
            mtlDev->_boCache[last] = ninpia_cached_bo_t{};
            mtlDev->_boCacheCount = last;
        }
        pthread_mutex_unlock(&mtlDev->_lock);

        if (hit) {
            /* Clear stale kernel zeroed bit since BO may contain prior contents.
             * When gpuZeroOk && hit->cpu_ptr == nullptr, caller schedules a 1-us GPU CP_DMA
             * metadata clear instead of CPU-mapping or kernel-allocating a fresh BO. */
            hit->placed_bits &= ~NINPIAN_PLACED_ZEROED;
            if (needZero && hit->cpu_ptr != nullptr) {
                memset(hit->cpu_ptr, 0, static_cast<size_t>(hit->size));
            }
            *outBo = hit;
            return 0;
        }
    }

    int rc = ninpia_alloc_mtl_bo_raw(mtlDev->_dev, boSize, effAlign, storageMode,
                                  rawAllocFlags, needZero, outBo);
    if (rc == ENOMEM || rc == ENOSPC) {
        [mtlDev ninpiaDrainCachesForBoPressure];
        rc = ninpia_alloc_mtl_bo_raw(mtlDev->_dev, boSize, effAlign, storageMode,
                                  rawAllocFlags, needZero, outBo);
    }
    return rc;
}

static int ninpia_slab_alloc_shared_cb(void *ctx, uint64_t size, uint64_t align, ninpia_bo_t **out_bo)
{
    NinpiaMTLDevice *dev = (__bridge NinpiaMTLDevice *)ctx;
    if (!dev || !dev->_dev) {
        return EINVAL;
    }
    return ninpia_alloc_mtl_bo_for_device(dev, size, align, MTLStorageModeShared,
                                       NINPIA_BO_CPU_MAP, /*needZero=*/false, out_bo);
}

static int ninpia_slab_alloc_private_cb(void *ctx, uint64_t size, uint64_t align, ninpia_bo_t **out_bo)
{
    NinpiaMTLDevice *dev = (__bridge NinpiaMTLDevice *)ctx;
    if (!dev || !dev->_dev) {
        return EINVAL;
    }
    return ninpia_alloc_mtl_bo_for_device(dev, size, align, MTLStorageModePrivate,
                                       0u, /*needZero=*/false, out_bo);
}

static int ninpia_slab_alloc_isa_cb(void *ctx, uint64_t size, uint64_t align, ninpia_bo_t **out_bo)
{
    NinpiaMTLDevice *dev = (__bridge NinpiaMTLDevice *)ctx;
    if (!dev || !dev->_dev || !out_bo) {
        return EINVAL;
    }
    *out_bo = nullptr;
    int rc = ninpia_bo_alloc(dev->_dev,
                          size,
                          align,
                          NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | NINPIA_BO_LOW_VA,
                          0u,
                          out_bo);
    if (rc == ENOMEM || rc == ENOSPC) {
        [dev ninpiaDrainCachesForBoPressure];
        rc = ninpia_bo_alloc(dev->_dev,
                          size,
                          align,
                          NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC | NINPIA_BO_LOW_VA,
                          0u,
                          out_bo);
    }
    return rc;
}

static void ninpia_slab_free_bo_cb(void *ctx, ninpia_bo_t *bo)
{
    NinpiaMTLDevice *dev = (__bridge NinpiaMTLDevice *)ctx;
    if (dev && dev->_dev && bo) {
        [dev ninpiaAsyncFreeBo:bo holdIOSurface:nullptr];
    }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

static bool ninpia_mtl_is_denied_process(const char *prog)
{
    if (!prog || prog[0] == '\0') return true;
    errno = 0;
    FILE *f = fopen("/Library/GPUBundles/ninpia-mtl-allow.txt", "r");
    if (!f) {
        return !(errno == ENOENT || errno == EACCES || errno == EPERM);
    }
    char line[256];
    bool denied = false;
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#') continue;
        if (*p == '-') {
            ++p;
            while (*p == ' ' || *p == '\t') ++p;
            size_t len = strlen(p);
            while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t')) p[--len] = '\0';
            if (strcmp(p, prog) == 0) { denied = true; break; }
        }
    }
    fclose(f);
    return denied;
}

@implementation NinpiaMTLDevice

- (BOOL)ninpiaShouldAllowCurrentProcess
{
    if (access("/Users/Shared/ninpia/metal-off", F_OK) == 0) {
        return NO;
    }
    const char *me = getprogname();
    if (!me || me[0] == '\0') {
        return NO;
    }
    if (ninpia_mtl_is_denied_process(me)) {
        return NO;
    }
    return YES;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
    self = [super initWithAcceleratorPort:port];
    if (!self) {
        return nil;
    }
    if (![self ninpiaShouldAllowCurrentProcess]) {
        return nil;
    }

    _registryID = 0u;
    _deviceName = @"AMD Radeon 780M (NinpiaMetal)";
    if (port != IO_OBJECT_NULL) {
        uint64_t regID = 0u;
        if (IORegistryEntryGetRegistryEntryID(port, &regID) == KERN_SUCCESS) {
            _registryID = regID;
        }
        CFTypeRef modelProp = IORegistryEntryCreateCFProperty(port, CFSTR("model"), kCFAllocatorDefault, 0);
        if (modelProp) {
            NSString *modelStr = nil;
            if (CFGetTypeID(modelProp) == CFDataGetTypeID()) {
                NSData *d = (__bridge NSData *)modelProp;
                const char *bytes = (const char *)d.bytes;
                size_t n = d.length;
                while (n > 0u && (bytes[n - 1u] == '\0' || bytes[n - 1u] == ' ')) --n;
                if (n > 0u) {
                    modelStr = [[NSString alloc] initWithBytes:bytes length:n encoding:NSUTF8StringEncoding];
                }
            } else if (CFGetTypeID(modelProp) == CFStringGetTypeID()) {
                modelStr = [(__bridge NSString *)modelProp stringByTrimmingCharactersInSet:
                            [NSCharacterSet whitespaceAndNewlineCharacterSet]];
            }
            if (modelStr && modelStr.length > 0u) {
                _deviceName = [NSString stringWithFormat:@"%@ (NinpiaMetal)", modelStr];
            }
            CFRelease(modelProp);
        }
    }

    if (pthread_mutex_init(&_lock, nullptr) != 0) {
        return nil;
    }
    _lockInit = true;
    if (pthread_mutex_init(&_gpuSubmitLock, nullptr) != 0) {
        return nil;
    }
    _gpuLockInit = true;
    if (pthread_mutex_init(&_ioSurfLock, nullptr) != 0) {
        return nil;
    }
    _ioSurfLockInit = true;
    if (pthread_mutex_init(&_borderColorLock, nullptr) != 0) {
        return nil;
    }
    _borderColorLockInit = true;
    _borderColorBo = nullptr;
    memset(_borderColorUsed, 0, sizeof(_borderColorUsed));
    _gpuTsProbeBo = nullptr;
    _gpuTsCalibrated.store(false, std::memory_order_relaxed);
    _liveCounterSampleBuffers.store(0u, std::memory_order_relaxed);
    _gpuTsFreqHz = 100000000ull; /* 100 MHz Phoenix crystal default */
    _gpuTsCalCpuNs = 0ull;
    _gpuTsCalGpuTick = 0ull;
    {
        NinpiaMTLCounter *tsCounter = [[NinpiaMTLCounter alloc] initWithName:MTLCommonCounterTimestamp];
        _timestampCounterSet = [[NinpiaMTLCounterSet alloc] initWithName:MTLCommonCounterSetTimestamp
                                                             counters:tsCounter ? @[tsCounter] : @[]];
    }
    _activeCbCount.store(0u, std::memory_order_relaxed);
    _idleWaiters.store(0u, std::memory_order_relaxed);
    if (pthread_mutex_init(&_idleLock, nullptr) == 0 &&
        pthread_cond_init(&_idleCond, nullptr) == 0) {
        _idleSyncInit = true;
    }
    _drainingDealloc = false;
    {
        const char *pn = getprogname();
        _isWindowServer = (getuid() == 88u) || (pn && strcmp(pn, "WindowServer") == 0);
    }
    _reaperPendingBytes.store(0ull, std::memory_order_relaxed);
    _reaperPendingCount.store(0u, std::memory_order_relaxed);
    _reaperDrainScheduled = false;
    _reaperLockInit = (pthread_mutex_init(&_reaperLock, nullptr) == 0);
    _reaperQueue = dispatch_queue_create("com.ninpia.metal.reaper", DISPATCH_QUEUE_SERIAL);
    _reaperGroup = dispatch_group_create();
    if (_reaperQueue) {
        dispatch_queue_set_specific(_reaperQueue, &kNinpiaReaperQueueTag, (__bridge void *)self, nullptr);
    }
    _ioSurfKeep.reserve(64u);
    _ioSurfLive = [NSMapTable strongToWeakObjectsMapTable];
    _ioSurfTick = 0ull;
    _ioSurfCountedBytes = 0ull;
    _ioSurfMaxBytes = kNinpiaIOSurfKeepMaxBytes;
    _ioSurfMaxCount = kNinpiaIOSurfKeepMaxCount;
    _ioSurfMissCounter = 0u;
    _nextResId.store(1ull, std::memory_order_relaxed);
    _maxThreadsPerTG = 1024u;
    _gpuTimeoutGen.store(0u, std::memory_order_relaxed);
    _boCacheCount = 0u;
    _boCacheBytes = 0u;
    _idleTrimArmed.store(false, std::memory_order_relaxed);
    _idleTrimRuns.store(0ull, std::memory_order_relaxed);
    _idleTrimFreedBytes.store(0ull, std::memory_order_relaxed);
    for (uint32_t si = 0u; si < kNinpiaSubmitRingSlots; ++si) {
        _submitSlots[si].pending_seq.store(0u, std::memory_order_relaxed);
        _submitSlots[si].last_used_ns.store(0ull, std::memory_order_relaxed);
    }

    const int devOpenRc = ninpia_dev_open(&_dev);
    if (devOpenRc != 0 || !_dev) {
        os_log_error(OS_LOG_DEFAULT,
                     "NinpiaMTLDevice: init failed at ninpia_dev_open (prog=%{public}s rc=%d)",
                     getprogname() ? getprogname() : "(null)", devOpenRc);
        return nil;
    }

    /* M10A Apple Silicon-style dynamic Unified Memory working-set & max-buffer sizing. */
    {
        uint64_t physRam = 0ull;
        size_t sz = sizeof(physRam);
        if (sysctlbyname("hw.memsize", &physRam, &sz, nullptr, 0) != 0 ||
            physRam < (4ull << 30)) {
            physRam = 16ull << 30;
        }
        _physRamBytes = physRam;

        uint64_t targetWs = (physRam >= (8ull << 30))
                                ? ((physRam * 3ull) / 4ull)
                                : ((physRam * 2ull) / 3ull);
        const char *envWs = getenv("NINPIA_UMA_WORKING_SET_MB");
        if (envWs && envWs[0] != '\0') {
            unsigned long long mb = strtoull(envWs, nullptr, 10);
            if (mb >= 512ull) {
                uint64_t overrideBytes = static_cast<uint64_t>(mb) << 20;
                if (overrideBytes > physRam) overrideBytes = physRam;
                targetWs = overrideBytes;
            }
        }

        const struct phxn_info *kinfo = ninpia_dev_info(_dev);
        uint64_t kernelPoolTotal = kNinpiaMaxWorkingSet;
        uint64_t kernelMaxBo = kNinpiaMaxBufferLength;
        if (kinfo) {
            const uint64_t sum = kinfo->gtt_cap + kinfo->vram_vis_total + kinfo->vram_hi_total;
            if (sum > kernelPoolTotal) {
                kernelPoolTotal = sum;
            }
            if (kinfo->gtt_max_bo > 0ull) {
                kernelMaxBo = kinfo->gtt_max_bo;
            }
        }
        if (targetWs > kernelPoolTotal) {
            targetWs = kernelPoolTotal;
        }
        if (targetWs < kNinpiaMaxWorkingSet) {
            targetWs = kNinpiaMaxWorkingSet;
        }
        _recommendedMaxWorkingSetSize = targetWs & ~((1ull << 20) - 1ull);
        if (kernelMaxBo > _recommendedMaxWorkingSetSize) {
            kernelMaxBo = _recommendedMaxWorkingSetSize;
        }
        _maxBufferLength = static_cast<NSUInteger>(kernelMaxBo);

        /* v63 unified memory footprint & idle-trim policy (pure C policy in ninpia_mem_policy.h). */
        _memPolicy = ninpia_mem_policy_default(_physRamBytes, _isWindowServer);
        _ioSurfMaxBytes = _memPolicy.iosurf_max_bytes;
        _ioSurfMaxCount = static_cast<NSUInteger>(_memPolicy.iosurf_max_count);
        if (FILE *cfgFp = fopen("/Users/Shared/ninpia/metal-debug.cfg", "r")) {
            char line[256];
            while (fgets(line, sizeof(line), cfgFp)) {
                char *p = line;
                while (*p == ' ' || *p == '\t') ++p;
                if (*p == '\0' || *p == '#' || *p == '\n' || *p == '\r') continue;
                char *eq = strchr(p, '=');
                if (!eq) continue;
                *eq = '\0';
                unsigned long long v = strtoull(eq + 1, nullptr, 10);
                if (strcmp(p, "iosurf_mb") == 0 && v >= 64ull && v <= 4096ull) {
                    _ioSurfMaxBytes = static_cast<uint64_t>(v) << 20;
                    _memPolicy.iosurf_max_bytes = _ioSurfMaxBytes;
                } else if (strcmp(p, "iosurf_count") == 0 && v >= 128ull && v <= 16384ull) {
                    _ioSurfMaxCount = static_cast<NSUInteger>(v);
                    _memPolicy.iosurf_max_count = static_cast<size_t>(v);
                } else if (strcmp(p, "bo_cache_mb") == 0 && v <= 512ull) {
                    _memPolicy.bo_cache_max_bytes = static_cast<uint64_t>(v) << 20;
                }
            }
            fclose(cfgFp);
        }
        const char *envSurfMb = getenv("NINPIA_IOSURF_CACHE_MB");
        if (envSurfMb && envSurfMb[0] != '\0') {
            unsigned long long mb = strtoull(envSurfMb, nullptr, 10);
            if (mb >= 64ull && mb <= 4096ull) {
                _ioSurfMaxBytes = static_cast<uint64_t>(mb) << 20;
                _memPolicy.iosurf_max_bytes = _ioSurfMaxBytes;
            }
        }
        const char *envSurfCnt = getenv("NINPIA_IOSURF_CACHE_COUNT");
        if (envSurfCnt && envSurfCnt[0] != '\0') {
            unsigned long long cnt = strtoull(envSurfCnt, nullptr, 10);
            if (cnt >= 128ull && cnt <= 16384ull) {
                _ioSurfMaxCount = static_cast<NSUInteger>(cnt);
                _memPolicy.iosurf_max_count = static_cast<size_t>(cnt);
            }
        }
        const char *envBoMb = getenv("NINPIA_BO_CACHE_MB");
        if (envBoMb && envBoMb[0] != '\0') {
            unsigned long long mb = strtoull(envBoMb, nullptr, 10);
            if (mb <= 512ull) {
                _memPolicy.bo_cache_max_bytes = static_cast<uint64_t>(mb) << 20;
            }
        }
        const char *envTrimMs = getenv("NINPIA_IDLE_TRIM_MS");
        if (envTrimMs && envTrimMs[0] != '\0') {
            unsigned long long ms = strtoull(envTrimMs, nullptr, 10);
            if (ms >= 100ull && ms <= 60000ull) {
                const uint64_t tns = static_cast<uint64_t>(ms) * 1000000ull;
                _memPolicy.bo_cache_ttl_ns = tns;
                _memPolicy.iosurf_large_idle_ttl_ns = tns;
                _memPolicy.iosurf_small_idle_ttl_ns = tns * 2ull;
                _memPolicy.volatile_idle_ttl_ns = tns;
                _memPolicy.submit_slot_idle_ttl_ns = tns;
                _memPolicy.idle_trim_delay_ns = tns;
                _memPolicy.idle_trim_leeway_ns = tns / 5ull;
            }
        }
    }

    _purgedBytesTotal.store(0ull, std::memory_order_relaxed);
    _memPressureEvents.store(0u, std::memory_order_relaxed);
    if (pthread_mutex_init(&_volatileLock, nullptr) == 0) {
        _volatileLockInit = true;
    }
    _volatileResources = [NSHashTable weakObjectsHashTable];

    /* v72: Resolve writable .phxaco shader disk-cache directory via pure-C policy
     * (ninpia_cache_dir_policy.h): preserves WindowServer.sb Seatbelt isolation, shares the
     * global .../C/NinpiaMetal pool for unsandboxed apps, reuses containerized daemon
     * caches (e.g. iconservicesagent), and adds CFBundleIdentifier probing for sandboxed
     * XPC services (e.g. com.apple.quicklook.QuickLookUIService). NEVER uses /tmp. */
    auto dirExistsFn = [](const char *dir, void *) -> bool {
        if (!dir || dir[0] != '/') return false;
        struct stat st{};
        return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
    };
    auto mkdirDirFn = [](const char *dir, void *) -> bool {
        if (!dir || dir[0] != '/') return false;
        return mkdir(dir, 0700) == 0 || errno == EEXIST;
    };
    auto probeWritableFn = [](const char *dir, void *) -> bool {
        if (!dir || dir[0] != '/') return false;
        struct stat st{};
        if (stat(dir, &st) != 0) {
            if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
                return false;
            }
            if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
                return false;
            }
        } else if (!S_ISDIR(st.st_mode)) {
            return false;
        }
        char probe[PATH_MAX];
        const int n = snprintf(probe, sizeof(probe), "%s/.ninpia_probe.XXXXXX", dir);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(probe)) return false;
        const int fd = mkstemp(probe);
        if (fd < 0) return false;
        close(fd);
        unlink(probe);
        return true;
    };

    char cacheDir[PATH_MAX];
    const char *cacheDirPtr = nullptr;
    char darwinCache[PATH_MAX];
    darwinCache[0] = '\0';
    const char *prog = getprogname();
    const bool isWindowServerProc =
        (getuid() == 88u) || (prog && strcmp(prog, "WindowServer") == 0);
    const size_t dcLen = confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCache, sizeof(darwinCache));
    const char *darwinCachePtr =
        (dcLen > 1u && dcLen < sizeof(darwinCache) && darwinCache[0] == '/') ? darwinCache : nullptr;
    NSString *bundleIdStr = [[NSBundle mainBundle] bundleIdentifier];
    const char *bundleIdPtr = (bundleIdStr && bundleIdStr.length > 0u) ? bundleIdStr.UTF8String : nullptr;

    ninpia_cache_dir_inputs_t cacheIn{};
    cacheIn.env_cache_dir   = getenv("NINPIA_NATIVE_CACHE_DIR");
    cacheIn.darwin_cache    = darwinCachePtr;
    cacheIn.home_dir        = getenv("HOME");
    cacheIn.prog_name       = prog;
    cacheIn.bundle_id       = bundleIdPtr;
    cacheIn.is_windowserver = isWindowServerProc;

    ninpia_cache_dir_ops_t cacheOps{};
    cacheOps.dir_exists     = dirExistsFn;
    cacheOps.mkdir_dir      = mkdirDirFn;
    cacheOps.probe_writable = probeWritableFn;
    cacheOps.ctx            = nullptr;

    if (ninpia_cache_dir_resolve(&cacheIn, &cacheOps, cacheDir, sizeof(cacheDir))) {
        cacheDirPtr = cacheDir;
    }
    if (ninpia_diag_level() >= 2) {
        ninpia_diag_log("v80 burst_coalesce_16slot_deque_512m_iosurf + v79 render_shadow_blit_state_fastdraw_fix + v78 snap_pool_iosurf_bpe_nolock_zero_arc + v77 cb_coalesce_split_rtbl_iosurf_srd + v76 inplace_msaa_serial_cb_pool + v75 memoryless_rpd_iosurf + v74 compute_fill_u32 + v73 compute_stage_in + v72 sandbox_bundle_cache prog=%s bid=%s dir=%s",
                     prog ? prog : "(null)",
                     bundleIdPtr ? bundleIdPtr : "(null)",
                     cacheDirPtr ? cacheDirPtr : "(disabled)");
    }

    _compiler = ninpia_compiler_create(cacheDirPtr);
    if (_compiler && cacheDirPtr != nullptr) {
        _cacheDir = [NSString stringWithUTF8String:cacheDirPtr];
    }
    if (!_compiler && cacheDirPtr != nullptr) {
        _compiler = ninpia_compiler_create(nullptr);
    }
    if (!_compiler) {
        os_log_error(OS_LOG_DEFAULT,
                     "NinpiaMTLDevice: init failed at ninpia_compiler_create (prog=%{public}s)",
                     getprogname() ? getprogname() : "(null)");
        return nil;
    }

    const int attrRc = ninpia_bo_alloc(_dev,
                                    kNinpiaAttrRingSize,
                                    65536ull,
                                    NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                    NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                                    NINPIA_BO_CPU_MAP | NINPIA_BO_LOW_VA,
                                    0u,
                                    &_attrRingBo);
    if (attrRc != 0 || !_attrRingBo ||
        (_attrRingBo->gpu_va >> 32) != 0ull ||
        (_attrRingBo->gpu_va & 0xFFFFull) != 0ull) {
        os_log_error(OS_LOG_DEFAULT,
                     "NinpiaMTLDevice: init failed at attrRingBo (prog=%{public}s rc=%d va=0x%llx)",
                     getprogname() ? getprogname() : "(null)", attrRc,
                     _attrRingBo ? (unsigned long long)_attrRingBo->gpu_va : 0ull);
        return nil;
    }
    if (_attrRingBo->cpu_ptr) {
        memset(_attrRingBo->cpu_ptr, 0, static_cast<size_t>(_attrRingBo->size));
    }

    ninpia_slab_pool_cfg_t sharedCfg{};
    sharedCfg.slab_size = kNinpiaSlabSize;
    sharedCfg.max_alloc_size = kNinpiaSlabMaxAlloc;
    sharedCfg.min_align = kNinpiaSlabMinAlign;
    /* Align 4 MiB slabs to 2 MiB leaf-PT boundaries so each slab uses exactly 2 leaf PTs (not 3). */
    sharedCfg.slab_align = (2ull << 20);
    sharedCfg.max_slabs = kNinpiaSlabMaxSlabs;
    sharedCfg.max_idle_slabs = kNinpiaSlabMaxIdleSlabs;
    sharedCfg.require_low_va = false;
    sharedCfg.require_cpu_map = true;
    sharedCfg.alloc_bo = ninpia_slab_alloc_shared_cb;
    sharedCfg.free_bo = ninpia_slab_free_bo_cb;
    sharedCfg.ctx = (__bridge void *)self;
    if (ninpia_slab_pool_init(&_sharedSlabPool, &sharedCfg) != 0) {
        os_log_error(OS_LOG_DEFAULT,
                     "NinpiaMTLDevice: init failed at sharedSlabPool (prog=%{public}s)",
                     getprogname() ? getprogname() : "(null)");
        return nil;
    }

    ninpia_slab_pool_cfg_t privateCfg = sharedCfg;
    privateCfg.require_cpu_map = false;
    privateCfg.alloc_bo = ninpia_slab_alloc_private_cb;
    if (ninpia_slab_pool_init(&_privateSlabPool, &privateCfg) != 0) {
        os_log_error(OS_LOG_DEFAULT,
                     "NinpiaMTLDevice: init failed at privateSlabPool (prog=%{public}s)",
                     getprogname() ? getprogname() : "(null)");
        ninpia_slab_pool_destroy(&_sharedSlabPool);
        return nil;
    }

    ninpia_slab_pool_cfg_t isaCfg{};
    isaCfg.slab_size = kNinpiaSlabSize;
    isaCfg.max_alloc_size = kNinpiaSlabMaxAlloc;
    isaCfg.min_align = kNinpiaSlabMinAlign;
    isaCfg.slab_align = 4096ull;
    isaCfg.max_slabs = kNinpiaSlabIsaMaxSlabs;
    isaCfg.max_idle_slabs = 1u;
    isaCfg.require_low_va = true;
    isaCfg.require_cpu_map = true;
    isaCfg.alloc_bo = ninpia_slab_alloc_isa_cb;
    isaCfg.free_bo = ninpia_slab_free_bo_cb;
    isaCfg.ctx = (__bridge void *)self;
    if (ninpia_slab_pool_init(&_isaSlabPool, &isaCfg) != 0) {
        os_log_error(OS_LOG_DEFAULT,
                     "NinpiaMTLDevice: init failed at isaSlabPool (prog=%{public}s)",
                     getprogname() ? getprogname() : "(null)");
        ninpia_slab_pool_destroy(&_privateSlabPool);
        ninpia_slab_pool_destroy(&_sharedSlabPool);
        return nil;
    }
    _slabPoolsInit = true;

    ninpia_slab_pool_cfg_t srdCfg{};
    srdCfg.slab_size = 256ull * 1024ull;
    srdCfg.max_alloc_size = 4096ull;
    srdCfg.min_align = 32ull;
    srdCfg.slab_align = 4096ull;
    srdCfg.max_slabs = 64u;
    srdCfg.max_idle_slabs = 2u;
    srdCfg.require_low_va = false;
    srdCfg.require_cpu_map = true;
    srdCfg.alloc_bo = ninpia_slab_alloc_shared_cb;
    srdCfg.free_bo = ninpia_slab_free_bo_cb;
    srdCfg.ctx = (__bridge void *)self;
    if (ninpia_slab_pool_init(&_srdSlabPool, &srdCfg) == 0) {
        _srdSlabPoolInit = true;
    }

    _handleRegistry = [NSMapTable strongToWeakObjectsMapTable];
    _pendingDccClears = [[NSHashTable alloc]
        initWithOptions:(NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality)
               capacity:16u];
    _pendingDccClearCount.store(0u, std::memory_order_relaxed);

    /* Subscribe to real macOS kernel memory pressure notifications (WARN / CRITICAL)
     * so idle caches, unused slabs, and MTLPurgeableStateVolatile resources return wired RAM. */
    if (_reaperQueue) {
        _memPressureSrc = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_MEMORYPRESSURE,
            0,
            DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
            _reaperQueue);
        if (_memPressureSrc) {
            __weak NinpiaMTLDevice *weakSelf = self;
            dispatch_source_t src = _memPressureSrc;
            dispatch_source_set_event_handler(_memPressureSrc, ^{
                NinpiaMTLDevice *strongSelf = weakSelf;
                if (!strongSelf || strongSelf->_drainingDealloc) {
                    return;
                }
                const unsigned long flags = dispatch_source_get_data(src);
                (void)[strongSelf ninpiaHandleMemoryPressureFlags:flags];
            });
            dispatch_resume(_memPressureSrc);
        }
        /* Demand-armed one-shot coalesced idle trim timer (0 wakeups/sec once quiesced). */
        _idleTrimTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _reaperQueue);
        if (_idleTrimTimer) {
            __weak NinpiaMTLDevice *weakSelf = self;
            dispatch_source_set_timer(_idleTrimTimer,
                                      DISPATCH_TIME_FOREVER,
                                      DISPATCH_TIME_FOREVER,
                                      _memPolicy.idle_trim_leeway_ns);
            dispatch_source_set_event_handler(_idleTrimTimer, ^{
                NinpiaMTLDevice *strongSelf = weakSelf;
                if (!strongSelf || strongSelf->_drainingDealloc) {
                    return;
                }
                [strongSelf ninpiaRunIdleTrim];
            });
            dispatch_resume(_idleTrimTimer);
        }
    }

    SEL initLimitsSel = sel_registerName("initLimits");
    if ([self respondsToSelector:initLimitsSel]) {
        typedef void (*InitLimitsFn)(id, SEL);
        reinterpret_cast<InitLimitsFn>(objc_msgSend)(self, initLimitsSel);
    }

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        ninpia_av1_auto_register();
    });

    return self;
}

- (void)dealloc
{
    _drainingDealloc = true;
    if (_idleTrimTimer) {
        dispatch_source_cancel(_idleTrimTimer);
        _idleTrimTimer = nil;
    }
    if (_memPressureSrc) {
        dispatch_source_cancel(_memPressureSrc);
        _memPressureSrc = nil;
    }
    if (_dev) {
        for (uint32_t si = 0u; si < kNinpiaSubmitRingSlots; ++si) {
            ninpia_submit_slot_t *s = &_submitSlots[si];
            const uint64_t pseq = s->pending_seq.load(std::memory_order_acquire);
            if (pseq != 0u) {
                uint64_t retired = 0u;
                int wrc = ninpia_wait_seq(_dev, pseq, 10000000000ull, &retired);
                if (wrc != 0) {
                    if (s->ring_bo) {
                        [self ninpiaQuarantineBo:s->ring_bo];
                        s->ring_bo = nullptr;
                    }
                    if (s->ib_bo) {
                        [self ninpiaQuarantineBo:s->ib_bo];
                        s->ib_bo = nullptr;
                        s->ib_next_slot = 0u;
                    }
                }
                s->pending_seq.store(0u, std::memory_order_release);
            }
        }
    }
    [self ninpiaDrainIOSurfaceCache];
    [self ninpiaDrainBoCache];
    _internalBlitQueue = nil;
    if (_lockInit) {
        pthread_mutex_lock(&_lock);
        [_pendingDccClears removeAllObjects];
        _pendingDccClears = nil;
        _pendingDccClearCount.store(0u, std::memory_order_release);
        pthread_mutex_unlock(&_lock);
    }
    if (_computeScratchBo) {
        ninpia_bo_free(_dev, _computeScratchBo);
        _computeScratchBo = nullptr;
        _computeScratchWaveBytes = 0u;
    }
    if (_asyncComputeScratchBo) {
        ninpia_bo_free(_dev, _asyncComputeScratchBo);
        _asyncComputeScratchBo = nullptr;
        _asyncComputeScratchWaveBytes = 0u;
    }
    if (_sparseZeroBo) {
        ninpia_bo_free(_dev, _sparseZeroBo);
        _sparseZeroBo = nullptr;
    }
    if (_borderColorBo) {
        _borderColorBaseVa.store(0ull, std::memory_order_release);
        ninpia_bo_free(_dev, _borderColorBo);
        _borderColorBo = nullptr;
    }
    if (_gpuTsProbeBo) {
        ninpia_bo_free(_dev, _gpuTsProbeBo);
        _gpuTsProbeBo = nullptr;
    }
    _timestampCounterSet = nil;
    for (uint32_t si = 0u; si < kNinpiaSubmitRingSlots; ++si) {
        ninpia_submit_slot_t *s = &_submitSlots[si];
        if (s->ib_bo) {
            ninpia_bo_free(_dev, s->ib_bo);
            s->ib_bo = nullptr;
            s->ib_next_slot = 0u;
        }
        if (s->ring_bo) {
            ninpia_bo_free(_dev, s->ring_bo);
            s->ring_bo = nullptr;
        }
        s->pending_seq.store(0u, std::memory_order_release);
    }
    _submitRingNext = 0u;
    for (uint32_t bi = 0u; bi < 5u; ++bi) {
        _blitB2TPso[bi] = nil;
        _blitT2BPso[bi] = nil;
        _blitT2TPso[bi] = nil;
        _blitClearPso[bi] = nil;
        _blitB2T1DPso[bi] = nil;
        _blitT2B1DPso[bi] = nil;
        _blitB2T1DAPso[bi] = nil;
        _blitT2B1DAPso[bi] = nil;
        _blitB2T2DAPso[bi] = nil;
        _blitT2B2DAPso[bi] = nil;
        _blitB2T3DPso[bi] = nil;
        _blitT2B3DPso[bi] = nil;
    }
    _blitClear1DPso = nil;
    _blitClear2DAPso = nil;
    _blitClear3DPso = nil;
    _genMip2DPso = nil;
    _genMip2DAPso = nil;
    _genMip3DPso = nil;
    _resolveMsaaFloatPso = nil;
    _resolveMsaaUintPso = nil;
    _resolveMsaaSintPso = nil;
    _extAuxPsos = nil;
    _blitExtLib = nil;
    _blitExtInitDone = false;
    _blitLib = nil;
    _blitInitDone = false;
    if (_srdSlabPoolInit) {
        ninpia_slab_pool_destroy(&_srdSlabPool);
        _srdSlabPoolInit = false;
    }
    if (_slabPoolsInit) {
        ninpia_slab_pool_destroy(&_isaSlabPool);
        ninpia_slab_pool_destroy(&_privateSlabPool);
        ninpia_slab_pool_destroy(&_sharedSlabPool);
        _slabPoolsInit = false;
    }
    if (_attrRingBo) {
        ninpia_bo_free(_dev, _attrRingBo);
        _attrRingBo = nullptr;
    }
    if (_quarantinedBos) {
        for (uint32_t qi = 0u; qi < _quarantinedBoCount; ++qi) {
            if (_dev && _quarantinedBos[qi]) {
                ninpia_bo_free(_dev, _quarantinedBos[qi]);
            }
        }
        free(_quarantinedBos);
        _quarantinedBos = nullptr;
        _quarantinedBoCount = 0u;
        _quarantinedBoCap = 0u;
    }
    if (_compiler) {
        ninpia_compiler_destroy(_compiler);
        _compiler = nullptr;
    }
    [self ninpiaFlushReaperBoundedMs:0u];
    if (_reaperLockInit) {
        pthread_mutex_destroy(&_reaperLock);
        _reaperLockInit = false;
    }
    if (_dev) {
        ninpia_dev_close(_dev);
        _dev = nullptr;
    }
    if (_idleSyncInit) {
        pthread_cond_destroy(&_idleCond);
        pthread_mutex_destroy(&_idleLock);
        _idleSyncInit = false;
    }
    if (_volatileLockInit) {
        pthread_mutex_lock(&_volatileLock);
        [_volatileResources removeAllObjects];
        _volatileResources = nil;
        pthread_mutex_unlock(&_volatileLock);
        pthread_mutex_destroy(&_volatileLock);
        _volatileLockInit = false;
    }
    if (_borderColorLockInit) {
        pthread_mutex_destroy(&_borderColorLock);
        _borderColorLockInit = false;
    }
    if (_ioSurfLockInit) {
        pthread_mutex_destroy(&_ioSurfLock);
        _ioSurfLockInit = false;
    }
    _reaperQueue = nil;
    _reaperGroup = nil;
    if (_gpuLockInit) {
        pthread_mutex_destroy(&_gpuSubmitLock);
        _gpuLockInit = false;
    }
    if (_lockInit) {
        pthread_mutex_destroy(&_lock);
        _lockInit = false;
    }
}

- (void)ninpiaTrackCbStart
{
    _activeCbCount.fetch_add(1u, std::memory_order_seq_cst);
}

- (void)ninpiaTrackCbFinish
{
    const uint32_t prev = _activeCbCount.fetch_sub(1u, std::memory_order_seq_cst);
    if (prev <= 1u && _idleSyncInit &&
        _idleWaiters.load(std::memory_order_seq_cst) != 0u) {
        pthread_mutex_lock(&_idleLock);
        pthread_cond_broadcast(&_idleCond);
        pthread_mutex_unlock(&_idleLock);
    }
}

- (BOOL)ninpiaIsGpuIdle
{
    if (_activeCbCount.load(std::memory_order_acquire) != 0u) {
        return NO;
    }
    if (!_dev) {
        return YES;
    }
    uint64_t maxSeq = 0u;
    for (uint32_t si = 0u; si < kNinpiaSubmitRingSlots; ++si) {
        const uint64_t pseq = _submitSlots[si].pending_seq.load(std::memory_order_acquire);
        if (pseq > maxSeq) maxSeq = pseq;
    }
    if (maxSeq == 0u) {
        return YES;
    }
    uint64_t retired = 0u;
    return (ninpia_wait_seq(_dev, maxSeq, 0ull, &retired) == 0) ? YES : NO;
}

- (void)ninpiaWaitGpuIdle
{
    if (_idleSyncInit) {
        pthread_mutex_lock(&_idleLock);
        _idleWaiters.fetch_add(1u, std::memory_order_seq_cst);
        struct timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 10;
        while (_activeCbCount.load(std::memory_order_seq_cst) != 0u) {
            if (pthread_cond_timedwait(&_idleCond, &_idleLock, &ts) == ETIMEDOUT) {
                break;
            }
        }
        _idleWaiters.fetch_sub(1u, std::memory_order_seq_cst);
        pthread_mutex_unlock(&_idleLock);
    }
    if (_dev) {
        uint64_t maxSeq = 0u;
        for (uint32_t si = 0u; si < kNinpiaSubmitRingSlots; ++si) {
            const uint64_t pseq = _submitSlots[si].pending_seq.load(std::memory_order_acquire);
            if (pseq > maxSeq) maxSeq = pseq;
        }
        if (maxSeq != 0u) {
            uint64_t retired = 0u;
            (void)ninpia_wait_seq(_dev, maxSeq, 10000000000ull, &retired);
        }
    }
}

- (int32_t)ninpiaAllocBorderColorSlotRGBA:(const uint32_t[4])rgba
{
    if (!rgba || !_dev || !_borderColorLockInit) return -1;
    pthread_mutex_lock(&_borderColorLock);
    if (!_borderColorBo) {
        ninpia_bo_t *bo = nullptr;
        const uint64_t tableBytes = 4096ull * 16ull; /* 64 KiB GFX11 TA border color table */
        int rc = ninpia_bo_alloc(_dev,
                              tableBytes,
                              4096ull,
                              NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                              NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              NINPIA_BO_CPU_MAP,
                              0u,
                              &bo);
        if (rc != 0 || !bo || !bo->cpu_ptr || (bo->gpu_va & 0xFFull) != 0ull) {
            if (bo) ninpia_bo_free(_dev, bo);
            pthread_mutex_unlock(&_borderColorLock);
            return -1;
        }
        memset(bo->cpu_ptr, 0, static_cast<size_t>(tableBytes));
        __asm__ volatile("sfence" ::: "memory");
        _borderColorBo = bo;
        _borderColorBaseVa.store(ninpia_va_canonical(bo->gpu_va), std::memory_order_release);
    }
    int32_t slot = -1;
    for (uint32_t w = 0u; w < 64u; ++w) {
        const uint64_t avail = ~_borderColorUsed[w];
        if (avail != 0ull) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(avail));
            _borderColorUsed[w] |= (1ull << bit);
            slot = static_cast<int32_t>((w << 6) | bit);
            break;
        }
    }
    if (slot >= 0) {
        uint32_t *entry = static_cast<uint32_t *>(_borderColorBo->cpu_ptr) + (static_cast<size_t>(slot) * 4u);
        entry[0] = rgba[0];
        entry[1] = rgba[1];
        entry[2] = rgba[2];
        entry[3] = rgba[3];
        __asm__ volatile("sfence" ::: "memory");
    }
    pthread_mutex_unlock(&_borderColorLock);
    return slot;
}

- (void)ninpiaFreeBorderColorSlot:(int32_t)slot
{
    if (slot < 0 || slot >= 4096 || !_borderColorLockInit) return;
    pthread_mutex_lock(&_borderColorLock);
    _borderColorUsed[static_cast<uint32_t>(slot) >> 6] &= ~(1ull << (static_cast<uint32_t>(slot) & 63u));
    pthread_mutex_unlock(&_borderColorLock);
}

- (uint64_t)ninpiaBorderColorBaseVA
{
    return _borderColorBaseVa.load(std::memory_order_acquire);
}

/* Caller MUST hold _gpuSubmitLock. Never acquires _lock (avoids ABBA inversion and
 * self-deadlock when called from NinpiaBlitOpResolveCounters inside commit's _gpuSubmitLock). */
- (BOOL)ninpiaSampleHardwareGpuTimestampLocked:(uint64_t *)outGpuTick cpuNs:(uint64_t *)outCpuNs
{
    if (!_dev || _drainingDealloc) return NO;
    if (!_gpuTsProbeBo) {
        ninpia_bo_t *bo = nullptr;
        /* CRITICAL: _gpuTsProbeBo is submitted directly to NINPIA_AMDGPU_HW_IP_GFX as a PM4 IB,
         * so it MUST carry NINPIA_BO_EXEC (kPteExecutable) or GFXHUB 3.0.3 CPF raises an EXEC
         * permission fault (STATUS 0x00x00880) and halts CPG if UTCL1 halt-disable is off! */
        int rc = ninpia_bo_alloc(_dev,
                              4096ull,
                              4096ull,
                              NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                              NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC,
                              0u,
                              &bo);
        if (rc == ENOMEM || rc == ENOSPC) {
            [self ninpiaDrainCachesForBoPressure];
            rc = ninpia_bo_alloc(_dev,
                              4096ull,
                              4096ull,
                              NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                              NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC,
                              0u,
                              &bo);
        }
        if (rc != 0 || !bo || !bo->cpu_ptr) {
            if (bo) ninpia_bo_free(_dev, bo);
            return NO;
        }
        memset(bo->cpu_ptr, 0, 4096u);
        _gpuTsProbeBo = bo;
    }

    uint32_t *ibPtr = static_cast<uint32_t *>(_gpuTsProbeBo->cpu_ptr);
    volatile uint64_t *tsSlot = reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(_gpuTsProbeBo->cpu_ptr) + 256u);
    *tsSlot = 0ull;
    const uint64_t tsVa = ninpia_va_canonical(_gpuTsProbeBo->gpu_va + 256ull);

    pm4_cmdbuf_t cb{};
    pm4_init(&cb, ibPtr, 64u);
    int erc = pm4_emit_timestamp_top(&cb, tsVa);
    if (erc == 0) erc = pm4_pad_ib_8dw(&cb);
    if (erc != 0 || !pm4_ok(&cb)) {
        return NO;
    }
    __asm__ volatile("sfence" ::: "memory");

    ninpia_ib_t ib{};
    ib.va_start = ninpia_va_canonical(_gpuTsProbeBo->gpu_va);
    ib.ib_bytes = pm4_bytes(&cb);
    ib.flags = 0u;

    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t seq = 0ull;
    int rc = ninpia_submit_ibs(_dev, NINPIA_AMDGPU_HW_IP_GFX, &ib, 1u, &seq);
    if (rc == 0) {
        uint64_t retired = 0ull;
        rc = ninpia_wait_seq(_dev, seq, 2000000000ull, &retired);
    }
    const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    __asm__ volatile("lfence" ::: "memory");
    const uint64_t tick = *tsSlot;

    if (rc != 0 || tick == 0ull) return NO;
    if (outGpuTick) *outGpuTick = tick;
    if (outCpuNs) *outCpuNs = t0 + ((t1 - t0) >> 1);
    return YES;
}

- (BOOL)ninpiaSampleHardwareGpuTimestamp:(uint64_t *)outGpuTick cpuNs:(uint64_t *)outCpuNs
{
    if (!_dev || !_gpuLockInit || _drainingDealloc) return NO;
    pthread_mutex_lock(&_gpuSubmitLock);
    const BOOL ok = [self ninpiaSampleHardwareGpuTimestampLocked:outGpuTick cpuNs:outCpuNs];
    pthread_mutex_unlock(&_gpuSubmitLock);
    return ok;
}

/* Caller MUST hold _gpuSubmitLock. */
- (void)ninpiaEnsureGpuTimestampCalibratedLocked
{
    if (_gpuTsCalibrated.load(std::memory_order_acquire) || !_dev || _drainingDealloc) {
        return;
    }
    uint64_t g0 = 0ull, c0 = 0ull, g1 = 0ull, c1 = 0ull;
    if ([self ninpiaSampleHardwareGpuTimestampLocked:&g0 cpuNs:&c0]) {
        usleep(4000u);
        if ([self ninpiaSampleHardwareGpuTimestampLocked:&g1 cpuNs:&c1] &&
            g1 > g0 && c1 > c0 && (c1 - c0) >= 1000000ull) {
            const uint64_t dg = g1 - g0;
            const uint64_t dc = c1 - c0;
            const uint64_t measHz = static_cast<uint64_t>(
                (static_cast<unsigned __int128>(dg) * 1000000000ull) / dc);
            if (measHz >= 10000000ull && measHz <= 2000000000ull) {
                /* Snap to exact crystal reference if within +/-3% (Phoenix = 100 MHz). */
                static const uint64_t kCrystalRefs[] = { 100000000ull, 25000000ull, 24000000ull };
                uint64_t chosen = measHz;
                for (uint64_t ref : kCrystalRefs) {
                    const uint64_t diff = (measHz > ref) ? (measHz - ref) : (ref - measHz);
                    if (diff * 100ull <= ref * 3ull) {
                        chosen = ref;
                        break;
                    }
                }
                __atomic_store_n(&_gpuTsFreqHz, chosen, __ATOMIC_RELEASE);
            }
            _gpuTsCalCpuNs = c1;
            _gpuTsCalGpuTick = g1;
        }
    }
    _gpuTsCalibrated.store(true, std::memory_order_release);
}

- (void)ninpiaEnsureGpuTimestampCalibrated
{
    if (_gpuTsCalibrated.load(std::memory_order_acquire) || !_gpuLockInit || _drainingDealloc) {
        return;
    }
    pthread_mutex_lock(&_gpuSubmitLock);
    [self ninpiaEnsureGpuTimestampCalibratedLocked];
    pthread_mutex_unlock(&_gpuSubmitLock);
}

- (uint64_t)ninpiaGpuTickToNs:(uint64_t)gpuTick
{
    if (gpuTick == MTLCounterErrorValue) return MTLCounterErrorValue;
    const uint64_t loaded = __atomic_load_n(&_gpuTsFreqHz, __ATOMIC_ACQUIRE);
    const uint64_t freq = loaded ? loaded : 100000000ull;
    return static_cast<uint64_t>(
        (static_cast<unsigned __int128>(gpuTick) * 1000000000ull) / freq);
}

- (uint64_t)ninpiaAllocResId
{
    uint64_t rid = _nextResId.fetch_add(1ull, std::memory_order_relaxed);
    if (rid == 0ull) {
        rid = _nextResId.fetch_add(1ull, std::memory_order_relaxed);
    }
    return rid;
}

- (uint64_t)ninpiaRegisterGpuHandleForObject:(id)obj
{
    if (!obj || !_lockInit) return 0ull;
    uint64_t hid = [self ninpiaAllocResId];
    pthread_mutex_lock(&_lock);
    if (!_handleRegistry) {
        _handleRegistry = [NSMapTable strongToWeakObjectsMapTable];
    _pendingDccClears = [[NSHashTable alloc]
        initWithOptions:(NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality)
               capacity:16u];
    _pendingDccClearCount.store(0u, std::memory_order_relaxed);
    }
    [_handleRegistry setObject:obj forKey:@(hid)];
    pthread_mutex_unlock(&_lock);
    return hid;
}

- (void)ninpiaUnregisterGpuHandle:(uint64_t)handle
{
    if (handle == 0ull || !_lockInit) return;
    pthread_mutex_lock(&_lock);
    [_handleRegistry removeObjectForKey:@(handle)];
    pthread_mutex_unlock(&_lock);
}

- (id)ninpiaLookupGpuHandle:(uint64_t)handle expectedClass:(Class)cls
{
    if (handle == 0ull || !_lockInit) return nil;
    id obj = nil;
    pthread_mutex_lock(&_lock);
    obj = [_handleRegistry objectForKey:@(handle)];
    pthread_mutex_unlock(&_lock);
    if (obj && cls && ![obj isKindOfClass:cls]) {
        return nil;
    }
    return obj;
}

- (ninpia_bo_t *)ninpiaEnsureSparseZeroBo
{
    if (!_dev || !_lockInit) return nullptr;
    pthread_mutex_lock(&_lock);
    if (!_sparseZeroBo) {
        ninpia_bo_t *zbo = nullptr;
        int rc = ninpia_bo_alloc(_dev,
                              NINPIA_SPARSE_TILE_BYTES,
                              NINPIA_SPARSE_TILE_BYTES,
                              NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                              0u,
                              NINPIA_BO_CPU_MAP,
                              0u,
                              &zbo);
        if (rc == 0 && zbo) {
            if (zbo->cpu_ptr) {
                memset(zbo->cpu_ptr, 0, NINPIA_SPARSE_TILE_BYTES);
            }
            _sparseZeroBo = zbo;
        } else if (zbo) {
            ninpia_bo_free(_dev, zbo);
        }
    }
    ninpia_bo_t *ret = _sparseZeroBo;
    pthread_mutex_unlock(&_lock);
    return ret;
}

- (id<MTLCommandQueue>)ninpiaInternalBlitQueue
{
    if (!_lockInit || _drainingDealloc) {
        return nil;
    }
    pthread_mutex_lock(&_lock);
    id<MTLCommandQueue> q = _internalBlitQueue;
    pthread_mutex_unlock(&_lock);
    if (q) {
        return q;
    }
    q = [self newCommandQueue];
    if (!q) {
        return nil;
    }
    pthread_mutex_lock(&_lock);
    if (!_internalBlitQueue && !_drainingDealloc) {
        _internalBlitQueue = q;
    } else if (_internalBlitQueue) {
        q = _internalBlitQueue;
    }
    pthread_mutex_unlock(&_lock);
    return q;
}

- (void)ninpiaQuarantineBo:(ninpia_bo_t *)bo
{
    if (!bo) {
        return;
    }
    _gpuTimeoutGen.fetch_add(1u, std::memory_order_acq_rel);
    pthread_mutex_lock(&_lock);
    _quarantineRetireSeq++;
    if (_quarantinedBoCount >= _quarantinedBoCap) {
        const uint32_t newCap = (_quarantinedBoCap == 0u) ? 16u : (_quarantinedBoCap * 2u);
        if (newCap > _quarantinedBoCap) {
            ninpia_bo_t **grown = static_cast<ninpia_bo_t **>(
                realloc(_quarantinedBos, static_cast<size_t>(newCap) * sizeof(ninpia_bo_t *)));
            if (grown) {
                _quarantinedBos = grown;
                _quarantinedBoCap = newCap;
            }
        }
    }
    if (_quarantinedBoCount < _quarantinedBoCap) {
        _quarantinedBos[_quarantinedBoCount++] = bo;
    }
    pthread_mutex_unlock(&_lock);
}

- (void)ninpiaTryReclaimQuarantine
{
    if (!_dev || !_lockInit || _drainingDealloc) {
        return;
    }
    /* Only reclaim quarantined BOs/slabs once the GPU is completely idle across all submit slots */
    if (![self ninpiaIsGpuIdle]) {
        return;
    }
    ninpia_bo_t **dropList = nullptr;
    uint32_t dropCount = 0u;
    pthread_mutex_lock(&_lock);
    if (_quarantinedBoCount > 0u) {
        dropList = _quarantinedBos;
        dropCount = _quarantinedBoCount;
        _quarantinedBos = nullptr;
        _quarantinedBoCount = 0u;
        _quarantinedBoCap = 0u;
    }
    pthread_mutex_unlock(&_lock);
    if (dropList) {
        ninpia_bo_free_batch(_dev, dropList, dropCount);
        free(dropList);
    }
    if (_slabPoolsInit) {
        (void)ninpia_slab_pool_reclaim_quarantined(&_sharedSlabPool);
        (void)ninpia_slab_pool_reclaim_quarantined(&_privateSlabPool);
        (void)ninpia_slab_pool_reclaim_quarantined(&_isaSlabPool);
    }
}

static inline bool ninpia_on_device_reaper_queue(NinpiaMTLDevice *dev)
{
    return dev && dev->_reaperQueue &&
           (dispatch_get_specific(&kNinpiaReaperQueueTag) == (__bridge void *)dev);
}

- (void)ninpiaFlushInlineReapItemsOnReaper
{
    if (_reaperInlineItems.empty()) {
        return;
    }
    size_t idx = 0u;
    const size_t total = _reaperInlineItems.size();
    while (idx < total) {
        ninpia_bo_t *bos[16];
        uint32_t boCnt = 0u;
        const size_t start = idx;
        while (idx < total) {
            const NinpiaReapItem &it = _reaperInlineItems[idx];
            const uint32_t need = (it.hostBo ? 1u : 0u) + (it.bo ? 1u : 0u);
            if (idx > start && boCnt + need > 16u) {
                break;
            }
            if (it.hostBo) {
                bos[boCnt++] = it.hostBo;
            }
            if (it.bo) {
                bos[boCnt++] = it.bo;
            }
            ++idx;
        }
        if (boCnt > 0u) {
            ninpia_bo_free_batch(_dev, bos, boCnt);
        }
        for (size_t i = start; i < idx; ++i) {
            if (_reaperInlineItems[i].surf) {
                CFRelease(_reaperInlineItems[i].surf);
            }
            if (_reaperInlineItems[i].deallocator) {
                _reaperInlineItems[i].deallocator(_reaperInlineItems[i].hostPtr, _reaperInlineItems[i].length);
                _reaperInlineItems[i].deallocator = nil;
            }
        }
    }
    _reaperInlineItems.clear();
}

- (void)ninpiaBeginInlineReapBatch
{
    _reaperInlineDepth++;
}

- (void)ninpiaEndInlineReapBatch
{
    if (_reaperInlineDepth > 0u) {
        _reaperInlineDepth--;
    }
    if (_reaperInlineDepth == 0u) {
        [self ninpiaFlushInlineReapItemsOnReaper];
    }
}

- (void)ninpiaReapObjectsAsync:(NSArray *)objs
{
    if (!objs || objs.count == 0u) {
        return;
    }
    if (_drainingDealloc || !_reaperQueue || !_reaperGroup || ninpia_on_device_reaper_queue(self)) {
        return;
    }
    __block NSArray *batch = [objs copy];
    dispatch_group_enter(_reaperGroup);
    dispatch_async(_reaperQueue, ^{
        [self ninpiaBeginInlineReapBatch];
        @autoreleasepool {
            batch = nil;
        }
        [self ninpiaEndInlineReapBatch];
        dispatch_group_leave(self->_reaperGroup);
    });
}

- (void)ninpiaDrainReaperQueueOnReaper
{
    for (;;) {
        NinpiaReapItem chunk[16];
        uint32_t itemCnt = 0u;
        ninpia_bo_t *bos[16];
        uint32_t boCnt = 0u;
        uint64_t chunkBytes = 0ull;

        pthread_mutex_lock(&_reaperLock);
        while (!_reaperItems.empty() && itemCnt < 16u) {
            const NinpiaReapItem &front = _reaperItems.front();
            const uint32_t need = (front.hostBo ? 1u : 0u) + (front.bo ? 1u : 0u);
            if (itemCnt > 0u && boCnt + need > 16u) {
                break;
            }
            chunk[itemCnt] = std::move(_reaperItems.front());
            _reaperItems.pop_front();
            if (chunk[itemCnt].hostBo) {
                bos[boCnt++] = chunk[itemCnt].hostBo;
            }
            if (chunk[itemCnt].bo) {
                bos[boCnt++] = chunk[itemCnt].bo;
            }
            chunkBytes += chunk[itemCnt].bytes;
            itemCnt++;
        }
        if (itemCnt == 0u) {
            _reaperDrainScheduled = false;
            pthread_mutex_unlock(&_reaperLock);
            return;
        }
        pthread_mutex_unlock(&_reaperLock);

        if (boCnt > 0u) {
            ninpia_bo_free_batch(_dev, bos, boCnt);
        }
        for (uint32_t i = 0u; i < itemCnt; ++i) {
            if (chunk[i].surf) {
                CFRelease(chunk[i].surf);
            }
            if (chunk[i].deallocator) {
                chunk[i].deallocator(chunk[i].hostPtr, chunk[i].length);
                chunk[i].deallocator = nil;
            }
        }
        _reaperPendingBytes.fetch_sub(chunkBytes, std::memory_order_relaxed);
        _reaperPendingCount.fetch_sub(boCnt ? boCnt : itemCnt, std::memory_order_relaxed);
    }
}

- (void)ninpiaEnqueueReapItem:(NinpiaReapItem &&)item boCount:(uint32_t)boCnt
{
    const uint64_t bytes = item.bytes;
    const uint32_t cnt = boCnt ? boCnt : 1u;
    const uint64_t pendBytes = _reaperPendingBytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    const uint32_t pendCount = _reaperPendingCount.fetch_add(cnt, std::memory_order_relaxed) + cnt;

    bool shouldSchedule = false;
    pthread_mutex_lock(&_reaperLock);
    _reaperItems.push_back(std::move(item));
    if (!_reaperDrainScheduled) {
        _reaperDrainScheduled = true;
        shouldSchedule = true;
    }
    pthread_mutex_unlock(&_reaperLock);

    if (shouldSchedule) {
        dispatch_group_enter(_reaperGroup);
        dispatch_async(_reaperQueue, ^{
            [self ninpiaDrainReaperQueueOnReaper];
            dispatch_group_leave(self->_reaperGroup);
        });
    }

    /* Bounded backpressure for BOTH clients and WindowServer (prevents Issue #7 ENOSPC handle storms
     * under rapid Telegram/scrolling IOSurface churn without risking a WS watchdog stall). */
    if (_isWindowServer) {
        if (pendBytes > (128ull * 1024ull * 1024ull) || pendCount > 512u) {
            [self ninpiaFlushReaperBoundedMs:16u];
        }
    } else if (pendBytes > (256ull * 1024ull * 1024ull) || pendCount > 1024u) {
        [self ninpiaFlushReaperBoundedMs:50u];
    }
}

- (void)ninpiaAsyncFreeIOSurfaceBosHost:(ninpia_bo_t *)hostBo
                                  bo:(ninpia_bo_t *)bo
                       holdIOSurface:(IOSurfaceRef)surf
{
    if (!hostBo && !bo) {
        if (surf) {
            CFRelease(surf);
        }
        return;
    }
    if (_drainingDealloc || !_reaperQueue || !_reaperGroup || !_reaperLockInit || !_dev) {
        ninpia_bo_t *pair[2] = { hostBo, bo };
        ninpia_bo_free_batch(_dev, pair, 2u);
        if (surf) {
            CFRelease(surf);
        }
        return;
    }
    if (ninpia_on_device_reaper_queue(self)) {
        if (_reaperInlineDepth > 0u) {
            NinpiaReapItem item{};
            item.hostBo = hostBo;
            item.bo = bo;
            item.surf = surf;
            item.bytes = (hostBo ? hostBo->size : 0ull) + (bo ? bo->size : 0ull);
            _reaperInlineItems.push_back(std::move(item));
            if (_reaperInlineItems.size() >= 16u) {
                [self ninpiaFlushInlineReapItemsOnReaper];
            }
            return;
        }
        ninpia_bo_t *pair[2] = { hostBo, bo };
        ninpia_bo_free_batch(_dev, pair, 2u);
        if (surf) {
            CFRelease(surf);
        }
        return;
    }
    NinpiaReapItem item{};
    item.hostBo = hostBo;
    item.bo = bo;
    item.surf = surf;
    item.bytes = (hostBo ? hostBo->size : 0ull) + (bo ? bo->size : 0ull);
    const uint32_t bc = (hostBo ? 1u : 0u) + (bo ? 1u : 0u);
    [self ninpiaEnqueueReapItem:std::move(item) boCount:bc];
}

- (void)ninpiaAsyncFreeBo:(ninpia_bo_t *)bo holdIOSurface:(IOSurfaceRef)surf
{
    [self ninpiaAsyncFreeIOSurfaceBosHost:nullptr bo:bo holdIOSurface:surf];
}

- (void)ninpiaAsyncFreeBoBatch:(ninpia_bo_t *const *)bos count:(uint32_t)count
{
    if (!bos || count == 0u || !_dev) {
        return;
    }
    if (count == 1u) {
        [self ninpiaAsyncFreeBo:bos[0] holdIOSurface:nullptr];
        return;
    }
    if (_drainingDealloc || !_reaperQueue || !_reaperGroup || !_reaperLockInit ||
        ninpia_on_device_reaper_queue(self)) {
        ninpia_bo_free_batch(_dev, bos, count);
        return;
    }
    uint64_t totalBytes = 0ull;
    uint32_t validCnt = 0u;
    bool shouldSchedule = false;
    pthread_mutex_lock(&_reaperLock);
    for (uint32_t i = 0u; i < count; ++i) {
        if (bos[i]) {
            NinpiaReapItem item{};
            item.bo = bos[i];
            item.bytes = bos[i]->size;
            totalBytes += item.bytes;
            validCnt++;
            _reaperItems.push_back(std::move(item));
        }
    }
    if (validCnt > 0u && !_reaperDrainScheduled) {
        _reaperDrainScheduled = true;
        shouldSchedule = true;
    }
    pthread_mutex_unlock(&_reaperLock);
    if (validCnt == 0u) {
        return;
    }
    const uint64_t pendBytes = _reaperPendingBytes.fetch_add(totalBytes, std::memory_order_relaxed) + totalBytes;
    const uint32_t pendCount = _reaperPendingCount.fetch_add(validCnt, std::memory_order_relaxed) + validCnt;
    if (shouldSchedule) {
        dispatch_group_enter(_reaperGroup);
        dispatch_async(_reaperQueue, ^{
            [self ninpiaDrainReaperQueueOnReaper];
            dispatch_group_leave(self->_reaperGroup);
        });
    }
    if (_isWindowServer) {
        if (pendBytes > (128ull * 1024ull * 1024ull) || pendCount > 512u) {
            [self ninpiaFlushReaperBoundedMs:16u];
        }
    } else if (pendBytes > (256ull * 1024ull * 1024ull) || pendCount > 1024u) {
        [self ninpiaFlushReaperBoundedMs:50u];
    }
}

- (void)ninpiaAsyncFreeBo:(ninpia_bo_t *)bo
           deallocator:(void (^)(void *, NSUInteger))deallocator
               hostPtr:(void *)hostPtr
                length:(NSUInteger)length
{
    if (!bo) {
        if (deallocator) {
            deallocator(hostPtr, length);
        }
        return;
    }
    if (_drainingDealloc || !_reaperQueue || !_reaperGroup || !_reaperLockInit || !_dev ||
        ninpia_on_device_reaper_queue(self)) {
        ninpia_bo_free(_dev, bo);
        if (deallocator) {
            deallocator(hostPtr, length);
        }
        return;
    }
    NinpiaReapItem item{};
    item.bo = bo;
    item.deallocator = [deallocator copy];
    item.hostPtr = hostPtr;
    item.length = length;
    item.bytes = bo->size;
    [self ninpiaEnqueueReapItem:std::move(item) boCount:1u];
}

- (void)ninpiaFlushReaperBoundedMs:(uint32_t)timeoutMs
{
    if (!_reaperGroup || ninpia_on_device_reaper_queue(self)) {
        return;
    }
    const dispatch_time_t dl = (timeoutMs == 0u)
        ? DISPATCH_TIME_FOREVER
        : dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeoutMs) * 1000000ll);
    (void)dispatch_group_wait(_reaperGroup, dl);
}

- (void)ninpiaRegisterPendingDccClear:(NinpiaMTLTexture *)tex
{
    if (!tex || !_lockInit || _drainingDealloc) {
        return;
    }
    pthread_mutex_lock(&_lock);
    if (_pendingDccClears) {
        [_pendingDccClears addObject:tex];
        _pendingDccClearCount.store(static_cast<uint32_t>(_pendingDccClears.count),
                                    std::memory_order_release);
    }
    pthread_mutex_unlock(&_lock);
}

- (NSArray<NinpiaMTLTexture *> *)ninpiaTakePendingDccClears
{
    if (!_lockInit || _drainingDealloc ||
        _pendingDccClearCount.load(std::memory_order_acquire) == 0u) {
        return nil;
    }
    NSArray<NinpiaMTLTexture *> *out = nil;
    pthread_mutex_lock(&_lock);
    if (_pendingDccClears && _pendingDccClears.count > 0u) {
        out = [_pendingDccClears allObjects];
        [_pendingDccClears removeAllObjects];
    }
    _pendingDccClearCount.store(0u, std::memory_order_release);
    pthread_mutex_unlock(&_lock);
    return out;
}

- (void)ninpiaRecycleOrFreeBo:(ninpia_bo_t *)bo storageMode:(MTLStorageMode)mode timeoutGen:(uint64_t)gen
{
    if (!bo || !_dev) {
        return;
    }
    const uint32_t maxEntries = (_memPolicy.bo_cache_max_entries < kNinpiaBoCacheMaxEntries)
                                    ? _memPolicy.bo_cache_max_entries
                                    : kNinpiaBoCacheMaxEntries;
    const uint64_t maxBytes = _memPolicy.bo_cache_max_bytes;
    const bool eligible =
        _lockInit &&
        !_drainingDealloc &&
        maxEntries > 0u &&
        maxBytes > 0ull &&
        !bo->is_host_import &&
        bo->is_high_va &&
        bo->size >= _memPolicy.bo_cache_min_bytes &&
        bo->size <= _memPolicy.bo_cache_max_single &&
        bo->size <= maxBytes &&
        gen == _gpuTimeoutGen.load(std::memory_order_acquire);
    if (!eligible) {
        [self ninpiaAsyncFreeBo:bo holdIOSurface:nullptr];
        return;
    }

    ninpia_bo_t *toFree[kNinpiaBoCacheMaxEntries] = {};
    uint32_t freeCount = 0u;
    bool rejected = false;
    const uint64_t nowNs = ninpia_uptime_ns();

    pthread_mutex_lock(&_lock);
    if (gen != _gpuTimeoutGen.load(std::memory_order_acquire)) {
        rejected = true;
    } else {
        uint32_t drop = 0u;
        uint64_t bytes = _boCacheBytes;
        while (drop < _boCacheCount &&
               ((_boCacheCount - drop) >= maxEntries ||
                (bytes + bo->size) > maxBytes ||
                ninpia_mem_age_expired(nowNs, _boCache[drop].cachedNs, _memPolicy.bo_cache_ttl_ns))) {
            ninpia_bo_t *evict = _boCache[drop].bo;
            if (evict) {
                if (bytes >= evict->size) {
                    bytes -= evict->size;
                } else {
                    bytes = 0u;
                }
                toFree[freeCount++] = evict;
            }
            ++drop;
        }
        if (drop > 0u) {
            const uint32_t keep = _boCacheCount - drop;
            if (keep > 0u) {
                memmove(&_boCache[0], &_boCache[drop],
                        static_cast<size_t>(keep) * sizeof(ninpia_cached_bo_t));
            }
            for (uint32_t k = keep; k < _boCacheCount; ++k) {
                _boCache[k] = ninpia_cached_bo_t{};
            }
            _boCacheCount = keep;
            _boCacheBytes = bytes;
        }
        _boCache[_boCacheCount++] = ninpia_cached_bo_t{
            bo, mode, (bo->domain == NINPIA_AMDGPU_GEM_DOMAIN_VRAM), nowNs
        };
        _boCacheBytes += bo->size;
    }
    pthread_mutex_unlock(&_lock);

    if (rejected) {
        [self ninpiaAsyncFreeBo:bo holdIOSurface:nullptr];
        return;
    }
    if (freeCount > 0u) {
        [self ninpiaAsyncFreeBoBatch:toFree count:freeCount];
    }
    [self ninpiaArmIdleTrimIfNeeded];
}

- (uint64_t)ninpiaTrimExpiredBoCacheNowNs:(uint64_t)nowNs
{
    if (!_dev || !_lockInit) {
        return 0ull;
    }
    ninpia_bo_t *toFree[kNinpiaBoCacheMaxEntries] = {};
    uint32_t freeCount = 0u;
    uint64_t freedBytes = 0ull;

    pthread_mutex_lock(&_lock);
    uint32_t keep = 0u;
    uint64_t bytes = 0ull;
    for (uint32_t i = 0u; i < _boCacheCount; ++i) {
        ninpia_cached_bo_t e = _boCache[i];
        if (!e.bo) continue;
        if (ninpia_mem_age_expired(nowNs, e.cachedNs, _memPolicy.bo_cache_ttl_ns)) {
            toFree[freeCount++] = e.bo;
            freedBytes += e.bo->size;
        } else {
            _boCache[keep++] = e;
            bytes += e.bo->size;
        }
    }
    for (uint32_t k = keep; k < _boCacheCount; ++k) {
        _boCache[k] = ninpia_cached_bo_t{};
    }
    _boCacheCount = keep;
    _boCacheBytes = bytes;
    pthread_mutex_unlock(&_lock);

    if (freeCount > 0u) {
        if (_drainingDealloc || ninpia_on_device_reaper_queue(self)) {
            ninpia_bo_free_batch(_dev, toFree, freeCount);
        } else {
            [self ninpiaAsyncFreeBoBatch:toFree count:freeCount];
        }
    }
    return freedBytes;
}

- (uint32_t)ninpiaTrimIdleSubmitSlotsNowNs:(uint64_t)nowNs outExtraLive:(uint32_t *)outExtraLive
{
    if (outExtraLive) *outExtraLive = 0u;
    if (!_dev || !_gpuLockInit || _drainingDealloc) {
        return 0u;
    }
    if (pthread_mutex_trylock(&_gpuSubmitLock) != 0) {
        if (outExtraLive) *outExtraLive = 1u; /* busy: retry next trim tick */
        return 0u;
    }
    ninpia_bo_t *toFree[kNinpiaSubmitRingSlots * 2u] = {};
    uint32_t freeCount = 0u;
    uint32_t extraLive = 0u;
    uint32_t trimmedSlots = 0u;
    for (uint32_t si = 1u; si < kNinpiaSubmitRingSlots; ++si) {
        ninpia_submit_slot_t *s = &_submitSlots[si];
        const bool hasBos = (s->ring_bo != nullptr || s->ib_bo != nullptr);
        if (!hasBos) continue;
        const uint64_t pseq = s->pending_seq.load(std::memory_order_acquire);
        const uint64_t lastNs = s->last_used_ns.load(std::memory_order_relaxed);
        if (ninpia_mem_submit_slot_evictable(si, pseq, hasBos, nowNs, lastNs,
                                          _memPolicy.submit_slot_idle_ttl_ns)) {
            if (s->ring_bo) {
                toFree[freeCount++] = s->ring_bo;
                s->ring_bo = nullptr;
            }
            if (s->ib_bo) {
                toFree[freeCount++] = s->ib_bo;
                s->ib_bo = nullptr;
                s->ib_next_slot = 0u;
            }
            s->last_used_ns.store(0ull, std::memory_order_relaxed);
            ++trimmedSlots;
        } else {
            ++extraLive;
        }
    }
    pthread_mutex_unlock(&_gpuSubmitLock);
    if (outExtraLive) *outExtraLive = extraLive;

    if (freeCount > 0u) {
        if (_drainingDealloc || ninpia_on_device_reaper_queue(self)) {
            ninpia_bo_free_batch(_dev, toFree, freeCount);
        } else {
            [self ninpiaAsyncFreeBoBatch:toFree count:freeCount];
        }
    }
    return trimmedSlots;
}

- (void)ninpiaArmIdleTrimIfNeeded
{
    if (_drainingDealloc || !_idleTrimTimer) {
        return;
    }
    if (_idleTrimArmed.load(std::memory_order_relaxed)) {
        return;
    }
    if (!_idleTrimArmed.exchange(true, std::memory_order_acq_rel)) {
        const dispatch_time_t when = dispatch_time(
            DISPATCH_TIME_NOW, static_cast<int64_t>(_memPolicy.idle_trim_delay_ns));
        dispatch_source_set_timer(_idleTrimTimer,
                                  when,
                                  DISPATCH_TIME_FOREVER,
                                  _memPolicy.idle_trim_leeway_ns);
    }
}

- (void)ninpiaRunIdleTrim
{
    _idleTrimArmed.store(false, std::memory_order_release);
    if (_drainingDealloc || !_dev) {
        return;
    }
    const uint64_t nowNs = ninpia_uptime_ns();
    uint64_t freedBytes = 0ull;
    /* Coalesce ALL BO frees across IOSurface eviction, volatile purge, and idle slab
     * reclamation into 16-BO NINPIA_SEL_VM_MAP_BATCH calls instead of single-BO traps. */
    [self ninpiaBeginInlineReapBatch];

    /* 1. Prune dead, volatile, and idle-TTL IOSurface cache entries (unwiring host BOs). */
    size_t ioSurfRemain = 0u;
    if (_ioSurfLockInit) {
        @autoreleasepool {
            NSMutableArray *evicted = [NSMutableArray array];
            pthread_mutex_lock(&_ioSurfLock);
            [self ninpiaPruneIOSurfaceCacheLocked:NO checkIdleTtl:YES nowNs:nowNs evicted:evicted];
            ioSurfRemain = _ioSurfKeep.size();
            pthread_mutex_unlock(&_ioSurfLock);
            for (NinpiaIOSurfaceBacking *b in evicted) {
                if (b) {
                    freedBytes += b->_surfAllocSize;
                }
            }
            /* On _reaperQueue inside ninpiaBeginInlineReapBatch, ARC deallocs push BOs into _reaperInlineItems. */
            [evicted removeAllObjects];
        }
    }

    /* 2. Free expired _boCache entries (untouched >= bo_cache_ttl_ns). */
    freedBytes += [self ninpiaTrimExpiredBoCacheNowNs:nowNs];

    /* 3. Proactively purge MTLPurgeableStateVolatile resources idle >= volatile_idle_ttl_ns. */
    freedBytes += [self ninpiaPurgeVolatileResourcesOlderThanNs:_memPolicy.volatile_idle_ttl_ns
                                                 targetBytes:0ull];

    /* 4. Reclaim idle slabs, retired timeout quarantine & extra submit slots [1..7] when GPU is quiescent. */
    const bool gpuIdle = ([self ninpiaIsGpuIdle] == YES);
    uint32_t extraSlotsLive = 0u;
    if (gpuIdle) {
        (void)[self ninpiaReclaimIdleSlabs];
        [self ninpiaTryReclaimQuarantine];
        (void)[self ninpiaTrimIdleSubmitSlotsNowNs:nowNs outExtraLive:&extraSlotsLive];
    } else {
        extraSlotsLive = 1u; /* GPU active: recheck next tick */
    }
    [self ninpiaEndInlineReapBatch];

    uint32_t boRemain = 0u;
    if (_lockInit) {
        pthread_mutex_lock(&_lock);
        boRemain = _boCacheCount;
        pthread_mutex_unlock(&_lock);
    }
    size_t volRemain = 0u;
    if (_volatileLockInit) {
        pthread_mutex_lock(&_volatileLock);
        volRemain = _volatileResources ? _volatileResources.count : 0u;
        pthread_mutex_unlock(&_volatileLock);
    }

    _idleTrimRuns.fetch_add(1ull, std::memory_order_relaxed);
    if (freedBytes > 0ull) {
        _idleTrimFreedBytes.fetch_add(freedBytes, std::memory_order_relaxed);
    }

    if (ninpia_mem_should_rearm_idle_trim(boRemain, ioSurfRemain, volRemain,
                                       extraSlotsLive, !gpuIdle)) {
        [self ninpiaArmIdleTrimIfNeeded];
    }
}

- (void)ninpiaDrainBoCache
{
    if (!_dev) {
        return;
    }
    ninpia_bo_t *toFree[kNinpiaBoCacheMaxEntries] = {};
    uint32_t freeCount = 0u;
    if (_lockInit) {
        pthread_mutex_lock(&_lock);
        for (uint32_t i = 0u; i < _boCacheCount; ++i) {
            if (_boCache[i].bo) {
                toFree[freeCount++] = _boCache[i].bo;
            }
            _boCache[i] = ninpia_cached_bo_t{};
        }
        _boCacheCount = 0u;
        _boCacheBytes = 0u;
        pthread_mutex_unlock(&_lock);
    } else {
        for (uint32_t i = 0u; i < _boCacheCount; ++i) {
            if (_boCache[i].bo) {
                toFree[freeCount++] = _boCache[i].bo;
            }
            _boCache[i] = ninpia_cached_bo_t{};
        }
        _boCacheCount = 0u;
        _boCacheBytes = 0u;
    }
    if (freeCount > 0u) {
        if (_drainingDealloc) {
            ninpia_bo_free_batch(_dev, toFree, freeCount);
        } else {
            [self ninpiaAsyncFreeBoBatch:toFree count:freeCount];
        }
    }
}

- (uint32_t)ninpiaReclaimIdleSlabs
{
    uint32_t freed = 0u;
    if (_slabPoolsInit) {
        freed += ninpia_slab_pool_reclaim_idle(&_sharedSlabPool);
        freed += ninpia_slab_pool_reclaim_idle(&_privateSlabPool);
        freed += ninpia_slab_pool_reclaim_idle(&_isaSlabPool);
    }
    if (_srdSlabPoolInit) {
        freed += ninpia_slab_pool_reclaim_idle(&_srdSlabPool);
    }
    return freed;
}

- (void)ninpiaRegisterVolatileResource:(id)res
{
    if (!res || !_volatileLockInit || _drainingDealloc) {
        return;
    }
    pthread_mutex_lock(&_volatileLock);
    if (_volatileResources) {
        [_volatileResources addObject:res];
    }
    pthread_mutex_unlock(&_volatileLock);
}

- (void)ninpiaUnregisterVolatileResource:(id)res
{
    if (!res || !_volatileLockInit) {
        return;
    }
    pthread_mutex_lock(&_volatileLock);
    if (_volatileResources) {
        [_volatileResources removeObject:res];
    }
    pthread_mutex_unlock(&_volatileLock);
}

- (uint64_t)ninpiaPurgeVolatileResourcesOlderThanNs:(uint64_t)minAgeNs targetBytes:(uint64_t)targetBytes
{
    if (!_volatileLockInit) {
        return 0ull;
    }
    NSArray *snapshot = nil;
    pthread_mutex_lock(&_volatileLock);
    if (_volatileResources && _volatileResources.count > 0u) {
        snapshot = [_volatileResources allObjects];
    }
    pthread_mutex_unlock(&_volatileLock);
    if (!snapshot || snapshot.count == 0u) {
        return 0ull;
    }

    const uint64_t nowNs = (minAgeNs > 0ull) ? ninpia_uptime_ns() : 0ull;
    uint64_t reclaimed = 0ull;
    for (id obj in snapshot) {
        uint64_t freed = 0ull;
        if ([obj isKindOfClass:[NinpiaMTLBuffer class]]) {
            freed = [static_cast<NinpiaMTLBuffer *>(obj) ninpiaPurgeIfVolatileOlderThanNs:nowNs minAgeNs:minAgeNs];
        } else if ([obj isKindOfClass:[NinpiaMTLTexture class]]) {
            freed = [static_cast<NinpiaMTLTexture *>(obj) ninpiaPurgeIfVolatileOlderThanNs:nowNs minAgeNs:minAgeNs];
        } else if ([obj isKindOfClass:[NinpiaMTLHeap class]]) {
            freed = [static_cast<NinpiaMTLHeap *>(obj) ninpiaPurgeIfVolatileOlderThanNs:nowNs minAgeNs:minAgeNs];
        }
        reclaimed += freed;
        if (targetBytes > 0ull && reclaimed >= targetBytes) {
            break;
        }
    }
    if (reclaimed > 0ull) {
        _purgedBytesTotal.fetch_add(reclaimed, std::memory_order_relaxed);
    }
    return reclaimed;
}

- (uint64_t)ninpiaPurgeVolatileResourcesTargetBytes:(uint64_t)targetBytes
{
    return [self ninpiaPurgeVolatileResourcesOlderThanNs:0ull targetBytes:targetBytes];
}

- (uint64_t)ninpiaHandleMemoryPressureFlags:(unsigned long)flags
{
    if (_drainingDealloc) {
        return 0ull;
    }
    _memPressureEvents.fetch_add(1u, std::memory_order_relaxed);
    const uint64_t before = ninpia_dev_live_bo_bytes(_dev);
    [self ninpiaDrainBoCache];
    (void)[self ninpiaReclaimIdleSlabs];
    uint64_t purged = [self ninpiaPurgeVolatileResourcesTargetBytes:0ull];
    if ((flags & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0ul) {
        [self ninpiaDrainIOSurfaceCache];
        [self ninpiaFlushReaperBoundedMs:_isWindowServer ? 50u : 500u];
    }
    const uint64_t after = ninpia_dev_live_bo_bytes(_dev);
    const uint64_t delta = (before > after) ? (before - after) : 0ull;
    const uint64_t total = (delta > purged) ? delta : purged;
    if (ninpia_diag_level() >= 1) {
        ninpia_diag_log("memoryPressure(flags=0x%lx): purged=%llu reclaimed=%llu live=%llu",
                     flags,
                     static_cast<unsigned long long>(purged),
                     static_cast<unsigned long long>(total),
                     static_cast<unsigned long long>(after));
    }
    return total;
}

- (void)ninpiaDrainCachesForBoPressure
{
    [self ninpiaDrainIOSurfaceCache];
    [self ninpiaDrainBoCache];
    _internalBlitQueue = nil;
    /* NEVER nil or drop _pendingDccClears here: _pendingDccClears is a weak NSHashTable
     * tracking live recycled Private DCC textures awaiting GPU CP_DMA metadata zero-fill!
     * Clearing or nulling it permanently breaks DCC clears for the rest of process lifetime. */
    (void)[self ninpiaReclaimIdleSlabs];
    [self ninpiaTryReclaimQuarantine];
    (void)[self ninpiaPurgeVolatileResourcesTargetBytes:0ull];
    /* Wait briefly for async reaper frees to release VRAM/GTT handles, bounded so
     * WindowServer's main thread can never hit the 40s watchdog if a GPU fence stalls. */
    [self ninpiaFlushReaperBoundedMs:_isWindowServer ? 150u : 2000u];
}

static inline uint64_t ninpia_iosurf_backing_bytes(NinpiaIOSurfaceBacking *b)
{
    if (!b) return 0ull;
    const size_t planeCount = b->_iosurface ? IOSurfaceGetPlaneCount(b->_iosurface) : 0u;
    return ninpia_mem_iosurf_counted_bytes(
        static_cast<uint64_t>(b->_surfAllocSize),
        static_cast<uint64_t>(b->_width),
        static_cast<uint64_t>(b->_height),
        b->_bpe,
        planeCount);
}

static inline NSString *ninpia_iosurf_live_key(const NinpiaIOSurfKey &k)
{
    return [NSString stringWithFormat:@"%u/%u/%ux%u/%u",
            k.surfId, k.plane, k.width, k.height, k.bpe];
}

/* Called strictly with _ioSurfLock held. Maintains honest O(1) _ioSurfCountedBytes
 * (no WindowServer 0-byte exemption) and monotonic _lastUseTick + _lastUseNs stamps. */
- (void)ninpiaIOSurfKeepInsertLocked:(NinpiaIOSurfaceBacking *)backing forKey:(const NinpiaIOSurfKey &)key
{
    if (!backing) {
        return;
    }
    const uint64_t nowNs = ninpia_uptime_ns();
    auto it = _ioSurfKeep.find(key);
    NinpiaIOSurfaceBacking *old = (it != _ioSurfKeep.end()) ? it->second : nil;
    if (old == backing) {
        backing->_lastUseTick = ++_ioSurfTick;
        backing->_lastUseNs = nowNs;
        return;
    }
    if (old) {
        const uint64_t ob = old->_countedBytes;
        _ioSurfCountedBytes = (_ioSurfCountedBytes > ob) ? (_ioSurfCountedBytes - ob) : 0ull;
        old->_countedBytes = 0ull;
    }
    const uint64_t cb = ninpia_iosurf_backing_bytes(backing);
    backing->_countedBytes = cb;
    backing->_lastUseTick = ++_ioSurfTick;
    backing->_lastUseNs = nowNs;
    _ioSurfCountedBytes += cb;
    if (it != _ioSurfKeep.end()) {
        it->second = backing;
    } else {
        _ioSurfKeep.emplace(key, backing);
    }
}

- (void)ninpiaIOSurfKeepRemoveKeyLocked:(const NinpiaIOSurfKey &)key
{
    auto it = _ioSurfKeep.find(key);
    if (it == _ioSurfKeep.end()) {
        return;
    }
    NinpiaIOSurfaceBacking *old = it->second;
    if (old) {
        const uint64_t ob = old->_countedBytes;
        _ioSurfCountedBytes = (_ioSurfCountedBytes > ob) ? (_ioSurfCountedBytes - ob) : 0ull;
        old->_countedBytes = 0ull;
    }
    _ioSurfKeep.erase(it);
}

/* Called strictly with _ioSurfLock held. Appends evicted backings to `outEvicted` so
 * their -dealloc (ninpiaRecycleOrFreeBo: / ninpia_bo_free) runs strictly outside _ioSurfLock. */
- (void)ninpiaPruneIOSurfaceCacheLocked:(BOOL)drainAll
                        checkIdleTtl:(BOOL)checkIdleTtl
                               nowNs:(uint64_t)nowNs
                             evicted:(NSMutableArray *)outEvicted
{
    if (_ioSurfKeep.empty()) {
        _ioSurfCountedBytes = 0ull;
        return;
    }
    if (drainAll) {
        for (const auto &kv : _ioSurfKeep) {
            NinpiaIOSurfaceBacking *b = kv.second;
            if (b) {
                b->_countedBytes = 0ull;
                [outEvicted addObject:b];
            }
        }
        _ioSurfKeep.clear();
        _ioSurfCountedBytes = 0ull;
        return;
    }

    const bool overBytes = (_ioSurfCountedBytes > _ioSurfMaxBytes);
    const bool overCount = (_ioSurfKeep.size() > _ioSurfMaxCount);
    const bool periodic = checkIdleTtl ||
                          ((++_ioSurfMissCounter & _memPolicy.iosurf_pass1_miss_mask) == 0u);
    if (!overBytes && !overCount && !periodic) {
        return;
    }

    /* Pass 1: exact selfCount dead-surface eviction + volatile/empty IOSurface unwiring +
     * optional idle-TTL eviction (on demand-armed idle trim). */
    std::unordered_map<uint32_t, uint32_t> selfCount;
    selfCount.reserve(_ioSurfKeep.size());
    for (const auto &kv : _ioSurfKeep) {
        NinpiaIOSurfaceBacking *b = kv.second;
        if (!b || !b->_iosurface) continue;
        if (b->_surfId != 0u) {
            selfCount[b->_surfId] += 1u;
        }
    }
    std::vector<NinpiaIOSurfKey> deadKeys;
    for (const auto &kv : _ioSurfKeep) {
        NinpiaIOSurfaceBacking *b = kv.second;
        if (!b || !b->_iosurface) {
            deadKeys.push_back(kv.first);
            continue;
        }
        const CFIndex rc = CFGetRetainCount(b->_iosurface);
        const auto it = (b->_surfId != 0u) ? selfCount.find(b->_surfId) : selfCount.end();
        const uint32_t mine = (it != selfCount.end()) ? it->second : 1u;
        const bool inUse = (rc <= static_cast<CFIndex>(mine))
                               ? (IOSurfaceIsInUse(b->_iosurface) ? true : false)
                               : false;
        const bool isLive = (rc > static_cast<CFIndex>(mine) || inUse);
        uint32_t pstate = NINPIA_IOSURF_PURGE_NONVOLATILE;
        if (ninpia_mem_iosurf_should_query_purgeable(nowNs, b->_lastUseNs, isLive,
                                                  checkIdleTtl ? true : false, &_memPolicy)) {
            if (IOSurfaceSetPurgeable(b->_iosurface, kIOSurfacePurgeableKeepCurrent, &pstate) !=
                kIOReturnSuccess) {
                pstate = NINPIA_IOSURF_PURGE_NONVOLATILE;
            }
        }
        const int reason = ninpia_mem_iosurf_evict_reason_ex(
            nowNs,
            b->_lastUseNs,
            b->_countedBytes,
            static_cast<int64_t>(rc),
            mine,
            inUse,
            static_cast<int>(pstate),
            checkIdleTtl ? true : false,
            &_memPolicy);
        if (reason != NINPIA_IOSURF_KEEP) {
            deadKeys.push_back(kv.first);
        }
    }
    for (const NinpiaIOSurfKey &k : deadKeys) {
        auto it = _ioSurfKeep.find(k);
        if (it != _ioSurfKeep.end()) {
            if (it->second) {
                [outEvicted addObject:it->second];
            }
            [self ninpiaIOSurfKeepRemoveKeyLocked:k];
        }
    }

    if (_ioSurfCountedBytes <= _ioSurfMaxBytes && _ioSurfKeep.size() <= _ioSurfMaxCount) {
        return;
    }

    /* Pass 2: bounded dynamic RAM-scaled true LRU cap (sorted once by _lastUseTick). */
    std::vector<std::pair<uint64_t, NinpiaIOSurfKey>> order;
    order.reserve(_ioSurfKeep.size());
    for (const auto &kv : _ioSurfKeep) {
        NinpiaIOSurfaceBacking *b = kv.second;
        order.emplace_back(b ? b->_lastUseTick : 0ull, kv.first);
    }
    std::sort(order.begin(), order.end(),
              [](const std::pair<uint64_t, NinpiaIOSurfKey> &a,
                 const std::pair<uint64_t, NinpiaIOSurfKey> &b) {
                  return a.first < b.first;
              });
    std::vector<uint8_t> removed(order.size(), 0u);

    if (_ioSurfCountedBytes > _ioSurfMaxBytes) {
        for (size_t i = 0u; i < order.size(); ++i) {
            if (_ioSurfCountedBytes <= _ioSurfMaxBytes) break;
            if (removed[i]) continue;
            const NinpiaIOSurfKey &k = order[i].second;
            auto it = _ioSurfKeep.find(k);
            if (it != _ioSurfKeep.end() && it->second && it->second->_countedBytes > 0ull) {
                [outEvicted addObject:it->second];
                [self ninpiaIOSurfKeepRemoveKeyLocked:k];
                removed[i] = 1u;
            }
        }
    }
    if (_ioSurfKeep.size() > _ioSurfMaxCount) {
        for (size_t i = 0u; i < order.size(); ++i) {
            if (_ioSurfKeep.size() <= _ioSurfMaxCount) break;
            if (removed[i]) continue;
            const NinpiaIOSurfKey &k = order[i].second;
            auto it = _ioSurfKeep.find(k);
            if (it != _ioSurfKeep.end()) {
                if (it->second) {
                    [outEvicted addObject:it->second];
                }
                [self ninpiaIOSurfKeepRemoveKeyLocked:k];
            }
            removed[i] = 1u;
        }
    }
}

- (void)ninpiaPruneIOSurfaceCacheLocked:(BOOL)drainAll evicted:(NSMutableArray *)outEvicted
{
    [self ninpiaPruneIOSurfaceCacheLocked:drainAll checkIdleTtl:NO nowNs:ninpia_uptime_ns() evicted:outEvicted];
}

- (void)ninpiaDrainIOSurfaceCache
{
    if (!_ioSurfLockInit) {
        return;
    }
    @autoreleasepool {
        NSMutableArray *evicted = [NSMutableArray array];
        pthread_mutex_lock(&_ioSurfLock);
        [self ninpiaPruneIOSurfaceCacheLocked:YES evicted:evicted];
        pthread_mutex_unlock(&_ioSurfLock);
        if (!_drainingDealloc && evicted.count > 0u) {
            [self ninpiaReapObjectsAsync:evicted];
        }
    }
}

/* --------------------------------------------------------------------------
 * Device identity, capabilities & SPI helpers
 * -------------------------------------------------------------------------- */
- (NSString *)name
{
    const char *envName = getenv("NINPIA_MTL_DEVICE_NAME");
    if (envName && envName[0] != '\0') {
        return [NSString stringWithUTF8String:envName];
    }
    return _deviceName ?: @"AMD Radeon 780M (NinpiaMetal)";
}

- (NSString *)vendorName
{
    return @"AMD";
}

- (uint64_t)registryID
{
    return _registryID;
}

- (MTLArchitecture *)architecture
{
    static MTLArchitecture *cachedArch = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        Class cls = objc_getClass("MTLArchitecture");
        Ivar nameIvar = cls ? class_getInstanceVariable(cls, "_name") : nullptr;
        if (!cls || !nameIvar) {
            return;
        }
        id obj = [[cls alloc] init];
        if (!obj) {
            return;
        }
        object_setIvar(obj, nameIvar, @"ninpia_gfx1103");
        cachedArch = (MTLArchitecture *)obj;
    });
    return cachedArch;
}

- (id)targetDeviceArchitecture
{
    static id cachedTargetArch = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        Class cls = NSClassFromString(@"MTLTargetDeviceArchitecture");
        if (!cls) {
            return;
        }
        id arch = [cls new];
        if (!arch) {
            return;
        }
        typedef void (*SetUintFn)(id, SEL, unsigned int);
        SEL setCpu = sel_registerName("setCpuType:");
        SEL setSub = sel_registerName("setSubType:");
        if ([arch respondsToSelector:setCpu]) {
            reinterpret_cast<SetUintFn>(objc_msgSend)(arch, setCpu, 0x01000016u); /* AIR64 */
        }
        if ([arch respondsToSelector:setSub]) {
            reinterpret_cast<SetUintFn>(objc_msgSend)(arch, setSub, 0u);
        }
        cachedTargetArch = arch;
    });
    return cachedTargetArch;
}

- (NSUInteger)featureProfile
{
    return 10002u;
}

- (NSUInteger)singleFPConfig { return 0u; }
- (NSUInteger)doubleFPConfig { return 0u; }

- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)hasUnifiedMemory { return YES; }
- (uint64_t)recommendedMaxWorkingSetSize {
    return _recommendedMaxWorkingSetSize ? _recommendedMaxWorkingSetSize : kNinpiaMaxWorkingSet;
}
- (NSUInteger)maxBufferLength {
    return _maxBufferLength ? _maxBufferLength : kNinpiaMaxBufferLength;
}

- (MTLSize)maxThreadsPerThreadgroup
{
    const NSUInteger m = _maxThreadsPerTG ? _maxThreadsPerTG : 1024u;
    return MTLSizeMake(m, m, m);
}

- (NSUInteger)maxThreadgroupMemoryLength { return kNinpiaMaxTGMemLength; }

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily
{
    switch (gpuFamily) {
    case MTLGPUFamilyCommon1:
    case MTLGPUFamilyCommon2:
    case MTLGPUFamilyCommon3:
    case MTLGPUFamilyMac2:
    case MTLGPUFamilyMetal3:
        return YES;
    default:
        return NO;
    }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet
{
    switch (featureSet) {
    case MTLFeatureSet_macOS_GPUFamily1_v1:
    case MTLFeatureSet_macOS_GPUFamily1_v2:
    case MTLFeatureSet_macOS_GPUFamily1_v3:
    case MTLFeatureSet_macOS_GPUFamily1_v4:
    case MTLFeatureSet_macOS_GPUFamily2_v1:
    case MTLFeatureSet_macOS_ReadWriteTextureTier2:
        return YES;
    default:
        return NO;
    }
}
#pragma clang diagnostic pop

- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }

- (NSUInteger)currentAllocatedSize
{
    return static_cast<NSUInteger>(ninpia_dev_live_bo_bytes(_dev));
}

- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supportsPullModelInterpolation { return YES; }
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsShaderBarycentricCoordinates { return YES; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (BOOL)areProgrammableSamplePositionsSupported { return YES; }
- (BOOL)supportsDynamicAttributeStride { return YES; }
- (BOOL)isDynamicAttributeStrideSupported { return YES; }
- (BOOL)supportsRaytracing { return YES; }
- (BOOL)supportsRaytracingFromRender { return YES; }
- (BOOL)supportsDynamicLibraries { return YES; }
- (BOOL)supportsRenderDynamicLibraries { return YES; }
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount { return (sampleCount == 1u || sampleCount == 2u || sampleCount == 4u || sampleCount == 8u); }
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return [self supportsTextureSampleCount:sampleCount]; }
- (BOOL)supports32bpcMSAATextures { return YES; }
- (BOOL)supportsBlackOrWhiteSamplerBorderColors { return YES; }
- (BOOL)supportsMirrorClampToEdgeSamplerMode { return YES; }
- (BOOL)supportsCustomBorderColor { return YES; }
- (BOOL)isCustomBorderColorSupported { return YES; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (BOOL)supportsForceSeamsOnCubemaps { return NO; }
- (NSUInteger)maxConstantBufferArguments { return 31u; }
- (NSUInteger)maxComputeBuffers { return 31u; }
- (NSUInteger)maxTextureWidth2D { return 16384u; }
- (NSUInteger)maxTextureHeight2D { return 16384u; }
- (NSUInteger)maxTextureWidth3D { return 2048u; }
- (NSUInteger)maxTextureHeight3D { return 2048u; }
- (NSUInteger)maxTextureDepth3D { return 2048u; }
- (NSUInteger)maxTextureBufferWidth { return 16384u; }
- (NSUInteger)halfFPConfig { return 0u; }
- (BOOL)metalAssertionsEnabled { return NO; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { (void)enabled; }
- (uint64_t)dedicatedMemorySize {
    const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
    if (info && info->vram_vis_total > 0ull) {
        return info->vram_vis_total;
    }
    return 512ull * 1024ull * 1024ull;
}
- (NSUInteger)maxTextureLayers { return 2048u; }
- (NSUInteger)maxComputeThreadgroupMemory { return 65536u; }
- (NSUInteger)gpuCoreCount {
    const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
    if (info) {
        if (info->pci_device_id == 0x15C8u) return 4u; /* Radeon 740M (Phoenix2, 4 CU) */
        if (info->pci_device_id == 0x15BFu &&
            (info->pci_revision_id == 0xC2u || info->pci_revision_id == 0xC6u ||
             info->pci_revision_id == 0xC8u || info->pci_revision_id == 0xD2u ||
             info->pci_revision_id == 0xD6u || info->pci_revision_id == 0xD8u)) {
            return 8u; /* Radeon 760M (8 CU) */
        }
    }
    return 12u; /* Radeon 780M (12 RDNA3 CUs) */
}
- (BOOL)supportsInt64 { return YES; }
- (BOOL)isQuadDataSharingSupported { return YES; }
- (uint64_t)getTimestampFrequency { return 1000000000ull; }
- (uint64_t)queryTimestampFrequency { return 1000000000ull; }
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    [self ninpiaEnsureGpuTimestampCalibrated];
    uint64_t gtick = 0ull, cns = 0ull;
    if ([self ninpiaSampleHardwareGpuTimestamp:&gtick cpuNs:&cns]) {
        if (cpuTimestamp) *cpuTimestamp = cns;
        if (gpuTimestamp) *gpuTimestamp = [self ninpiaGpuTickToNs:gtick];
        return;
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (cpuTimestamp) *cpuTimestamp = now;
    if (gpuTimestamp) *gpuTimestamp = now;
}
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    if (!positions || count == 0u) return;
    float xy[NINPIA_MSAA_MAX_SAMPLES * 2u] = {};
    if (ninpia_msaa_default_positions(static_cast<uint32_t>(count), xy)) {
        for (NSUInteger i = 0u; i < count; ++i) {
            positions[i] = MTLSamplePositionMake(xy[i * 2u + 0u], xy[i * 2u + 1u]);
        }
    } else {
        for (NSUInteger i = 0u; i < count; ++i) {
            positions[i] = MTLSamplePositionMake(0.5f, 0.5f);
        }
    }
}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 256u; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 256u; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 4096u; }

- (nullable id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments
{
    if (!arguments || arguments.count == 0u) {
        return nil;
    }
    return [[NinpiaMTLArgumentEncoder alloc] initWithDevice:self arguments:arguments];
}

- (nullable id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                                                maxCommandCount:(NSUInteger)maxCount
                                                                        options:(MTLResourceOptions)options
{
    return [[NinpiaMTLIndirectCommandBuffer alloc] initWithDevice:self
                                                    descriptor:descriptor
                                               maxCommandCount:maxCount
                                                       options:options];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)bufferBinding
{
    if (!bufferBinding) {
        return nil;
    }
    if ([bufferBinding isKindOfClass:[NinpiaMTLArgument class]]) {
        NinpiaMTLArgument *arg = static_cast<NinpiaMTLArgument *>(bufferBinding);
        NinpiaMTLStructType *st = arg->_bufStruct ?: (arg->_bufPtr ? arg->_bufPtr->_elemStruct : nil);
        if (st) {
            return [[NinpiaMTLArgumentEncoder alloc] initWithDevice:self
                                                      structType:st
                                                   encodedLength:arg->_bufSize
                                                       alignment:arg->_bufAlign];
        }
    }
    if ([bufferBinding respondsToSelector:@selector(bufferStructType)]) {
        id st = bufferBinding.bufferStructType;
        if ([st isKindOfClass:[NinpiaMTLStructType class]]) {
            const NSUInteger sz = [bufferBinding respondsToSelector:@selector(bufferDataSize)]
                                      ? bufferBinding.bufferDataSize
                                      : 0u;
            const NSUInteger al = [bufferBinding respondsToSelector:@selector(bufferAlignment)]
                                      ? bufferBinding.bufferAlignment
                                      : 8u;
            return [[NinpiaMTLArgumentEncoder alloc] initWithDevice:self
                                                      structType:static_cast<NinpiaMTLStructType *>(st)
                                                   encodedLength:sz
                                                       alignment:al];
        }
    }
    return nil;
}
- (uint64_t)maxTransferRate { return 0ull; }
- (MTLDeviceLocation)location { return MTLDeviceLocationBuiltIn; }
- (NSUInteger)locationNumber { return 0u; }
- (uint64_t)peerGroupID { return 0ull; }
- (uint32_t)peerIndex { return 0u; }
- (uint32_t)peerCount { return 0u; }
- (NSUInteger)sparseTileSizeInBytes { return static_cast<NSUInteger>(NINPIA_SPARSE_TILE_BYTES); }
- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)sparsePageSize
{
    (void)sparsePageSize;
    return static_cast<NSUInteger>(NINPIA_SPARSE_TILE_BYTES);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
{
    bool dimOk = false;
    ninpia_tex_dim_t dim = ninpia_mtl_tex_type_to_dim(textureType, &dimOk);
    uint32_t bpe = 0u;
    if (!dimOk || !ninpia_mtl_format_info(pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return MTLSizeMake(0u, 0u, 0u);
    }
    const bool isBC = ninpia_mtl_is_bc_format(pixelFormat);
    const uint32_t bw = isBC ? 4u : 1u;
    const uint32_t bh = isBC ? 4u : 1u;
    const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
    const uint32_t cfg = info ? info->gb_addr_config : 0u;
    uint32_t tw = 0u, th = 0u, td = 0u;
    if (ninpia_compute_gfx11_sparse_tile_size(bpe, bw, bh, dim,
                                           static_cast<uint32_t>(sampleCount ? sampleCount : 1u),
                                           cfg, &tw, &th, &td) != 0) {
        return MTLSizeMake(0u, 0u, 0u);
    }
    return MTLSizeMake(tw, th, td);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(MTLSparsePageSize)sparsePageSize
{
    (void)sparsePageSize;
    return [self sparseTileSizeWithTextureType:textureType pixelFormat:pixelFormat sampleCount:sampleCount];
}
- (void)convertSparsePixelRegions:(const MTLRegion *)pixelRegions
                    toTileRegions:(MTLRegion *)tileRegions
                     withTileSize:(MTLSize)tileSize
                    alignmentMode:(MTLSparseTextureRegionAlignmentMode)mode
                       numRegions:(NSUInteger)numRegions
{
    if (!pixelRegions || !tileRegions ||
        tileSize.width == 0u || tileSize.height == 0u || tileSize.depth == 0u) {
        return;
    }
    for (NSUInteger i = 0u; i < numRegions; ++i) {
        const MTLRegion pr = pixelRegions[i];
        const NSUInteger px0 = pr.origin.x, py0 = pr.origin.y, pz0 = pr.origin.z;
        const NSUInteger px1 = px0 + pr.size.width;
        const NSUInteger py1 = py0 + pr.size.height;
        const NSUInteger pz1 = pz0 + pr.size.depth;
        NSUInteger tx0, ty0, tz0, tx1, ty1, tz1;
        if (mode == MTLSparseTextureRegionAlignmentModeInward) {
            tx0 = (px0 + tileSize.width - 1u) / tileSize.width;
            ty0 = (py0 + tileSize.height - 1u) / tileSize.height;
            tz0 = (pz0 + tileSize.depth - 1u) / tileSize.depth;
            tx1 = px1 / tileSize.width;
            ty1 = py1 / tileSize.height;
            tz1 = pz1 / tileSize.depth;
        } else {
            tx0 = px0 / tileSize.width;
            ty0 = py0 / tileSize.height;
            tz0 = pz0 / tileSize.depth;
            tx1 = (px1 + tileSize.width - 1u) / tileSize.width;
            ty1 = (py1 + tileSize.height - 1u) / tileSize.height;
            tz1 = (pz1 + tileSize.depth - 1u) / tileSize.depth;
        }
        tileRegions[i].origin = MTLOriginMake(tx0, ty0, tz0);
        tileRegions[i].size = MTLSizeMake((tx1 > tx0) ? (tx1 - tx0) : 0u,
                                          (ty1 > ty0) ? (ty1 - ty0) : 0u,
                                          (tz1 > tz0) ? (tz1 - tz0) : 0u);
    }
}
- (void)convertSparseTileRegions:(const MTLRegion *)tileRegions
                  toPixelRegions:(MTLRegion *)pixelRegions
                    withTileSize:(MTLSize)tileSize
                      numRegions:(NSUInteger)numRegions
{
    if (!tileRegions || !pixelRegions) return;
    for (NSUInteger i = 0u; i < numRegions; ++i) {
        const MTLRegion tr = tileRegions[i];
        pixelRegions[i].origin = MTLOriginMake(tr.origin.x * tileSize.width,
                                               tr.origin.y * tileSize.height,
                                               tr.origin.z * tileSize.depth);
        pixelRegions[i].size = MTLSizeMake(tr.size.width * tileSize.width,
                                           tr.size.height * tileSize.height,
                                           tr.size.depth * tileSize.depth);
    }
}
- (NSArray<id<MTLCounterSet>> *)counterSets {
    return _timestampCounterSet ? @[_timestampCounterSet] : @[];
}
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    switch (samplingPoint) {
    case MTLCounterSamplingPointAtStageBoundary:
    case MTLCounterSamplingPointAtDrawBoundary:
    case MTLCounterSamplingPointAtDispatchBoundary:
    case MTLCounterSamplingPointAtBlitBoundary:
        return YES;
    default:
        return NO;
    }
}
- (nullable id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor
                                                                      error:(NSError *__autoreleasing *)error {
    return [[NinpiaMTLCounterSampleBuffer alloc] initWithDevice:self descriptor:descriptor error:error];
}
- (BOOL)supportsPlacementSparse { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)shouldMaximizeConcurrentCompilation
{
    return _shouldMaximizeConcurrentCompilation.load(std::memory_order_acquire) ? YES : NO;
}
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)v
{
    _shouldMaximizeConcurrentCompilation.store(v ? true : false, std::memory_order_release);
}
- (NSUInteger)maximumConcurrentCompilationTaskCount
{
    static uint32_t s_physCpus = 0u;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        int n = 0;
        size_t sz = sizeof(n);
        if (sysctlbyname("hw.physicalcpu", &n, &sz, nullptr, 0) != 0 || n < 1) {
            n = 4;
        }
        s_physCpus = static_cast<uint32_t>(n);
    });
    const char *serEnv = getenv("NINPIA_SERIAL_COMPILE");
    const bool serialOverride = (serEnv && serEnv[0] == '1' && serEnv[1] == '\0');
    const char *thrEnv = getenv("NINPIA_COMPILE_THREADS");
    uint32_t envThreads = 0u;
    if (thrEnv && thrEnv[0] != '\0') {
        const long parsed = strtol(thrEnv, nullptr, 10);
        if (parsed > 0) envThreads = static_cast<uint32_t>(parsed);
    }
    const bool maximize = _shouldMaximizeConcurrentCompilation.load(std::memory_order_acquire);
    return static_cast<NSUInteger>(
        ninpia_v67_concurrent_compile_tasks(maximize, s_physCpus, serialOverride, envThreads));
}

- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)d
{
    if (!d || d.textureType != MTLTextureType2D ||
        (d.mipmapLevelCount ? d.mipmapLevelCount : 1u) != 1u ||
        (d.sampleCount ? d.sampleCount : 1u) != 1u ||
        (d.arrayLength ? d.arrayLength : 1u) != 1u ||
        (d.depth ? d.depth : 1u) != 1u ||
        d.width < 1u || d.width > 16384u ||
        d.height < 1u || d.height > 16384u) {
        return nil;
    }
    if (ninpia_mtl_is_depth_stencil_format(d.pixelFormat, nullptr)) {
        return nil;
    }
    uint32_t bpe = 0u;
    if (!ninpia_mtl_format_info(d.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return nil;
    }
    if (static_cast<uint64_t>(d.width) > UINT64_MAX / bpe) {
        return nil;
    }
    const size_t minRow = static_cast<size_t>(d.width) * static_cast<size_t>(bpe);
    size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, minRow);
    if (row < minRow) {
        row = minRow;
    }
    if (row < 256u) {
        row = 256u;
    }
    if (row > SIZE_MAX - 255u) {
        return nil;
    }
    row = (row + 255u) & ~static_cast<size_t>(255u);
    if (static_cast<uint64_t>(d.height) > UINT64_MAX / row) {
        return nil;
    }
    const size_t rawAlloc = row * static_cast<size_t>(d.height);
    size_t alloc = IOSurfaceAlignProperty(kIOSurfaceAllocSize, rawAlloc);
    if (alloc < rawAlloc) {
        alloc = rawAlloc;
    }
    if (alloc > SIZE_MAX - 4095u) {
        return nil;
    }
    alloc = (alloc + 4095u) & ~static_cast<size_t>(4095u);
    return [@{
        (__bridge NSString *)kIOSurfaceWidth: @(d.width),
        (__bridge NSString *)kIOSurfaceHeight: @(d.height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(bpe),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(row),
        (__bridge NSString *)kIOSurfaceAllocSize: @(alloc),
    } mutableCopy];
}

- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)handle
{
    /* Target MTLIOAccelDevice directly (safe when NinpiaMTLDevice subclasses NinpiaMTLDevice). */
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    struct objc_super sup = { self, base };
    typedef void *(*SuperFn)(struct objc_super *, SEL, MTLSharedTextureHandle *);
    if (!base || !class_respondsToSelector(base, _cmd)) {
        return nil;
    }
    id<MTLTexture> tex = (__bridge_transfer id<MTLTexture>)reinterpret_cast<SuperFn>(objc_msgSendSuper)(
        &sup, _cmd, handle);
    if (tex && [(id)tex isKindOfClass:[NinpiaMTLTexture class]]) {
        static_cast<NinpiaMTLTexture *>(tex)->_isShareable = YES;
    }
    return tex;
}

- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)iosurface
{
    if (!iosurface) {
        return nil;
    }
    if (IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        return nil;
    }
    void *base = IOSurfaceGetBaseAddress(iosurface);
    const size_t allocSz = IOSurfaceGetAllocSize(iosurface);
    IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, nullptr);
    if (!base || allocSz == 0u) {
        return nil;
    }
    CFRetain(iosurface);
    id<MTLBuffer> buf = [self newBufferWithBytesNoCopy:base
                                                length:allocSz
                                               options:MTLResourceStorageModeShared
                                           deallocator:^(void *ptr, NSUInteger len) {
                                               (void)ptr;
                                               (void)len;
                                               CFRelease(iosurface);
                                           }];
    if (!buf) {
        CFRelease(iosurface);
    }
    return buf;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
                                     slice:(NSUInteger)slice
{
    if (slice != 0u) {
        return nil;
    }
    return [self newTextureWithDescriptor:descriptor iosurface:iosurface plane:plane];
}

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)pointer
                                     length:(NSUInteger)length
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                deallocator:(void (^)(void *, NSUInteger))deallocator
{
    if (!pointer || length == 0u || !descriptor) {
        return nil;
    }
    uint32_t bpe = 0u;
    if (!ninpia_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return nil;
    }
    const NSUInteger w = descriptor.width;
    const NSUInteger h = descriptor.height;
    if (w == 0u || h == 0u || static_cast<uint64_t>(w) > UINT64_MAX / bpe) {
        return nil;
    }
    const NSUInteger bpr = w * bpe;
    id<MTLBuffer> buf = [self newBufferWithBytesNoCopy:pointer
                                                length:length
                                               options:descriptor.resourceOptions
                                           deallocator:deallocator];
    if (!buf) {
        return nil;
    }
    id<MTLTexture> tex = [buf newTextureWithDescriptor:descriptor offset:0u bytesPerRow:bpr];
    if (!tex) {
        /* Never invoke caller's deallocator when returning nil (prevents double-free/UAF). */
        static_cast<NinpiaMTLBuffer *>(buf)->_deallocator = nil;
    }
    return tex;
}

- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor
                                                 error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    return [[NinpiaMTLBinaryArchive alloc] initWithDevice:self
                                            descriptor:descriptor
                                                 error:error];
}

- (nullable id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)descriptor
                                                        error:(NSError *__autoreleasing *)error
{
    if (!descriptor) {
        if (error) {
            *error = ninpia_mtl_make_error(@"MTLResidencySetDescriptor must not be nil", EINVAL);
        }
        return nil;
    }
    if (error) *error = nil;
    NSString *lbl = [descriptor respondsToSelector:@selector(label)] ? [descriptor label] : nil;
    const NSUInteger cap = [descriptor respondsToSelector:@selector(initialCapacity)]
                               ? [descriptor initialCapacity]
                               : 0u;
    return [[NinpiaMTLResidencySet alloc] initWithDevice:self label:lbl initialCapacity:cap];
}

/* --------------------------------------------------------------------------
 * Metal 3 MTLIOFileHandle & MTLIOCommandQueue (M16 / v64)
 * -------------------------------------------------------------------------- */
- (nullable id<MTLIOFileHandle>)newIOFileHandleWithURL:(NSURL *)url
                                                 error:(NSError *__autoreleasing *)error
{
    return [[NinpiaMTLIOFileHandle alloc] initWithURL:url error:error];
}

- (nullable id<MTLIOFileHandle>)newIOFileHandleWithURL:(NSURL *)url
                                     compressionMethod:(MTLIOCompressionMethod)compressionMethod
                                                 error:(NSError *__autoreleasing *)error
{
    return [[NinpiaMTLIOFileHandle alloc] initWithURL:url
                                 compressionMethod:compressionMethod
                                             error:error];
}

- (nullable id<MTLIOFileHandle>)newIOHandleWithURL:(NSURL *)url
                                             error:(NSError *__autoreleasing *)error
{
    return [self newIOFileHandleWithURL:url error:error];
}

- (nullable id<MTLIOFileHandle>)newIOHandleWithURL:(NSURL *)url
                                 compressionMethod:(MTLIOCompressionMethod)compressionMethod
                                             error:(NSError *__autoreleasing *)error
{
    return [self newIOFileHandleWithURL:url compressionMethod:compressionMethod error:error];
}

- (nullable id<MTLIOCommandQueue>)newIOCommandQueueWithDescriptor:(MTLIOCommandQueueDescriptor *)descriptor
                                                            error:(NSError *__autoreleasing *)error
{
    return [[NinpiaMTLIOCommandQueue alloc] initWithDevice:self descriptor:descriptor error:error];
}

- (id<MTLEvent>)newEventWithOptions:(NSUInteger)options
{
    (void)options;
    return [self newEvent];
}

- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSUInteger)options
{
    (void)options;
    return [self newSharedEvent];
}

- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)sharedEventHandle
{
    return [[NinpiaMTLSharedEvent alloc] initWithDevice:self sharedEventHandle:sharedEventHandle];
}

/* --------------------------------------------------------------------------
 * Command queues
 * -------------------------------------------------------------------------- */
- (id<MTLCommandQueue>)newCommandQueue
{
    return [[NinpiaMTLCommandQueue alloc] initWithDevice:self];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount
{
    NinpiaMTLCommandQueue *q = [[NinpiaMTLCommandQueue alloc] initWithDevice:self];
    if (q && maxCommandBufferCount > 0u) {
        q->_maxCommandBufferCount = maxCommandBufferCount;
    }
    return q;
}

- (nullable id<MTLLogState>)newLogStateWithDescriptor:(MTLLogStateDescriptor *)descriptor
                                                error:(NSError **)error
{
    if (!descriptor) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLogStateErrorDomain
                                         code:MTLLogStateErrorInvalid
                                     userInfo:@{ NSLocalizedDescriptionKey: @"MTLLogStateDescriptor is nil" }];
        }
        return nil;
    }
    if (!ninpia_log_state_validate_size(static_cast<int64_t>(descriptor.bufferSize))) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLogStateErrorDomain
                                         code:MTLLogStateErrorInvalidSize
                                     userInfo:@{ NSLocalizedDescriptionKey: @"MTLLogStateDescriptor bufferSize must be >= 1024 and <= 128 MiB" }];
        }
        return nil;
    }
    return [[NinpiaMTLLogState alloc] initWithDescriptor:descriptor];
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor
{
    NinpiaMTLCommandQueue *q = [[NinpiaMTLCommandQueue alloc] initWithDevice:self];
    if (q && descriptor) {
        if (descriptor.maxCommandBufferCount > 0u) {
            q->_maxCommandBufferCount = descriptor.maxCommandBufferCount;
        }
        if ([descriptor respondsToSelector:@selector(logState)]) {
            q->_logState = descriptor.logState;
        }
    }
    return q;
}

/* --------------------------------------------------------------------------
 * Buffers
 * -------------------------------------------------------------------------- */
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    const NSUInteger maxLen = [self maxBufferLength];
    if (!_dev || length == 0u || length > maxLen) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newBufferWithLength: nil (len=%lu opts=0x%lx max=%lu)",
                         (unsigned long)length, (unsigned long)options,
                         (unsigned long)maxLen);
        }
        return nil;
    }

    const MTLStorageMode sm = static_cast<MTLStorageMode>(
        (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
    const bool isGpuOnly = ninpia_storage_is_gpu_only(sm);
    const uint64_t tgen = _gpuTimeoutGen.load(std::memory_order_acquire);
    if (_slabPoolsInit && length <= kNinpiaSlabMaxAlloc) {
        ninpia_slab_pool_t *pool = isGpuOnly ? &_privateSlabPool : &_sharedSlabPool;
        ninpia_slab_alloc_t sa{};
        if (ninpia_slab_alloc(pool, static_cast<uint64_t>(length), kNinpiaSlabMinAlign, &sa) == 0) {
            if (isGpuOnly || sa.cpu_ptr != nullptr) {
                if (sa.cpu_ptr != nullptr && !isGpuOnly) {
                    memset(sa.cpu_ptr, 0, static_cast<size_t>(sa.size));
                }
                NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                               slabAlloc:&sa
                                                                  length:length
                                                                 options:options
                                                                 hostPtr:nullptr
                                                             deallocator:nil];
                if (!buf) {
                    ninpia_slab_free(&sa, false);
                    return nil;
                }
                buf->_allocTimeoutGen = tgen;
                return buf;
            }
            ninpia_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    const int rc = ninpia_alloc_mtl_bo_for_device(self, boSize, 4096ull, sm, 0u,
                                               /*needZero=*/!isGpuOnly, &bo);
    if (rc != 0 || !bo || (!isGpuOnly && !bo->cpu_ptr)) {
        if (bo) {
            [self ninpiaRecycleOrFreeBo:bo storageMode:sm timeoutGen:tgen];
        }
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newBufferWithLength: alloc failed (rc=%d len=%lu mode=%lu opts=0x%lx)",
                         rc, (unsigned long)length, (unsigned long)sm, (unsigned long)options);
        }
        return nil;
    }

    NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                          bo:bo
                                                      length:length
                                                     options:options
                                                     hostPtr:nullptr
                                                    zeroCopy:NO
                                                 deallocator:nil];
    if (!buf) {
        [self ninpiaRecycleOrFreeBo:bo storageMode:sm timeoutGen:tgen];
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newBufferWithLength: init failed (len=%lu opts=0x%lx)",
                         (unsigned long)length, (unsigned long)options);
        }
        return nil;
    }
    buf->_allocTimeoutGen = tgen;
    return buf;
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer
                             length:(NSUInteger)length
                            options:(MTLResourceOptions)options
{
    if (!_dev || !pointer || length == 0u || length > [self maxBufferLength]) {
        return nil;
    }

    const uint64_t tgen = _gpuTimeoutGen.load(std::memory_order_acquire);
    if (_slabPoolsInit && length <= kNinpiaSlabMaxAlloc) {
        ninpia_slab_alloc_t sa{};
        if (ninpia_slab_alloc(&_sharedSlabPool, static_cast<uint64_t>(length), kNinpiaSlabMinAlign, &sa) == 0) {
            if (sa.cpu_ptr != nullptr) {
                memcpy(sa.cpu_ptr, pointer, length);
                if (sa.size > static_cast<uint64_t>(length)) {
                    memset(static_cast<uint8_t *>(sa.cpu_ptr) + length,
                           0,
                           static_cast<size_t>(sa.size - static_cast<uint64_t>(length)));
                }
                NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                               slabAlloc:&sa
                                                                  length:length
                                                                 options:options
                                                                 hostPtr:nullptr
                                                             deallocator:nil];
                if (!buf) {
                    ninpia_slab_free(&sa, false);
                    return nil;
                }
                buf->_allocTimeoutGen = tgen;
                return buf;
            }
            ninpia_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
    ninpia_bo_t *bo = nullptr;
    const int rc = ninpia_alloc_mtl_bo_for_device(self, boSize, 4096ull,
                                               MTLStorageModeShared, NINPIA_BO_CPU_MAP,
                                               /*needZero=*/false, &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) {
            [self ninpiaRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        }
        return nil;
    }

    memcpy(bo->cpu_ptr, pointer, length);
    if ((bo->placed_bits & NINPIAN_PLACED_ZEROED) == 0u && bo->size > static_cast<uint64_t>(length)) {
        memset(static_cast<uint8_t *>(bo->cpu_ptr) + length,
               0,
               static_cast<size_t>(bo->size - static_cast<uint64_t>(length)));
    }

    NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                          bo:bo
                                                      length:length
                                                     options:options
                                                     hostPtr:nullptr
                                                    zeroCopy:NO
                                                 deallocator:nil];
    if (!buf) {
        [self ninpiaRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        return nil;
    }
    buf->_allocTimeoutGen = tgen;
    return buf;
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator
{
    const MTLStorageMode reqMode = static_cast<MTLStorageMode>(
        (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
    const NSUInteger maxLen = [self maxBufferLength];
    if (!_dev || !pointer || length == 0u || length > maxLen ||
        reqMode == MTLStorageModePrivate || reqMode == MTLStorageModeMemoryless) {
        return nil;
    }

    if (!ninpia_probe_host_readable(pointer, length)) {
        return nil;
    }

    /* M10A Apple Silicon-class zero-copy host import: wrap ANY valid pointer & length
     * in its exact page-aligned envelope [pageBase, pageBase + impSpan) with boOffset = pageOff.
     * Supports arbitrary non-4K lengths and sub-page slices of mmap()'d GGUF/MLX weights with 0 copy! */
    ninpia_bo_t *bo = nullptr;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(pointer);
    const uintptr_t pageBase = addr & ~static_cast<uintptr_t>(0xFFFull);
    const size_t pageOff = static_cast<size_t>(addr - pageBase);
    if (pageBase != 0u &&
        pageOff <= SIZE_MAX - length &&
        static_cast<uint64_t>(pageOff) + static_cast<uint64_t>(length) <= UINT64_MAX - 4095ull) {
        const uint64_t impSpan =
            (static_cast<uint64_t>(pageOff) + static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
        int irc = ninpia_bo_import_host(_dev,
                                     reinterpret_cast<void *>(pageBase),
                                     impSpan,
                                     0u,
                                     0u,
                                     &bo);
        if (irc == ENOMEM || irc == ENOSPC) {
            [self ninpiaDrainCachesForBoPressure];
            irc = ninpia_bo_import_host(_dev,
                                     reinterpret_cast<void *>(pageBase),
                                     impSpan,
                                     0u,
                                     0u,
                                     &bo);
        }
        if (irc == 0 && bo != nullptr) {
            NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                                  bo:bo
                                                            boOffset:pageOff
                                                              length:length
                                                             options:options
                                                             hostPtr:pointer
                                                            zeroCopy:YES
                                                         deallocator:deallocator];
            if (!buf) {
                ninpia_bo_free(_dev, bo);
                return nil;
            }
            return buf;
        }
    }

    if (ninpia_diag_level() >= 1) {
        ninpia_diag_log("newBufferWithBytesNoCopy: shadow copy fallback (ptr=%p len=%lu opts=0x%lx)",
                     pointer,
                     (unsigned long)length,
                     (unsigned long)options);
    }

    const uint64_t tgen = _gpuTimeoutGen.load(std::memory_order_acquire);
    if (_slabPoolsInit && length <= kNinpiaSlabMaxAlloc) {
        ninpia_slab_alloc_t sa{};
        if (ninpia_slab_alloc(&_sharedSlabPool, static_cast<uint64_t>(length), kNinpiaSlabMinAlign, &sa) == 0) {
            if (sa.cpu_ptr != nullptr) {
                if (!ninpia_safe_copy_from_host(sa.cpu_ptr, pointer, length)) {
                    ninpia_slab_free(&sa, false);
                    return nil;
                }
                if (sa.size > static_cast<uint64_t>(length)) {
                    memset(static_cast<uint8_t *>(sa.cpu_ptr) + length,
                           0,
                           static_cast<size_t>(sa.size - static_cast<uint64_t>(length)));
                }
                NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                               slabAlloc:&sa
                                                                  length:length
                                                                 options:options
                                                                 hostPtr:pointer
                                                             deallocator:deallocator];
                if (!buf) {
                    ninpia_slab_free(&sa, false);
                    return nil;
                }
                buf->_allocTimeoutGen = tgen;
                return buf;
            }
            ninpia_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
    const int rc = ninpia_alloc_mtl_bo_for_device(self, boSize, 4096ull,
                                               MTLStorageModeShared, NINPIA_BO_CPU_MAP,
                                               /*needZero=*/false, &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) {
            [self ninpiaRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        }
        return nil;
    }

    if (!ninpia_safe_copy_from_host(bo->cpu_ptr, pointer, length)) {
        [self ninpiaRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        return nil;
    }
    if ((bo->placed_bits & NINPIAN_PLACED_ZEROED) == 0u && bo->size > static_cast<uint64_t>(length)) {
        memset(static_cast<uint8_t *>(bo->cpu_ptr) + length,
               0,
               static_cast<size_t>(bo->size - static_cast<uint64_t>(length)));
    }

    NinpiaMTLBuffer *buf = [[NinpiaMTLBuffer alloc] initWithDevice:self
                                                          bo:bo
                                                      length:length
                                                     options:options
                                                     hostPtr:pointer
                                                    zeroCopy:NO
                                                 deallocator:deallocator];
    if (!buf) {
        [self ninpiaRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        return nil;
    }
    buf->_allocTimeoutGen = tgen;
    return buf;
}

/* --------------------------------------------------------------------------
 * Textures & Samplers
 * -------------------------------------------------------------------------- */
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
    id<MTLTexture> tex = [[NinpiaMTLTexture alloc] initWithDevice:self
                                                    descriptor:descriptor
                                                     iosurface:nullptr
                                                         plane:0u];
    if (!tex && ninpia_diag_level() >= 1) {
        ninpia_diag_log("newTextureWithDescriptor: nil (fmt=%lu type=%lu %lux%lux%lu mip=%lu arr=%lu samp=%lu usage=0x%lx mode=%lu)",
                     (unsigned long)(descriptor ? descriptor.pixelFormat : 0u),
                     (unsigned long)(descriptor ? descriptor.textureType : 0u),
                     (unsigned long)(descriptor ? descriptor.width : 0u),
                     (unsigned long)(descriptor ? descriptor.height : 0u),
                     (unsigned long)(descriptor ? descriptor.depth : 0u),
                     (unsigned long)(descriptor ? descriptor.mipmapLevelCount : 0u),
                     (unsigned long)(descriptor ? descriptor.arrayLength : 0u),
                     (unsigned long)(descriptor ? descriptor.sampleCount : 0u),
                     (unsigned long)(descriptor ? descriptor.usage : 0u),
                     (unsigned long)(descriptor ? descriptor.storageMode : 0u));
    }
    return tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
{
    if (!descriptor || !iosurface || !_ioSurfLockInit) {
        return nil;
    }
    const MTLTextureType tt = descriptor.textureType;
    const bool is2D = (tt == MTLTextureType2D);
    const NSUInteger w = descriptor.width;
    const NSUInteger h = descriptor.height;
    const NSUInteger d = descriptor.depth ? descriptor.depth : 1u;
    const NSUInteger mips = descriptor.mipmapLevelCount ? descriptor.mipmapLevelCount : 1u;
    const NSUInteger arrLen = descriptor.arrayLength ? descriptor.arrayLength : 1u;
    const NSUInteger samples = descriptor.sampleCount ? descriptor.sampleCount : 1u;
    uint32_t bpe = 0u;
    if (!is2D || w == 0u || h == 0u || d != 1u || mips != 1u || arrLen != 1u || samples != 1u ||
        w > 16384u || h > 16384u ||
        !ninpia_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) ||
        bpe == 0u) {
        return nil;
    }
    const size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    if ((planeCount == 0u && plane != 0u) || (planeCount > 0u && plane >= planeCount)) {
        return nil;
    }

    /* v78: Fast zero-IOKit-trap cache hit path!
     * For already-mapped cached IOSurfaces, read surfId/base/allocSz/bpr directly
     * without IOSurfaceLock/Unlock (eliminates 2 IOKit kernel traps per wrap).
     * Also key NinpiaIOSurfKey by physical bpe (not pixelFormat) so BGRA8Unorm +
     * BGRA8Unorm_sRGB / RGBA8Unorm views of the SAME IOSurface share ONE GPUVM BO
     * instead of doing 2x ninpia_bo_import_host + 2x PT/TLB teardown! */
    const uint32_t surfId = IOSurfaceGetID(iosurface);
    void *base = IOSurfaceGetBaseAddress(iosurface);
    size_t allocSz = IOSurfaceGetAllocSize(iosurface);
    void *planeBase = (planeCount > 0u) ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane) : base;
    size_t bpr = (planeCount > 0u) ? IOSurfaceGetBytesPerRowOfPlane(iosurface, plane)
                                   : IOSurfaceGetBytesPerRow(iosurface);
    bool lockedOnce = false;
    auto ensureSurfaceLockedRead = [&]() -> bool {
        if (lockedOnce) return true;
        if (IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            return false;
        }
        base = IOSurfaceGetBaseAddress(iosurface);
        allocSz = IOSurfaceGetAllocSize(iosurface);
        planeBase = (planeCount > 0u) ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane) : base;
        bpr = (planeCount > 0u) ? IOSurfaceGetBytesPerRowOfPlane(iosurface, plane)
                                : IOSurfaceGetBytesPerRow(iosurface);
        IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, nullptr);
        lockedOnce = true;
        return true;
    };
    if (!base || !planeBase ||
        reinterpret_cast<uintptr_t>(planeBase) < reinterpret_cast<uintptr_t>(base) ||
        allocSz == 0u) {
        if (!ensureSurfaceLockedRead()) {
            return nil;
        }
    }

    if (!base || !planeBase ||
        reinterpret_cast<uintptr_t>(planeBase) < reinterpret_cast<uintptr_t>(base) ||
        allocSz == 0u) {
        return nil;
    }
    uint64_t planeOff = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(planeBase) - reinterpret_cast<uintptr_t>(base));
    const uint64_t curTgen = _gpuTimeoutGen.load(std::memory_order_acquire);

    const NinpiaIOSurfKey key{
        surfId,
        static_cast<uint32_t>(plane),
        static_cast<uint32_t>(w),
        static_cast<uint32_t>(h),
        bpe
    };

    auto backingMatches = [&](NinpiaIOSurfaceBacking *b) -> bool {
        if (!b || !b->_iosurface ||
            (b->_surfId == 0u && b->_iosurface != iosurface) ||
            b->_surfId != surfId ||
            b->_plane != plane ||
            b->_width != w ||
            b->_height != h ||
            b->_bpe != bpe ||
            b->_surfBasePtr != base ||
            b->_surfAllocSize != allocSz ||
            b->_hostBpr != bpr ||
            b->_hostOff != planeOff ||
            (b->_isShadow && b->_allocTimeoutGen != curTgen)) {
            return false;
        }
        return true;
    };

    /* Fast path: O(1) zero-alloc C++ lookup under _ioSurfLock (no NSString/CFStringFormat
     * on cache hit; evicted entries reaped asynchronously on _reaperQueue so WindowServer's
     * main thread never stalls in NinpiaKMD::doBoFree). */
    NinpiaIOSurfaceBacking *hit = nil;
    NinpiaIOSurfaceBacking *staleEvict = nil;
    pthread_mutex_lock(&_ioSurfLock);
    auto keepIt = _ioSurfKeep.find(key);
    NinpiaIOSurfaceBacking *cand = (keepIt != _ioSurfKeep.end()) ? keepIt->second : nil;
    if (cand) {
        if (backingMatches(cand)) {
            hit = cand;
            cand->_lastUseTick = ++_ioSurfTick;
            cand->_lastUseNs = ninpia_uptime_ns();
        } else {
            staleEvict = cand;
            [self ninpiaIOSurfKeepRemoveKeyLocked:key];
            if (_ioSurfLive) {
                @autoreleasepool {
                    [_ioSurfLive removeObjectForKey:ninpia_iosurf_live_key(key)];
                }
            }
        }
    } else if (_ioSurfLive) {
        @autoreleasepool {
            NSString *liveKey = ninpia_iosurf_live_key(key);
            NinpiaIOSurfaceBacking *liveCand = [_ioSurfLive objectForKey:liveKey];
            if (liveCand) {
                if (backingMatches(liveCand)) {
                    hit = liveCand;
                    [self ninpiaIOSurfKeepInsertLocked:liveCand forKey:key];
                } else {
                    staleEvict = liveCand;
                    [_ioSurfLive removeObjectForKey:liveKey];
                }
            }
        }
    }
    pthread_mutex_unlock(&_ioSurfLock);
    if (staleEvict) {
        @autoreleasepool {
            [self ninpiaReapObjectsAsync:@[ staleEvict ]];
        }
        staleEvict = nil;
    }

    if (hit) {
        NinpiaMTLTexture *tex = [[NinpiaMTLTexture alloc] initWithDevice:self descriptor:descriptor ioBacking:hit];
        if (tex && ninpia_diag_level() >= 3 &&
            (ninpia_diag_level() >= 4 || w >= 400u || h >= 400u) &&
            ninpia_diag3_budget_take()) {
            ninpia_diag_log("iosurf(hit) tex=%p res=%llu surf=%u pl=%lu %lux%lu fmt=%lu bpr=%zu off=%llu alloc=%zu sh=%d swz=%u hostBo=%d va=0x%llx",
                         (__bridge const void *)tex, (unsigned long long)tex->_resId,
                         surfId, (unsigned long)plane, (unsigned long)w, (unsigned long)h,
                         (unsigned long)descriptor.pixelFormat, bpr,
                         (unsigned long long)planeOff, allocSz, (int)tex->_iosurfaceShadow,
                         tex->_swizzleMode, (hit->_hostBo != nullptr) ? 1 : 0,
                         (unsigned long long)tex->_gpuVA);
        }
        return tex;
    }

    /* Cache miss: ensure IOSurface is faulted/mapped via IOSurfaceLock once, then create backing strictly outside _ioSurfLock. */
    if (!ensureSurfaceLockedRead()) {
        return nil;
    }
    if (!base || !planeBase ||
        reinterpret_cast<uintptr_t>(planeBase) < reinterpret_cast<uintptr_t>(base) ||
        allocSz == 0u) {
        return nil;
    }
    planeOff = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(planeBase) - reinterpret_cast<uintptr_t>(base));
    NinpiaIOSurfaceBacking *fresh = ninpia_create_iosurface_backing(
        self, descriptor, iosurface, plane, surfId, base, allocSz, bpr, planeOff,
        bpe, is2D, w, h, arrLen);
    if (!fresh) {
        if (ninpia_diag_level() >= 1) {
            ninpia_diag_log("newTextureWithDescriptor:iosurface:plane: nil (fmt=%lu %lux%lu plane=%lu surf=%p bpr=%zu off=%llu)",
                         (unsigned long)descriptor.pixelFormat,
                         (unsigned long)w, (unsigned long)h,
                         (unsigned long)plane, (const void *)iosurface,
                         bpr, static_cast<unsigned long long>(planeOff));
        }
        return nil;
    }

    /* Race-safe publish into _ioSurfKeep + _ioSurfLive (single throttled prune). */
    NinpiaIOSurfaceBacking *chosen = fresh;
    @autoreleasepool {
        NSString *liveKey = ninpia_iosurf_live_key(key);
        NSMutableArray *evicted = [NSMutableArray array];
        pthread_mutex_lock(&_ioSurfLock);
        auto exIt = _ioSurfKeep.find(key);
        NinpiaIOSurfaceBacking *existing = (exIt != _ioSurfKeep.end()) ? exIt->second : nil;
        bool inKeep = (existing != nil);
        if (!existing && _ioSurfLive) {
            existing = [_ioSurfLive objectForKey:liveKey];
        }
        if (existing && backingMatches(existing)) {
            chosen = existing;
            [evicted addObject:fresh];
            if (!inKeep) {
                [self ninpiaIOSurfKeepInsertLocked:existing forKey:key];
            } else {
                existing->_lastUseTick = ++_ioSurfTick;
                existing->_lastUseNs = ninpia_uptime_ns();
            }
        } else {
            if (existing) {
                [evicted addObject:existing];
                if (inKeep) {
                    [self ninpiaIOSurfKeepRemoveKeyLocked:key];
                }
            }
            [self ninpiaIOSurfKeepInsertLocked:fresh forKey:key];
            [_ioSurfLive setObject:fresh forKey:liveKey];
            [self ninpiaPruneIOSurfaceCacheLocked:NO evicted:evicted];
        }
        pthread_mutex_unlock(&_ioSurfLock);
        [self ninpiaArmIdleTrimIfNeeded];
        if (evicted.count > 0u) {
            [self ninpiaReapObjectsAsync:evicted];
        }
    }

    NinpiaMTLTexture *tex = [[NinpiaMTLTexture alloc] initWithDevice:self descriptor:descriptor ioBacking:chosen];
    if (tex && ninpia_diag_level() >= 3 &&
        (ninpia_diag_level() >= 4 || w >= 400u || h >= 400u) &&
        ninpia_diag3_budget_take()) {
        ninpia_diag_log("iosurf(new) tex=%p res=%llu surf=%u pl=%lu %lux%lu fmt=%lu bpr=%zu off=%llu alloc=%zu sh=%d swz=%u hostBo=%d va=0x%llx",
                     (__bridge const void *)tex, (unsigned long long)tex->_resId,
                     surfId, (unsigned long)plane, (unsigned long)w, (unsigned long)h,
                     (unsigned long)descriptor.pixelFormat, bpr,
                     (unsigned long long)planeOff, allocSz, (int)tex->_iosurfaceShadow,
                     tex->_swizzleMode, (chosen->_hostBo != nullptr) ? 1 : 0,
                     (unsigned long long)tex->_gpuVA);
    }
    return tex;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
    id<MTLSamplerState> s = [[NinpiaMTLSamplerState alloc] initWithDevice:self descriptor:descriptor];
    if (!s && ninpia_diag_level() >= 1) {
        ninpia_diag_log("newSamplerStateWithDescriptor: nil (min=%lu mag=%lu mip=%lu s=%lu t=%lu r=%lu norm=%d)",
                     (unsigned long)(descriptor ? descriptor.minFilter : 0u),
                     (unsigned long)(descriptor ? descriptor.magFilter : 0u),
                     (unsigned long)(descriptor ? descriptor.mipFilter : 0u),
                     (unsigned long)(descriptor ? descriptor.sAddressMode : 0u),
                     (unsigned long)(descriptor ? descriptor.tAddressMode : 0u),
                     (unsigned long)(descriptor ? descriptor.rAddressMode : 0u),
                     descriptor ? (int)descriptor.normalizedCoordinates : -1);
    }
    return s;
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
    return [[NinpiaMTLDepthStencilState alloc] initWithDevice:self descriptor:descriptor];
}

- (id<MTLFence>)newFence
{
    return [[NinpiaMTLFence alloc] initWithDevice:self];
}

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    return ninpia_rt_calc_sizes(descriptor);
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
{
    return [[NinpiaMTLAccelerationStructure alloc] initWithDevice:self size:size];
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    const MTLAccelerationStructureSizes sz = ninpia_rt_calc_sizes(descriptor);
    return [[NinpiaMTLAccelerationStructure alloc] initWithDevice:self size:sz.accelerationStructureSize];
}

- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size
{
    const NSUInteger align = 256u;
    if (size == 0u || size > NSUIntegerMax - (align - 1u)) {
        return MTLSizeAndAlign{ 0u, align };
    }
    const NSUInteger sz = (size + align - 1u) & ~(align - 1u);
    return MTLSizeAndAlign{ sz, align };
}

- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    const MTLAccelerationStructureSizes sz = ninpia_rt_calc_sizes(descriptor);
    return [self heapAccelerationStructureSizeAndAlignWithSize:sz.accelerationStructureSize];
}

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
    id<MTLHeap> h = [[NinpiaMTLHeap alloc] initWithDevice:self descriptor:descriptor];
    if (!h && ninpia_diag_level() >= 1) {
        ninpia_diag_log("newHeapWithDescriptor: nil (type=%lu size=%lu mode=%lu opts=0x%lx)",
                     (unsigned long)(descriptor ? descriptor.type : 0u),
                     (unsigned long)(descriptor ? descriptor.size : 0u),
                     (unsigned long)(descriptor ? descriptor.storageMode : 0u),
                     (unsigned long)(descriptor ? descriptor.resourceOptions : 0u));
    }
    return h;
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length
                                            options:(MTLResourceOptions)options
{
    (void)options;
    const NSUInteger align = 256u;
    if (length == 0u || length > kNinpiaMaxBufferLength) {
        return MTLSizeAndAlign{ 0u, align };
    }
    const NSUInteger sz = (length + align - 1u) & ~(align - 1u);
    return MTLSizeAndAlign{ sz, align };
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc
{
    if (!desc) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    const MTLTextureType tt = desc.textureType;
    bool dimValid = false;
    const ninpia_tex_dim_t dim = ninpia_mtl_tex_type_to_dim(tt, &dimValid);
    if (!dimValid) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    const NSUInteger w = desc.width;
    const NSUInteger h = desc.height;
    const NSUInteger d = desc.depth ? desc.depth : 1u;
    const NSUInteger mips = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1u;
    const NSUInteger arrLen = desc.arrayLength ? desc.arrayLength : 1u;
    const NSUInteger samples = desc.sampleCount ? desc.sampleCount : 1u;

    if (w < 1u || w > 16384u || h < 1u || h > 16384u) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    if (tt == MTLTextureType2DMultisample) {
        if (mips != 1u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
    } else if (samples > 1u) {
        return MTLSizeAndAlign{ 0u, 256u };
    }

    if (mips < 1u || mips > NINPIA_COLOR_MAX_MIP_LEVELS) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    NSUInteger maxDim = (w > h) ? w : h;
    if (d > maxDim) {
        maxDim = d;
    }
    NSUInteger maxMips = 1u;
    for (NSUInteger tmp = maxDim; tmp > 1u; tmp >>= 1u) {
        ++maxMips;
    }
    if (mips > maxMips) {
        return MTLSizeAndAlign{ 0u, 256u };
    }

    NSUInteger totalSlices = arrLen;
    switch (tt) {
    case MTLTextureType1D:
        if (h != 1u || d != 1u || arrLen != 1u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        break;
    case MTLTextureType1DArray:
        if (h != 1u || d != 1u || arrLen < 1u || arrLen > 2048u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        break;
    case MTLTextureType2D:
        if (d != 1u || arrLen != 1u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        break;
    case MTLTextureType2DArray:
        if (d != 1u || arrLen < 1u || arrLen > 2048u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        break;
    case MTLTextureType3D:
        if (d < 1u || d > 2048u || arrLen != 1u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        break;
    case MTLTextureTypeCube:
        if (w != h || d != 1u || arrLen != 1u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        totalSlices = 6u;
        break;
    case MTLTextureTypeCubeArray:
        if (w != h || d != 1u || arrLen < 1u || arrLen > (2046u / 6u)) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        totalSlices = arrLen * 6u;
        break;
    case MTLTextureType2DMultisample:
        if (d != 1u || arrLen != 1u) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        break;
    default:
        return MTLSizeAndAlign{ 0u, 256u };
    }

    const bool is2D = (tt == MTLTextureType2D && totalSlices == 1u);
    const bool is2DArray = (tt == MTLTextureType2DArray && totalSlices >= 1u && totalSlices <= 2048u);

    ninpia_ds_format_t dsFmt = NINPIA_DS_FMT_INVALID;
    if (ninpia_mtl_is_depth_stencil_format(desc.pixelFormat, &dsFmt)) {
        const bool isCubeDs = (tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray);
        const bool dsOk = ((tt == MTLTextureType2D || tt == MTLTextureType2DArray || isCubeDs) && samples == 1u) ||
                          (tt == MTLTextureType2DMultisample &&
                           (samples == 1u || samples == 2u || samples == 4u || samples == 8u) && mips == 1u);
        if (!dsOk) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_ds_layout_t lay{};
        if (ninpia_compute_gfx11_ds_layout_v2(dsFmt,
                                           static_cast<uint32_t>(w),
                                           static_cast<uint32_t>(h),
                                           static_cast<uint32_t>(totalSlices),
                                           static_cast<uint32_t>(mips),
                                           static_cast<uint32_t>(samples),
                                           isCubeDs,
                                           gbAddr,
                                           &lay) != 0) {
            return MTLSizeAndAlign{ 0u, 65536u };
        }
        const NSUInteger align = static_cast<NSUInteger>(lay.alignment > 4096ull ? lay.alignment : 4096ull);
        return MTLSizeAndAlign{ static_cast<NSUInteger>(lay.total_size), align };
    }
    uint32_t bpe = 0u;
    if (!ninpia_mtl_format_info(desc.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    if (ninpia_mtl_is_bc_format(desc.pixelFormat)) {
        const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_color_layout_v2_t v2{};
        if (ninpia_compute_gfx11_bc_layout_v2(bpe,
                                           dim,
                                           static_cast<uint32_t>(w),
                                           static_cast<uint32_t>(h),
                                           static_cast<uint32_t>(d),
                                           static_cast<uint32_t>(totalSlices),
                                           static_cast<uint32_t>(mips),
                                           gbAddr,
                                           &v2) != 0 ||
            v2.surf_size == 0ull) {
            return MTLSizeAndAlign{ 0u, 4096u };
        }
        const NSUInteger align = static_cast<NSUInteger>(
            v2.surf_alignment > 4096ull ? v2.surf_alignment : 4096ull);
        return MTLSizeAndAlign{ static_cast<NSUInteger>(v2.surf_size), align };
    }
    if ((!is2D && !is2DArray) || mips != 1u || samples != 1u) {
        const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_color_layout_v2_t v2{};
        if (ninpia_compute_gfx11_color_layout_v2(bpe,
                                              dim,
                                              static_cast<uint32_t>(w),
                                              static_cast<uint32_t>(h),
                                              static_cast<uint32_t>(d),
                                              static_cast<uint32_t>(totalSlices),
                                              static_cast<uint32_t>(mips),
                                              static_cast<uint32_t>(samples),
                                              (desc.usage & MTLTextureUsageRenderTarget) != 0u,
                                              /*allow_dcc=*/false,
                                              gbAddr,
                                              &v2) != 0 ||
            v2.surf_size == 0ull) {
            return MTLSizeAndAlign{ 0u, 4096u };
        }
        const NSUInteger align = static_cast<NSUInteger>(
            v2.surf_alignment > 4096ull ? v2.surf_alignment : 4096ull);
        return MTLSizeAndAlign{ static_cast<NSUInteger>(v2.surf_size), align };
    }
    const bool tryHeapTiled = ninpia_storage_is_gpu_only(desc.storageMode) &&
                              is2D &&
                              (w >= 32u) && (h >= 32u);
    if (tryHeapTiled) {
        const struct phxn_info *info = _dev ? ninpia_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        ninpia_color_layout_t clay{};
        if (ninpia_compute_gfx11_color_layout_ex(bpe,
                                              static_cast<uint32_t>(w),
                                              static_cast<uint32_t>(h),
                                              1u,
                                              (desc.usage & MTLTextureUsageRenderTarget) != 0u,
                                              /*allow_dcc=*/false,
                                              gbAddr,
                                              &clay) == 0 &&
            clay.swizzle_mode != 0u &&
            clay.surf_size > 0ull &&
            clay.surf_alignment >= 256ull) {
            const NSUInteger align = static_cast<NSUInteger>(
                clay.surf_alignment > 4096ull ? clay.surf_alignment : 4096ull);
            return MTLSizeAndAlign{ static_cast<NSUInteger>(clay.surf_size), align };
        }
    }
    const uint64_t rowRaw = static_cast<uint64_t>(w) * static_cast<uint64_t>(bpe);
    if (rowRaw > UINT64_MAX - 255ull) {
        return MTLSizeAndAlign{ 0u, 4096u };
    }
    const uint64_t bpr = (rowRaw + 255ull) & ~255ull;
    if (static_cast<uint64_t>(h) > UINT64_MAX / bpr) {
        return MTLSizeAndAlign{ 0u, 4096u };
    }
    const uint64_t sliceBytes = bpr * static_cast<uint64_t>(h);
    if (static_cast<uint64_t>(totalSlices) > (UINT64_MAX - 4095ull) / sliceBytes) {
        return MTLSizeAndAlign{ 0u, 4096u };
    }
    const uint64_t total = ((sliceBytes * static_cast<uint64_t>(totalSlices)) + 4095ull) & ~4095ull;
    return MTLSizeAndAlign{ static_cast<NSUInteger>(total), 4096u };
}

/* --------------------------------------------------------------------------
 * Libraries
 * -------------------------------------------------------------------------- */
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!source) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithSource: source is nil", 100);
        }
        return nil;
    }

    /* Target MTLIOAccelDevice directly (safe when NinpiaMTLDevice subclasses NinpiaMTLDevice). */
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    struct objc_super sup = { self, base };
    typedef void *(*SuperLibFn)(struct objc_super *, SEL, NSString *,
                                MTLCompileOptions *, NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperLibFn>(objc_msgSendSuper)(
        &sup, @selector(newLibraryWithSource:options:error:), source, options, &superErr);
    if (!appleLib) {
        if (error) {
            *error = superErr ?: ninpia_mtl_make_error(@"MTLCompilerService compilation failed", 101);
        }
        return nil;
    }
    if ([appleLib isKindOfClass:[NinpiaMTLLibrary class]]) {
        return appleLib;
    }

    SEL contentsSel = sel_registerName("libraryDataContents");
    if (![appleLib respondsToSelector:contentsSel]) {
        if (error) {
            *error = ninpia_mtl_make_error(@"Compiled library missing libraryDataContents", 102);
        }
        return nil;
    }

    typedef void *(*ContentsFn)(id, SEL);
    id raw = (__bridge id)reinterpret_cast<ContentsFn>(objc_msgSend)(appleLib, contentsSel);
    if (![raw isKindOfClass:[NSData class]] || ((NSData *)raw).length < 4u) {
        if (error) {
            *error = ninpia_mtl_make_error(@"Compiled libraryDataContents is invalid", 103);
        }
        return nil;
    }

    NinpiaMTLLibrary *res = [[NinpiaMTLLibrary alloc] initWithDevice:self mtlbData:(NSData *)raw error:error];
    if (res) {
        res->_libraryType = options ? options.libraryType : MTLLibraryTypeExecutable;
        if (options && options.installName.length > 0u) {
            res->_installName = [options.installName copy];
        } else if ([appleLib respondsToSelector:@selector(installName)]) {
            NSString *aname = [appleLib installName];
            res->_installName = aname ? [aname copy] : nil;
        }
    }
    return res;
}

- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completionHandler
{
    NSString *srcCopy = [source copy];
    MTLCompileOptions *optCopy = [options copy];
    MTLNewLibraryCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = [self newLibraryWithSource:srcCopy options:optCopy error:&err];
        if (handler) {
            handler(lib, err);
        }
    });
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data
                               error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!data) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithData: data is nil", 104);
        }
        return nil;
    }

    const void *ptr = nullptr;
    size_t sz = 0u;
    __attribute__((objc_precise_lifetime))
    dispatch_data_t contig = dispatch_data_create_map(data, &ptr, &sz);
    if (!contig || !ptr || sz < 4u) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithData: empty or unreadable data", 105);
        }
        return nil;
    }

    NSData *nsData = [NSData dataWithBytes:ptr length:sz];
    return [[NinpiaMTLLibrary alloc] initWithDevice:self mtlbData:nsData error:error];
}

static bool ninpia_is_blocked_nn_library_path(NSString *path)
{
    /* M12F (v49): MPSNeuralNetwork (3,092/3,092 = 100%) and Espresso (1,988/1,988 = 100%)
     * are enabled by default on NinpiaMetal (fixes QQ/Vision/Live Text SIGABRT in
     * MPSDevice::GetLibrary). Keep an emergency opt-out kill-switch via NINPIA_NATIVE_ALLOW_NN=0
     * or /Users/Shared/ninpia/no-nn for debugging. */
    if (!path) {
        return false;
    }
    const bool isNN = ([path containsString:@"/Espresso.framework/"] ||
                       [path containsString:@"/MPSNeuralNetwork.framework/"]);
    if (!isNN) {
        return false;
    }
    const char *allow = getenv("NINPIA_NATIVE_ALLOW_NN");
    if (allow && allow[0] == '0') {
        return true;
    }
    if (allow && allow[0] == '1') {
        return false;
    }
    return access("/Users/Shared/ninpia/metal-no-nn", F_OK) == 0;
}

- (id)ninpiaAppleTwinOfLibrary:(NinpiaMTLLibrary *)lib
{
    if (!lib) {
        return nil;
    }
    @synchronized(lib) {
        if (lib->_appleTwinTried) {
            return lib->_appleTwin;
        }
        lib->_appleTwinTried = YES;
        if (!lib->_mtlbData || lib->_mtlbData.length < 4u) {
            return nil;
        }
        Class base = class_getSuperclass([NinpiaMTLDevice class]);
        SEL sel = @selector(newLibraryWithData:error:);
        if (!base || !class_respondsToSelector(base, sel)) {
            return nil;
        }
        dispatch_data_t dd = dispatch_data_create(lib->_mtlbData.bytes,
                                                  lib->_mtlbData.length,
                                                  dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                                  DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        struct objc_super sup = { self, base };
        typedef void *(*SuperDataFn)(struct objc_super *, SEL, dispatch_data_t,
                                     NSError *__autoreleasing *);
        NSError *twinErr = nil;
        id apple = (__bridge_transfer id)reinterpret_cast<SuperDataFn>(objc_msgSendSuper)(
            &sup, sel, dd, &twinErr);
        lib->_appleTwin = apple;
        return apple;
    }
}

- (id<MTLLibrary>)ninpiaBridgeAppleLibrary:(id)apple error:(NSError *__autoreleasing *)error
{
    if (!apple) {
        return nil;
    }
    if ([apple isKindOfClass:[NinpiaMTLLibrary class]]) {
        return apple;
    }
    SEL contentsSel = sel_registerName("libraryDataContents");
    if (![apple respondsToSelector:contentsSel]) {
        if (error) {
            *error = ninpia_mtl_make_error(@"Apple library missing libraryDataContents", 114);
        }
        return nil;
    }
    typedef void *(*ContentsFn)(id, SEL);
    id raw = (__bridge id)reinterpret_cast<ContentsFn>(objc_msgSend)(apple, contentsSel);
    if (![raw isKindOfClass:[NSData class]] || ((NSData *)raw).length < 4u) {
        if (error) {
            *error = ninpia_mtl_make_error(@"Apple libraryDataContents invalid", 115);
        }
        return nil;
    }
    return [[NinpiaMTLLibrary alloc] initWithDevice:self mtlbData:(NSData *)raw error:error];
}

- (NSArray *)ninpiaSwapToAppleFunctions:(NSArray *)fns error:(NSError *__autoreleasing *)error
{
    if (!fns || fns.count == 0u) {
        return fns ?: @[];
    }
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:fns.count];
    for (id f in fns) {
        if (![f isKindOfClass:[NinpiaMTLFunction class]]) {
            [out addObject:f];
            continue;
        }
        NinpiaMTLFunction *pf = static_cast<NinpiaMTLFunction *>(f);
        id<MTLLibrary> twin = [self ninpiaAppleTwinOfLibrary:pf->_library];
        id<MTLFunction> af = nil;
        if (twin) {
            if (pf->_functionDescriptor != nil) {
                NSError *fdErr = nil;
                af = [twin newFunctionWithDescriptor:pf->_functionDescriptor error:&fdErr];
                if (!af) {
                    if (error) {
                        *error = fdErr ?: ninpia_mtl_make_error(
                            [NSString stringWithFormat:@"Apple twin descriptor specialization failed for '%@'",
                                                       pf.name ?: @"?"],
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
            } else if (pf->_constantValues != nil) {
                NSError *cvErr = nil;
                af = [twin newFunctionWithName:pf->_name
                                constantValues:pf->_constantValues
                                         error:&cvErr];
                if (!af) {
                    if (error) {
                        *error = cvErr ?: ninpia_mtl_make_error(
                            [NSString stringWithFormat:@"Apple twin specialization failed for '%@'",
                                                       pf->_name ?: @"?"],
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
            } else if (pf->_funcConstEntries && pf->_funcConstEntries.count > 0u) {
                if (error) {
                    *error = ninpia_mtl_make_error(
                        [NSString stringWithFormat:@"Apple twin bridge does not support specialized function '%@'",
                                                   pf->_name ?: @"?"],
                        MTLLibraryErrorUnsupported);
                }
                return nil;
            } else {
                af = [twin newFunctionWithName:pf->_name];
            }
        }
        if (!af) {
            if (error) {
                *error = ninpia_mtl_make_error(
                    [NSString stringWithFormat:@"Cannot supply Apple twin for function '%@'",
                                               pf->_name ?: @"?"],
                    116);
            }
            return nil;
        }
        [out addObject:af];
    }
    return out;
}

- (id<MTLLibrary>)ninpiaLinkCoreImage:(SEL)sel
                         functions:(id)fns
                              info:(const void *)info
                             error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    /* Target MTLIOAccelDevice directly (safe when NinpiaMTLDevice subclasses NinpiaMTLDevice). */
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    struct objc_super sup = { self, base };
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = ninpia_mtl_make_error(@"CoreImage linker SPI unavailable on superclass", 112);
        }
        return nil;
    }
    id sendFns = fns;
    if ([fns isKindOfClass:[NSArray class]]) {
        NSArray *swapped = [self ninpiaSwapToAppleFunctions:(NSArray *)fns error:error];
        if (!swapped) {
            return nil;
        }
        sendFns = swapped;
    }
    typedef void *(*SuperLinkFn)(struct objc_super *, SEL, id, const void *,
                                 NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperLinkFn>(objc_msgSendSuper)(
        &sup, sel, sendFns, info, &superErr);
    if (!appleLib) {
        if (error) {
            *error = superErr ?: ninpia_mtl_make_error(@"CoreImage filter link failed", 113);
        }
        return nil;
    }
    return [self ninpiaBridgeAppleLibrary:appleLib error:error];
}

- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag
                          functions:(NSArray *)fns
                              error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithDAG:functions:error: unavailable on superclass", 117);
        }
        return nil;
    }
    NSArray *afns = [self ninpiaSwapToAppleFunctions:fns error:error];
    if (!afns) {
        return nil;
    }
    struct objc_super sup = { self, base };
    typedef void *(*SuperDagFn)(struct objc_super *, SEL, NSString *, NSArray *,
                                NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperDagFn>(objc_msgSendSuper)(
        &sup, sel, dag, afns, &superErr);
    if (!appleLib) {
        if (error) {
            *error = superErr ?: ninpia_mtl_make_error(@"DAG library stitch failed", 118);
        }
        return nil;
    }
    return [self ninpiaBridgeAppleLibrary:appleLib error:error];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)desc
                                             error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithStitchedDescriptor:error: unavailable on superclass", 119);
        }
        return nil;
    }
    MTLStitchedLibraryDescriptor *sendDesc = desc;
    if (desc) {
        MTLStitchedLibraryDescriptor *copy = [desc copy];
        if (desc.functions.count > 0u) {
            NSArray *afns = [self ninpiaSwapToAppleFunctions:desc.functions error:error];
            if (!afns) {
                return nil;
            }
            copy.functions = afns;
        }
        /* Strip NinpiaMTLBinaryArchive objects & FailOnBinaryArchiveMiss before delegating to
         * Apple's Metal framework superclass, which expects Apple's private binary archive class. */
        if ([copy respondsToSelector:@selector(setBinaryArchives:)]) {
            copy.binaryArchives = @[];
        }
        if ([copy respondsToSelector:@selector(options)] &&
            [copy respondsToSelector:@selector(setOptions:)]) {
            copy.options = (copy.options & ~MTLStitchedLibraryOptionFailOnBinaryArchiveMiss);
        }
        sendDesc = copy;
    }
    struct objc_super sup = { self, base };
    typedef void *(*SuperStitchFn)(struct objc_super *, SEL, MTLStitchedLibraryDescriptor *,
                                   NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperStitchFn>(objc_msgSendSuper)(
        &sup, sel, sendDesc, &superErr);
    if (!appleLib) {
        if (error) {
            *error = superErr ?: ninpia_mtl_make_error(@"Stitched library build failed", 119);
        }
        return nil;
    }
    return [self ninpiaBridgeAppleLibrary:appleLib error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)desc
                       completionHandler:(void (^)(id<MTLLibrary>, NSError *))completionHandler
{
    MTLStitchedLibraryDescriptor *descCopy = [desc copy];
    void (^handler)(id<MTLLibrary>, NSError *) = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descCopy error:&err];
        if (handler) {
            handler(lib, err);
        }
    });
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(MTLStitchedLibraryDescriptor *)desc
                                                error:(NSError *__autoreleasing *)error
{
    return [self newLibraryWithStitchedDescriptor:desc error:error];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)desc
                          destinationBinaryArchive:(id<MTLBinaryArchive>)archive
                                             error:(NSError *__autoreleasing *)error
{
    (void)archive;
    return [self newLibraryWithStitchedDescriptor:desc error:error];
}

- (id<MTLLibrary>)newLibraryWithGraphs:(id)graphs
                             functions:(NSArray *)fns
                                 error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithGraphs:functions:error: unavailable", 123);
        }
        return nil;
    }
    NSArray *afns = fns ? [self ninpiaSwapToAppleFunctions:fns error:error] : @[];
    if (!afns) return nil;
    struct objc_super sup = { self, base };
    typedef void *(*SuperGraphFn)(struct objc_super *, SEL, id, NSArray *, NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperGraphFn>(objc_msgSendSuper)(
        &sup, sel, graphs, afns, &superErr);
    if (!appleLib) {
        if (error) *error = superErr ?: ninpia_mtl_make_error(@"Graph library build failed", 124);
        return nil;
    }
    return [self ninpiaBridgeAppleLibrary:appleLib error:error];
}

- (id<MTLLibrary>)newLibraryWithDescriptor:(id)desc
                                     error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    Class base = class_getSuperclass([NinpiaMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithDescriptor:error: unavailable", 125);
        }
        return nil;
    }
    struct objc_super sup = { self, base };
    typedef void *(*SuperDescFn)(struct objc_super *, SEL, id, NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperDescFn>(objc_msgSendSuper)(
        &sup, sel, desc, &superErr);
    if (!appleLib) {
        if (error) *error = superErr ?: ninpia_mtl_make_error(@"newLibraryWithDescriptor failed", 126);
        return nil;
    }
    return [self ninpiaBridgeAppleLibrary:appleLib error:error];
}

- (void)newLibraryWithDescriptor:(id)desc
               completionHandler:(void (^)(id<MTLLibrary>, NSError *))completionHandler
{
    id descCopy = [desc respondsToSelector:@selector(copy)] ? [desc copy] : desc;
    void (^handler)(id<MTLLibrary>, NSError *) = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = [self newLibraryWithDescriptor:descCopy error:&err];
        if (handler) handler(lib, err);
    });
}

- (id<MTLLibrary>)newLibraryWithDescriptorSPI:(id)desc
                                        error:(NSError *__autoreleasing *)error
{
    return [self newLibraryWithDescriptor:desc error:error];
}

- (id<MTLLibrary>)newLibraryWithImageFilterFunctionsSPI:(id)fns
                                imageFilterFunctionInfo:(const void *)info
                                                  error:(NSError *__autoreleasing *)error
{
    return [self ninpiaLinkCoreImage:_cmd functions:fns info:info error:error];
}

- (id<MTLLibrary>)newLibraryWithCIFilters:(id)fns
                  imageFilterFunctionInfo:(const void *)info
                                    error:(NSError *__autoreleasing *)error
{
    return [self ninpiaLinkCoreImage:_cmd functions:fns info:info error:error];
}

- (id<MTLLibrary>)newLibraryWithCIFiltersForComputePipeline:(id)fns
                                    imageFilterFunctionInfo:(const void *)info
                                                      error:(NSError *__autoreleasing *)error
{
    return [self ninpiaLinkCoreImage:_cmd functions:fns info:info error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithImageFilterFunctionsSPI:(id)fns
                                                          imageFilterFunctionInfo:(const void *)info
                                                                            error:(NSError *__autoreleasing *)error
{
    id<MTLLibrary> lib = [self newLibraryWithImageFilterFunctionsSPI:fns
                                             imageFilterFunctionInfo:info
                                                               error:error];
    if (!lib) return nil;
    NSArray<NSString *> *names = [lib functionNames];
    if (names.count == 0u) {
        if (error) *error = ninpia_mtl_make_error(@"ImageFilter library contains no functions", 127);
        return nil;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:names[0]];
    if (!fn) {
        if (error) *error = ninpia_mtl_make_error(@"ImageFilter function lookup failed", 128);
        return nil;
    }
    return [self newComputePipelineStateWithFunction:fn error:error];
}

- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url
                              error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!url) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithURL: url is nil", 106);
        }
        return nil;
    }
    if (ninpia_is_blocked_nn_library_path(url.path)) {
        if (error) {
            *error = ninpia_mtl_make_error(
                @"Neural-network metallib refused by opt-out (NINPIA_NATIVE_ALLOW_NN=0 or phx-native-no-nn)",
                111);
        }
        return nil;
    }

    NSError *readErr = nil;
    NSData *d = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:&readErr];
    if (!d) {
        readErr = nil;
        d = [NSData dataWithContentsOfURL:url options:0 error:&readErr];
    }
    if (!d && url.path.length > 0u) {
        readErr = nil;
        d = [NSData dataWithContentsOfFile:url.path options:NSDataReadingMappedIfSafe error:&readErr];
        if (!d) {
            readErr = nil;
            d = [NSData dataWithContentsOfFile:url.path options:0 error:&readErr];
        }
    }
    if (!d) {
        if (error) {
            *error = readErr ?: ninpia_mtl_make_error(@"newLibraryWithURL: failed to read metallib", 107);
        }
        return nil;
    }

    return [[NinpiaMTLLibrary alloc] initWithDevice:self mtlbData:d error:error];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath
                               error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!filepath) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newLibraryWithFile: filepath is nil", 108);
        }
        return nil;
    }
    if (ninpia_is_blocked_nn_library_path(filepath)) {
        if (error) {
            *error = ninpia_mtl_make_error(
                @"Neural-network metallib refused by opt-out (NINPIA_NATIVE_ALLOW_NN=0 or phx-native-no-nn)",
                111);
        }
        return nil;
    }

    NSError *readErr = nil;
    NSData *d = [NSData dataWithContentsOfFile:filepath options:NSDataReadingMappedIfSafe error:&readErr];
    if (!d) {
        readErr = nil;
        d = [NSData dataWithContentsOfFile:filepath options:0 error:&readErr];
    }
    if (!d) {
        if (error) {
            *error = readErr ?: ninpia_mtl_make_error(@"newLibraryWithFile: failed to read metallib", 109);
        }
        return nil;
    }

    return [[NinpiaMTLLibrary alloc] initWithDevice:self mtlbData:d error:error];
}

- (id<MTLLibrary>)newDefaultLibrary
{
    NSURL *url = [[NSBundle mainBundle] URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        return nil;
    }
    return [self newLibraryWithURL:url error:nil];
}

- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle
                                        error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) {
            *error = ninpia_mtl_make_error(@"default.metallib not found in bundle", 110);
        }
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library
                                     error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!library || ![(id)library isKindOfClass:[NinpiaMTLLibrary class]]) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newDynamicLibrary: invalid library", 130);
        }
        return nil;
    }
    return [[NinpiaMTLDynamicLibrary alloc] initWithDevice:self
                                                library:static_cast<NinpiaMTLLibrary *>(library)
                                                  error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url
                                            error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!url) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newDynamicLibraryWithURL: url is nil", 131);
        }
        return nil;
    }
    return [[NinpiaMTLDynamicLibrary alloc] initWithDevice:self url:url error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibraryFromURL:(NSURL *)url
                                            error:(NSError *__autoreleasing *)error
{
    return [self newDynamicLibraryWithURL:url error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url
                                          options:(NSUInteger)options
                                            error:(NSError *__autoreleasing *)error
{
    (void)options;
    return [self newDynamicLibraryWithURL:url error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library
                         computeDescriptor:(id)desc
                                     error:(NSError *__autoreleasing *)error
{
    (void)desc;
    return [self newDynamicLibrary:library error:error];
}

/* --------------------------------------------------------------------------
 * Compute pipelines
 * -------------------------------------------------------------------------- */
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                             error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    NinpiaMTLFunction *resolvedFn = ninpia_resolve_gl_function(self, computeFunction, error);
    if (!resolvedFn) {
        if (error && !*error) {
            *error = ninpia_mtl_make_error(@"newComputePipelineStateWithFunction: invalid function", 200);
        }
        return nil;
    }
    return [[NinpiaMTLComputePipelineState alloc] initWithDevice:self
                                                     function:resolvedFn
                                                        error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError *__autoreleasing *)error
{
    if (reflection) {
        *reflection = nil;
    }
    NinpiaMTLFunction *resolvedFn = ninpia_resolve_gl_function(self, computeFunction, error);
    if (!resolvedFn) {
        if (error && !*error) {
            *error = ninpia_mtl_make_error(@"newComputePipelineStateWithFunction: invalid function", 200);
        }
        return nil;
    }
    id<MTLComputePipelineState> pso =
        [[NinpiaMTLComputePipelineState alloc] initWithDevice:self
                                                  function:resolvedFn
                                                     error:error];
    const bool wantRefl = (options != MTLPipelineOptionNone) || (resolvedFn->_pluginReturnData != nil);
    if (pso && reflection && wantRefl) {
        *reflection = (MTLComputePipelineReflection *)ninpia_build_compute_reflection(resolvedFn);
    }
    return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError *__autoreleasing *)error
{
    if (reflection) {
        *reflection = nil;
    }
    if (!descriptor || !descriptor.computeFunction) {
        if (error) {
            *error = ninpia_mtl_make_error(@"newComputePipelineStateWithDescriptor: missing computeFunction", 201);
        }
        return nil;
    }
    NinpiaMTLFunction *resolvedFn = ninpia_resolve_gl_function(self, descriptor.computeFunction, error);
    if (!resolvedFn) {
        if (error && !*error) {
            *error = ninpia_mtl_make_error(@"newComputePipelineStateWithDescriptor: invalid computeFunction", 202);
        }
        return nil;
    }

    NSMutableArray<NinpiaMTLFunction *> *linkedFns = nil;
    MTLLinkedFunctions *lf = descriptor.linkedFunctions;
    if (lf) {
        NSMutableSet<NSString *> *seenNames = [NSMutableSet set];
        auto addArr = [&](NSArray<id<MTLFunction>> *arr) {
            if (!arr) return;
            for (id<MTLFunction> f in arr) {
                if (![(id)f isKindOfClass:[NinpiaMTLFunction class]]) continue;
                NSString *nm = f.name;
                if (!nm || nm.length == 0u || [seenNames containsObject:nm]) continue;
                [seenNames addObject:nm];
                if (!linkedFns) linkedFns = [NSMutableArray array];
                [linkedFns addObject:static_cast<NinpiaMTLFunction *>(f)];
            }
        };
        addArr(lf.functions);
        addArr(lf.privateFunctions);
        addArr(lf.binaryFunctions);
        if (lf.groups) {
            for (NSString *gkey in lf.groups) {
                addArr(lf.groups[gkey]);
            }
        }
    }

    NSMutableArray<NSData *> *extraMtlbs = nil;
    auto addDynLibs = [&](NSArray<id<MTLDynamicLibrary>> *libs) {
        if (!libs) return;
        for (id<MTLDynamicLibrary> dl in libs) {
            if (![(id)dl isKindOfClass:[NinpiaMTLDynamicLibrary class]]) continue;
            NSData *d = static_cast<NinpiaMTLDynamicLibrary *>(dl)->_mtlbData;
            if (!d || d.length == 0u) continue;
            if (!extraMtlbs) extraMtlbs = [NSMutableArray array];
            bool dup = false;
            for (NSData *existing in extraMtlbs) {
                if (existing == d || (existing.length == d.length && [existing isEqualToData:d])) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                [extraMtlbs addObject:d];
            }
        }
    };
    addDynLibs(descriptor.preloadedLibraries);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    addDynLibs(descriptor.insertLibraries);
#pragma clang diagnostic pop

    const BOOL failOnMiss = ((options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0) ? YES : NO;
    NinpiaMTLComputePipelineState *pso =
        [[NinpiaMTLComputePipelineState alloc] initWithDevice:self
                                                  function:resolvedFn
                                           linkedFunctions:linkedFns
                                                extraMtlbs:extraMtlbs
                                            binaryArchives:descriptor.binaryArchives
                                         failOnArchiveMiss:failOnMiss
                                      stageInputDescriptor:descriptor.stageInputDescriptor
                                                     error:error];
    if (!pso) {
        return nil;
    }
    if (descriptor.label) {
        pso->_label = [descriptor.label copy];
    }
    pso->_supportIndirectCommandBuffers = descriptor.supportIndirectCommandBuffers ? YES : NO;
    if (descriptor.maxTotalThreadsPerThreadgroup > 0u &&
        descriptor.maxTotalThreadsPerThreadgroup < pso->_maxTotalThreadsPerTG) {
        pso->_maxTotalThreadsPerTG = descriptor.maxTotalThreadsPerThreadgroup;
    }
    const bool wantRefl = ((options & ~MTLPipelineOptionFailOnBinaryArchiveMiss) != MTLPipelineOptionNone) ||
                          (resolvedFn->_pluginReturnData != nil);
    if (reflection && wantRefl) {
        *reflection = (MTLComputePipelineReflection *)ninpia_build_compute_reflection(resolvedFn);
    }
    return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                               error:(NSError *__autoreleasing *)error
{
    return [self newComputePipelineStateWithDescriptor:descriptor
                                               options:MTLPipelineOptionNone
                                            reflection:nil
                                                 error:error];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
    MTLComputePipelineDescriptor *descCopy = [descriptor copy];
    MTLNewComputePipelineStateCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso =
            [self newComputePipelineStateWithDescriptor:descCopy error:&err];
        if (handler) {
            handler(pso, err);
        }
    });
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
    MTLNewComputePipelineStateCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso =
            [self newComputePipelineStateWithFunction:computeFunction error:&err];
        if (handler) {
            handler(pso, err);
        }
    });
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler
{
    MTLNewComputePipelineStateWithReflectionCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLComputePipelineReflection *refl = nil;
        id<MTLComputePipelineState> pso =
            [self newComputePipelineStateWithFunction:computeFunction
                                              options:options
                                           reflection:&refl
                                                error:&err];
        if (handler) {
            handler(pso, refl, err);
        }
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler
{
    MTLComputePipelineDescriptor *descCopy = [descriptor copy];
    MTLNewComputePipelineStateWithReflectionCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLComputePipelineReflection *refl = nil;
        id<MTLComputePipelineState> pso =
            [self newComputePipelineStateWithDescriptor:descCopy
                                                options:options
                                             reflection:&refl
                                                  error:&err];
        if (handler) {
            handler(pso, refl, err);
        }
    });
}

/* --------------------------------------------------------------------------
 * Render pipelines
 * -------------------------------------------------------------------------- */
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                             error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    return [[NinpiaMTLRenderPipelineState alloc] initWithDevice:self
                                                  descriptor:descriptor
                                                       error:error];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError *__autoreleasing *)error
{
    if (reflection) {
        *reflection = nil;
    }
    const BOOL failOnMiss = ((options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0) ? YES : NO;
    NinpiaMTLRenderPipelineState *pso =
        [[NinpiaMTLRenderPipelineState alloc] initWithDevice:self
                                               descriptor:descriptor
                                        failOnArchiveMiss:failOnMiss
                                                    error:error];
    const bool hasPluginRet = pso && ((pso->_vsFn && pso->_vsFn->_pluginReturnData != nil) ||
                                      (pso->_psFn && pso->_psFn->_pluginReturnData != nil));
    const bool wantRefl = ((options & ~MTLPipelineOptionFailOnBinaryArchiveMiss) != MTLPipelineOptionNone) ||
                          hasPluginRet;
    if (pso && reflection && wantRefl) {
        *reflection = (MTLRenderPipelineReflection *)ninpia_build_render_reflection_with_fns(
            descriptor, pso->_vsFn, pso->_psFn);
    }
    return pso;
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
    MTLRenderPipelineDescriptor *descCopy = [descriptor copy];
    MTLNewRenderPipelineStateCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLRenderPipelineState> pso =
            [self newRenderPipelineStateWithDescriptor:descCopy error:&err];
        if (handler) {
            handler(pso, err);
        }
    });
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
    MTLRenderPipelineDescriptor *descCopy = [descriptor copy];
    MTLNewRenderPipelineStateWithReflectionCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLRenderPipelineReflection *refl = nil;
        id<MTLRenderPipelineState> pso =
            [self newRenderPipelineStateWithDescriptor:descCopy
                                               options:options
                                            reflection:&refl
                                                 error:&err];
        if (handler) {
            handler(pso, refl, err);
        }
    });
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError *__autoreleasing *)error
{
    if (reflection) {
        *reflection = nil;
    }
    if (error) {
        *error = nil;
    }
    const BOOL failOnMiss = ((options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0) ? YES : NO;
    NinpiaMTLRenderPipelineState *pso =
        [[NinpiaMTLRenderPipelineState alloc] initWithDevice:self
                                           meshDescriptor:descriptor
                                        failOnArchiveMiss:failOnMiss
                                                    error:error];
    if (pso && reflection &&
        (options & ~MTLPipelineOptionFailOnBinaryArchiveMiss) != MTLPipelineOptionNone) {
        NinpiaMTLRenderPipelineReflection *r = [[NinpiaMTLRenderPipelineReflection alloc] init];
        r->_objectBindings = pso->_objFn ? [pso->_objFn ninpiaArguments] : @[];
        r->_meshBindings = pso->_meshFn ? [pso->_meshFn ninpiaArguments] : @[];
        r->_fragmentArguments = pso->_psFn ? [pso->_psFn ninpiaArguments] : @[];
        *reflection = (MTLRenderPipelineReflection *)r;
    }
    return pso;
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler
{
    MTLMeshRenderPipelineDescriptor *descCopy = [descriptor copy];
    MTLNewRenderPipelineStateWithReflectionCompletionHandler handler = [completionHandler copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLRenderPipelineReflection *refl = nil;
        id<MTLRenderPipelineState> pso =
            [self newRenderPipelineStateWithMeshDescriptor:descCopy
                                                   options:options
                                                reflection:&refl
                                                     error:&err];
        if (handler) {
            handler(pso, refl, err);
        }
    });
}

/* --------------------------------------------------------------------------
 * Events
 * -------------------------------------------------------------------------- */
- (id<MTLEvent>)newEvent
{
    return [[NinpiaMTLEvent alloc] initWithDevice:self];
}

- (id<MTLSharedEvent>)newSharedEvent
{
    return [[NinpiaMTLSharedEvent alloc] initWithDevice:self];
}

@end

#pragma clang diagnostic pop
