/*
 * ninpia_transport.c — Direct IOKit ('N48N') userspace transport to NinpiaKMD.kext.
 */
#include "ninpia_metal/ninpia_transport.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "ninpia_metal/ninpia_va_alloc.h"

struct ninpia_dev {
    io_connect_t conn;
    bool is_proxy;
    _Atomic bool proxy_legacy_sel;
    _Atomic bool batch_vm_unsupported;
    struct phxn_info info;
    struct ninpia_topology topology;
    bool has_topology;
    bool has_ctx;
    bool has_low_va;
    bool has_high_va;
    uint32_t ctx_id;
    uint32_t abi_minor;
    uint32_t kext_build;
    uint32_t max_ibs;
    uint32_t vmid;
    ninpia_va_alloc_t low_va;
    ninpia_va_alloc_t high_va;
    pthread_mutex_t map_lock;
    bool map_lock_init;
    _Atomic uint64_t live_bo_bytes;
};

static int iokit_to_errno(kern_return_t kr) {
    switch (kr) {
    case kIOReturnSuccess:       return 0;
    case kIOReturnBadArgument:   return EINVAL;
    case kIOReturnNoMemory:      return ENOMEM;
    case kIOReturnNoResources:   return ENOSPC;
    case kIOReturnNotFound:      return ENOENT;
    case kIOReturnNotOpen:       return EBADF;
    case kIOReturnNotReady:      return EAGAIN;
    case kIOReturnUnsupported:   return ENOTSUP;
    case kIOReturnNotPrivileged: return EACCES;
    case kIOReturnNotPermitted:  return EPERM;
    case kIOReturnTimeout:       return ETIMEDOUT;
    case kIOReturnBusy:          return EBUSY;
    default:                     return EIO;
    }
}

/*
 * Round inclusive [first, last] inward to page-aligned [out_base, out_base + out_size)
 * without overflowing uint64_t when last == UINT64_MAX.
 */
static bool align_va_bounds(uint64_t first, uint64_t last,
                            uint64_t *out_base, uint64_t *out_size) {
    const uint64_t mask = NINPIA_VA_PAGE_SIZE - 1ull;
    if (first > last) {
        return false;
    }
    if (first > UINT64_MAX - mask) {
        return false;
    }
    uint64_t base = (first + mask) & ~mask;
    uint64_t end = (last == UINT64_MAX)
                       ? (UINT64_MAX & ~mask)
                       : ((last + 1ull) & ~mask);
    if (end <= base) {
        return false;
    }
    if (!ninpia_va_is_canonical(base) || !ninpia_va_is_canonical(end - 1ull)) {
        return false;
    }
    *out_base = base;
    *out_size = end - base;
    return true;
}

static inline uint32_t ninpia_eff_sel(const ninpia_dev_t *dev, uint32_t sel) {
    if (dev && dev->is_proxy &&
        !atomic_load_explicit(&dev->proxy_legacy_sel, memory_order_relaxed)) {
        if (sel == NINPIAN_SEL_BOCREATE) {
            return NINPIAN_SEL_PROXY_BOCREATE;
        }
        if (sel == NINPIAN_SEL_BOIMPORTHOST) {
            return NINPIAN_SEL_PROXY_BOIMPORT;
        }
    }
    return sel;
}

static int call_bo_free(io_connect_t conn, uint32_t handle) {
    uint64_t sin[1] = { handle };
    kern_return_t kr = IOConnectCallMethod(conn, NINPIAN_SEL_BOFREE, sin, 1, NULL, 0,
                                           NULL, NULL, NULL, NULL);
    return iokit_to_errno(kr);
}

static int call_gem_va_map(io_connect_t conn, uint32_t handle, uint64_t gpu_va,
                           uint64_t size, uint32_t va_flags) {
    struct phxn_gem_va gv;
    memset(&gv, 0, sizeof(gv));
    gv.handle = handle;
    gv.operation = NINPIA_AMDGPU_VA_OP_MAP;
    gv.flags = va_flags;
    gv.va_address = ninpia_va_canonical(gpu_va);
    gv.offset_in_bo = 0;
    gv.map_size = size;

    kern_return_t kr = IOConnectCallMethod(conn, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv),
                                           NULL, NULL, NULL, NULL);
    return iokit_to_errno(kr);
}

static int map_bo_va(ninpia_dev_t *dev, ninpia_bo_t *bo, uint32_t alloc_flags,
                     uint32_t va_flags, uint64_t align) {
    bool use_low = (alloc_flags & NINPIA_BO_LOW_VA) != 0u;
    ninpia_va_alloc_t *arena = NULL;
    if (use_low) {
        if (!dev->has_low_va) {
            return ENOMEM;
        }
        arena = &dev->low_va;
    } else {
        if (!dev->has_high_va) {
            return ENOMEM;
        }
        arena = &dev->high_va;
    }

    uint32_t effective_va_flags = va_flags;
    if (alloc_flags & NINPIA_BO_EXEC) {
        effective_va_flags |= NINPIA_AMDGPU_VM_PAGE_EXECUTABLE;
    }

    /* Size-segregated VA locality inside high_va (same 1 GiB PDB0 #0, zero extra upper PTs):
     *   - Small BOs (<= 512 KiB) & 2 MiB-aligned long-lived slabs pack densely in [base..base+64 MiB)
     *   - Large/transient BOs & IOSurfaces (> 512 KiB, align < 2 MiB) live in [base+64 MiB..)
     * Prevents small permanent BOs from wedging into freed large IOSurface 2 MiB leaf PTs. */
    uint64_t raw_va = 0;
    int rc = 0;
    if (!use_low && bo->size > (512ull << 10) && align < (2ull << 20) &&
        arena->size > (128ull << 20)) {
        rc = ninpia_va_alloc_range_from(arena, bo->size, align,
                                        arena->base + (64ull << 20), &raw_va);
    } else {
        rc = ninpia_va_alloc_range(arena, bo->size, align, &raw_va);
    }
    if (rc != 0) {
        return rc;
    }

    uint64_t canon_va = ninpia_va_canonical(raw_va);
    if (canon_va != raw_va) {
        (void)ninpia_va_free_range(arena, raw_va, bo->size);
        return EPROTO;
    }
    rc = call_gem_va_map(dev->conn, bo->handle, canon_va, bo->size, effective_va_flags);
    if (rc != 0) {
        (void)ninpia_va_free_range(arena, raw_va, bo->size);
        return rc;
    }

    bo->gpu_va = canon_va;
    bo->va_flags = effective_va_flags;
    bo->is_high_va = !use_low;
    return 0;
}

