/*
 * PhxMTLDevice.mm — PhxMTLDevice (MTLIOAccelDevice subclass) and safe
 *                   asynchronous VCN 4.0.2 AV1 decoder auto-registration.
 *
 * ZERO Vulkan. ZERO RADV. ZERO libnvmtl_translate. ZERO libLLVM.
 */

#import "PhxMTLInternal.h"

#import <IOKit/IOKitLib.h>
#import <dispatch/dispatch.h>
#import <mach-o/dyld.h>
#import <mach-o/loader.h>
#import <mach/mach.h>
#import <mach/mach_vm.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>

namespace {

constexpr NSUInteger kPhxMaxBufferLength = 1024ULL << 20;     /* 1024 MiB */
constexpr uint64_t   kPhxMaxWorkingSet   = 2ULL << 30;        /* 2 GiB */
constexpr NSUInteger kPhxMaxTGMemLength  = 65536u;            /* 64 KiB LDS */
constexpr uint32_t   kPhxFourCCAV1       = 0x61763031u;       /* 'av01' */

constexpr const char *kPhxAv1DecoderPath =
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/"
    "VideoPlugIns/PhxAV1VideoDecoder.bundle/Contents/MacOS/PhxAV1VideoDecoder";

static const char kPhxReaperQueueTag = 0;

/* Note: once _dyld_register_func_for_add_image installs phx_av1_on_image_add,
 * this bundle is permanently resident for the lifetime of the process (macOS
 * does not support unregistering dyld add-image callbacks). */
std::atomic<int> g_av1_reg_state{0};   /* -1 = failed, 0 = idle, 1 = registering, 2 = registered */
std::atomic<int> g_av1_dyld_hooked{0}; /* 0 = not hooked, 1 = hooked */

bool phx_av1_killswitch_active(void)
{
    const char *env = getenv("PHX_AV1_HW_OFF");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) {
        return true;
    }
    return (access("/Library/GPUBundles/phxav1-off", F_OK) == 0 ||
            access("/Users/Shared/gpu/av1-hw-off", F_OK) == 0 ||
            access("/Library/GPUBundles/phxva-off", F_OK) == 0);
}

bool phx_av1_validate_root_only_path(const char *path)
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

void phx_av1_on_image_add(const struct mach_header *mh, intptr_t slide)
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
                        phx_av1_auto_register();
                    });
                }
            }
            break;
        }
        offset += lc->cmdsize;
    }
}

bool phx_probe_host_readable(const void *ptr, size_t len)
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

bool phx_safe_copy_from_host(void *dst, const void *src, size_t len)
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

extern "C" void phx_av1_auto_register(void)
{
    const int curState = g_av1_reg_state.load(std::memory_order_acquire);
    if (curState == 2 || curState == -1) {
        return;
    }

    const char *me = getprogname();
    if (!me || strcmp(me, "WindowServer") == 0) {
        return;
    }
    if (phx_av1_killswitch_active()) {
        return;
    }

    typedef int32_t (*VTRegFn)(uint32_t, CFDictionaryRef, void *);
    VTRegFn reg = reinterpret_cast<VTRegFn>(
        dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo"));
    if (!reg) {
        if (g_av1_dyld_hooked.exchange(1, std::memory_order_acq_rel) == 0) {
            _dyld_register_func_for_add_image(phx_av1_on_image_add);
        }
        return;
    }

    int expected = 0;
    if (!g_av1_reg_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        return;
    }

    if (!phx_av1_validate_root_only_path(kPhxAv1DecoderPath)) {
        g_av1_reg_state.store(0, std::memory_order_release);
        return;
    }

    void *handle = dlopen(kPhxAv1DecoderPath, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        g_av1_reg_state.store(0, std::memory_order_release);
        return;
    }

    void *factory = dlsym(handle, "PhxAV1_VTDecoder_CreateInstance");
    if (!factory) {
        dlclose(handle);
        g_av1_reg_state.store(0, std::memory_order_release);
        return;
    }

    int32_t st = -1;
    @autoreleasepool {
        NSDictionary *info = @{
            @"CMClassImplementationID": @"com.wujie14.videotoolbox.videodecoder.av1.phx",
            @"CMClassImplementationName": @"Radeon 780M VCN AV1 HW Decoder",
            @"VTRating": @1000,
            @"VTIsHardwareAccelerated": @YES,
        };
        st = reg(kPhxFourCCAV1, (__bridge CFDictionaryRef)info, factory);
    }
    if (st == 0) {
        g_av1_reg_state.store(2, std::memory_order_release);
    } else {
        dlclose(handle);
        g_av1_reg_state.store(-1, std::memory_order_release);
    }
}

extern "C" int phx_diag_level(void)
{
    static int g_level = 0;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        const char *env = getenv("PHX_NATIVE_DIAG");
        if (env && env[0] != '\0') {
            int v = atoi(env);
            if (v > 0) {
                g_level = v;
            }
        }
    });
    return g_level;
}

