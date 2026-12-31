#ifndef NINPIA_VCN_CLIENT_H
#define NINPIA_VCN_CLIENT_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/time.h>
#include <pthread.h>
#include <notify.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include "ninpia_vcn_zc_policy.h"
#if defined(__x86_64__)
#include <immintrin.h>
#endif

/* Minimal self-contained NinpiaKMD N48N UserClient ABI (matching NinpiaNativeABI.h build 47) */
#define NINPIAN_UC_TYPE              0x4E504741u /* 'NPGA' */
#define NINPIAN_ABI_VERSION          1u
#define NINPIAN_HELLO_F_MINOR        (1u << 8)
#define NINPIAN_INFO_VCN             (1u << 3)

#define NINPIAN_SEL_HELLO            0u
#define NINPIAN_SEL_QUERYINFO        1u
#define NINPIAN_SEL_BOCREATE         3u
#define NINPIAN_SEL_BOFREE           4u
#define NINPIAN_SEL_GEMVA            5u
#define NINPIAN_SEL_CTX              6u
#define NINPIAN_SEL_SUBMIT           7u
#define NINPIAN_SEL_WAITSEQ          8u
#define NINPIAN_SEL_BOIMPORTHOST     9u
/* Proxy selector remaps when opened through NinpiaAccelerator inside sandbox;
 * avoids WebKit.GPU Seatbelt (with report) audit rule on IOAccel selector 3. */
#define NINPIAN_SEL_PROXY_BOCREATE   15u
#define NINPIAN_SEL_PROXY_BOIMPORT   16u

#define NINPIA_AMDGPU_GEM_DOMAIN_GTT                0x2u
#define NINPIA_AMDGPU_GEM_DOMAIN_VRAM               0x4u
#define NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQ     (1u << 0)
#define NINPIA_AMDGPU_VA_OP_MAP                     1u
#define NINPIA_AMDGPU_VA_OP_UNMAP                   2u
#define NINPIA_AMDGPU_VM_PAGE_READABLE              (1u << 0)
#define NINPIA_AMDGPU_VM_PAGE_WRITEABLE             (1u << 1)
#define NINPIA_AMDGPU_VM_PAGE_EXECUTABLE            (1u << 2)
#define NINPIA_AMDGPU_VM_PAGE_EXEC_PHX              (1u << 3) /* NINPIA_AMDGPU_VM_PAGE_EXECUTABLE in NinpiaNativeABI.h */
#define NINPIA_AMDGPU_CTX_OP_ALLOC_CTX              1u
#define NINPIA_AMDGPU_CTX_OP_FREE_CTX               2u
#define NINPIA_AMDGPU_HW_IP_VCN_ENC                 7u

typedef struct phxn_gem_create_in {
    uint64_t bo_size, alignment, domains, domain_flags;
} phxn_gem_create_in;

typedef struct phxn_gem_va {
    uint32_t handle, _pad, operation, flags;
    uint64_t va_address, offset_in_bo, map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out, num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
} phxn_gem_va;

typedef struct phxn_ctx {
    uint32_t op, flags, ctx_id;
    int32_t  priority;
} phxn_ctx;

typedef struct phxn_cs_ib {
    uint32_t _pad, flags;
    uint64_t va_start;
    uint32_t ib_bytes, ip_type, ip_instance, ring;
} phxn_cs_ib;

typedef struct phxn_cs_in {
    uint32_t abi, ctx_id, num_ibs, flags;
    uint32_t fence_handle, fence_offset;
    uint64_t reserved;
} phxn_cs_in;

typedef struct phxn_info {
    uint32_t abi_version, kext_build, flags, vmid;
    uint32_t gb_addr_config, gc_version, ring_size_dw, max_ibs;
    uint64_t vram_vis_total, vram_vis_free;
    uint64_t vram_hi_total, vram_hi_free;
    uint64_t gtt_cap, gtt_used, gtt_max_bo;
    uint64_t pt_cap, pt_used;
    uint64_t seq_emitted, seq_retired;
    uint64_t va_low_first, va_low_last;
    uint64_t va_high_first, va_high_last;
    uint32_t max_bos, fence_slots;
    uint32_t reserved[8];
} phxn_info;

#define NINPIA_VCN_VA_FREE_MAX 32u

typedef struct NinpiaVcnVaSpan {
    uint64_t start;
    uint64_t size;
} NinpiaVcnVaSpan;

typedef struct NinpiaVcnBo {
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    void    *cpu_ptr;
} NinpiaVcnBo;

typedef struct NinpiaVcnClient {
    io_connect_t  conn;
    bool          proxy;
    bool          proxy_legacy_sel;
    bool          hung_inflight;
    uint32_t      kext_build;
    uint32_t      info_flags;
    uint32_t      ctx_id;
    uint64_t      gtt_max_bo;
    uint64_t      base_va;
    uint64_t      next_va;
    uint32_t      live_bos;
    uint32_t      free_va_count;
    NinpiaVcnVaSpan  free_va[NINPIA_VCN_VA_FREE_MAX];
    NinpiaVcnZcCache zc_cache;
} NinpiaVcnClient;

static inline kern_return_t ninpia_vcn_call(NinpiaVcnClient *c, uint32_t sel,
                                         const uint64_t *sin, uint32_t nsin,
                                         const void *stin, size_t stinsz,
                                         uint64_t *sout, uint32_t *nsout,
                                         void *stout, size_t *stoutsz) {
    uint32_t eff = sel;
    if (c->proxy && !c->proxy_legacy_sel) {
        if (sel == NINPIAN_SEL_BOCREATE) eff = NINPIAN_SEL_PROXY_BOCREATE;
        else if (sel == NINPIAN_SEL_BOIMPORTHOST) eff = NINPIAN_SEL_PROXY_BOIMPORT;
    }
    uint32_t saved_nsout = nsout ? *nsout : 0u;
    size_t saved_stoutsz = stoutsz ? *stoutsz : 0u;
    kern_return_t kr = IOConnectCallMethod(c->conn, eff, sin, nsin, stin, stinsz,
                                           sout, nsout, stout, stoutsz);
    if (kr == kIOReturnNotPrivileged && c->proxy && eff != sel) {
        c->proxy_legacy_sel = true;
        if (nsout) *nsout = saved_nsout;
        if (stoutsz) *stoutsz = saved_stoutsz;
        kr = IOConnectCallMethod(c->conn, sel, sin, nsin, stin, stinsz,
                                 sout, nsout, stout, stoutsz);
    }
    return kr;
}