int ninpia_dev_open(ninpia_dev_t **out) {
    if (!out) {
        return EINVAL;
    }
    *out = NULL;

    ninpia_dev_t *dev = (ninpia_dev_t *)calloc(1, sizeof(*dev));
    if (!dev) {
        return ENOMEM;
    }

    kern_return_t kr = KERN_FAILURE;
    bool found_any = false;
    /* Non-root / sandboxed processes (WindowServer, Safari, Chrome, WebKit.GPU,
     * VTDecoderXPCService, etc.) open NinpiaAccelerator (IOAccelNinpiaProxy) FIRST so
     * Seatbelt never logs a deny(1) on direct NinpiaKMD service open. Root CLI tools
     * try direct NinpiaKMD first and fall back to NinpiaAccelerator. */
    if (geteuid() != 0) {
        io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching("NinpiaAccelerator"));
        if (acc == IO_OBJECT_NULL) {
            acc = IOServiceGetMatchingService(kIOMainPortDefault,
                                              IOServiceMatching("IOAccelerator"));
        }
        if (acc != IO_OBJECT_NULL) {
            found_any = true;
            kr = IOServiceOpen(acc, mach_task_self(), NINPIAN_UC_TYPE, &dev->conn);
            IOObjectRelease(acc);
            if (kr == KERN_SUCCESS && dev->conn != IO_OBJECT_NULL) {
                dev->is_proxy = true;
            }
        }
        if (kr != KERN_SUCCESS || dev->conn == IO_OBJECT_NULL) {
            dev->conn = IO_OBJECT_NULL;
            io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                               IOServiceMatching("NinpiaKMD"));
            if (service == IO_OBJECT_NULL) {
                service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                      IOServiceNameMatching("NinpiaKMD"));
            }
            if (service != IO_OBJECT_NULL) {
                found_any = true;
                kr = IOServiceOpen(service, mach_task_self(), NINPIAN_UC_TYPE, &dev->conn);
                IOObjectRelease(service);
            }
        }
    } else {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                           IOServiceMatching("NinpiaKMD"));
        if (service == IO_OBJECT_NULL) {
            service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                  IOServiceNameMatching("NinpiaKMD"));
        }
        if (service != IO_OBJECT_NULL) {
            found_any = true;
            kr = IOServiceOpen(service, mach_task_self(), NINPIAN_UC_TYPE, &dev->conn);
            IOObjectRelease(service);
        }
        if (kr != KERN_SUCCESS || dev->conn == IO_OBJECT_NULL) {
            dev->conn = IO_OBJECT_NULL;
            io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                           IOServiceMatching("NinpiaAccelerator"));
            if (acc == IO_OBJECT_NULL) {
                acc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                  IOServiceMatching("IOAccelerator"));
            }
            if (acc != IO_OBJECT_NULL) {
                found_any = true;
                kr = IOServiceOpen(acc, mach_task_self(), NINPIAN_UC_TYPE, &dev->conn);
                IOObjectRelease(acc);
                if (kr == KERN_SUCCESS && dev->conn != IO_OBJECT_NULL) {
                    dev->is_proxy = true;
                }
            }
        }
    }
    if (!found_any) {
        free(dev);
        return ENOENT;
    }
    if (kr != KERN_SUCCESS || dev->conn == IO_OBJECT_NULL) {
        dev->conn = IO_OBJECT_NULL;
        free(dev);
        return iokit_to_errno(kr);
    }

    /* NINPIAN_SEL_HELLO: 2 scalar in, 4 scalar out */
    uint64_t hello_in[2] = { NINPIAN_ABI_VERSION, NINPIAN_HELLO_F_MINOR };
    uint64_t hello_out[4] = { 0 };
    uint32_t hello_out_cnt = 4;
    kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_HELLO, hello_in, 2, NULL, 0,
                             hello_out, &hello_out_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        ninpia_dev_close(dev);
        return iokit_to_errno(kr);
    }
    if (hello_out_cnt != 4 || (hello_out[0] & 0xFFFFull) != NINPIAN_ABI_VERSION ||
        hello_out[2] == 0ull || hello_out[1] > UINT32_MAX || hello_out[3] > UINT32_MAX) {
        ninpia_dev_close(dev);
        return EPROTO;
    }
    dev->abi_minor = (uint32_t)((hello_out[0] >> 16) & 0xFFFFull);
    dev->kext_build = (uint32_t)hello_out[1];
    dev->max_ibs = (hello_out[2] < NINPIAN_MAX_IBS) ? (uint32_t)hello_out[2] : NINPIAN_MAX_IBS;
    dev->vmid = (uint32_t)hello_out[3];

    /* NINPIAN_SEL_QUERYINFO: 0 scalar in/out, sizeof(phxn_info) struct out */
    size_t info_sz = sizeof(dev->info);
    kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_QUERYINFO, NULL, 0, NULL, 0,
                             NULL, NULL, &dev->info, &info_sz);
    if (kr != KERN_SUCCESS) {
        ninpia_dev_close(dev);
        return iokit_to_errno(kr);
    }
    if (info_sz != sizeof(dev->info)) {
        ninpia_dev_close(dev);
        return EPROTO;
    }

    {
        const char *no_b1 = getenv("NINPIA_NO_BATCH_VM");
        const char *no_b2 = getenv("NINPIA_NO_BATCH_VM");
        const bool env_disable = (no_b1 && no_b1[0] == '1') || (no_b2 && no_b2[0] == '1');
        if (env_disable || (dev->info.flags & NINPIAN_INFO_VM_BATCH) == 0u) {
            atomic_store_explicit(&dev->batch_vm_unsupported, true, memory_order_relaxed);
        }
    }

    /* Optional NINPIAN_SEL_TOPOLOGY: ignore errors cleanly */
    size_t topo_sz = sizeof(dev->topology);
    kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_TOPOLOGY, NULL, 0, NULL, 0,
                             NULL, NULL, &dev->topology, &topo_sz);
    if (kr == KERN_SUCCESS && topo_sz == sizeof(dev->topology) &&
        ninpia_topology_valid(&dev->topology)) {
        dev->has_topology = true;
    } else {
        memset(&dev->topology, 0, sizeof(dev->topology));
        dev->has_topology = false;
    }

    /* Allocate default context. NOTE: doCtx returns allocated ctx_id in out.op, NOT out.ctx_id. */
    struct phxn_ctx ctx_in;
    struct phxn_ctx ctx_out;
    memset(&ctx_in, 0, sizeof(ctx_in));
    memset(&ctx_out, 0, sizeof(ctx_out));
    ctx_in.op = NINPIA_AMDGPU_CTX_OP_ALLOC_CTX;
    size_t ctx_out_sz = sizeof(ctx_out);
    kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_CTX, NULL, 0, &ctx_in, sizeof(ctx_in),
                             NULL, NULL, &ctx_out, &ctx_out_sz);
    if (kr != KERN_SUCCESS) {
        ninpia_dev_close(dev);
        return iokit_to_errno(kr);
    }
    if (ctx_out_sz != sizeof(ctx_out) || ctx_out.op == 0u || ctx_out.op > NINPIAN_MAX_CTX) {
        ninpia_dev_close(dev);
        return EPROTO;
    }
    dev->ctx_id = ctx_out.op;
    dev->has_ctx = true;

    /* Initialize low and high GPUVM VA arenas from info bounds */
    uint64_t arena_base = 0;
    uint64_t arena_size = 0;
    if (align_va_bounds(dev->info.va_low_first, dev->info.va_low_last,
                        &arena_base, &arena_size)) {
        int rc = ninpia_va_alloc_init(&dev->low_va, arena_base, arena_size);
        if (rc != 0) {
            ninpia_dev_close(dev);
            return rc;
        }
        dev->has_low_va = true;
    }

    if (align_va_bounds(dev->info.va_high_first, dev->info.va_high_last,
                        &arena_base, &arena_size)) {
        int rc = ninpia_va_alloc_init(&dev->high_va, arena_base, arena_size);
        if (rc != 0) {
            ninpia_dev_close(dev);
            return rc;
        }
        dev->has_high_va = true;
    }

    if (!dev->has_low_va && !dev->has_high_va) {
        ninpia_dev_close(dev);
        return EINVAL;
    }

    if (pthread_mutex_init(&dev->map_lock, NULL) != 0) {
        ninpia_dev_close(dev);
        return ENOMEM;
    }
    dev->map_lock_init = true;

    *out = dev;
    return 0;
}