extern "C" void phx_diag_log(const char *fmt, ...)
{
    if (!fmt || phx_diag_level() <= 0) {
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
    fprintf(stderr, "[PhxDiag] %s\n", buf);
}

extern "C" bool phx_diag3_budget_take(void)
{
    static uint64_t g_diag3_limit = 4000ull;
    static std::atomic<uint64_t> g_diag3_count{0ull};
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *env = getenv("PHX_NATIVE_DIAG_LIMIT");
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

static int phx_alloc_mtl_bo_raw(phx_dev_t *dev,
                                uint64_t size,
                                uint64_t align,
                                MTLStorageMode storageMode,
                                uint32_t extraAllocFlags,
                                bool needZero,
                                phx_bo_t **outBo)
{
    if (!dev || !outBo || size == 0ull || size > UINT64_MAX - 4095ull) {
        return EINVAL;
    }
    *outBo = nullptr;
    const uint64_t boSize = (size + 4095ull) & ~4095ull;
    const uint64_t effAlign = align ? align : 4096ull;
    const bool needCpuMap = (extraAllocFlags & PHX_BO_CPU_MAP) != 0u;
    phx_bo_t *bo = nullptr;
    int rc = ENOMEM;

    if (storageMode == MTLStorageModePrivate) {
        /* Try VRAM visible (2 GiB) -> GTT (4 GiB) -> VRAM hi no-CPU-map (+2 GiB). */
        rc = phx_bo_alloc(dev, boSize, effAlign,
                          PHX_AMDGPU_GEM_DOMAIN_VRAM,
                          PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          PHX_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
        if (rc == ENOMEM) {
            rc = phx_bo_alloc(dev, boSize, effAlign,
                              PHX_AMDGPU_GEM_DOMAIN_GTT,
                              PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              PHX_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
        }
        if (rc == ENOMEM && !needCpuMap) {
            rc = phx_bo_alloc(dev, boSize, effAlign,
                              PHX_AMDGPU_GEM_DOMAIN_VRAM,
                              PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS,
                              extraAllocFlags, 0u, &bo);
        }
    } else {
        /* Shared/Managed: try GTT (4 GiB) -> VRAM visible (2 GiB). */
        rc = phx_bo_alloc(dev, boSize, effAlign,
                          PHX_AMDGPU_GEM_DOMAIN_GTT,
                          PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          PHX_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
        if (rc == ENOMEM) {
            rc = phx_bo_alloc(dev, boSize, effAlign,
                              PHX_AMDGPU_GEM_DOMAIN_VRAM,
                              PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                              PHX_BO_CPU_MAP | extraAllocFlags, 0u, &bo);
        }
    }

    if (rc == 0 && bo) {
        if (needZero && (bo->placed_bits & PHXN_PLACED_ZEROED) == 0u && bo->cpu_ptr != nullptr) {
            memset(bo->cpu_ptr, 0, static_cast<size_t>(bo->size));
        }
        *outBo = bo;
        return 0;
    }

    if (bo) {
        phx_bo_free(dev, bo);
    }
    const uint32_t idx = g_bo_alloc_fail_logs.fetch_add(1u, std::memory_order_relaxed);
    if (idx < 8u) {
        fprintf(stderr, "[PhxNativeMetal] bo alloc failed rc=%d size=%llu mode=%lu live=%llu\n",
                rc,
                static_cast<unsigned long long>(boSize),
                static_cast<unsigned long>(storageMode),
                static_cast<unsigned long long>(phx_dev_live_bo_bytes(dev)));
    }
    return rc;
}

int phx_alloc_mtl_bo(phx_dev_t *dev,
                     uint64_t size,
                     uint64_t align,
                     MTLStorageMode storageMode,
                     uint32_t extraAllocFlags,
                     phx_bo_t **outBo)
{
    return phx_alloc_mtl_bo_raw(dev, size, align, storageMode, extraAllocFlags,
                                /*needZero=*/true, outBo);
}

int phx_alloc_mtl_bo_for_device(PhxMTLDevice *mtlDev,
                                uint64_t size,
                                uint64_t align,
                                MTLStorageMode storageMode,
                                uint32_t extraAllocFlags,
                                bool needZero,
                                phx_bo_t **outBo)
{
    if (!mtlDev || !mtlDev->_dev || !outBo || size == 0ull || size > UINT64_MAX - 4095ull) {
        return EINVAL;
    }
    *outBo = nullptr;
    const uint64_t boSize = (size + 4095ull) & ~4095ull;
    const uint64_t effAlign = align ? align : 4096ull;
    const bool needCpuMap = (extraAllocFlags & PHX_BO_CPU_MAP) != 0u;
    const bool bypassCache =
        ((extraAllocFlags & (PHX_BO_EXEC | PHX_BO_LOW_VA)) != 0u) ||
        boSize < kPhxBoCacheMinBytes ||
        boSize > kPhxBoCacheMaxSingle;

    if (!bypassCache && mtlDev->_lockInit) {
        phx_bo_t *hit = nullptr;
        const bool wantVram = (storageMode == MTLStorageModePrivate);
        const bool requireCpu = needCpuMap || needZero || (storageMode != MTLStorageModePrivate);

        pthread_mutex_lock(&mtlDev->_lock);
        int bestIdx = -1;
        for (int i = static_cast<int>(mtlDev->_boCacheCount) - 1; i >= 0; --i) {
            const phx_cached_bo_t &e = mtlDev->_boCache[i];
            if (!e.bo || e.bo->size != boSize) {
                continue;
            }
            if ((e.bo->gpu_va & (effAlign - 1ull)) != 0ull) {
                continue;
            }
            if (requireCpu && e.bo->cpu_ptr == nullptr) {
                continue;
            }
            if (e.isVram == wantVram) {
                bestIdx = i;
                break;
            }
            if (bestIdx < 0) {
                bestIdx = i;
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
                            sizeof(phx_cached_bo_t));
            }
            mtlDev->_boCache[last] = phx_cached_bo_t{};
            mtlDev->_boCacheCount = last;
        }
        pthread_mutex_unlock(&mtlDev->_lock);

        if (hit) {
            /* Clear stale kernel zeroed bit since BO may contain prior contents. */
            hit->placed_bits &= ~PHXN_PLACED_ZEROED;
            if (needZero) {
                memset(hit->cpu_ptr, 0, static_cast<size_t>(hit->size));
            }
            *outBo = hit;
            return 0;
        }
    }

    int rc = phx_alloc_mtl_bo_raw(mtlDev->_dev, boSize, effAlign, storageMode,
                                  extraAllocFlags, needZero, outBo);
    if (rc == ENOMEM || rc == ENOSPC) {
        [mtlDev phxDrainCachesForBoPressure];
        rc = phx_alloc_mtl_bo_raw(mtlDev->_dev, boSize, effAlign, storageMode,
                                  extraAllocFlags, needZero, outBo);
    }
    return rc;
}

static int phx_slab_alloc_shared_cb(void *ctx, uint64_t size, uint64_t align, phx_bo_t **out_bo)
{
    PhxMTLDevice *dev = (__bridge PhxMTLDevice *)ctx;
    if (!dev || !dev->_dev) {
        return EINVAL;
    }
    return phx_alloc_mtl_bo_for_device(dev, size, align, MTLStorageModeShared,
                                       PHX_BO_CPU_MAP, /*needZero=*/false, out_bo);
}

static int phx_slab_alloc_private_cb(void *ctx, uint64_t size, uint64_t align, phx_bo_t **out_bo)
{
    PhxMTLDevice *dev = (__bridge PhxMTLDevice *)ctx;
    if (!dev || !dev->_dev) {
        return EINVAL;
    }
    return phx_alloc_mtl_bo_for_device(dev, size, align, MTLStorageModePrivate,
                                       PHX_BO_CPU_MAP, /*needZero=*/false, out_bo);
}

static int phx_slab_alloc_isa_cb(void *ctx, uint64_t size, uint64_t align, phx_bo_t **out_bo)
{
    PhxMTLDevice *dev = (__bridge PhxMTLDevice *)ctx;
    if (!dev || !dev->_dev || !out_bo) {
        return EINVAL;
    }
    *out_bo = nullptr;
    int rc = phx_bo_alloc(dev->_dev,
                          size,
                          align,
                          PHX_AMDGPU_GEM_DOMAIN_GTT,
                          PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          PHX_BO_CPU_MAP | PHX_BO_EXEC | PHX_BO_LOW_VA,
                          0u,
                          out_bo);
    if (rc == ENOMEM || rc == ENOSPC) {
        [dev phxDrainCachesForBoPressure];
        rc = phx_bo_alloc(dev->_dev,
                          size,
                          align,
                          PHX_AMDGPU_GEM_DOMAIN_GTT,
                          PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          PHX_BO_CPU_MAP | PHX_BO_EXEC | PHX_BO_LOW_VA,
                          0u,
                          out_bo);
    }
    return rc;
}

static void phx_slab_free_bo_cb(void *ctx, phx_bo_t *bo)
{
    PhxMTLDevice *dev = (__bridge PhxMTLDevice *)ctx;
    if (dev && dev->_dev && bo) {
        phx_bo_free(dev->_dev, bo);
    }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"

@implementation PhxMTLDevice

- (BOOL)phxShouldAllowCurrentProcess
{
    return YES;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
    self = [super initWithAcceleratorPort:port];
    if (!self) {
        return nil;
    }
    if (![self phxShouldAllowCurrentProcess]) {
        return nil;
    }

    _registryID = 0u;
    if (port != IO_OBJECT_NULL) {
        uint64_t regID = 0u;
        if (IORegistryEntryGetRegistryEntryID(port, &regID) == KERN_SUCCESS) {
            _registryID = regID;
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
    _activeCbCount.store(0u, std::memory_order_relaxed);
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
    _reaperQueue = dispatch_queue_create("com.wujie14.phxmetal.reaper", DISPATCH_QUEUE_SERIAL);
    _reaperGroup = dispatch_group_create();
    if (_reaperQueue) {
        dispatch_queue_set_specific(_reaperQueue, &kPhxReaperQueueTag, (__bridge void *)self, nullptr);
    }
    _ioSurfKeep = [NSMutableDictionary new];
    _ioSurfOrder = [NSMutableArray new];
    _ioSurfLive = [NSMapTable strongToWeakObjectsMapTable];
    _nextResId = 1u;
    _maxThreadsPerTG = 1024u;
    _gpuTimeoutGen.store(0u, std::memory_order_relaxed);
    _boCacheCount = 0u;
    _boCacheBytes = 0u;
    for (uint32_t si = 0u; si < kPhxSubmitRingSlots; ++si) {
        _submitSlots[si].pending_seq.store(0u, std::memory_order_relaxed);
    }

    if (phx_dev_open(&_dev) != 0 || !_dev) {
        return nil;
    }

    /* Prefer per-process Darwin user cache subdir (required by Tahoe WindowServer.sb Seatbelt
     * profile: .../C/WindowServer/PhxNativeMetal), then .../C/PhxNativeMetal, then HOME/Library/Caches.
     * Probe actual writability via mkstemp+unlink so sandboxed processes cleanly disable disk caching
     * without generating Seatbelt violation spam. NEVER fall back to world-writable /tmp. */
    auto probeCacheDirWritable = [](const char *dir) -> bool {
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
        const int n = snprintf(probe, sizeof(probe), "%s/.phx_probe.XXXXXX", dir);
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
    const char *prog = getprogname();
    const bool isWindowServerProc =
        (getuid() == 88u) || (prog && strcmp(prog, "WindowServer") == 0);
    const size_t dcLen = confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCache, sizeof(darwinCache));
    if (dcLen > 1u && dcLen < sizeof(darwinCache) && darwinCache[0] == '/') {
        if (prog && prog[0] != '\0' && !strchr(prog, '/')) {
            char progParent[PATH_MAX];
            const int pn = snprintf(progParent, sizeof(progParent), "%s%s", darwinCache, prog);
            if (pn > 0 && static_cast<size_t>(pn) < sizeof(progParent)) {
                struct stat pst{};
                if (stat(progParent, &pst) != 0 && isWindowServerProc) {
                    (void)mkdir(progParent, 0700);
                }
                if (stat(progParent, &pst) == 0 && S_ISDIR(pst.st_mode)) {
                    const int n = snprintf(cacheDir, sizeof(cacheDir), "%s/PhxNativeMetal", progParent);
                    if (n > 0 && static_cast<size_t>(n) < sizeof(cacheDir) &&
                        probeCacheDirWritable(cacheDir)) {
                        cacheDirPtr = cacheDir;
                    }
                }
            }
        }
        if (!cacheDirPtr && !isWindowServerProc) {
            const int n = snprintf(cacheDir, sizeof(cacheDir), "%sPhxNativeMetal", darwinCache);
            if (n > 0 && static_cast<size_t>(n) < sizeof(cacheDir) &&
                probeCacheDirWritable(cacheDir)) {
                cacheDirPtr = cacheDir;
            }
        }
    }
    if (!cacheDirPtr && !isWindowServerProc) {
        const char *home = getenv("HOME");
        if (home && home[0] == '/') {
            const int n = snprintf(cacheDir, sizeof(cacheDir),
                                   "%s/Library/Caches/PhxNativeMetal", home);
            if (n > 0 && static_cast<size_t>(n) < sizeof(cacheDir) &&
                probeCacheDirWritable(cacheDir)) {
                cacheDirPtr = cacheDir;
            }
        }
    }

    _compiler = phx_compiler_create(cacheDirPtr);
    if (_compiler && cacheDirPtr != nullptr) {
        _cacheDir = [NSString stringWithUTF8String:cacheDirPtr];
    }
    if (!_compiler && cacheDirPtr != nullptr) {
        _compiler = phx_compiler_create(nullptr);
    }
    if (!_compiler) {
        return nil;
    }

    const int attrRc = phx_bo_alloc(_dev,
                                    kPhxAttrRingSize,
                                    65536ull,
                                    PHX_AMDGPU_GEM_DOMAIN_GTT,
                                    PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                                    PHX_BO_CPU_MAP | PHX_BO_LOW_VA,
                                    0u,
                                    &_attrRingBo);
    if (attrRc != 0 || !_attrRingBo ||
        (_attrRingBo->gpu_va >> 32) != 0ull ||
        (_attrRingBo->gpu_va & 0xFFFFull) != 0ull) {
        return nil;
    }
    if (_attrRingBo->cpu_ptr) {
        memset(_attrRingBo->cpu_ptr, 0, static_cast<size_t>(_attrRingBo->size));
    }

    phx_slab_pool_cfg_t sharedCfg{};
    sharedCfg.slab_size = kPhxSlabSize;
    sharedCfg.max_alloc_size = kPhxSlabMaxAlloc;
    sharedCfg.min_align = kPhxSlabMinAlign;
    sharedCfg.slab_align = 65536ull;
    sharedCfg.max_slabs = kPhxSlabMaxSlabs;
    sharedCfg.max_idle_slabs = kPhxSlabMaxIdleSlabs;
    sharedCfg.require_low_va = false;
    sharedCfg.require_cpu_map = true;
    sharedCfg.alloc_bo = phx_slab_alloc_shared_cb;
    sharedCfg.free_bo = phx_slab_free_bo_cb;
    sharedCfg.ctx = (__bridge void *)self;
    if (phx_slab_pool_init(&_sharedSlabPool, &sharedCfg) != 0) {
        return nil;
    }

    phx_slab_pool_cfg_t privateCfg = sharedCfg;
    privateCfg.alloc_bo = phx_slab_alloc_private_cb;
    if (phx_slab_pool_init(&_privateSlabPool, &privateCfg) != 0) {
        phx_slab_pool_destroy(&_sharedSlabPool);
        return nil;
    }

    phx_slab_pool_cfg_t isaCfg{};
    isaCfg.slab_size = kPhxSlabSize;
    isaCfg.max_alloc_size = kPhxSlabMaxAlloc;
    isaCfg.min_align = kPhxSlabMinAlign;
    isaCfg.slab_align = 4096ull;
    isaCfg.max_slabs = kPhxSlabIsaMaxSlabs;
    isaCfg.max_idle_slabs = 1u;
    isaCfg.require_low_va = true;
    isaCfg.require_cpu_map = true;
    isaCfg.alloc_bo = phx_slab_alloc_isa_cb;
    isaCfg.free_bo = phx_slab_free_bo_cb;
    isaCfg.ctx = (__bridge void *)self;
    if (phx_slab_pool_init(&_isaSlabPool, &isaCfg) != 0) {
        phx_slab_pool_destroy(&_privateSlabPool);
        phx_slab_pool_destroy(&_sharedSlabPool);
        return nil;
    }
    _slabPoolsInit = true;

    phx_slab_pool_cfg_t srdCfg{};
    srdCfg.slab_size = 256ull * 1024ull;
    srdCfg.max_alloc_size = 4096ull;
    srdCfg.min_align = 32ull;
    srdCfg.slab_align = 4096ull;
    srdCfg.max_slabs = 64u;
    srdCfg.max_idle_slabs = 2u;
    srdCfg.require_low_va = false;
    srdCfg.require_cpu_map = true;
    srdCfg.alloc_bo = phx_slab_alloc_shared_cb;
    srdCfg.free_bo = phx_slab_free_bo_cb;
    srdCfg.ctx = (__bridge void *)self;
    if (phx_slab_pool_init(&_srdSlabPool, &srdCfg) == 0) {
        _srdSlabPoolInit = true;
    }

    _handleRegistry = [NSMapTable strongToWeakObjectsMapTable];

    SEL initLimitsSel = sel_registerName("initLimits");
    if ([self respondsToSelector:initLimitsSel]) {
        typedef void (*InitLimitsFn)(id, SEL);
        reinterpret_cast<InitLimitsFn>(objc_msgSend)(self, initLimitsSel);
    }

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        phx_av1_auto_register();
    });

    return self;
}

- (void)dealloc
{
    _drainingDealloc = true;
    if (_dev) {
        for (uint32_t si = 0u; si < kPhxSubmitRingSlots; ++si) {
            phx_submit_slot_t *s = &_submitSlots[si];
            const uint64_t pseq = s->pending_seq.load(std::memory_order_acquire);
            if (pseq != 0u) {
                uint64_t retired = 0u;
                int wrc = phx_wait_seq(_dev, pseq, PHXN_WAIT_CAP_NS, &retired);
                if (wrc != 0) {
                    if (s->ring_bo) {
                        [self phxQuarantineBo:s->ring_bo];
                        s->ring_bo = nullptr;
                    }
                    if (s->ib_bo) {
                        [self phxQuarantineBo:s->ib_bo];
                        s->ib_bo = nullptr;
                        s->ib_next_slot = 0u;
                    }
                }
                s->pending_seq.store(0u, std::memory_order_release);
            }
        }
    }
    [self phxDrainIOSurfaceCache];
    [self phxDrainBoCache];
    if (_computeScratchBo) {
        phx_bo_free(_dev, _computeScratchBo);
        _computeScratchBo = nullptr;
        _computeScratchWaveBytes = 0u;
    }
    if (_sparseZeroBo) {
        phx_bo_free(_dev, _sparseZeroBo);
        _sparseZeroBo = nullptr;
    }
    for (uint32_t si = 0u; si < kPhxSubmitRingSlots; ++si) {
        phx_submit_slot_t *s = &_submitSlots[si];
        if (s->ib_bo) {
            phx_bo_free(_dev, s->ib_bo);
            s->ib_bo = nullptr;
            s->ib_next_slot = 0u;
        }
        if (s->ring_bo) {
            phx_bo_free(_dev, s->ring_bo);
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
        phx_slab_pool_destroy(&_srdSlabPool);
        _srdSlabPoolInit = false;
    }
    if (_slabPoolsInit) {
        phx_slab_pool_destroy(&_isaSlabPool);
        phx_slab_pool_destroy(&_privateSlabPool);
        phx_slab_pool_destroy(&_sharedSlabPool);
        _slabPoolsInit = false;
    }
    if (_attrRingBo) {
        phx_bo_free(_dev, _attrRingBo);
        _attrRingBo = nullptr;
    }
    if (_quarantinedBos) {
        for (uint32_t qi = 0u; qi < _quarantinedBoCount; ++qi) {
            if (_dev && _quarantinedBos[qi]) {
                phx_bo_free(_dev, _quarantinedBos[qi]);
            }
        }
        free(_quarantinedBos);
        _quarantinedBos = nullptr;
        _quarantinedBoCount = 0u;
        _quarantinedBoCap = 0u;
    }
    if (_compiler) {
        phx_compiler_destroy(_compiler);
        _compiler = nullptr;
    }
    if (_dev) {
        phx_dev_close(_dev);
        _dev = nullptr;
    }
    if (_idleSyncInit) {
        pthread_cond_destroy(&_idleCond);
        pthread_mutex_destroy(&_idleLock);
        _idleSyncInit = false;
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

- (void)phxTrackCbStart
{
    if (_idleSyncInit) {
        pthread_mutex_lock(&_idleLock);
        _activeCbCount.fetch_add(1u, std::memory_order_acq_rel);
        pthread_mutex_unlock(&_idleLock);
    } else {
        _activeCbCount.fetch_add(1u, std::memory_order_acq_rel);
    }
}

- (void)phxTrackCbFinish
{
    if (_idleSyncInit) {
        pthread_mutex_lock(&_idleLock);
        const uint32_t prev = _activeCbCount.fetch_sub(1u, std::memory_order_acq_rel);
        if (prev <= 1u) {
            pthread_cond_broadcast(&_idleCond);
        }
        pthread_mutex_unlock(&_idleLock);
    } else {
        _activeCbCount.fetch_sub(1u, std::memory_order_acq_rel);
    }
}

- (BOOL)phxIsGpuIdle
{
    if (_activeCbCount.load(std::memory_order_acquire) != 0u) {
        return NO;
    }
    if (!_dev) {
        return YES;
    }
    uint64_t maxSeq = 0u;
    for (uint32_t si = 0u; si < kPhxSubmitRingSlots; ++si) {
        const uint64_t pseq = _submitSlots[si].pending_seq.load(std::memory_order_acquire);
        if (pseq > maxSeq) maxSeq = pseq;
    }
    if (maxSeq == 0u) {
        return YES;
    }
    uint64_t retired = 0u;
    return (phx_wait_seq(_dev, maxSeq, 0ull, &retired) == 0) ? YES : NO;
}

- (void)phxWaitGpuIdle
{
    if (_idleSyncInit) {
        pthread_mutex_lock(&_idleLock);
        struct timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 10;
        while (_activeCbCount.load(std::memory_order_acquire) != 0u) {
            if (pthread_cond_timedwait(&_idleCond, &_idleLock, &ts) == ETIMEDOUT) {
                break;
            }
        }
        pthread_mutex_unlock(&_idleLock);
    }
    if (_dev) {
        uint64_t maxSeq = 0u;
        for (uint32_t si = 0u; si < kPhxSubmitRingSlots; ++si) {
            const uint64_t pseq = _submitSlots[si].pending_seq.load(std::memory_order_acquire);
            if (pseq > maxSeq) maxSeq = pseq;
        }
        if (maxSeq != 0u) {
            uint64_t retired = 0u;
            (void)phx_wait_seq(_dev, maxSeq, PHXN_WAIT_CAP_NS, &retired);
        }
    }
}

- (uint64_t)phxAllocResId
{
    pthread_mutex_lock(&_lock);
    uint64_t rid = _nextResId++;
    if (rid == 0u) {
        rid = _nextResId++;
    }
    pthread_mutex_unlock(&_lock);
    return rid;
}

- (uint64_t)phxRegisterGpuHandleForObject:(id)obj
{
    if (!obj || !_lockInit) return 0ull;
    pthread_mutex_lock(&_lock);
    uint64_t hid = _nextResId++;
    if (hid == 0u) {
        hid = _nextResId++;
    }
    if (!_handleRegistry) {
        _handleRegistry = [NSMapTable strongToWeakObjectsMapTable];
    }
    [_handleRegistry setObject:obj forKey:@(hid)];
    pthread_mutex_unlock(&_lock);
    return hid;
}

- (void)phxUnregisterGpuHandle:(uint64_t)handle
{
    if (handle == 0ull || !_lockInit) return;
    pthread_mutex_lock(&_lock);
    [_handleRegistry removeObjectForKey:@(handle)];
    pthread_mutex_unlock(&_lock);
}

- (id)phxLookupGpuHandle:(uint64_t)handle expectedClass:(Class)cls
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

- (phx_bo_t *)phxEnsureSparseZeroBo
{
    if (!_dev || !_lockInit) return nullptr;
    pthread_mutex_lock(&_lock);
    if (!_sparseZeroBo) {
        phx_bo_t *zbo = nullptr;
        int rc = phx_bo_alloc(_dev,
                              PHX_SPARSE_TILE_BYTES,
                              PHX_SPARSE_TILE_BYTES,
                              PHX_AMDGPU_GEM_DOMAIN_GTT,
                              0u,
                              PHX_BO_CPU_MAP,
                              0u,
                              &zbo);
        if (rc == 0 && zbo) {
            if (zbo->cpu_ptr) {
                memset(zbo->cpu_ptr, 0, PHX_SPARSE_TILE_BYTES);
            }
            _sparseZeroBo = zbo;
        } else if (zbo) {
            phx_bo_free(_dev, zbo);
        }
    }
    phx_bo_t *ret = _sparseZeroBo;
    pthread_mutex_unlock(&_lock);
    return ret;
}

- (void)phxQuarantineBo:(phx_bo_t *)bo
{
    if (!bo) {
        return;
    }
    _gpuTimeoutGen.fetch_add(1u, std::memory_order_acq_rel);
    pthread_mutex_lock(&_lock);
    if (_quarantinedBoCount >= _quarantinedBoCap) {
        const uint32_t newCap = (_quarantinedBoCap == 0u) ? 16u : (_quarantinedBoCap * 2u);
        if (newCap > _quarantinedBoCap) {
            phx_bo_t **grown = static_cast<phx_bo_t **>(
                realloc(_quarantinedBos, static_cast<size_t>(newCap) * sizeof(phx_bo_t *)));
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

static inline bool phx_on_device_reaper_queue(PhxMTLDevice *dev)
{
    return dev && dev->_reaperQueue &&
           (dispatch_get_specific(&kPhxReaperQueueTag) == (__bridge void *)dev);
}

- (void)phxReapObjectsAsync:(NSArray *)objs
{
    if (!objs || objs.count == 0u) {
        return;
    }
    if (_drainingDealloc || !_reaperQueue || !_reaperGroup || phx_on_device_reaper_queue(self)) {
        return;
    }
    NSArray *batch = [objs copy];
    dispatch_group_enter(_reaperGroup);
    dispatch_async(_reaperQueue, ^{
        @autoreleasepool {
            (void)batch;
        }
        dispatch_group_leave(self->_reaperGroup);
    });
}

- (void)phxAsyncFreeIOSurfaceBosHost:(phx_bo_t *)hostBo
                                  bo:(phx_bo_t *)bo
                       holdIOSurface:(IOSurfaceRef)surf
{
    if (!hostBo && !bo) {
        if (surf) {
            CFRelease(surf);
        }
        return;
    }
    if (_drainingDealloc || !_reaperQueue || !_reaperGroup || !_dev ||
        phx_on_device_reaper_queue(self)) {
        if (hostBo) {
            phx_bo_free(_dev, hostBo);
        }
        if (bo) {
            phx_bo_free(_dev, bo);
        }
        if (surf) {
            CFRelease(surf);
        }
        return;
    }
    const uint64_t bytes = (hostBo ? hostBo->size : 0ull) + (bo ? bo->size : 0ull);
    _reaperPendingBytes.fetch_add(bytes, std::memory_order_relaxed);
    dispatch_group_enter(_reaperGroup);
    dispatch_async(_reaperQueue, ^{
        if (hostBo) {
            phx_bo_free(self->_dev, hostBo);
        }
        if (bo) {
            phx_bo_free(self->_dev, bo);
        }
        if (surf) {
            CFRelease(surf);
        }
        self->_reaperPendingBytes.fetch_sub(bytes, std::memory_order_relaxed);
        dispatch_group_leave(self->_reaperGroup);
    });
    if (!_isWindowServer &&
        _reaperPendingBytes.load(std::memory_order_relaxed) > (256ull * 1024ull * 1024ull)) {
        [self phxFlushReaperBoundedMs:50u];
    }
}

- (void)phxAsyncFreeBo:(phx_bo_t *)bo holdIOSurface:(IOSurfaceRef)surf
{
    [self phxAsyncFreeIOSurfaceBosHost:nullptr bo:bo holdIOSurface:surf];
}

- (void)phxFlushReaperBoundedMs:(uint32_t)timeoutMs
{
    if (!_reaperGroup || phx_on_device_reaper_queue(self)) {
        return;
    }
    const dispatch_time_t dl = (timeoutMs == 0u)
        ? DISPATCH_TIME_FOREVER
        : dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeoutMs) * 1000000ll);
    (void)dispatch_group_wait(_reaperGroup, dl);
}

- (void)phxRecycleOrFreeBo:(phx_bo_t *)bo storageMode:(MTLStorageMode)mode timeoutGen:(uint64_t)gen
{
    if (!bo || !_dev) {
        return;
    }
    const bool eligible =
        _lockInit &&
        !_drainingDealloc &&
        !bo->is_host_import &&
        bo->is_high_va &&
        bo->size >= kPhxBoCacheMinBytes &&
        bo->size <= kPhxBoCacheMaxSingle &&
        gen == _gpuTimeoutGen.load(std::memory_order_acquire);
    if (!eligible) {
        [self phxAsyncFreeBo:bo holdIOSurface:nullptr];
        return;
    }

    phx_bo_t *toFree[kPhxBoCacheMaxEntries] = {};
    uint32_t freeCount = 0u;
    bool rejected = false;

    pthread_mutex_lock(&_lock);
    if (gen != _gpuTimeoutGen.load(std::memory_order_acquire)) {
        rejected = true;
    } else {
        uint32_t drop = 0u;
        uint64_t bytes = _boCacheBytes;
        while ((_boCacheCount - drop) >= kPhxBoCacheMaxEntries ||
               (bytes + bo->size) > kPhxBoCacheMaxBytes) {
            if (drop >= _boCacheCount) {
                break;
            }
            phx_bo_t *evict = _boCache[drop].bo;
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
                        static_cast<size_t>(keep) * sizeof(phx_cached_bo_t));
            }
            for (uint32_t k = keep; k < _boCacheCount; ++k) {
                _boCache[k] = phx_cached_bo_t{};
            }
            _boCacheCount = keep;
            _boCacheBytes = bytes;
        }
        _boCache[_boCacheCount++] = phx_cached_bo_t{
            bo, mode, (bo->domain == PHX_AMDGPU_GEM_DOMAIN_VRAM)
        };
        _boCacheBytes += bo->size;
    }
    pthread_mutex_unlock(&_lock);

    if (rejected) {
        [self phxAsyncFreeBo:bo holdIOSurface:nullptr];
        return;
    }
    for (uint32_t i = 0u; i < freeCount; ++i) {
        [self phxAsyncFreeBo:toFree[i] holdIOSurface:nullptr];
    }
}

- (void)phxDrainBoCache
{
    if (!_dev) {
        return;
    }
    phx_bo_t *toFree[kPhxBoCacheMaxEntries] = {};
    uint32_t freeCount = 0u;
    if (_lockInit) {
        pthread_mutex_lock(&_lock);
        for (uint32_t i = 0u; i < _boCacheCount; ++i) {
            if (_boCache[i].bo) {
                toFree[freeCount++] = _boCache[i].bo;
            }
            _boCache[i] = phx_cached_bo_t{};
        }
        _boCacheCount = 0u;
        _boCacheBytes = 0u;
        pthread_mutex_unlock(&_lock);
    } else {
        for (uint32_t i = 0u; i < _boCacheCount; ++i) {
            if (_boCache[i].bo) {
                toFree[freeCount++] = _boCache[i].bo;
            }
            _boCache[i] = phx_cached_bo_t{};
        }
        _boCacheCount = 0u;
        _boCacheBytes = 0u;
    }
    for (uint32_t i = 0u; i < freeCount; ++i) {
        if (_drainingDealloc) {
            phx_bo_free(_dev, toFree[i]);
        } else {
            [self phxAsyncFreeBo:toFree[i] holdIOSurface:nullptr];
        }
    }
}

- (uint32_t)phxReclaimIdleSlabs
{
    if (!_slabPoolsInit) {
        return 0u;
    }
    uint32_t freed = 0u;
    freed += phx_slab_pool_reclaim_idle(&_sharedSlabPool);
    freed += phx_slab_pool_reclaim_idle(&_privateSlabPool);
    freed += phx_slab_pool_reclaim_idle(&_isaSlabPool);
    return freed;
}

- (void)phxDrainCachesForBoPressure
{
    [self phxDrainIOSurfaceCache];
    [self phxDrainBoCache];
    (void)[self phxReclaimIdleSlabs];
    /* Wait briefly for async reaper frees to release VRAM/GTT handles, bounded so
     * WindowServer's main thread can never hit the 40s watchdog if a GPU fence stalls. */
    [self phxFlushReaperBoundedMs:_isWindowServer ? 150u : 2000u];
}

static inline uint64_t phx_iosurf_backing_bytes(PhxIOSurfaceBacking *b)
{
    if (!b) return 0ull;
    return static_cast<uint64_t>(b->_width) *
           static_cast<uint64_t>(b->_height) *
           static_cast<uint64_t>(b->_bpe ? b->_bpe : 4u);
}

static inline BOOL phx_iosurf_is_pinned_ws_scanout(PhxIOSurfaceBacking *b, bool isWindowServer)
{
    if (!isWindowServer || !b || !b->_iosurface || b->_isShadow) {
        return NO;
    }
    return (b->_plane == 0u && IOSurfaceGetPlaneCount(b->_iosurface) <= 1u) ? YES : NO;
}

/* Called strictly with _ioSurfLock held. Appends evicted backings to `outEvicted` so
 * their -dealloc (phxRecycleOrFreeBo: / phx_bo_free) runs strictly outside _ioSurfLock. */
- (void)phxPruneIOSurfaceCacheLocked:(BOOL)drainAll evicted:(NSMutableArray *)outEvicted
{
    if (!_ioSurfKeep || _ioSurfKeep.count == 0u) {
        return;
    }
    if (drainAll) {
        for (NSString *k in _ioSurfKeep) {
            PhxIOSurfaceBacking *b = _ioSurfKeep[k];
            if (b) {
                [outEvicted addObject:b];
            }
        }
        [_ioSurfKeep removeAllObjects];
        [_ioSurfOrder removeAllObjects];
        return;
    }

    static int s_isWS = -1;
    if (s_isWS < 0) {
        const char *pn = getprogname();
        s_isWS = (pn && strcmp(pn, "WindowServer") == 0) ? 1 : 0;
    }
    const bool isWS = (s_isWS == 1);

    /* Pass 1: exact selfCount eviction for dead multi-plane/single-plane IOSurfaces. */
    NSMutableDictionary<NSNumber *, NSNumber *> *selfCount = [NSMutableDictionary dictionary];
    for (NSString *k in _ioSurfKeep) {
        PhxIOSurfaceBacking *b = _ioSurfKeep[k];
        if (!b || !b->_iosurface) continue;
        NSNumber *sid = @(b->_surfId);
        NSNumber *prev = selfCount[sid];
        selfCount[sid] = @(prev ? (prev.unsignedIntegerValue + 1u) : 1u);
    }
    NSMutableArray<NSString *> *deadKeys = [NSMutableArray array];
    for (NSString *k in _ioSurfKeep) {
        PhxIOSurfaceBacking *b = _ioSurfKeep[k];
        if (!b || !b->_iosurface) {
            [deadKeys addObject:k];
            continue;
        }
        const CFIndex rc = CFGetRetainCount(b->_iosurface);
        const NSUInteger mine = selfCount[@(b->_surfId)].unsignedIntegerValue;
        if (rc <= static_cast<CFIndex>(mine)) {
            [deadKeys addObject:k];
        }
    }
    if (deadKeys.count > 0u) {
        for (NSString *k in deadKeys) {
            PhxIOSurfaceBacking *b = _ioSurfKeep[k];
            if (b) {
                [outEvicted addObject:b];
            }
            [_ioSurfKeep removeObjectForKey:k];
        }
        [_ioSurfOrder removeObjectsInArray:deadKeys];
    }

    /* Pass 2: bounded 256 MiB / 1024-entry LRU cap.
     * In WindowServer only, direct single-plane scanout surfaces are excluded from byte cap
     * (still bounded by count cap). In all other processes, all surfaces count. */
    uint64_t liveBytes = 0ull;
    for (NSString *k in _ioSurfOrder) {
        PhxIOSurfaceBacking *b = _ioSurfKeep[k];
        if (b && !phx_iosurf_is_pinned_ws_scanout(b, isWS)) {
            liveBytes += phx_iosurf_backing_bytes(b);
        }
    }
    while (liveBytes > kPhxIOSurfKeepMaxBytes && _ioSurfOrder.count > 0u) {
        NSUInteger pick = NSNotFound;
        for (NSUInteger i = 0u; i < _ioSurfOrder.count; ++i) {
            PhxIOSurfaceBacking *b = _ioSurfKeep[_ioSurfOrder[i]];
            if (b && !phx_iosurf_is_pinned_ws_scanout(b, isWS) &&
                phx_iosurf_backing_bytes(b) >= kPhxIOSurfLargeThresh) {
                pick = i;
                break;
            }
        }
        if (pick == NSNotFound) {
            for (NSUInteger i = 0u; i < _ioSurfOrder.count; ++i) {
                PhxIOSurfaceBacking *b = _ioSurfKeep[_ioSurfOrder[i]];
                if (b && !phx_iosurf_is_pinned_ws_scanout(b, isWS)) {
                    pick = i;
                    break;
                }
            }
        }
        if (pick == NSNotFound) {
            break;
        }
        NSString *victim = _ioSurfOrder[pick];
        PhxIOSurfaceBacking *vb = _ioSurfKeep[victim];
        const uint64_t vbytes = phx_iosurf_backing_bytes(vb);
        if (vb) {
            [outEvicted addObject:vb];
        }
        [_ioSurfOrder removeObjectAtIndex:pick];
        [_ioSurfKeep removeObjectForKey:victim];
        liveBytes = (liveBytes > vbytes) ? (liveBytes - vbytes) : 0ull;
    }
    while (_ioSurfKeep.count > kPhxIOSurfKeepMaxCount && _ioSurfOrder.count > 0u) {
        NSString *oldest = _ioSurfOrder[0];
        PhxIOSurfaceBacking *ob = _ioSurfKeep[oldest];
        if (ob) {
            [outEvicted addObject:ob];
        }
        [_ioSurfOrder removeObjectAtIndex:0];
        [_ioSurfKeep removeObjectForKey:oldest];
    }
}

- (void)phxDrainIOSurfaceCache
{
    if (!_ioSurfLockInit) {
        return;
    }
    @autoreleasepool {
        NSMutableArray *evicted = [NSMutableArray array];
        pthread_mutex_lock(&_ioSurfLock);
        [self phxPruneIOSurfaceCacheLocked:YES evicted:evicted];
        pthread_mutex_unlock(&_ioSurfLock);
        if (!_drainingDealloc && evicted.count > 0u) {
            [self phxReapObjectsAsync:evicted];
        }
    }
}

/* --------------------------------------------------------------------------
 * Device identity, capabilities & SPI helpers
 * -------------------------------------------------------------------------- */
- (NSString *)name
{
    return @"AMD Radeon 780M (PhxNativeMetal)";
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
        object_setIvar(obj, nameIvar, @"phx_gfx1103");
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
- (uint64_t)recommendedMaxWorkingSetSize { return kPhxMaxWorkingSet; }
- (NSUInteger)maxBufferLength { return kPhxMaxBufferLength; }

- (MTLSize)maxThreadsPerThreadgroup
{
    const NSUInteger m = _maxThreadsPerTG ? _maxThreadsPerTG : 1024u;
    return MTLSizeMake(m, m, m);
}

- (NSUInteger)maxThreadgroupMemoryLength { return kPhxMaxTGMemLength; }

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
    return static_cast<NSUInteger>(phx_dev_live_bo_bytes(_dev));
}

- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supportsPullModelInterpolation { return YES; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)supportsRaytracing { return YES; }
- (BOOL)supportsRaytracingFromRender { return YES; }
- (BOOL)supportsDynamicLibraries { return YES; }
- (BOOL)supportsRenderDynamicLibraries { return YES; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsFunctionPointersFromRender { return NO; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount { return (sampleCount == 1u || sampleCount == 2u || sampleCount == 4u || sampleCount == 8u); }
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return [self supportsTextureSampleCount:sampleCount]; }
- (BOOL)supports32bpcMSAATextures { return YES; }
- (BOOL)supportsBlackOrWhiteSamplerBorderColors { return YES; }
- (BOOL)supportsMirrorClampToEdgeSamplerMode { return YES; }
- (BOOL)supportsCustomBorderColor { return NO; }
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
    const struct phxn_info *info = _dev ? phx_dev_info(_dev) : nullptr;
    if (info && info->vram_vis_total > 0ull) {
        return info->vram_vis_total;
    }
    return 512ull * 1024ull * 1024ull;
}
- (NSUInteger)maxTextureLayers { return 2048u; }
- (NSUInteger)maxComputeThreadgroupMemory { return 65536u; }
- (NSUInteger)gpuCoreCount { return 12u; } /* Radeon 780M Phoenix: 12 RDNA3 CUs */
- (BOOL)supportsInt64 { return YES; }
- (BOOL)isQuadDataSharingSupported { return YES; }
- (uint64_t)getTimestampFrequency { return 1000000000ull; }
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (cpuTimestamp) *cpuTimestamp = now;
    if (gpuTimestamp) *gpuTimestamp = now;
}
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    if (!positions || count == 0u) return;
    if (count == 1u) {
        positions[0] = MTLSamplePositionMake(0.5f, 0.5f);
    } else if (count == 2u) {
        positions[0] = MTLSamplePositionMake(0.25f, 0.25f);
        positions[1] = MTLSamplePositionMake(0.75f, 0.75f);
    } else if (count == 4u) {
        positions[0] = MTLSamplePositionMake(0.375f, 0.125f);
        positions[1] = MTLSamplePositionMake(0.875f, 0.375f);
        positions[2] = MTLSamplePositionMake(0.125f, 0.625f);
        positions[3] = MTLSamplePositionMake(0.625f, 0.875f);
    } else if (count == 8u) {
        positions[0] = MTLSamplePositionMake(0.5625f, 0.3125f);
        positions[1] = MTLSamplePositionMake(0.4375f, 0.6875f);
        positions[2] = MTLSamplePositionMake(0.8125f, 0.5625f);
        positions[3] = MTLSamplePositionMake(0.3125f, 0.1875f);
        positions[4] = MTLSamplePositionMake(0.1875f, 0.8125f);
        positions[5] = MTLSamplePositionMake(0.0625f, 0.4375f);
        positions[6] = MTLSamplePositionMake(0.6875f, 0.9375f);
        positions[7] = MTLSamplePositionMake(0.9375f, 0.0625f);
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
    return [[PhxMTLArgumentEncoder alloc] initWithDevice:self arguments:arguments];
}

- (nullable id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                                                maxCommandCount:(NSUInteger)maxCount
                                                                        options:(MTLResourceOptions)options
{
    return [[PhxMTLIndirectCommandBuffer alloc] initWithDevice:self
                                                    descriptor:descriptor
                                               maxCommandCount:maxCount
                                                       options:options];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)bufferBinding
{
    if (!bufferBinding) {
        return nil;
    }
    if ([bufferBinding isKindOfClass:[PhxMTLArgument class]]) {
        PhxMTLArgument *arg = static_cast<PhxMTLArgument *>(bufferBinding);
        PhxMTLStructType *st = arg->_bufStruct ?: (arg->_bufPtr ? arg->_bufPtr->_elemStruct : nil);
        if (st) {
            return [[PhxMTLArgumentEncoder alloc] initWithDevice:self
                                                      structType:st
                                                   encodedLength:arg->_bufSize
                                                       alignment:arg->_bufAlign];
        }
    }
    if ([bufferBinding respondsToSelector:@selector(bufferStructType)]) {
        id st = bufferBinding.bufferStructType;
        if ([st isKindOfClass:[PhxMTLStructType class]]) {
            const NSUInteger sz = [bufferBinding respondsToSelector:@selector(bufferDataSize)]
                                      ? bufferBinding.bufferDataSize
                                      : 0u;
            const NSUInteger al = [bufferBinding respondsToSelector:@selector(bufferAlignment)]
                                      ? bufferBinding.bufferAlignment
                                      : 8u;
            return [[PhxMTLArgumentEncoder alloc] initWithDevice:self
                                                      structType:static_cast<PhxMTLStructType *>(st)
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
- (NSUInteger)sparseTileSizeInBytes { return static_cast<NSUInteger>(PHX_SPARSE_TILE_BYTES); }
- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)sparsePageSize
{
    (void)sparsePageSize;
    return static_cast<NSUInteger>(PHX_SPARSE_TILE_BYTES);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
{
    bool dimOk = false;
    phx_tex_dim_t dim = phx_mtl_tex_type_to_dim(textureType, &dimOk);
    uint32_t bpe = 0u;
    if (!dimOk || !phx_mtl_format_info(pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return MTLSizeMake(0u, 0u, 0u);
    }
    const bool isBC = phx_mtl_is_bc_format(pixelFormat);
    const uint32_t bw = isBC ? 4u : 1u;
    const uint32_t bh = isBC ? 4u : 1u;
    const struct phxn_info *info = _dev ? phx_dev_info(_dev) : nullptr;
    const uint32_t cfg = info ? info->gb_addr_config : 0u;
    uint32_t tw = 0u, th = 0u, td = 0u;
    if (phx_compute_gfx11_sparse_tile_size(bpe, bw, bh, dim,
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
- (NSArray<id<MTLCounterSet>> *)counterSets { return @[]; }
- (BOOL)supportsPlacementSparse { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)shouldMaximizeConcurrentCompilation { return NO; }
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)v { (void)v; }
- (NSUInteger)maximumConcurrentCompilationTaskCount { return 1u; }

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
    if (phx_mtl_is_depth_stencil_format(d.pixelFormat, nullptr)) {
        return nil;
    }
    uint32_t bpe = 0u;
    if (!phx_mtl_format_info(d.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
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
    /* Target MTLIOAccelDevice directly (safe when NVMTLDevice subclasses PhxMTLDevice). */
    Class base = class_getSuperclass([PhxMTLDevice class]);
    struct objc_super sup = { self, base };
    typedef void *(*SuperFn)(struct objc_super *, SEL, MTLSharedTextureHandle *);
    if (!base || !class_respondsToSelector(base, _cmd)) {
        return nil;
    }
    id<MTLTexture> tex = (__bridge_transfer id<MTLTexture>)reinterpret_cast<SuperFn>(objc_msgSendSuper)(
        &sup, _cmd, handle);
    if (tex && [(id)tex isKindOfClass:[PhxMTLTexture class]]) {
        static_cast<PhxMTLTexture *>(tex)->_isShareable = YES;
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
    if (!phx_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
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
        static_cast<PhxMTLBuffer *>(buf)->_deallocator = nil;
    }
    return tex;
}

- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor
                                                 error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    NSString *lbl = (descriptor && descriptor.url) ? descriptor.url.lastPathComponent : nil;
    return [[PhxMTLBinaryArchive alloc] initWithDevice:self label:lbl];
}

- (id)newResidencySetWithDescriptor:(id)descriptor
                              error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    NSString *lbl = (descriptor && [descriptor respondsToSelector:@selector(label)])
                        ? [descriptor label]
                        : nil;
    return [[PhxMTLResidencySet alloc] initWithDevice:self label:lbl];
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
    (void)sharedEventHandle;
    return nil;
}

/* --------------------------------------------------------------------------
 * Command queues
 * -------------------------------------------------------------------------- */
- (id<MTLCommandQueue>)newCommandQueue
{
    return [[PhxMTLCommandQueue alloc] initWithDevice:self];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount
{
    PhxMTLCommandQueue *q = [[PhxMTLCommandQueue alloc] initWithDevice:self];
    if (q && maxCommandBufferCount > 0u) {
        q->_maxCommandBufferCount = maxCommandBufferCount;
    }
    return q;
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor
{
    (void)descriptor;
    return [[PhxMTLCommandQueue alloc] initWithDevice:self];
}

/* --------------------------------------------------------------------------
 * Buffers
 * -------------------------------------------------------------------------- */
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    if (!_dev || length == 0u || length > kPhxMaxBufferLength) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("newBufferWithLength: nil (len=%lu opts=0x%lx max=%lu)",
                         (unsigned long)length, (unsigned long)options,
                         (unsigned long)kPhxMaxBufferLength);
        }
        return nil;
    }

    const MTLStorageMode sm = static_cast<MTLStorageMode>(
        (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
    const uint64_t tgen = _gpuTimeoutGen.load(std::memory_order_acquire);
    if (_slabPoolsInit && length <= kPhxSlabMaxAlloc && sm != MTLStorageModeMemoryless) {
        phx_slab_pool_t *pool = (sm == MTLStorageModePrivate) ? &_privateSlabPool : &_sharedSlabPool;
        phx_slab_alloc_t sa{};
        if (phx_slab_alloc(pool, static_cast<uint64_t>(length), kPhxSlabMinAlign, &sa) == 0) {
            if (sa.cpu_ptr != nullptr) {
                memset(sa.cpu_ptr, 0, static_cast<size_t>(sa.size));
                PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                               slabAlloc:&sa
                                                                  length:length
                                                                 options:options
                                                                 hostPtr:nullptr
                                                             deallocator:nil];
                if (!buf) {
                    phx_slab_free(&sa, false);
                    return nil;
                }
                buf->_allocTimeoutGen = tgen;
                return buf;
            }
            phx_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
    phx_bo_t *bo = nullptr;
    const int rc = phx_alloc_mtl_bo_for_device(self, boSize, 4096ull, sm, 0u,
                                               /*needZero=*/true, &bo);
    if (rc != 0 || !bo || (sm != MTLStorageModePrivate && !bo->cpu_ptr)) {
        if (bo) {
            [self phxRecycleOrFreeBo:bo storageMode:sm timeoutGen:tgen];
        }
        if (phx_diag_level() >= 1) {
            phx_diag_log("newBufferWithLength: alloc failed (rc=%d len=%lu mode=%lu opts=0x%lx)",
                         rc, (unsigned long)length, (unsigned long)sm, (unsigned long)options);
        }
        return nil;
    }

    PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                          bo:bo
                                                      length:length
                                                     options:options
                                                     hostPtr:nullptr
                                                    zeroCopy:NO
                                                 deallocator:nil];
    if (!buf) {
        [self phxRecycleOrFreeBo:bo storageMode:sm timeoutGen:tgen];
        if (phx_diag_level() >= 1) {
            phx_diag_log("newBufferWithLength: init failed (len=%lu opts=0x%lx)",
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
    if (!_dev || !pointer || length == 0u || length > kPhxMaxBufferLength) {
        return nil;
    }

    const uint64_t tgen = _gpuTimeoutGen.load(std::memory_order_acquire);
    if (_slabPoolsInit && length <= kPhxSlabMaxAlloc) {
        phx_slab_alloc_t sa{};
        if (phx_slab_alloc(&_sharedSlabPool, static_cast<uint64_t>(length), kPhxSlabMinAlign, &sa) == 0) {
            if (sa.cpu_ptr != nullptr) {
                memcpy(sa.cpu_ptr, pointer, length);
                if (sa.size > static_cast<uint64_t>(length)) {
                    memset(static_cast<uint8_t *>(sa.cpu_ptr) + length,
                           0,
                           static_cast<size_t>(sa.size - static_cast<uint64_t>(length)));
                }
                PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                               slabAlloc:&sa
                                                                  length:length
                                                                 options:options
                                                                 hostPtr:nullptr
                                                             deallocator:nil];
                if (!buf) {
                    phx_slab_free(&sa, false);
                    return nil;
                }
                buf->_allocTimeoutGen = tgen;
                return buf;
            }
            phx_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
    phx_bo_t *bo = nullptr;
    const int rc = phx_alloc_mtl_bo_for_device(self, boSize, 4096ull,
                                               MTLStorageModeShared, PHX_BO_CPU_MAP,
                                               /*needZero=*/false, &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) {
            [self phxRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        }
        return nil;
    }

    memcpy(bo->cpu_ptr, pointer, length);
    if ((bo->placed_bits & PHXN_PLACED_ZEROED) == 0u && bo->size > static_cast<uint64_t>(length)) {
        memset(static_cast<uint8_t *>(bo->cpu_ptr) + length,
               0,
               static_cast<size_t>(bo->size - static_cast<uint64_t>(length)));
    }

    PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                          bo:bo
                                                      length:length
                                                     options:options
                                                     hostPtr:nullptr
                                                    zeroCopy:NO
                                                 deallocator:nil];
    if (!buf) {
        [self phxRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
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
    if (!_dev || !pointer || length == 0u || length > kPhxMaxBufferLength ||
        reqMode == MTLStorageModePrivate || reqMode == MTLStorageModeMemoryless) {
        return nil;
    }

    if (!phx_probe_host_readable(pointer, length)) {
        return nil;
    }

    phx_bo_t *bo = nullptr;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(pointer);
    if ((addr & 0xFFFu) == 0u && (length & 0xFFFu) == 0u) {
        int irc = phx_bo_import_host(_dev,
                                     pointer,
                                     static_cast<uint64_t>(length),
                                     0u,
                                     0u,
                                     &bo);
        if (irc == ENOMEM) {
            [self phxDrainCachesForBoPressure];
            irc = phx_bo_import_host(_dev,
                                     pointer,
                                     static_cast<uint64_t>(length),
                                     0u,
                                     0u,
                                     &bo);
        }
        if (irc == 0 && bo != nullptr) {
            PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                                  bo:bo
                                                              length:length
                                                             options:options
                                                             hostPtr:pointer
                                                            zeroCopy:YES
                                                         deallocator:deallocator];
            if (!buf) {
                phx_bo_free(_dev, bo);
                return nil;
            }
            return buf;
        }
    }

    if (phx_diag_level() >= 1) {
        phx_diag_log("newBufferWithBytesNoCopy: shadow copy fallback (ptr=%p len=%lu opts=0x%lx)",
                     pointer,
                     (unsigned long)length,
                     (unsigned long)options);
    }

    const uint64_t tgen = _gpuTimeoutGen.load(std::memory_order_acquire);
    if (_slabPoolsInit && length <= kPhxSlabMaxAlloc) {
        phx_slab_alloc_t sa{};
        if (phx_slab_alloc(&_sharedSlabPool, static_cast<uint64_t>(length), kPhxSlabMinAlign, &sa) == 0) {
            if (sa.cpu_ptr != nullptr) {
                if (!phx_safe_copy_from_host(sa.cpu_ptr, pointer, length)) {
                    phx_slab_free(&sa, false);
                    return nil;
                }
                if (sa.size > static_cast<uint64_t>(length)) {
                    memset(static_cast<uint8_t *>(sa.cpu_ptr) + length,
                           0,
                           static_cast<size_t>(sa.size - static_cast<uint64_t>(length)));
                }
                PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                               slabAlloc:&sa
                                                                  length:length
                                                                 options:options
                                                                 hostPtr:pointer
                                                             deallocator:deallocator];
                if (!buf) {
                    phx_slab_free(&sa, false);
                    return nil;
                }
                buf->_allocTimeoutGen = tgen;
                return buf;
            }
            phx_slab_free(&sa, false);
        }
    }

    const uint64_t boSize = (static_cast<uint64_t>(length) + 4095ull) & ~4095ull;
    const int rc = phx_alloc_mtl_bo_for_device(self, boSize, 4096ull,
                                               MTLStorageModeShared, PHX_BO_CPU_MAP,
                                               /*needZero=*/false, &bo);
    if (rc != 0 || !bo || !bo->cpu_ptr) {
        if (bo) {
            [self phxRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        }
        return nil;
    }

    if (!phx_safe_copy_from_host(bo->cpu_ptr, pointer, length)) {
        [self phxRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
        return nil;
    }
    if ((bo->placed_bits & PHXN_PLACED_ZEROED) == 0u && bo->size > static_cast<uint64_t>(length)) {
        memset(static_cast<uint8_t *>(bo->cpu_ptr) + length,
               0,
               static_cast<size_t>(bo->size - static_cast<uint64_t>(length)));
    }

    PhxMTLBuffer *buf = [[PhxMTLBuffer alloc] initWithDevice:self
                                                          bo:bo
                                                      length:length
                                                     options:options
                                                     hostPtr:pointer
                                                    zeroCopy:NO
                                                 deallocator:deallocator];
    if (!buf) {
        [self phxRecycleOrFreeBo:bo storageMode:MTLStorageModeShared timeoutGen:tgen];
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
    id<MTLTexture> tex = [[PhxMTLTexture alloc] initWithDevice:self
                                                    descriptor:descriptor
                                                     iosurface:nullptr
                                                         plane:0u];
    if (!tex && phx_diag_level() >= 1) {
        phx_diag_log("newTextureWithDescriptor: nil (fmt=%lu type=%lu %lux%lux%lu mip=%lu arr=%lu samp=%lu usage=0x%lx mode=%lu)",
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
        !phx_mtl_format_info(descriptor.pixelFormat, &bpe, nullptr, nullptr, nullptr) ||
        bpe == 0u) {
        return nil;
    }
    const size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    if ((planeCount == 0u && plane != 0u) || (planeCount > 0u && plane >= planeCount)) {
        return nil;
    }

    if (IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        return nil;
    }
    const uint32_t surfId = IOSurfaceGetID(iosurface);
    void *base = IOSurfaceGetBaseAddress(iosurface);
    const size_t allocSz = IOSurfaceGetAllocSize(iosurface);
    void *planeBase = (planeCount > 0u) ? IOSurfaceGetBaseAddressOfPlane(iosurface, plane) : base;
    const size_t bpr = (planeCount > 0u) ? IOSurfaceGetBytesPerRowOfPlane(iosurface, plane)
                                         : IOSurfaceGetBytesPerRow(iosurface);
    IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, nullptr);

    if (!base || !planeBase ||
        reinterpret_cast<uintptr_t>(planeBase) < reinterpret_cast<uintptr_t>(base) ||
        allocSz == 0u) {
        return nil;
    }
    const uint64_t planeOff = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(planeBase) - reinterpret_cast<uintptr_t>(base));
    const uint64_t curTgen = _gpuTimeoutGen.load(std::memory_order_acquire);

    NSString *key = [NSString stringWithFormat:@"%u/%lu/%lux%lu/%lu",
                     surfId, (unsigned long)plane,
                     (unsigned long)w, (unsigned long)h,
                     (unsigned long)descriptor.pixelFormat];

    auto backingMatches = [&](PhxIOSurfaceBacking *b) -> bool {
        return b && b->_iosurface &&
               b->_surfId == surfId &&
               b->_plane == plane &&
               b->_width == w &&
               b->_height == h &&
               b->_pixelFormat == descriptor.pixelFormat &&
               b->_surfBasePtr == base &&
               b->_surfAllocSize == allocSz &&
               b->_hostBpr == bpr &&
               b->_hostOff == planeOff &&
               (!b->_isShadow || b->_allocTimeoutGen == curTgen);
    };

    /* Fast path: cache lookup under _ioSurfLock (evicted entries reaped asynchronously
     * on _reaperQueue so WindowServer's main thread never stalls in PhxBringup::doBoFree). */
    PhxIOSurfaceBacking *hit = nil;
    @autoreleasepool {
        NSMutableArray *evicted = [NSMutableArray array];
        pthread_mutex_lock(&_ioSurfLock);
        PhxIOSurfaceBacking *cand = _ioSurfKeep[key];
        bool fromLiveOnly = false;
        if (!cand && _ioSurfLive) {
            cand = [_ioSurfLive objectForKey:key];
            fromLiveOnly = (cand != nil);
        }
        if (cand) {
            if (backingMatches(cand)) {
                hit = cand;
                if (fromLiveOnly) {
                    _ioSurfKeep[key] = cand;
                    [_ioSurfOrder addObject:key];
                } else if (_ioSurfOrder.count > 0u && ![_ioSurfOrder.lastObject isEqualToString:key]) {
                    NSUInteger idx = [_ioSurfOrder indexOfObject:key];
                    if (idx != NSNotFound) {
                        [_ioSurfOrder removeObjectAtIndex:idx];
                        [_ioSurfOrder addObject:key];
                    }
                }
            } else {
                [evicted addObject:cand];
                [_ioSurfKeep removeObjectForKey:key];
                [_ioSurfOrder removeObject:key];
                [_ioSurfLive removeObjectForKey:key];
            }
        }
        if (!hit && _ioSurfKeep.count > 0u) {
            [self phxPruneIOSurfaceCacheLocked:NO evicted:evicted];
        }
        pthread_mutex_unlock(&_ioSurfLock);
        if (evicted.count > 0u) {
            [self phxReapObjectsAsync:evicted];
        }
    }

    if (hit) {
        PhxMTLTexture *tex = [[PhxMTLTexture alloc] initWithDevice:self descriptor:descriptor ioBacking:hit];
        if (tex && phx_diag_level() >= 3 &&
            (phx_diag_level() >= 4 || w >= 400u || h >= 400u) &&
            phx_diag3_budget_take()) {
            phx_diag_log("iosurf(hit) tex=%p res=%llu surf=%u pl=%lu %lux%lu fmt=%lu bpr=%zu off=%llu alloc=%zu sh=%d swz=%u hostBo=%d va=0x%llx",
                         (__bridge const void *)tex, (unsigned long long)tex->_resId,
                         surfId, (unsigned long)plane, (unsigned long)w, (unsigned long)h,
                         (unsigned long)descriptor.pixelFormat, bpr,
                         (unsigned long long)planeOff, allocSz, (int)tex->_iosurfaceShadow,
                         tex->_swizzleMode, (hit->_hostBo != nullptr) ? 1 : 0,
                         (unsigned long long)tex->_gpuVA);
        }
        return tex;
    }

    /* Cache miss: create backing strictly outside _ioSurfLock. */
    PhxIOSurfaceBacking *fresh = phx_create_iosurface_backing(
        self, descriptor, iosurface, plane, surfId, base, allocSz, bpr, planeOff,
        bpe, is2D, w, h, arrLen);
    if (!fresh) {
        if (phx_diag_level() >= 1) {
            phx_diag_log("newTextureWithDescriptor:iosurface:plane: nil (fmt=%lu %lux%lu plane=%lu surf=%p bpr=%zu off=%llu)",
                         (unsigned long)descriptor.pixelFormat,
                         (unsigned long)w, (unsigned long)h,
                         (unsigned long)plane, (const void *)iosurface,
                         bpr, static_cast<unsigned long long>(planeOff));
        }
        return nil;
    }

    /* Race-safe publish into _ioSurfKeep + _ioSurfOrder + _ioSurfLive. */
    PhxIOSurfaceBacking *chosen = fresh;
    @autoreleasepool {
        NSMutableArray *evicted = [NSMutableArray array];
        pthread_mutex_lock(&_ioSurfLock);
        PhxIOSurfaceBacking *existing = _ioSurfKeep[key];
        if (!existing && _ioSurfLive) {
            existing = [_ioSurfLive objectForKey:key];
        }
        if (existing && backingMatches(existing)) {
            chosen = existing;
            [evicted addObject:fresh];
            if (!_ioSurfKeep[key]) {
                _ioSurfKeep[key] = existing;
                [_ioSurfOrder addObject:key];
            } else if (_ioSurfOrder.count > 0u && ![_ioSurfOrder.lastObject isEqualToString:key]) {
                NSUInteger idx = [_ioSurfOrder indexOfObject:key];
                if (idx != NSNotFound) {
                    [_ioSurfOrder removeObjectAtIndex:idx];
                    [_ioSurfOrder addObject:key];
                }
            }
        } else {
            if (existing) {
                [evicted addObject:existing];
                [_ioSurfOrder removeObject:key];
            }
            _ioSurfKeep[key] = fresh;
            [_ioSurfOrder addObject:key];
            [_ioSurfLive setObject:fresh forKey:key];
            [self phxPruneIOSurfaceCacheLocked:NO evicted:evicted];
        }
        pthread_mutex_unlock(&_ioSurfLock);
        if (evicted.count > 0u) {
            [self phxReapObjectsAsync:evicted];
        }
    }

    PhxMTLTexture *tex = [[PhxMTLTexture alloc] initWithDevice:self descriptor:descriptor ioBacking:chosen];
    if (tex && phx_diag_level() >= 3 &&
        (phx_diag_level() >= 4 || w >= 400u || h >= 400u) &&
        phx_diag3_budget_take()) {
        phx_diag_log("iosurf(new) tex=%p res=%llu surf=%u pl=%lu %lux%lu fmt=%lu bpr=%zu off=%llu alloc=%zu sh=%d swz=%u hostBo=%d va=0x%llx",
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
    id<MTLSamplerState> s = [[PhxMTLSamplerState alloc] initWithDevice:self descriptor:descriptor];
    if (!s && phx_diag_level() >= 1) {
        phx_diag_log("newSamplerStateWithDescriptor: nil (min=%lu mag=%lu mip=%lu s=%lu t=%lu r=%lu norm=%d)",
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
    return [[PhxMTLDepthStencilState alloc] initWithDevice:self descriptor:descriptor];
}

- (id<MTLFence>)newFence
{
    return [[PhxMTLFence alloc] initWithDevice:self];
}

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    return phx_rt_calc_sizes(descriptor);
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
{
    return [[PhxMTLAccelerationStructure alloc] initWithDevice:self size:size];
}

- (nullable id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
{
    const MTLAccelerationStructureSizes sz = phx_rt_calc_sizes(descriptor);
    return [[PhxMTLAccelerationStructure alloc] initWithDevice:self size:sz.accelerationStructureSize];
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
    const MTLAccelerationStructureSizes sz = phx_rt_calc_sizes(descriptor);
    return [self heapAccelerationStructureSizeAndAlignWithSize:sz.accelerationStructureSize];
}

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
    id<MTLHeap> h = [[PhxMTLHeap alloc] initWithDevice:self descriptor:descriptor];
    if (!h && phx_diag_level() >= 1) {
        phx_diag_log("newHeapWithDescriptor: nil (type=%lu size=%lu mode=%lu opts=0x%lx)",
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
    if (length == 0u || length > kPhxMaxBufferLength) {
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
    const phx_tex_dim_t dim = phx_mtl_tex_type_to_dim(tt, &dimValid);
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

    if (mips < 1u || mips > PHX_COLOR_MAX_MIP_LEVELS) {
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

    phx_ds_format_t dsFmt = PHX_DS_FMT_INVALID;
    if (phx_mtl_is_depth_stencil_format(desc.pixelFormat, &dsFmt)) {
        const bool isCubeDs = (tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray);
        const bool dsOk = ((tt == MTLTextureType2D || tt == MTLTextureType2DArray || isCubeDs) && samples == 1u) ||
                          (tt == MTLTextureType2DMultisample &&
                           (samples == 1u || samples == 2u || samples == 4u || samples == 8u) && mips == 1u);
        if (!dsOk) {
            return MTLSizeAndAlign{ 0u, 256u };
        }
        const struct phxn_info *info = _dev ? phx_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_ds_layout_t lay{};
        if (phx_compute_gfx11_ds_layout_v2(dsFmt,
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
    if (!phx_mtl_format_info(desc.pixelFormat, &bpe, nullptr, nullptr, nullptr) || bpe == 0u) {
        return MTLSizeAndAlign{ 0u, 256u };
    }
    if (phx_mtl_is_bc_format(desc.pixelFormat)) {
        const struct phxn_info *info = _dev ? phx_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_color_layout_v2_t v2{};
        if (phx_compute_gfx11_bc_layout_v2(bpe,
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
        const struct phxn_info *info = _dev ? phx_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_color_layout_v2_t v2{};
        if (phx_compute_gfx11_color_layout_v2(bpe,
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
    const bool tryHeapTiled = (desc.storageMode == MTLStorageModePrivate) &&
                              is2D &&
                              (w >= 32u) && (h >= 32u);
    if (tryHeapTiled) {
        const struct phxn_info *info = _dev ? phx_dev_info(_dev) : nullptr;
        const uint32_t gbAddr = info ? info->gb_addr_config : 0u;
        phx_color_layout_t clay{};
        if (phx_compute_gfx11_color_layout_ex(bpe,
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
            *error = phx_mtl_make_error(@"newLibraryWithSource: source is nil", 100);
        }
        return nil;
    }

    /* Target MTLIOAccelDevice directly (safe when NVMTLDevice subclasses PhxMTLDevice). */
    Class base = class_getSuperclass([PhxMTLDevice class]);
    struct objc_super sup = { self, base };
    typedef void *(*SuperLibFn)(struct objc_super *, SEL, NSString *,
                                MTLCompileOptions *, NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperLibFn>(objc_msgSendSuper)(
        &sup, @selector(newLibraryWithSource:options:error:), source, options, &superErr);
    if (!appleLib) {
        if (error) {
            *error = superErr ?: phx_mtl_make_error(@"MTLCompilerService compilation failed", 101);
        }
        return nil;
    }
    if ([appleLib isKindOfClass:[PhxMTLLibrary class]]) {
        return appleLib;
    }

    SEL contentsSel = sel_registerName("libraryDataContents");
    if (![appleLib respondsToSelector:contentsSel]) {
        if (error) {
            *error = phx_mtl_make_error(@"Compiled library missing libraryDataContents", 102);
        }
        return nil;
    }

    typedef void *(*ContentsFn)(id, SEL);
    id raw = (__bridge id)reinterpret_cast<ContentsFn>(objc_msgSend)(appleLib, contentsSel);
    if (![raw isKindOfClass:[NSData class]] || ((NSData *)raw).length < 4u) {
        if (error) {
            *error = phx_mtl_make_error(@"Compiled libraryDataContents is invalid", 103);
        }
        return nil;
    }

    PhxMTLLibrary *res = [[PhxMTLLibrary alloc] initWithDevice:self mtlbData:(NSData *)raw error:error];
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
            *error = phx_mtl_make_error(@"newLibraryWithData: data is nil", 104);
        }
        return nil;
    }

    const void *ptr = nullptr;
    size_t sz = 0u;
    __attribute__((objc_precise_lifetime))
    dispatch_data_t contig = dispatch_data_create_map(data, &ptr, &sz);
    if (!contig || !ptr || sz < 4u) {
        if (error) {
            *error = phx_mtl_make_error(@"newLibraryWithData: empty or unreadable data", 105);
        }
        return nil;
    }

    NSData *nsData = [NSData dataWithBytes:ptr length:sz];
    return [[PhxMTLLibrary alloc] initWithDevice:self mtlbData:nsData error:error];
}

static bool phx_is_blocked_nn_library_path(NSString *path)
{
    const char *allow = getenv("PHX_NATIVE_ALLOW_NN");
    if (allow && allow[0] == '1') {
        return false;
    }
    if (!path) {
        return false;
    }
    return ([path containsString:@"/Espresso.framework/"] ||
            [path containsString:@"/MPSNeuralNetwork.framework/"]);
}

- (id)phxAppleTwinOfLibrary:(PhxMTLLibrary *)lib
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
        Class base = class_getSuperclass([PhxMTLDevice class]);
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

- (id<MTLLibrary>)phxBridgeAppleLibrary:(id)apple error:(NSError *__autoreleasing *)error
{
    if (!apple) {
        return nil;
    }
    if ([apple isKindOfClass:[PhxMTLLibrary class]]) {
        return apple;
    }
    SEL contentsSel = sel_registerName("libraryDataContents");
    if (![apple respondsToSelector:contentsSel]) {
        if (error) {
            *error = phx_mtl_make_error(@"Apple library missing libraryDataContents", 114);
        }
        return nil;
    }
    typedef void *(*ContentsFn)(id, SEL);
    id raw = (__bridge id)reinterpret_cast<ContentsFn>(objc_msgSend)(apple, contentsSel);
    if (![raw isKindOfClass:[NSData class]] || ((NSData *)raw).length < 4u) {
        if (error) {
            *error = phx_mtl_make_error(@"Apple libraryDataContents invalid", 115);
        }
        return nil;
    }
    return [[PhxMTLLibrary alloc] initWithDevice:self mtlbData:(NSData *)raw error:error];
}

- (NSArray *)phxSwapToAppleFunctions:(NSArray *)fns error:(NSError *__autoreleasing *)error
{
    if (!fns || fns.count == 0u) {
        return fns ?: @[];
    }
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:fns.count];
    for (id f in fns) {
        if (![f isKindOfClass:[PhxMTLFunction class]]) {
            [out addObject:f];
            continue;
        }
        PhxMTLFunction *pf = static_cast<PhxMTLFunction *>(f);
        id<MTLLibrary> twin = [self phxAppleTwinOfLibrary:pf->_library];
        id<MTLFunction> af = nil;
        if (twin) {
            if (pf->_functionDescriptor != nil) {
                NSError *fdErr = nil;
                af = [twin newFunctionWithDescriptor:pf->_functionDescriptor error:&fdErr];
                if (!af) {
                    if (error) {
                        *error = fdErr ?: phx_mtl_make_error(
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
                        *error = cvErr ?: phx_mtl_make_error(
                            [NSString stringWithFormat:@"Apple twin specialization failed for '%@'",
                                                       pf->_name ?: @"?"],
                            MTLLibraryErrorCompileFailure);
                    }
                    return nil;
                }
            } else if (pf->_funcConstEntries && pf->_funcConstEntries.count > 0u) {
                if (error) {
                    *error = phx_mtl_make_error(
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
                *error = phx_mtl_make_error(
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

- (id<MTLLibrary>)phxLinkCoreImage:(SEL)sel
                         functions:(id)fns
                              info:(const void *)info
                             error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    /* Target MTLIOAccelDevice directly (safe when NVMTLDevice subclasses PhxMTLDevice). */
    Class base = class_getSuperclass([PhxMTLDevice class]);
    struct objc_super sup = { self, base };
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = phx_mtl_make_error(@"CoreImage linker SPI unavailable on superclass", 112);
        }
        return nil;
    }
    id sendFns = fns;
    if ([fns isKindOfClass:[NSArray class]]) {
        NSArray *swapped = [self phxSwapToAppleFunctions:(NSArray *)fns error:error];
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
            *error = superErr ?: phx_mtl_make_error(@"CoreImage filter link failed", 113);
        }
        return nil;
    }
    return [self phxBridgeAppleLibrary:appleLib error:error];
}

- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag
                          functions:(NSArray *)fns
                              error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    Class base = class_getSuperclass([PhxMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = phx_mtl_make_error(@"newLibraryWithDAG:functions:error: unavailable on superclass", 117);
        }
        return nil;
    }
    NSArray *afns = [self phxSwapToAppleFunctions:fns error:error];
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
            *error = superErr ?: phx_mtl_make_error(@"DAG library stitch failed", 118);
        }
        return nil;
    }
    return [self phxBridgeAppleLibrary:appleLib error:error];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)desc
                                             error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    Class base = class_getSuperclass([PhxMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = phx_mtl_make_error(@"newLibraryWithStitchedDescriptor:error: unavailable on superclass", 119);
        }
        return nil;
    }
    MTLStitchedLibraryDescriptor *sendDesc = desc;
    if (desc && desc.functions.count > 0u) {
        NSArray *afns = [self phxSwapToAppleFunctions:desc.functions error:error];
        if (!afns) {
            return nil;
        }
        MTLStitchedLibraryDescriptor *copy = [desc copy];
        copy.functions = afns;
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
            *error = superErr ?: phx_mtl_make_error(@"Stitched library build failed", 119);
        }
        return nil;
    }
    return [self phxBridgeAppleLibrary:appleLib error:error];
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
    Class base = class_getSuperclass([PhxMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = phx_mtl_make_error(@"newLibraryWithGraphs:functions:error: unavailable", 123);
        }
        return nil;
    }
    NSArray *afns = fns ? [self phxSwapToAppleFunctions:fns error:error] : @[];
    if (!afns) return nil;
    struct objc_super sup = { self, base };
    typedef void *(*SuperGraphFn)(struct objc_super *, SEL, id, NSArray *, NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperGraphFn>(objc_msgSendSuper)(
        &sup, sel, graphs, afns, &superErr);
    if (!appleLib) {
        if (error) *error = superErr ?: phx_mtl_make_error(@"Graph library build failed", 124);
        return nil;
    }
    return [self phxBridgeAppleLibrary:appleLib error:error];
}

- (id<MTLLibrary>)newLibraryWithDescriptor:(id)desc
                                     error:(NSError *__autoreleasing *)error
{
    if (error) *error = nil;
    Class base = class_getSuperclass([PhxMTLDevice class]);
    SEL sel = _cmd;
    if (!base || !class_respondsToSelector(base, sel)) {
        if (error) {
            *error = phx_mtl_make_error(@"newLibraryWithDescriptor:error: unavailable", 125);
        }
        return nil;
    }
    struct objc_super sup = { self, base };
    typedef void *(*SuperDescFn)(struct objc_super *, SEL, id, NSError *__autoreleasing *);
    NSError *superErr = nil;
    id appleLib = (__bridge_transfer id)reinterpret_cast<SuperDescFn>(objc_msgSendSuper)(
        &sup, sel, desc, &superErr);
    if (!appleLib) {
        if (error) *error = superErr ?: phx_mtl_make_error(@"newLibraryWithDescriptor failed", 126);
        return nil;
    }
    return [self phxBridgeAppleLibrary:appleLib error:error];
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
    return [self phxLinkCoreImage:_cmd functions:fns info:info error:error];
}

- (id<MTLLibrary>)newLibraryWithCIFilters:(id)fns
                  imageFilterFunctionInfo:(const void *)info
                                    error:(NSError *__autoreleasing *)error
{
    return [self phxLinkCoreImage:_cmd functions:fns info:info error:error];
}

- (id<MTLLibrary>)newLibraryWithCIFiltersForComputePipeline:(id)fns
                                    imageFilterFunctionInfo:(const void *)info
                                                      error:(NSError *__autoreleasing *)error
{
    return [self phxLinkCoreImage:_cmd functions:fns info:info error:error];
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
        if (error) *error = phx_mtl_make_error(@"ImageFilter library contains no functions", 127);
        return nil;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:names[0]];
    if (!fn) {
        if (error) *error = phx_mtl_make_error(@"ImageFilter function lookup failed", 128);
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
            *error = phx_mtl_make_error(@"newLibraryWithURL: url is nil", 106);
        }
        return nil;
    }
    if (phx_is_blocked_nn_library_path(url.path)) {
        if (error) {
            *error = phx_mtl_make_error(
                @"Neural-network metallib refused (CPU fallback; set PHX_NATIVE_ALLOW_NN=1 to override)",
                111);
        }
        return nil;
    }

    NSError *readErr = nil;
    NSData *d = [NSData dataWithContentsOfURL:url options:0 error:&readErr];
    if (!d && url.path.length > 0u) {
        readErr = nil;
        d = [NSData dataWithContentsOfFile:url.path options:0 error:&readErr];
    }
    if (!d) {
        if (error) {
            *error = readErr ?: phx_mtl_make_error(@"newLibraryWithURL: failed to read metallib", 107);
        }
        return nil;
    }

    return [[PhxMTLLibrary alloc] initWithDevice:self mtlbData:d error:error];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath
                               error:(NSError *__autoreleasing *)error
{
    if (error) {
        *error = nil;
    }
    if (!filepath) {
        if (error) {
            *error = phx_mtl_make_error(@"newLibraryWithFile: filepath is nil", 108);
        }
        return nil;
    }
    if (phx_is_blocked_nn_library_path(filepath)) {
        if (error) {
            *error = phx_mtl_make_error(
                @"Neural-network metallib refused (CPU fallback; set PHX_NATIVE_ALLOW_NN=1 to override)",
                111);
        }
        return nil;
    }

    NSError *readErr = nil;
    NSData *d = [NSData dataWithContentsOfFile:filepath options:0 error:&readErr];
    if (!d) {
        if (error) {
            *error = readErr ?: phx_mtl_make_error(@"newLibraryWithFile: failed to read metallib", 109);
        }
        return nil;
    }

    return [[PhxMTLLibrary alloc] initWithDevice:self mtlbData:d error:error];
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
            *error = phx_mtl_make_error(@"default.metallib not found in bundle", 110);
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
    if (!library || ![(id)library isKindOfClass:[PhxMTLLibrary class]]) {
        if (error) {
            *error = phx_mtl_make_error(@"newDynamicLibrary: invalid library", 130);
        }
        return nil;
    }
    return [[PhxMTLDynamicLibrary alloc] initWithDevice:self
                                                library:static_cast<PhxMTLLibrary *>(library)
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
            *error = phx_mtl_make_error(@"newDynamicLibraryWithURL: url is nil", 131);
        }
        return nil;
    }
    return [[PhxMTLDynamicLibrary alloc] initWithDevice:self url:url error:error];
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
    PhxMTLFunction *resolvedFn = phx_resolve_gl_function(self, computeFunction, error);
    if (!resolvedFn) {
        if (error && !*error) {
            *error = phx_mtl_make_error(@"newComputePipelineStateWithFunction: invalid function", 200);
        }
        return nil;
    }
    return [[PhxMTLComputePipelineState alloc] initWithDevice:self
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
    PhxMTLFunction *resolvedFn = phx_resolve_gl_function(self, computeFunction, error);
    if (!resolvedFn) {
        if (error && !*error) {
            *error = phx_mtl_make_error(@"newComputePipelineStateWithFunction: invalid function", 200);
        }
        return nil;
    }
    id<MTLComputePipelineState> pso =
        [[PhxMTLComputePipelineState alloc] initWithDevice:self
                                                  function:resolvedFn
                                                     error:error];
    const bool wantRefl = (options != MTLPipelineOptionNone) || (resolvedFn->_pluginReturnData != nil);
    if (pso && reflection && wantRefl) {
        *reflection = (MTLComputePipelineReflection *)phx_build_compute_reflection(resolvedFn);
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
            *error = phx_mtl_make_error(@"newComputePipelineStateWithDescriptor: missing computeFunction", 201);
        }
        return nil;
    }
    PhxMTLFunction *resolvedFn = phx_resolve_gl_function(self, descriptor.computeFunction, error);
    if (!resolvedFn) {
        if (error && !*error) {
            *error = phx_mtl_make_error(@"newComputePipelineStateWithDescriptor: invalid computeFunction", 202);
        }
        return nil;
    }

    NSMutableArray<PhxMTLFunction *> *linkedFns = nil;
    MTLLinkedFunctions *lf = descriptor.linkedFunctions;
    if (lf) {
        NSMutableSet<NSString *> *seenNames = [NSMutableSet set];
        auto addArr = [&](NSArray<id<MTLFunction>> *arr) {
            if (!arr) return;
            for (id<MTLFunction> f in arr) {
                if (![(id)f isKindOfClass:[PhxMTLFunction class]]) continue;
                NSString *nm = f.name;
                if (!nm || nm.length == 0u || [seenNames containsObject:nm]) continue;
                [seenNames addObject:nm];
                if (!linkedFns) linkedFns = [NSMutableArray array];
                [linkedFns addObject:static_cast<PhxMTLFunction *>(f)];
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
            if (![(id)dl isKindOfClass:[PhxMTLDynamicLibrary class]]) continue;
            NSData *d = static_cast<PhxMTLDynamicLibrary *>(dl)->_mtlbData;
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

    PhxMTLComputePipelineState *pso =
        [[PhxMTLComputePipelineState alloc] initWithDevice:self
                                                  function:resolvedFn
                                           linkedFunctions:linkedFns
                                                extraMtlbs:extraMtlbs
                                                     error:error];
    if (!pso) {
        return nil;
    }
    if (descriptor.label) {
        pso->_label = [descriptor.label copy];
    }
    if (descriptor.maxTotalThreadsPerThreadgroup > 0u &&
        descriptor.maxTotalThreadsPerThreadgroup < pso->_maxTotalThreadsPerTG) {
        pso->_maxTotalThreadsPerTG = descriptor.maxTotalThreadsPerThreadgroup;
    }
    const bool wantRefl = (options != MTLPipelineOptionNone) || (resolvedFn->_pluginReturnData != nil);
    if (reflection && wantRefl) {
        *reflection = (MTLComputePipelineReflection *)phx_build_compute_reflection(resolvedFn);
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
    return [[PhxMTLRenderPipelineState alloc] initWithDevice:self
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
    PhxMTLRenderPipelineState *pso =
        [[PhxMTLRenderPipelineState alloc] initWithDevice:self
                                               descriptor:descriptor
                                                    error:error];
    const bool hasPluginRet = pso && ((pso->_vsFn && pso->_vsFn->_pluginReturnData != nil) ||
                                      (pso->_psFn && pso->_psFn->_pluginReturnData != nil));
    const bool wantRefl = (options != MTLPipelineOptionNone) || hasPluginRet;
    if (pso && reflection && wantRefl) {
        *reflection = (MTLRenderPipelineReflection *)phx_build_render_reflection_with_fns(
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
    (void)options;
    if (reflection) {
        *reflection = nil;
    }
    if (error) {
        *error = nil;
    }
    PhxMTLRenderPipelineState *pso =
        [[PhxMTLRenderPipelineState alloc] initWithDevice:self
                                           meshDescriptor:descriptor
                                                    error:error];
    if (pso && reflection && options != MTLPipelineOptionNone) {
        PhxMTLRenderPipelineReflection *r = [[PhxMTLRenderPipelineReflection alloc] init];
        r->_objectBindings = pso->_objFn ? [pso->_objFn phxArguments] : @[];
        r->_meshBindings = pso->_meshFn ? [pso->_meshFn phxArguments] : @[];
        r->_fragmentArguments = pso->_psFn ? [pso->_psFn phxArguments] : @[];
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
    return [[PhxMTLEvent alloc] initWithDevice:self];
}

- (id<MTLSharedEvent>)newSharedEvent
{
    return [[PhxMTLSharedEvent alloc] initWithDevice:self];
}

@end

#pragma clang diagnostic pop