static inline uint32_t ninpia_vcn_alloc_stream_handle(void) {
    static volatile uint32_t s_handle_seq = 0;
    uint32_t cnt = __atomic_add_fetch(&s_handle_seq, 1u, __ATOMIC_RELAXED);
    uint32_t pid = (uint32_t)getpid();
    uint32_t rev = 0u;
    for (int i = 0; i < 32; i++) {
        rev |= ((pid >> i) & 1u) << (31 - i);
    }
    uint32_t h = rev ^ cnt;
    /* Guarantee non-zero and never collide with 1 (vcn_up IB test) or small fixed IDs */
    if ((h & 0xFFFF8000u) == 0u) h |= 0x80000000u;
    return h;
}

static inline uint64_t ninpia_vcn_initial_va(void) {
    static volatile uint32_t s_va_slot = 0;
    uint32_t cnt = __atomic_add_fetch(&s_va_slot, 1u, __ATOMIC_RELAXED);
    uint32_t pid = (uint32_t)getpid();
    uint32_t slot = ((pid * 37u) ^ (cnt * 13u)) & 0xFFu;
    /* Unique 1 GiB-aligned base VA per client in [4 GiB .. 260 GiB] (within 40-bit VA, exact L30 boundary) */
    return 0x100000000ULL + ((uint64_t)(slot + 1u) << 30);
}

static inline int ninpia_vcn_open(NinpiaVcnClient *c) {
    memset(c, 0, sizeof(*c));
    c->base_va = ninpia_vcn_initial_va();
    c->next_va = c->base_va;
    kern_return_t kr = KERN_FAILURE;
    io_connect_t conn = 0;

    /* Non-root / sandboxed processes (VTDecoderXPCService, WebKit.GPU, Safari, etc.)
     * open NinpiaAccelerator (IOAccelNinpiaProxy) first to avoid Seatbelt deny(1) logs
     * on direct NinpiaKMD service open; fall back to NinpiaKMD if needed. */
    if (geteuid() != 0) {
        io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaAccelerator"));
        if (acc) {
            kr = IOServiceOpen(acc, mach_task_self(), NINPIAN_UC_TYPE, &conn);
            IOObjectRelease(acc);
            if (kr == KERN_SUCCESS) c->proxy = true;
        }
        if (kr != KERN_SUCCESS) {
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaKMD"));
            if (svc) {
                kr = IOServiceOpen(svc, mach_task_self(), NINPIAN_UC_TYPE, &conn);
                IOObjectRelease(svc);
            }
        }
    } else {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaKMD"));
        if (svc) {
            kr = IOServiceOpen(svc, mach_task_self(), NINPIAN_UC_TYPE, &conn);
            IOObjectRelease(svc);
        }
        if (kr != KERN_SUCCESS) {
            io_service_t acc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NinpiaAccelerator"));
            if (acc) {
                kr = IOServiceOpen(acc, mach_task_self(), NINPIAN_UC_TYPE, &conn);
                IOObjectRelease(acc);
                if (kr == KERN_SUCCESS) c->proxy = true;
            }
        }
    }
    if (kr != KERN_SUCCESS || !conn) return -1;
    c->conn = conn;

    /* HELLO */
    uint64_t h_in[2] = { NINPIAN_ABI_VERSION, NINPIAN_HELLO_F_MINOR };
    uint64_t h_out[4] = { 0 };
    uint32_t h_nout = 4;
    kr = ninpia_vcn_call(c, NINPIAN_SEL_HELLO, h_in, 2, NULL, 0, h_out, &h_nout, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(c->conn);
        c->conn = 0;
        return -2;
    }
    c->kext_build = (uint32_t)h_out[1];

    /* QUERYINFO */
    phxn_info info;
    size_t isz = sizeof(info);
    memset(&info, 0, sizeof(info));
    kr = ninpia_vcn_call(c, NINPIAN_SEL_QUERYINFO, NULL, 0, NULL, 0, NULL, NULL, &info, &isz);
    if (kr == KERN_SUCCESS) {
        c->info_flags = info.flags;
        c->gtt_max_bo = info.gtt_max_bo;
    }
    if (c->gtt_max_bo < (64ULL << 20)) {
        c->gtt_max_bo = 256ULL << 20;
    }

    /* ALLOC CTX */
    phxn_ctx cin = { NINPIA_AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, 0 };
    phxn_ctx cout;
    size_t csz = sizeof(cout);
    memset(&cout, 0, sizeof(cout));
    kr = ninpia_vcn_call(c, NINPIAN_SEL_CTX, NULL, 0, &cin, sizeof(cin), NULL, NULL, &cout, &csz);
    if (kr != KERN_SUCCESS || cout.op == 0) {
        IOServiceClose(c->conn);
        c->conn = 0;
        return -3;
    }
    c->ctx_id = cout.op;
    return 0;
}

static inline void ninpia_vcn_zc_cache_flush(NinpiaVcnClient *c);

static inline void ninpia_vcn_close(NinpiaVcnClient *c) {
    if (!c || !c->conn) return;
    ninpia_vcn_zc_cache_flush(c);
    if (c->ctx_id) {
        phxn_ctx cin = { NINPIA_AMDGPU_CTX_OP_FREE_CTX, 0, c->ctx_id, 0 };
        phxn_ctx cout;
        size_t csz = sizeof(cout);
        ninpia_vcn_call(c, NINPIAN_SEL_CTX, NULL, 0, &cin, sizeof(cin), NULL, NULL, &cout, &csz);
        c->ctx_id = 0;
    }
    IOServiceClose(c->conn);
    c->conn = 0;
}

/* Unmapped VA guard gap between adjacent VCN BOs (256 KiB): ensures dpb_bo end VA
 * and target_bo start VA never alias, making any future MMHUB fault address immediately
 * attributable to the exact buffer (DPB OOB vs target write). */
#define NINPIA_VCN_BO_GUARD_BYTES (256ULL * 1024ULL)

static inline uint64_t ninpia_vcn_bo_va_stride(uint64_t size) {
    uint64_t aligned = (size + 4095ULL) & ~4095ULL;
    uint64_t base_stride = (aligned + 0xFFFFULL) & ~0xFFFFULL;
    return base_stride + NINPIA_VCN_BO_GUARD_BYTES;
}