void ninpia_dev_close(ninpia_dev_t *dev) {
    if (!dev) {
        return;
    }

    if (dev->has_low_va) {
        ninpia_va_alloc_destroy(&dev->low_va);
        dev->has_low_va = false;
    }
    if (dev->has_high_va) {
        ninpia_va_alloc_destroy(&dev->high_va);
        dev->has_high_va = false;
    }

    if (dev->conn != IO_OBJECT_NULL) {
        if (dev->has_ctx) {
            struct phxn_ctx ctx_in;
            struct phxn_ctx ctx_out;
            memset(&ctx_in, 0, sizeof(ctx_in));
            memset(&ctx_out, 0, sizeof(ctx_out));
            ctx_in.op = NINPIA_AMDGPU_CTX_OP_FREE_CTX;
            ctx_in.ctx_id = dev->ctx_id;
            size_t ctx_out_sz = sizeof(ctx_out);
            (void)IOConnectCallMethod(dev->conn, NINPIAN_SEL_CTX, NULL, 0,
                                      &ctx_in, sizeof(ctx_in),
                                      NULL, NULL, &ctx_out, &ctx_out_sz);
            dev->has_ctx = false;
        }
        IOServiceClose(dev->conn);
        dev->conn = IO_OBJECT_NULL;
    }

    if (dev->map_lock_init) {
        pthread_mutex_destroy(&dev->map_lock);
        dev->map_lock_init = false;
    }

    free(dev);
}