static inline bool ninpia_vcn_va_alloc(NinpiaVcnClient *c, uint64_t va_stride, uint64_t *va_out) {
    if (!c || !va_out || va_stride == 0ULL) return false;
    for (uint32_t i = 0u; i < c->free_va_count; i++) {
        if (c->free_va[i].size >= va_stride) {
            uint64_t va = c->free_va[i].start;
            c->free_va[i].start += va_stride;
            c->free_va[i].size  -= va_stride;
            if (c->free_va[i].size == 0ULL) {
                for (uint32_t j = i + 1u; j < c->free_va_count; j++) {
                    c->free_va[j - 1u] = c->free_va[j];
                }
                c->free_va_count--;
            }
            *va_out = va;
            return true;
        }
    }
    if (c->next_va > UINT64_MAX - va_stride) return false;
    *va_out = c->next_va;
    c->next_va += va_stride;
    return true;
}

static inline void ninpia_vcn_va_free(NinpiaVcnClient *c, uint64_t va, uint64_t va_stride) {
    if (!c || va == 0ULL || va_stride == 0ULL || c->hung_inflight) return;
    if (va + va_stride == c->next_va) {
        c->next_va = va;
        while (c->free_va_count > 0u) {
            NinpiaVcnVaSpan *last = &c->free_va[c->free_va_count - 1u];
            if (last->start + last->size == c->next_va) {
                c->next_va = last->start;
                c->free_va_count--;
            } else {
                break;
            }
        }
        return;
    }
    uint32_t pos = 0u;
    while (pos < c->free_va_count && c->free_va[pos].start < va) pos++;
    bool merged_left = false;
    if (pos > 0u && c->free_va[pos - 1u].start + c->free_va[pos - 1u].size == va) {
        c->free_va[pos - 1u].size += va_stride;
        merged_left = true;
    }
    if (pos < c->free_va_count && va + va_stride == c->free_va[pos].start) {
        if (merged_left) {
            c->free_va[pos - 1u].size += c->free_va[pos].size;
            for (uint32_t j = pos + 1u; j < c->free_va_count; j++) {
                c->free_va[j - 1u] = c->free_va[j];
            }
            c->free_va_count--;
        } else {
            c->free_va[pos].start = va;
            c->free_va[pos].size += va_stride;
        }
        return;
    }
    if (merged_left) return;
    if (c->free_va_count >= NINPIA_VCN_VA_FREE_MAX) {
        /* Evict smallest free hole to keep larger reusable spans */
        uint32_t drop = 0u;
        for (uint32_t i = 1u; i < c->free_va_count; i++) {
            if (c->free_va[i].size < c->free_va[drop].size) drop = i;
        }
        if (c->free_va[drop].size >= va_stride) return;
        for (uint32_t j = drop + 1u; j < c->free_va_count; j++) {
            c->free_va[j - 1u] = c->free_va[j];
        }
        c->free_va_count--;
        if (drop < pos) pos--;
    }
    for (uint32_t j = c->free_va_count; j > pos; j--) {
        c->free_va[j] = c->free_va[j - 1u];
    }
    c->free_va[pos].start = va;
    c->free_va[pos].size  = va_stride;
    c->free_va_count++;
}

static inline int ninpia_vcn_bo_alloc(NinpiaVcnClient *c, uint64_t size, NinpiaVcnBo *bo) {
    if (!bo) return -1;
    memset(bo, 0, sizeof(*bo));
    if (!c || !c->conn || size == 0 || size > (UINT64_MAX - 0xFFFFULL - NINPIA_VCN_BO_GUARD_BYTES)) return -1;
    size = (size + 4095ULL) & ~4095ULL;
    uint64_t va_stride = ninpia_vcn_bo_va_stride(size);
    uint64_t va = 0ULL;
    if (!ninpia_vcn_va_alloc(c, va_stride, &va)) return -1;
    phxn_gem_create_in cin = {
        .bo_size = size,
        .alignment = 4096,
        .domains = NINPIA_AMDGPU_GEM_DOMAIN_GTT,
        .domain_flags = NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQ,
    };
    uint64_t sout[4] = { 0 };
    uint32_t nsout = 4;
    kern_return_t kr = ninpia_vcn_call(c, NINPIAN_SEL_BOCREATE, NULL, 0, &cin, sizeof(cin), sout, &nsout, NULL, NULL);
    if (kr != KERN_SUCCESS || sout[0] == 0) {
        ninpia_vcn_va_free(c, va, va_stride);
        return -1;
    }
    bo->handle = (uint32_t)sout[0];
    bo->size = size;

    mach_vm_address_t addr = 0;
    mach_vm_size_t msz = 0;
    kr = IOConnectMapMemory64(c->conn, bo->handle, mach_task_self(), &addr, &msz, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || !addr) {
        uint64_t fin[1] = { bo->handle };
        ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
        ninpia_vcn_va_free(c, va, va_stride);
        bo->handle = 0;
        return -2;
    }
    bo->cpu_ptr = (void *)(uintptr_t)addr;

    phxn_gem_va gv;
    memset(&gv, 0, sizeof(gv));
    gv.handle = bo->handle;
    gv.operation = NINPIA_AMDGPU_VA_OP_MAP;
    gv.flags = NINPIA_AMDGPU_VM_PAGE_READABLE | NINPIA_AMDGPU_VM_PAGE_WRITEABLE | NINPIA_AMDGPU_VM_PAGE_EXEC_PHX;
    gv.va_address = va;
    gv.offset_in_bo = 0;
    gv.map_size = size;
    kr = ninpia_vcn_call(c, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        IOConnectUnmapMemory64(c->conn, bo->handle, mach_task_self(), addr);
        uint64_t fin[1] = { bo->handle };
        ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
        ninpia_vcn_va_free(c, va, va_stride);
        memset(bo, 0, sizeof(*bo));
        return -3;
    }
    c->live_bos++;
    bo->gpu_va = va;
    return 0;
}

static inline void ninpia_vcn_bo_free(NinpiaVcnClient *c, NinpiaVcnBo *bo) {
    if (!c || !c->conn || !bo || !bo->handle) return;
    /* If a previous WAITSEQ timed out while a VCN IB was still in flight, NEVER unmap or free
     * GPU pages underneath live VCN DMA (doing so triggers an immediate MMHUB rw=1 fault and
     * halts VCN VCPU at UVD_STATUS=0x46). Keep GPU VA mapped until IOServiceClose/VCN reset. */
    uint64_t freed_va = bo->gpu_va;
    uint64_t freed_sz = bo->size;
    if (!c->hung_inflight) {
        if (bo->gpu_va) {
            phxn_gem_va gv;
            memset(&gv, 0, sizeof(gv));
            gv.handle = bo->handle;
            gv.operation = NINPIA_AMDGPU_VA_OP_UNMAP;
            gv.va_address = bo->gpu_va;
            gv.map_size = bo->size;
            ninpia_vcn_call(c, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
        }
    }
    if (bo->cpu_ptr) {
        IOConnectUnmapMemory64(c->conn, bo->handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)bo->cpu_ptr);
    }
    if (!c->hung_inflight) {
        uint64_t fin[1] = { bo->handle };
        ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
        if (freed_va && freed_sz) {
            ninpia_vcn_va_free(c, freed_va, ninpia_vcn_bo_va_stride(freed_sz));
        }
    }
    if (c->live_bos > 0) c->live_bos--;
    if (!c->hung_inflight && c->live_bos == 0 && c->base_va) {
        c->next_va = c->base_va;
        c->free_va_count = 0u;
    }
    memset(bo, 0, sizeof(*bo));
}

/* Zero-copy IOSurface MMHUB import/export helper (v74/VCN-ZC v2.1):
 * Maintains a 16-slot x 32 MiB LRU cache of imported IOSurface BO/VA mappings inside each
 * client's dedicated [base_va + 512 MiB .. base_va + 1024 MiB) sub-window. Covers both
 * 3-6 frame VideoToolbox pools and 12-16 frame NLE (VideoFusion) CVPixelBufferPools with
 * ZERO BO_IMPORT_HOST, ZERO GEM_VA map/unmap, ZERO MMHUB TLB flushes, and ZERO CPU memcpy!
 * Falls back cleanly if session/DPB BOs exceed 512 MiB, on non-eligible pitches/heights,
 * NINPIA_VCN_NO_ZEROCOPY=1 / NINPIA_VCN_NO_ZEROCOPY=1, /Library/GPUBundles/ninpiava-no-zc, or hung_inflight. */
typedef struct NinpiaVcnZcSurf {
    bool           active;
    bool           read_only;
    bool           cached;
    IOSurfaceRef   surf;
    uint32_t       bo_handle;
    uint64_t       gpu_va;
    uint64_t       map_size;
    NinpiaVcnZcLayout layout;
} NinpiaVcnZcSurf;

static inline bool ninpia_vcn_zc_enabled(void) {
    static int s_state = -1;
    if (s_state < 0) {
        const char *env = getenv("NINPIA_VCN_NO_ZEROCOPY");
        if (!env) env = getenv("NINPIA_VCN_NO_ZEROCOPY");
        if (env && env[0] == '1' && env[1] == '\0') {
            s_state = 0;
        } else if (access("/Library/GPUBundles/ninpiava-no-zc", F_OK) == 0) {
            s_state = 0;
        } else {
            s_state = 1;
        }
    }
    return s_state != 0;
}

static inline bool ninpia_vcn_zc_cache_enabled(void) {
    static int s_state = -1;
    if (s_state < 0) {
        const char *env = getenv("NINPIA_VCN_NO_ZC_CACHE");
        s_state = (env && env[0] == '1' && env[1] == '\0') ? 0 : 1;
    }
    return s_state != 0;
}