const struct phxn_info *ninpia_dev_info(const ninpia_dev_t *dev) {
    return dev ? &dev->info : NULL;
}

uint32_t ninpia_dev_abi_minor(const ninpia_dev_t *dev) {
    return dev ? dev->abi_minor : 0u;
}

uint64_t ninpia_dev_live_bo_bytes(const ninpia_dev_t *dev) {
    return dev ? atomic_load_explicit(&dev->live_bo_bytes, memory_order_relaxed) : 0ull;
}

int ninpia_dev_topology(const ninpia_dev_t *dev, struct ninpia_topology *out) {
    if (!dev || !out) {
        return EINVAL;
    }
    if (!dev->has_topology) {
        return ENOENT;
    }
    *out = dev->topology;
    return 0;
}

int ninpia_bo_alloc(ninpia_dev_t *dev, uint64_t size, uint64_t align, uint64_t domain,
                 uint64_t domain_flags, uint32_t alloc_flags, uint32_t va_flags,
                 ninpia_bo_t **out_bo) {
    const uint32_t allowed_alloc_flags = NINPIA_BO_CPU_MAP | NINPIA_BO_LOW_VA | NINPIA_BO_EXEC;
    if (!dev || dev->conn == IO_OBJECT_NULL || !out_bo ||
        (alloc_flags & ~allowed_alloc_flags) != 0u ||
        size == 0ull || size > UINT64_MAX - (NINPIA_VA_PAGE_SIZE - 1ull)) {
        return EINVAL;
    }
    *out_bo = NULL;

    uint64_t eff_align = align ? align : NINPIA_VA_MIN_ALIGN;
    if (eff_align < NINPIA_VA_MIN_ALIGN || eff_align > NINPIA_VA_MAX_ALIGN ||
        (eff_align & (eff_align - 1ull)) != 0ull) {
        return EINVAL;
    }

    uint64_t req_size = (size + (NINPIA_VA_PAGE_SIZE - 1ull)) & ~(NINPIA_VA_PAGE_SIZE - 1ull);

    ninpia_bo_t *bo = (ninpia_bo_t *)calloc(1, sizeof(*bo));
    if (!bo) {
        return ENOMEM;
    }

    struct phxn_gem_create_in in;
    in.bo_size = req_size;
    in.alignment = eff_align;
    in.domains = domain;
    in.domain_flags = domain_flags;

    uint64_t sout[4] = { 0 };
    uint32_t sout_cnt = 4;
    uint32_t eff_sel = ninpia_eff_sel(dev, NINPIAN_SEL_BOCREATE);
    kern_return_t kr = IOConnectCallMethod(dev->conn, eff_sel, NULL, 0,
                                           &in, sizeof(in), sout, &sout_cnt, NULL, NULL);
    if (kr == kIOReturnNotPrivileged && dev->is_proxy && eff_sel != NINPIAN_SEL_BOCREATE) {
        atomic_store_explicit(&dev->proxy_legacy_sel, true, memory_order_relaxed);
        sout_cnt = 4;
        kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_BOCREATE, NULL, 0,
                                 &in, sizeof(in), sout, &sout_cnt, NULL, NULL);
    }
    if (kr != KERN_SUCCESS) {
        free(bo);
        return iokit_to_errno(kr);
    }
    if (sout_cnt != 4 || sout[0] == 0ull || sout[0] >= NINPIAN_MAX_BOS ||
        sout[1] < req_size || (sout[1] & (NINPIA_VA_PAGE_SIZE - 1ull)) != 0ull) {
        if (sout_cnt >= 1 && sout[0] != 0ull && sout[0] < NINPIAN_MAX_BOS) {
            (void)call_bo_free(dev->conn, (uint32_t)sout[0]);
        }
        free(bo);
        return EPROTO;
    }

    bo->handle = (uint32_t)sout[0];
    bo->size = sout[1];
    bo->domain = (uint32_t)sout[2];
    bo->placed_bits = (uint32_t)sout[3];

    int rc = map_bo_va(dev, bo, alloc_flags, va_flags, eff_align);
    if (rc != 0) {
        (void)call_bo_free(dev->conn, bo->handle);
        free(bo);
        return rc;
    }

    if (alloc_flags & NINPIA_BO_CPU_MAP) {
        mach_vm_address_t cpu_addr = 0;
        mach_vm_size_t map_len = 0;
        kr = IOConnectMapMemory64(dev->conn, bo->handle, mach_task_self(),
                                  &cpu_addr, &map_len, kIOMapAnywhere);
        if (kr != KERN_SUCCESS || map_len < bo->size) {
            if (kr == KERN_SUCCESS && cpu_addr != 0) {
                (void)IOConnectUnmapMemory64(dev->conn, bo->handle, mach_task_self(), cpu_addr);
            }
            ninpia_va_alloc_t *arena = bo->is_high_va ? &dev->high_va : &dev->low_va;
            int free_rc = call_bo_free(dev->conn, bo->handle);
            if (free_rc == 0 || free_rc == ENOENT) {
                (void)ninpia_va_free_range(arena, bo->gpu_va, bo->size);
            }
            free(bo);
            return (kr != KERN_SUCCESS) ? iokit_to_errno(kr) : EPROTO;
        }
        bo->cpu_ptr = (void *)(uintptr_t)cpu_addr;
        bo->cpu_len = (uint64_t)map_len;
        bo->is_cpu_mapped = true;
    }

    atomic_fetch_add_explicit(&dev->live_bo_bytes, bo->size, memory_order_relaxed);
    *out_bo = bo;
    return 0;
}