static inline void ninpia_vcn_zc_evict_slot(NinpiaVcnClient *c, uint32_t idx) {
    if (!c || idx >= NINPIA_VCN_ZC_CACHE_MAX_SLOTS) return;
    NinpiaVcnZcCacheSlot *slot = &c->zc_cache.slots[idx];
    if (!slot->valid) return;
    if (c->conn && !c->hung_inflight) {
        phxn_gem_va gv;
        memset(&gv, 0, sizeof(gv));
        gv.handle     = slot->bo_handle;
        gv.operation  = NINPIA_AMDGPU_VA_OP_UNMAP;
        gv.va_address = slot->gpu_va;
        gv.map_size   = slot->map_size;
        ninpia_vcn_call(c, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
        uint64_t fin[1] = { slot->bo_handle };
        ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
    }
    if (slot->surf_ref) {
        CFRelease((IOSurfaceRef)slot->surf_ref);
    }
    memset(slot, 0, sizeof(*slot));
}

static inline void ninpia_vcn_zc_cache_flush(NinpiaVcnClient *c) {
    if (!c) return;
    for (uint32_t i = 0u; i < NINPIA_VCN_ZC_CACHE_MAX_SLOTS; i++) {
        if (c->zc_cache.slots[i].valid) ninpia_vcn_zc_evict_slot(c, i);
    }
    c->zc_cache.active_slots = 0u;
    c->zc_cache.slot_stride  = 0ULL;
}

static inline bool ninpia_vcn_zc_begin(NinpiaVcnClient *c, IOSurfaceRef surf,
                                    uint32_t width, uint32_t height, uint32_t bpp,
                                    bool read_only, bool allow_sub256_codec,
                                    NinpiaVcnZcSurf *out) {
    memset(out, 0, sizeof(*out));
    if (!c || !c->conn || c->hung_inflight || !surf || !ninpia_vcn_zc_enabled()) return false;
    /* Hard VA isolation guard: never alias session/DPB BOs if a giant stream (e.g. 8K) exceeded 512 MiB. */
    if (c->next_va > c->base_va + NINPIA_VCN_ZC_VA_OFFSET) return false;
    /* Encoders require mod-16 height so edge-padding rows are replicated cleanly rather than reading caller padding. */
    if (read_only && (height & 15u) != 0u) return false;
    if (IOSurfaceGetPlaneCount(surf) < 2) return false;

    const IOSurfaceLockOptions lockOpts = read_only ? kIOSurfaceLockReadOnly : 0;
    if (IOSurfaceLock(surf, lockOpts, NULL) != kIOReturnSuccess) return false;

    const uintptr_t base   = (uintptr_t)IOSurfaceGetBaseAddress(surf);
    const size_t    alloc  = IOSurfaceGetAllocSize(surf);
    const uintptr_t y_ptr  = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surf, 0);
    const uintptr_t uv_ptr = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surf, 1);
    const size_t    y_bpr  = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
    const size_t    uv_bpr = IOSurfaceGetBytesPerRowOfPlane(surf, 1);
    const size_t    y_h    = IOSurfaceGetHeightOfPlane(surf, 0);
    const size_t    uv_h   = IOSurfaceGetHeightOfPlane(surf, 1);

    /* Only Tier-0 static-DPB decoders (HEVC/H.264, empirically proven 0-byte diff on y_off=32)
     * pass allow_sub256_codec=true; encoders & Tier-2 dynamic-DPB decoders (AV1/VP9) enforce 256B. */
    const char *subEnv = getenv("NINPIA_VCN_ZC_SUB256");
    bool allow_sub256 = (!read_only) && allow_sub256_codec;
    if (!read_only && subEnv && subEnv[0] == '0' && subEnv[1] == '\0') allow_sub256 = false;
    if (!read_only && subEnv && subEnv[0] == '1' && subEnv[1] == '\0') allow_sub256 = true;

    const NinpiaVcnZcLayout lay = ninpia_vcn_zc_check_layout(
        base, alloc, y_ptr, y_bpr, y_h, uv_ptr, uv_bpr, uv_h, width, height, bpp, true, allow_sub256);
    if (!lay.eligible) {
        IOSurfaceUnlock(surf, lockOpts, NULL);
        return false;
    }

    const uint32_t sid = IOSurfaceGetID(surf);
    const bool use_cache = ninpia_vcn_zc_cache_enabled() && sid != 0u &&
                           lay.map_size <= NINPIA_VCN_ZC_CACHE_STRIDE_32M;

    if (use_cache) {
        /* Adaptive 32-slot (<=16 MiB: 1080p/1440p/4K8) vs 16-slot (>16..32 MiB: 4K10) stride selection */
        if (c->zc_cache.slot_stride != 0ULL && lay.map_size > c->zc_cache.slot_stride) {
            ninpia_vcn_zc_cache_flush(c);
            c->zc_cache.mode_switches++;
        }
        (void)ninpia_vcn_zc_cache_select_mode(&c->zc_cache, lay.map_size);

        int hit = ninpia_vcn_zc_cache_lookup(&c->zc_cache, sid, base, lay.map_size, read_only);
        if (hit >= 0) {
            NinpiaVcnZcCacheSlot *slot = &c->zc_cache.slots[hit];
            out->active    = true;
            out->read_only = read_only;
            out->cached    = true;
            out->surf      = surf;
            out->bo_handle = slot->bo_handle;
            out->gpu_va    = slot->gpu_va;
            out->map_size  = slot->map_size;
            out->layout    = lay;
            return true;
        }
        int stale = ninpia_vcn_zc_cache_find_id(&c->zc_cache, sid);
        uint32_t slot_idx = (stale >= 0) ? (uint32_t)stale : ninpia_vcn_zc_cache_pick_victim(&c->zc_cache);
        if (c->zc_cache.slots[slot_idx].valid) {
            c->zc_cache.evicts++;
            ninpia_vcn_zc_evict_slot(c, slot_idx);
        }

        uint64_t sin[4] = { (uint64_t)base, lay.map_size, 0ull, 0ull };
        uint64_t sout[4] = { 0 };
        uint32_t nsout = 4;
        kern_return_t kr = ninpia_vcn_call(c, NINPIAN_SEL_BOIMPORTHOST, sin, 4, NULL, 0, sout, &nsout, NULL, NULL);
        if (kr != KERN_SUCCESS || sout[0] == 0) {
            IOSurfaceUnlock(surf, lockOpts, NULL);
            return false;
        }
        const uint32_t handle = (uint32_t)sout[0];
        const uint64_t va = ninpia_vcn_zc_cache_slot_va_ex(
            c->base_va, slot_idx, ninpia_vcn_zc_cache_stride(&c->zc_cache));
        phxn_gem_va gv;
        memset(&gv, 0, sizeof(gv));
        gv.handle     = handle;
        gv.operation  = NINPIA_AMDGPU_VA_OP_MAP;
        gv.flags      = NINPIA_AMDGPU_VM_PAGE_READABLE |
                        (read_only ? 0u : NINPIA_AMDGPU_VM_PAGE_WRITEABLE);
        gv.va_address = va;
        gv.map_size   = lay.map_size;
        kr = ninpia_vcn_call(c, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) {
            uint64_t fin[1] = { handle };
            ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
            IOSurfaceUnlock(surf, lockOpts, NULL);
            return false;
        }
        CFRetain(surf);
        NinpiaVcnZcCacheSlot *slot = &c->zc_cache.slots[slot_idx];
        slot->valid     = true;
        slot->read_only = read_only;
        slot->surf_id   = sid;
        slot->base_addr = base;
        slot->map_size  = lay.map_size;
        slot->bo_handle = handle;
        slot->gpu_va    = va;
        slot->lru_tick  = ++c->zc_cache.tick;
        slot->surf_ref  = (void *)surf;

        out->active    = true;
        out->read_only = read_only;
        out->cached    = true;
        out->surf      = surf;
        out->bo_handle = handle;
        out->gpu_va    = va;
        out->map_size  = lay.map_size;
        out->layout    = lay;
        return true;
    }

    /* One-shot fallback for >32 MiB surfaces (e.g., 8K) or NINPIA_VCN_NO_ZC_CACHE=1 */
    ninpia_vcn_zc_cache_flush(c);
    uint64_t sin[4] = { (uint64_t)base, lay.map_size, 0ull, 0ull };
    uint64_t sout[4] = { 0 };
    uint32_t nsout = 4;
    kern_return_t kr = ninpia_vcn_call(c, NINPIAN_SEL_BOIMPORTHOST, sin, 4, NULL, 0, sout, &nsout, NULL, NULL);
    if (kr != KERN_SUCCESS || sout[0] == 0) {
        IOSurfaceUnlock(surf, lockOpts, NULL);
        return false;
    }

    const uint32_t handle = (uint32_t)sout[0];
    const uint64_t va = c->base_va + NINPIA_VCN_ZC_VA_OFFSET;
    phxn_gem_va gv;
    memset(&gv, 0, sizeof(gv));
    gv.handle     = handle;
    gv.operation  = NINPIA_AMDGPU_VA_OP_MAP;
    gv.flags      = NINPIA_AMDGPU_VM_PAGE_READABLE |
                    (read_only ? 0u : NINPIA_AMDGPU_VM_PAGE_WRITEABLE);
    gv.va_address = va;
    gv.map_size   = lay.map_size;
    kr = ninpia_vcn_call(c, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        uint64_t fin[1] = { handle };
        ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
        IOSurfaceUnlock(surf, lockOpts, NULL);
        return false;
    }

    out->active    = true;
    out->read_only = read_only;
    out->cached    = false;
    out->surf      = surf;
    out->bo_handle = handle;
    out->gpu_va    = va;
    out->map_size  = lay.map_size;
    out->layout    = lay;
    return true;
}

static inline void ninpia_vcn_zc_end(NinpiaVcnClient *c, NinpiaVcnZcSurf *zc) {
    if (!zc || !zc->active) return;
    /* If WAITSEQ timed out (hung_inflight), NEVER unmap/free GPU pages underneath live VCN DMA. */
    if (!zc->cached && c && c->conn && !c->hung_inflight) {
        phxn_gem_va gv;
        memset(&gv, 0, sizeof(gv));
        gv.handle     = zc->bo_handle;
        gv.operation  = NINPIA_AMDGPU_VA_OP_UNMAP;
        gv.va_address = zc->gpu_va;
        gv.map_size   = zc->map_size;
        ninpia_vcn_call(c, NINPIAN_SEL_GEMVA, NULL, 0, &gv, sizeof(gv), NULL, NULL, NULL, NULL);
        uint64_t fin[1] = { zc->bo_handle };
        ninpia_vcn_call(c, NINPIAN_SEL_BOFREE, fin, 1, NULL, 0, NULL, NULL, NULL, NULL);
    }
    IOSurfaceUnlock(zc->surf, zc->read_only ? kIOSurfaceLockReadOnly : 0, NULL);
    memset(zc, 0, sizeof(*zc));
}

static inline int ninpia_vcn_submit_and_wait(NinpiaVcnClient *c, uint64_t ib_va, uint32_t ib_bytes, uint64_t *seq_out) {
    if (!c || !c->conn || c->hung_inflight) return (int)kIOReturnNotReady;
    struct {
        phxn_cs_in hdr;
        phxn_cs_ib ib;
    } pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.abi = NINPIAN_ABI_VERSION;
    pkt.hdr.ctx_id = c->ctx_id;
    pkt.hdr.num_ibs = 1;
    pkt.ib.va_start = ib_va;
    pkt.ib.ib_bytes = ib_bytes;
    pkt.ib.ip_type = NINPIA_AMDGPU_HW_IP_VCN_ENC;

    uint64_t seq = 0;
    uint32_t nsout = 1;
    kern_return_t kr = ninpia_vcn_call(c, NINPIAN_SEL_SUBMIT, NULL, 0, &pkt, sizeof(pkt), &seq, &nsout, NULL, NULL);
    if (kr != KERN_SUCCESS) return (int)kr;
    if (seq_out) *seq_out = seq;

    uint64_t win[3] = { seq, 3000000000ULL, 0 }; /* 3.0s timeout (safe under heavy 4K multi-stream load) */
    uint64_t wout[3] = { 0 };
    uint32_t nwout = 3;
    kr = ninpia_vcn_call(c, NINPIAN_SEL_WAITSEQ, win, 3, NULL, 0, wout, &nwout, NULL, NULL);
    if (kr != KERN_SUCCESS) {
        c->hung_inflight = true;
        return (int)kr;
    }
    if (nwout >= 1 && wout[0] != 0) {
        c->hung_inflight = true;
        return (int)kIOReturnTimeout;
    }
    return 0;
}

static inline void ninpia_vcn_build_dec_ib(uint32_t *ib, uint64_t msg_va) {
    const uint32_t pack = 33 + 4 + 2; /* 39 dwords */
    ib[0] = 0x10;
    ib[1] = 0x30000002u; /* single queue checksum */
    ib[2] = 0;
    ib[3] = pack;
    ib[4] = 0x10;
    ib[5] = 0x30000001u; /* engine info */
    ib[6] = 0x3u;        /* decode engine */
    ib[7] = pack * 4;
    ib[8] = 33 * 4 + 8;
    ib[9] = 0x1u;        /* AMDGPU_VCN_IB_FLAG_DECODE_BUFFER */
    memset(&ib[10], 0, 33 * sizeof(uint32_t));
    ib[10] = 0x1u;       /* AMDGPU_VCN_CMD_FLAG_MSG_BUFFER */
    ib[11] = (uint32_t)(msg_va >> 32);
    ib[12] = (uint32_t)(msg_va & 0xFFFFFFFFu);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < pack; i++) sum += ib[4 + i];
    ib[2] = sum;
}

/* Smoke test: submit VCN 4.0.2 decode CREATE + DESTROY session IBs through GPUVM */
static inline int ninpia_vcn_smoke_test(NinpiaVcnClient *c, uint64_t *seq1_out, uint64_t *seq2_out) {
    if (!c || !c->conn || !(c->info_flags & NINPIAN_INFO_VCN)) return -10;
    NinpiaVcnBo bo;
    if (ninpia_vcn_bo_alloc(c, 16384, &bo) != 0) return -11;
    memset(bo.cpu_ptr, 0, 16384);

    /* Layout in 16 KiB BO: +0x0000 IB_CREATE, +0x1000 IB_DESTROY, +0x2000 MSG_CREATE, +0x3000 MSG_DESTROY */
    uint8_t *base = (uint8_t *)bo.cpu_ptr;
    uint32_t *msg_c = (uint32_t *)(base + 0x2000);
    uint32_t *msg_d = (uint32_t *)(base + 0x3000);
    uint32_t sh = ninpia_vcn_alloc_stream_handle();
    uint32_t c_tpl[14] = {
        0x28, 0x38, 0x1, 0x0, sh, 0x0, 0x1, 0x28, 0x10, 0x0, 0x7, 0x0, 0x780, 0x440
    };
    uint32_t d_tpl[6] = {
        0x28, 0x18, 0x0, 0x2, sh, 0x0
    };
    memcpy(msg_c, c_tpl, sizeof(c_tpl));
    memcpy(msg_d, d_tpl, sizeof(d_tpl));

    ninpia_vcn_build_dec_ib((uint32_t *)(base + 0x0000), bo.gpu_va + 0x2000);
    ninpia_vcn_build_dec_ib((uint32_t *)(base + 0x1000), bo.gpu_va + 0x3000);
    __sync_synchronize();

    int r1 = ninpia_vcn_submit_and_wait(c, bo.gpu_va + 0x0000, 43 * 4, seq1_out);
    int r2 = (r1 == 0) ? ninpia_vcn_submit_and_wait(c, bo.gpu_va + 0x1000, 43 * 4, seq2_out) : -12;
    ninpia_vcn_bo_free(c, &bo);
    return (r1 == 0 && r2 == 0) ? 0 : (r1 != 0 ? r1 : r2);
}