int ninpia_bo_import_host(ninpia_dev_t *dev, void *host_ptr, uint64_t size,
                       uint32_t alloc_flags, uint32_t va_flags, ninpia_bo_t **out_bo) {
    const uint32_t allowed_import_flags = NINPIA_BO_LOW_VA | NINPIA_BO_EXEC;
    if (!dev || dev->conn == IO_OBJECT_NULL || !host_ptr || !out_bo ||
        (alloc_flags & ~allowed_import_flags) != 0u || size == 0ull) {
        return EINVAL;
    }
    if (dev->abi_minor < 9u) {
        return ENOTSUP;
    }
    *out_bo = NULL;

    uint64_t host_va = (uint64_t)(uintptr_t)host_ptr;
    const uint64_t mask = NINPIA_VA_PAGE_SIZE - 1ull;
    if ((host_va & mask) != 0ull || (size & mask) != 0ull) {
        return EINVAL;
    }

    ninpia_bo_t *bo = (ninpia_bo_t *)calloc(1, sizeof(*bo));
    if (!bo) {
        return ENOMEM;
    }

    uint64_t sin[4] = { host_va, size, 0ull, 0ull };
    uint64_t sout[4] = { 0 };
    uint32_t sout_cnt = 4;
    uint32_t eff_sel = ninpia_eff_sel(dev, NINPIAN_SEL_BOIMPORTHOST);
    kern_return_t kr = IOConnectCallMethod(dev->conn, eff_sel, sin, 4,
                                           NULL, 0, sout, &sout_cnt, NULL, NULL);
    if (kr == kIOReturnNotPrivileged && dev->is_proxy && eff_sel != NINPIAN_SEL_BOIMPORTHOST) {
        atomic_store_explicit(&dev->proxy_legacy_sel, true, memory_order_relaxed);
        sout_cnt = 4;
        kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_BOIMPORTHOST, sin, 4,
                                 NULL, 0, sout, &sout_cnt, NULL, NULL);
    }
    if (kr != KERN_SUCCESS) {
        free(bo);
        return iokit_to_errno(kr);
    }
    if (sout_cnt != 4 || sout[0] == 0ull || sout[0] >= NINPIAN_MAX_BOS ||
        sout[1] != size || (sout[1] & mask) != 0ull) {
        if (sout_cnt >= 1 && sout[0] != 0ull && sout[0] < NINPIAN_MAX_BOS) {
            (void)call_bo_free(dev->conn, (uint32_t)sout[0]);
        }
        free(bo);
        return EPROTO;
    }

    bo->handle = (uint32_t)sout[0];
    bo->size = sout[1];
    bo->domain = NINPIA_AMDGPU_GEM_DOMAIN_GTT;
    bo->placed_bits = (uint32_t)sout[3];
    bo->cpu_ptr = host_ptr;
    bo->cpu_len = 0;
    bo->is_host_import = true;
    bo->is_cpu_mapped = false;

    int rc = map_bo_va(dev, bo, alloc_flags, va_flags, NINPIA_VA_MIN_ALIGN);
    if (rc != 0) {
        (void)call_bo_free(dev->conn, bo->handle);
        free(bo);
        return rc;
    }

    atomic_fetch_add_explicit(&dev->live_bo_bytes, bo->size, memory_order_relaxed);
    *out_bo = bo;
    return 0;
}

int ninpia_bo_map_cpu(ninpia_dev_t *dev, ninpia_bo_t *bo) {
    if (!dev || dev->conn == IO_OBJECT_NULL || !bo || bo->handle == 0u) {
        return EINVAL;
    }
    if (__atomic_load_n(&bo->cpu_ptr, __ATOMIC_ACQUIRE) != NULL || bo->is_host_import) {
        return 0;
    }
    if (!dev->map_lock_init) {
        return EINVAL;
    }
    pthread_mutex_lock(&dev->map_lock);
    if (__atomic_load_n(&bo->cpu_ptr, __ATOMIC_ACQUIRE) != NULL || bo->is_host_import) {
        pthread_mutex_unlock(&dev->map_lock);
        return 0;
    }
    mach_vm_address_t cpu_addr = 0;
    mach_vm_size_t map_len = 0;
    kern_return_t kr = IOConnectMapMemory64(dev->conn, bo->handle, mach_task_self(),
                                            &cpu_addr, &map_len, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || map_len < bo->size || cpu_addr == 0) {
        if (kr == KERN_SUCCESS && cpu_addr != 0) {
            (void)IOConnectUnmapMemory64(dev->conn, bo->handle, mach_task_self(), cpu_addr);
        }
        pthread_mutex_unlock(&dev->map_lock);
        return (kr != KERN_SUCCESS) ? iokit_to_errno(kr) : EPROTO;
    }
    bo->cpu_len = (uint64_t)map_len;
    bo->is_cpu_mapped = true;
    __atomic_store_n(&bo->cpu_ptr, (void *)(uintptr_t)cpu_addr, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&dev->map_lock);
    return 0;
}