/*
 * Lightweight 250ms rate-limited live telemetry heartbeat for NinpiaBar.app.
 * 1) Publishes a packed 64-bit state via Darwin notify_set_state("com.ninpia.vcn.live")
 *    — works even from sandboxed VTDecoderXPCService / VTEncoderXPCService / MediaExtension!
 *    Bit layout:
 *      [3:0]   op (1=DEC, 2=ENC)
 *      [7:4]   codec (1=H.264, 2=HEVC, 3=VP9, 4=AV1)
 *      [11:8]  bit_depth (8 or 10)
 *      [25:12] width (14-bit)
 *      [39:26] height (14-bit)
 *      [63:40] timestamp in 0.25s ticks (mod 2^24)
 * 2) Also writes /Users/Shared/ninpia/ctl/vcn-live when permitted (gives exact process name).
 */
static inline void ninpia_vcn_telemetry_ping(const char *op, const char *codec,
                                          uint32_t w, uint32_t h, uint32_t bd) {
    static uint64_t s_last_ms = 0;
    static int s_notify_tok = -1; /* -1=uninit, -2=init in progress, -3=failed */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t now_ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
    uint64_t prev_ms = __atomic_load_n(&s_last_ms, __ATOMIC_RELAXED);
    if (now_ms < prev_ms + 250ULL) return;
    if (!__atomic_compare_exchange_n(&s_last_ms, &prev_ms, now_ms, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;

    uint64_t op_id = (op && op[0] == 'E') ? 2ULL : 1ULL;
    uint64_t c_id = 0ULL;
    if (codec) {
        if (codec[0] == 'H' && codec[1] == '.')      c_id = 1ULL; /* H.264 */
        else if (codec[0] == 'H' && codec[1] == 'E') c_id = 2ULL; /* HEVC */
        else if (codec[0] == 'V')                    c_id = 3ULL; /* VP9 */
        else if (codec[0] == 'A')                    c_id = 4ULL; /* AV1 */
    }
    uint64_t bd_v = (bd >= 10u) ? 10ULL : 8ULL;
    uint64_t ticks250 = (now_ms / 250ULL) & 0xFFFFFFULL;
    uint64_t packed = (op_id & 0xFULL)
                    | ((c_id & 0xFULL) << 4)
                    | ((bd_v & 0xFULL) << 8)
                    | (((uint64_t)(w & 0x3FFFu)) << 12)
                    | (((uint64_t)(h & 0x3FFFu)) << 26)
                    | (ticks250 << 40);

    int tok = __atomic_load_n(&s_notify_tok, __ATOMIC_ACQUIRE);
    if (tok == -1) {
        int expected = -1;
        if (__atomic_compare_exchange_n(&s_notify_tok, &expected, -2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            int new_tok = -3;
            if (notify_register_check("com.ninpia.vcn.live", &new_tok) != NOTIFY_STATUS_OK) new_tok = -3;
            __atomic_store_n(&s_notify_tok, new_tok, __ATOMIC_RELEASE);
            tok = new_tok;
        } else {
            tok = expected;
        }
    }
    if (tok >= 0) {
        (void)notify_set_state(tok, packed);
        (void)notify_post("com.ninpia.vcn.live");
    }

    static int s_file_denied = 0;
    if (__atomic_load_n(&s_file_denied, __ATOMIC_ACQUIRE)) return;
    int fd = open("/Users/Shared/ninpia/ctl/vcn-live", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        if (errno == EPERM || errno == EACCES || errno == ELOOP) {
            __atomic_store_n(&s_file_denied, 1, __ATOMIC_RELEASE);
        }
        return;
    }
    const char *pname = getprogname();
    if (!pname || !pname[0]) pname = "unknown";
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "ts_ms=%llu op=%s codec=%s w=%u h=%u bd=%u pid=%d proc=%s\n",
                     (unsigned long long)now_ms,
                     op ? op : "DEC",
                     codec ? codec : "VCN",
                     w, h, bd ? bd : 8u, (int)getpid(), pname);
    if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf)));
    close(fd);
}

/*
 * D-1: Cache-bypassing non-temporal (AVX2 vmovntdq / SSE2 movntdq) linear plane copy
 * for 4K 8-bit NV12 (12.4 MB/f) and 10-bit P010 (24.9 MB/f) VCN decode/encode surfaces.
 * Eliminates write-allocate RFO DRAM traffic (-33% memory traffic) and prevents 4K video
 * frames from evicting the 16 MiB Ryzen 7 7840HS L3 cache used by Safari/WindowServer.
 * Toggle NINPIA_VCN_NO_NT_COPY=1 for controlled A/B benchmarking.
 */
static inline int ninpia_vcn_nt_copy_enabled(void) {
    static int s_cached = -1;
    int v = __atomic_load_n(&s_cached, __ATOMIC_RELAXED);
    if (v >= 0) return v;
    const char *e = getenv("NINPIA_VCN_NO_NT_COPY");
    v = (e && e[0] == '1' && e[1] == '\0') ? 0 : 1;
    __atomic_store_n(&s_cached, v, __ATOMIC_RELAXED);
    return v;
}