void ninpia_bo_free(ninpia_dev_t *dev, ninpia_bo_t *bo) {
    if (!bo) {
        return;
    }
    if (!dev) {
        free(bo);
        return;
    }

    if (bo->is_cpu_mapped && bo->cpu_ptr && dev->conn != IO_OBJECT_NULL) {
        (void)IOConnectUnmapMemory64(dev->conn, bo->handle, mach_task_self(),
                                     (mach_vm_address_t)(uintptr_t)bo->cpu_ptr);
        bo->cpu_ptr = NULL;
        bo->cpu_len = 0;
        bo->is_cpu_mapped = false;
    }

    /* Free BO in kernel first so GPUVM is unmapped and lastSeq waited before VA reuse.
     * Only recycle the GPU VA if the kernel confirmed release (0 or ENOENT). */
    int free_rc = 0;
    if (bo->handle != 0u && dev->conn != IO_OBJECT_NULL) {
        free_rc = call_bo_free(dev->conn, bo->handle);
    }

    if ((free_rc == 0 || free_rc == ENOENT) && bo->gpu_va != 0ull && bo->size != 0ull) {
        if (bo->is_high_va && dev->has_high_va) {
            (void)ninpia_va_free_range(&dev->high_va, bo->gpu_va, bo->size);
        } else if (!bo->is_high_va && dev->has_low_va) {
            (void)ninpia_va_free_range(&dev->low_va, bo->gpu_va, bo->size);
        }
    }

    if (bo->size != 0ull) {
        atomic_fetch_sub_explicit(&dev->live_bo_bytes, bo->size, memory_order_relaxed);
    }

    free(bo);
}

void ninpia_bo_free_batch(ninpia_dev_t *dev, ninpia_bo_t *const *bos, uint32_t count) {
    if (!bos || count == 0u) {
        return;
    }
    if (!dev || dev->conn == IO_OBJECT_NULL || count == 1u ||
        atomic_load_explicit(&dev->batch_vm_unsupported, memory_order_relaxed)) {
        for (uint32_t i = 0u; i < count; i++) {
            if (bos[i]) {
                ninpia_bo_free(dev, bos[i]);
            }
        }
        return;
    }

    uint32_t idx = 0u;
    while (idx < count) {
        ninpia_bo_t *chunk[NINPIAN_VM_BATCH_MAX];
        uint32_t n = 0u;
        while (idx < count && n < NINPIAN_VM_BATCH_MAX) {
            ninpia_bo_t *bo = bos[idx++];
            if (bo) {
                chunk[n++] = bo;
            }
        }
        if (n == 0u) {
            break;
        }
        if (n == 1u || atomic_load_explicit(&dev->batch_vm_unsupported, memory_order_relaxed)) {
            for (uint32_t i = 0u; i < n; i++) {
                ninpia_bo_free(dev, chunk[i]);
            }
            continue;
        }

        struct phxn_gem_va_batch batch;
        memset(&batch, 0, sizeof(batch));
        uint32_t hcnt = 0u;
        for (uint32_t i = 0u; i < n; i++) {
            ninpia_bo_t *bo = chunk[i];
            if (bo->is_cpu_mapped && bo->cpu_ptr) {
                (void)IOConnectUnmapMemory64(dev->conn, bo->handle, mach_task_self(),
                                             (mach_vm_address_t)(uintptr_t)bo->cpu_ptr);
                bo->cpu_ptr = NULL;
                bo->cpu_len = 0;
                bo->is_cpu_mapped = false;
            }
            if (bo->handle != 0u) {
                batch.ops[hcnt].handle = bo->handle;
                batch.ops[hcnt].operation = NINPIA_AMDGPU_VA_OP_BO_FREE;
                hcnt++;
            }
        }

        int batch_rc = 0;
        if (hcnt > 0u) {
            batch.count = hcnt;
            uint64_t sout[2] = { 0, 0 };
            uint32_t sout_cnt = 2;
            kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_GEMVA_BATCH, NULL, 0,
                                                   &batch, sizeof(batch), sout, &sout_cnt, NULL, NULL);
            if (kr == kIOReturnUnsupported || kr == kIOReturnNotPrivileged) {
                atomic_store_explicit(&dev->batch_vm_unsupported, true, memory_order_relaxed);
                for (uint32_t i = 0u; i < n; i++) {
                    ninpia_bo_free(dev, chunk[i]);
                }
                continue;
            }
            batch_rc = iokit_to_errno(kr);
        }

        for (uint32_t i = 0u; i < n; i++) {
            ninpia_bo_t *bo = chunk[i];
            int free_rc = batch_rc;
            if (free_rc != 0 && bo->handle != 0u) {
                /* Per-BO retry if batch returned an error */
                free_rc = call_bo_free(dev->conn, bo->handle);
            }
            if ((free_rc == 0 || free_rc == ENOENT) && bo->gpu_va != 0ull && bo->size != 0ull) {
                if (bo->is_high_va && dev->has_high_va) {
                    (void)ninpia_va_free_range(&dev->high_va, bo->gpu_va, bo->size);
                } else if (!bo->is_high_va && dev->has_low_va) {
                    (void)ninpia_va_free_range(&dev->low_va, bo->gpu_va, bo->size);
                }
            }
            if (bo->size != 0ull) {
                atomic_fetch_sub_explicit(&dev->live_bo_bytes, bo->size, memory_order_relaxed);
            }
            free(bo);
        }
    }
}

int ninpia_va_batch(ninpia_dev_t *dev, const struct phxn_gem_va *ops, uint32_t count) {
    if (!dev || dev->conn == IO_OBJECT_NULL || !ops || count == 0u) {
        return EINVAL;
    }
    if (count == 1u || atomic_load_explicit(&dev->batch_vm_unsupported, memory_order_relaxed)) {
        for (uint32_t i = 0u; i < count; i++) {
            struct phxn_gem_va gv = ops[i];
            gv.va_address = ninpia_va_canonical(gv.va_address);
            kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_GEMVA, NULL, 0,
                                                   &gv, sizeof(gv), NULL, NULL, NULL, NULL);
            if (kr != KERN_SUCCESS) {
                return iokit_to_errno(kr);
            }
        }
        return 0;
    }

    uint32_t done = 0u;
    while (done < count) {
        const uint32_t n = (count - done > NINPIAN_VM_BATCH_MAX) ? NINPIAN_VM_BATCH_MAX : (count - done);
        struct phxn_gem_va_batch batch;
        memset(&batch, 0, sizeof(batch));
        batch.count = n;
        for (uint32_t i = 0u; i < n; i++) {
            batch.ops[i] = ops[done + i];
            batch.ops[i].va_address = ninpia_va_canonical(batch.ops[i].va_address);
        }
        uint64_t sout[2] = { 0, 0 };
        uint32_t sout_cnt = 2;
        kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_GEMVA_BATCH, NULL, 0,
                                               &batch, sizeof(batch), sout, &sout_cnt, NULL, NULL);
        if (kr == kIOReturnUnsupported || kr == kIOReturnNotPrivileged) {
            atomic_store_explicit(&dev->batch_vm_unsupported, true, memory_order_relaxed);
            for (uint32_t i = done; i < count; i++) {
                struct phxn_gem_va gv = ops[i];
                gv.va_address = ninpia_va_canonical(gv.va_address);
                kern_return_t kr2 = IOConnectCallMethod(dev->conn, NINPIAN_SEL_GEMVA, NULL, 0,
                                                        &gv, sizeof(gv), NULL, NULL, NULL, NULL);
                if (kr2 != KERN_SUCCESS) {
                    return iokit_to_errno(kr2);
                }
            }
            return 0;
        }
        if (kr != KERN_SUCCESS) {
            return iokit_to_errno(kr);
        }
        done += n;
    }
    return 0;
}

int ninpia_va_reserve(ninpia_dev_t *dev, uint64_t size, uint64_t align, uint64_t *out_va) {
    if (!dev || !dev->has_high_va || !out_va || size == 0ull ||
        (size & (NINPIA_VA_PAGE_SIZE - 1ull)) != 0ull) {
        return EINVAL;
    }
    uint64_t eff_align = align ? align : 65536ull;
    if (eff_align < NINPIA_VA_MIN_ALIGN || eff_align > NINPIA_VA_MAX_ALIGN ||
        (eff_align & (eff_align - 1ull)) != 0ull) {
        return EINVAL;
    }
    uint64_t raw_va = 0ull;
    int rc = ninpia_va_alloc_range(&dev->high_va, size, eff_align, &raw_va);
    if (rc != 0) {
        return rc;
    }
    uint64_t canon_va = ninpia_va_canonical(raw_va);
    if (canon_va != raw_va) {
        (void)ninpia_va_free_range(&dev->high_va, raw_va, size);
        return EPROTO;
    }
    *out_va = canon_va;
    return 0;
}

void ninpia_va_release(ninpia_dev_t *dev, uint64_t va, uint64_t size) {
    if (!dev || !dev->has_high_va || va == 0ull || size == 0ull) {
        return;
    }
    (void)ninpia_va_free_range(&dev->high_va, ninpia_va_canonical(va), size);
}

int ninpia_va_map_bo_range(ninpia_dev_t *dev, uint32_t bo_handle, uint64_t gpu_va,
                        uint64_t offset_in_bo, uint64_t map_size, uint32_t va_flags) {
    if (!dev || dev->conn == IO_OBJECT_NULL || bo_handle == 0u || map_size == 0ull ||
        ((gpu_va | offset_in_bo | map_size) & (NINPIA_VA_PAGE_SIZE - 1ull)) != 0ull) {
        return EINVAL;
    }
    struct phxn_gem_va gv;
    memset(&gv, 0, sizeof(gv));
    gv.handle = bo_handle;
    gv.operation = NINPIA_AMDGPU_VA_OP_MAP;
    gv.flags = va_flags;
    gv.va_address = ninpia_va_canonical(gpu_va);
    gv.offset_in_bo = offset_in_bo;
    gv.map_size = map_size;
    kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_GEMVA, NULL, 0,
                                           &gv, sizeof(gv), NULL, NULL, NULL, NULL);
    return iokit_to_errno(kr);
}

int ninpia_va_unmap_bo_range(ninpia_dev_t *dev, uint32_t bo_handle, uint64_t gpu_va,
                          uint64_t offset_in_bo, uint64_t map_size) {
    if (!dev || dev->conn == IO_OBJECT_NULL || bo_handle == 0u || map_size == 0ull ||
        ((gpu_va | offset_in_bo | map_size) & (NINPIA_VA_PAGE_SIZE - 1ull)) != 0ull) {
        return EINVAL;
    }
    struct phxn_gem_va gv;
    memset(&gv, 0, sizeof(gv));
    gv.handle = bo_handle;
    gv.operation = NINPIA_AMDGPU_VA_OP_UNMAP;
    gv.flags = 0u;
    gv.va_address = ninpia_va_canonical(gpu_va);
    gv.offset_in_bo = offset_in_bo;
    gv.map_size = map_size;
    kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_GEMVA, NULL, 0,
                                           &gv, sizeof(gv), NULL, NULL, NULL, NULL);
    return iokit_to_errno(kr);
}