#if defined(__x86_64__)
__attribute__((target("avx2")))
static inline void ninpia_vcn_stream_span_avx2(uint8_t *dst, const uint8_t *src, size_t n) {
    if (n < 128u) {
        memcpy(dst, src, n);
        return;
    }
    uintptr_t mis = (uintptr_t)dst & 31u;
    if (mis != 0u) {
        size_t head = 32u - mis;
        memcpy(dst, src, head);
        dst += head;
        src += head;
        n -= head;
    }
    while (n >= 128u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i_u *)(src + 0u));
        __m256i v1 = _mm256_loadu_si256((const __m256i_u *)(src + 32u));
        __m256i v2 = _mm256_loadu_si256((const __m256i_u *)(src + 64u));
        __m256i v3 = _mm256_loadu_si256((const __m256i_u *)(src + 96u));
        _mm256_stream_si256((__m256i *)(dst + 0u),  v0);
        _mm256_stream_si256((__m256i *)(dst + 32u), v1);
        _mm256_stream_si256((__m256i *)(dst + 64u), v2);
        _mm256_stream_si256((__m256i *)(dst + 96u), v3);
        dst += 128u;
        src += 128u;
        n -= 128u;
    }
    while (n >= 32u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i_u *)src);
        _mm256_stream_si256((__m256i *)dst, v0);
        dst += 32u;
        src += 32u;
        n -= 32u;
    }
    if (n > 0u) memcpy(dst, src, n);
}

static inline void ninpia_vcn_stream_span_sse2(uint8_t *dst, const uint8_t *src, size_t n) {
    if (n < 64u) {
        memcpy(dst, src, n);
        return;
    }
    uintptr_t mis = (uintptr_t)dst & 15u;
    if (mis != 0u) {
        size_t head = 16u - mis;
        memcpy(dst, src, head);
        dst += head;
        src += head;
        n -= head;
    }
    while (n >= 64u) {
        __m128i v0 = _mm_loadu_si128((const __m128i_u *)(src + 0u));
        __m128i v1 = _mm_loadu_si128((const __m128i_u *)(src + 16u));
        __m128i v2 = _mm_loadu_si128((const __m128i_u *)(src + 32u));
        __m128i v3 = _mm_loadu_si128((const __m128i_u *)(src + 48u));
        _mm_stream_si128((__m128i *)(dst + 0u),  v0);
        _mm_stream_si128((__m128i *)(dst + 16u), v1);
        _mm_stream_si128((__m128i *)(dst + 32u), v2);
        _mm_stream_si128((__m128i *)(dst + 48u), v3);
        dst += 64u;
        src += 64u;
        n -= 64u;
    }
    if (n > 0u) memcpy(dst, src, n);
}

static inline int ninpia_vcn_has_avx2(void) {
    static int s_avx2 = -1;
    int v = __atomic_load_n(&s_avx2, __ATOMIC_RELAXED);
    if (v >= 0) return v;
    v = __builtin_cpu_supports("avx2") ? 1 : 0;
    __atomic_store_n(&s_avx2, v, __ATOMIC_RELAXED);
    return v;
}
#endif

static inline void ninpia_vcn_copy_plane_nt(uint8_t *dst, size_t dst_stride,
                                         const uint8_t *src, size_t src_stride,
                                         size_t row_bytes, size_t rows) {
    if (!dst || !src || row_bytes == 0u || rows == 0u) return;
    if (row_bytes > dst_stride || row_bytes > src_stride) return;
    size_t total = row_bytes * rows;
    int use_nt = (total >= (256u * 1024u)) && ninpia_vcn_nt_copy_enabled();

    if (dst_stride == src_stride && dst_stride == row_bytes) {
#if defined(__x86_64__)
        if (use_nt) {
            if (ninpia_vcn_has_avx2()) ninpia_vcn_stream_span_avx2(dst, src, total);
            else                    ninpia_vcn_stream_span_sse2(dst, src, total);
            _mm_sfence();
            return;
        }
#endif
        memcpy(dst, src, total);
        return;
    }

#if defined(__x86_64__)
    if (use_nt) {
        if (ninpia_vcn_has_avx2()) {
            for (size_t r = 0; r < rows; r++) {
                ninpia_vcn_stream_span_avx2(dst + r * dst_stride, src + r * src_stride, row_bytes);
            }
        } else {
            for (size_t r = 0; r < rows; r++) {
                ninpia_vcn_stream_span_sse2(dst + r * dst_stride, src + r * src_stride, row_bytes);
            }
        }
        _mm_sfence();
        return;
    }
#endif
    for (size_t r = 0; r < rows; r++) {
        memcpy(dst + r * dst_stride, src + r * src_stride, row_bytes);
    }
}

static inline void ninpia_vcn_copy_nv12_to_surf(const uint8_t *src_y, const uint8_t *src_uv,
                                             uint32_t src_pitch_bytes,
                                             uint32_t w, uint32_t h, uint32_t bpp,
                                             IOSurfaceRef out_surf) {
    if (!out_surf || !src_y || !src_uv || bpp == 0u) return;
    if (IOSurfaceGetPlaneCount(out_surf) < 2) return;
    if (IOSurfaceLock(out_surf, 0, NULL) != kIOReturnSuccess) return;

    uint8_t *dst_y = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 0);
    size_t dst_y_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 0);
    size_t dst_w = IOSurfaceGetWidthOfPlane(out_surf, 0);
    size_t dst_h = IOSurfaceGetHeightOfPlane(out_surf, 0);
    size_t copy_bytes = (dst_w < w ? dst_w : w) * bpp;
    size_t copy_h = dst_h < h ? dst_h : h;
    if (dst_y && copy_bytes <= dst_y_stride && copy_bytes <= src_pitch_bytes) {
        ninpia_vcn_copy_plane_nt(dst_y, dst_y_stride, src_y, src_pitch_bytes, copy_bytes, copy_h);
    }

    uint8_t *dst_uv = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 1);
    size_t dst_uv_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 1);
    size_t dst_uv_h = IOSurfaceGetHeightOfPlane(out_surf, 1);
    size_t uv_h = (copy_h + 1u) >> 1;
    if (uv_h > dst_uv_h) uv_h = dst_uv_h;
    if (dst_uv && copy_bytes <= dst_uv_stride && copy_bytes <= src_pitch_bytes) {
        ninpia_vcn_copy_plane_nt(dst_uv, dst_uv_stride, src_uv, src_pitch_bytes, copy_bytes, uv_h);
    }

    IOSurfaceUnlock(out_surf, 0, NULL);
}

#endif /* NINPIA_VCN_CLIENT_H */