int ninpia_submit_ibs(ninpia_dev_t *dev, uint32_t ip_type, const ninpia_ib_t *ibs,
                   uint32_t num_ibs, uint64_t *out_seq) {
    if (!dev || dev->conn == IO_OBJECT_NULL || !ibs || !out_seq) {
        return EINVAL;
    }
    if (num_ibs < 1u || num_ibs > dev->max_ibs) {
        return EINVAL;
    }
    if (ip_type != NINPIA_AMDGPU_HW_IP_GFX &&
        ip_type != NINPIA_AMDGPU_HW_IP_COMPUTE &&
        ip_type != NINPIA_AMDGPU_HW_IP_VCN_ENC) {
        return EINVAL;
    }

    const uint32_t allowed_ib_flags =
        NINPIA_AMDGPU_IB_FLAG_PREAMBLE |
        NINPIA_AMDGPU_IB_FLAG_PREEMPT |
        NINPIA_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE;

    uint8_t buf[sizeof(struct phxn_cs_in) + NINPIAN_MAX_IBS * sizeof(struct phxn_cs_ib)];
    struct phxn_cs_in hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.abi = NINPIAN_ABI_VERSION;
    hdr.ctx_id = dev->ctx_id;
    hdr.num_ibs = num_ibs;
    hdr.flags = 0u;
    memcpy(buf, &hdr, sizeof(hdr));

    for (uint32_t i = 0; i < num_ibs; i++) {
        if (ibs[i].ib_bytes == 0u || (ibs[i].ib_bytes & 3u) != 0u ||
            ibs[i].ib_bytes > NINPIA_AMDGPU_IB_MAX_DWORDS * 4u) {
            return EINVAL;
        }
        if (!ninpia_va_is_canonical(ibs[i].va_start) || (ibs[i].va_start & 3ull) != 0ull ||
            ibs[i].ib_bytes > UINT64_MAX - ibs[i].va_start) {
            return EINVAL;
        }
        const uint64_t ib_end = ibs[i].va_start + ibs[i].ib_bytes;
        if (ibs[i].va_start < 0x0000800000000000ull && ib_end > 0x0000800000000000ull) {
            return EINVAL;
        }
        if ((ibs[i].flags & ~allowed_ib_flags) != 0u) {
            return EINVAL;
        }

        struct phxn_cs_ib ib;
        memset(&ib, 0, sizeof(ib));
        ib.flags = ibs[i].flags;
        ib.va_start = ibs[i].va_start;
        ib.ib_bytes = ibs[i].ib_bytes;
        ib.ip_type = ip_type;
        memcpy(buf + sizeof(hdr) + (size_t)i * sizeof(ib), &ib, sizeof(ib));
    }

    size_t in_size = sizeof(hdr) + (size_t)num_ibs * sizeof(struct phxn_cs_ib);
    uint64_t seq = 0;
    uint32_t sout_cnt = 1;
    kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_SUBMIT, NULL, 0,
                                           buf, in_size, &seq, &sout_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        return iokit_to_errno(kr);
    }
    if (sout_cnt != 1) {
        return EPROTO;
    }

    *out_seq = seq;
    return 0;
}

int ninpia_wait_seq(ninpia_dev_t *dev, uint64_t seq, uint64_t timeout_ns, uint64_t *out_retired) {
    if (!dev || dev->conn == IO_OBJECT_NULL) {
        return EINVAL;
    }

    const uint64_t start_ns = (timeout_ns > NINPIAN_WAIT_CAP_NS)
                                  ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
                                  : 0ull;
    for (;;) {
        uint64_t slice = timeout_ns;
        if (timeout_ns > NINPIAN_WAIT_CAP_NS) {
            const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            const uint64_t elapsed = (now_ns >= start_ns) ? (now_ns - start_ns) : 0ull;
            const uint64_t rem = (elapsed < timeout_ns) ? (timeout_ns - elapsed) : 0ull;
            slice = (rem > NINPIAN_WAIT_CAP_NS) ? NINPIAN_WAIT_CAP_NS : rem;
        }

        uint64_t sin[3] = { seq, slice, 0ull };
        uint64_t sout[3] = { 0 };
        uint32_t sout_cnt = 3;
        kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_WAITSEQ, sin, 3,
                                               NULL, 0, sout, &sout_cnt, NULL, NULL);
        if (kr != KERN_SUCCESS) {
            return iokit_to_errno(kr);
        }
        if (sout_cnt != 3) {
            return EPROTO;
        }
        if (out_retired) {
            *out_retired = sout[1];
        }
        if (sout[0] == 0ull) {
            return 0;
        }
        if (timeout_ns <= NINPIAN_WAIT_CAP_NS) {
            return ETIMEDOUT;
        }
        const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now_ns >= start_ns && (now_ns - start_ns) >= timeout_ns) {
            return ETIMEDOUT;
        }
    }
}

int ninpia_surf_gpu_mark(ninpia_dev_t *dev, uint32_t surface_id, bool pending, uint32_t *out_status) {
    if (!dev || dev->conn == IO_OBJECT_NULL) {
        return EINVAL;
    }

    uint64_t sin[2] = { surface_id, pending ? 1ull : 0ull };
    uint64_t sout[1] = { 0 };
    uint32_t sout_cnt = 1;
    kern_return_t kr = IOConnectCallMethod(dev->conn, NINPIAN_SEL_SURF_GPU_MARK, sin, 2,
                                           NULL, 0, sout, &sout_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        return iokit_to_errno(kr);
    }
    if (sout_cnt != 1) {
        return EPROTO;
    }
    if (out_status) {
        *out_status = (uint32_t)sout[0];
    }
    return 0;
}

size_t ninpia_transport_va_alloc_sizeof(void) {
    return sizeof(ninpia_va_alloc_t);
}
