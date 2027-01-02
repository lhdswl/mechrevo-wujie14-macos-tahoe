/*
 * ninpia_native_abi.h — Self-contained C11 ABI header for NinpiaKMD ('NPGA')
 * user-client communication and AMD Phoenix GPU topology.
 */
#ifndef NINPIA_METAL_NATIVE_ABI_H
#define NINPIA_METAL_NATIVE_ABI_H

#include <stdint.h>

#ifdef __cplusplus
#define NINPIA_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define NINPIA_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* User-client connection and limits */
#define NINPIAN_UC_TYPE       0x4E504741u   /* 'N48N' */
#define NINPIAN_ABI_VERSION   1u
#define NINPIAN_ABI_MINOR     13u
#define NINPIAN_HELLO_F_MINOR (1u << 8)
#define NINPIAN_MAX_IBS       64u
#define NINPIAN_MAX_BOS       4096u         /* handles 1..4095 */
#define NINPIAN_MAX_CTX       64u           /* ids 1..64 */
#define NINPIAN_FENCE_SLOTS   16u
#define NINPIAN_WAIT_CAP_NS   2000000000ull
#define NINPIAN_SEQ_LAST      0xFFFFFFFFFFFFFFFFull
#define NINPIAN_VMID          8u

/* GPUVM canonical 48-bit virtual address helpers */
#define NINPIA_VA_BITS           48u
#define NINPIA_VA_MASK           ((1ull << NINPIA_VA_BITS) - 1ull)
#define NINPIA_VA_CANONICAL_MASK 0xFFFF000000000000ull
#define NINPIA_VA_PAGE_SIZE      4096ull
#define NINPIA_VA_MIN_ALIGN      NINPIA_VA_PAGE_SIZE
#define NINPIA_VA_MAX_ALIGN      (2ull << 20)

static inline uint64_t ninpia_va_canonical(uint64_t va) {
    return (va & (1ull << 47)) ? (va | NINPIA_VA_CANONICAL_MASK) : (va & NINPIA_VA_MASK);
}

static inline int ninpia_va_is_canonical(uint64_t va) {
    uint64_t top = va >> 47;
    return top == 0u || top == 0x1FFFFu;
}

/* N48N external method selectors */
enum {
    NINPIAN_SEL_HELLO         = 0,
    NINPIAN_SEL_QUERYINFO     = 1,
    NINPIAN_SEL_READREGS      = 2,
    NINPIAN_SEL_BOCREATE      = 3,
    NINPIAN_SEL_BOFREE        = 4,
    NINPIAN_SEL_GEMVA         = 5,
    NINPIAN_SEL_CTX           = 6,
    NINPIAN_SEL_SUBMIT        = 7,
    NINPIAN_SEL_WAITSEQ       = 8,
    /* Seatbelt-silent batch VM_MAP/UNMAP/BO_FREE selector (KMD Build 109+, ABI 1.13) */
    NINPIAN_SEL_GEMVA_BATCH   = 14,
    /* Sandbox proxy selector remaps when opened via NinpiaAccelerator (IOAccelerator);
     * avoids WebKit.GPU Seatbelt (with report) audit rule on IOAccel selector 3. */
    NINPIAN_SEL_PROXY_BOCREATE = 15,
    NINPIAN_SEL_PROXY_BOIMPORT = 16,
    NINPIAN_SEL_BOIMPORTHOST  = 9,
    NINPIAN_SEL_SURF_GPU_MARK = 10,
    NINPIAN_SEL_TOPOLOGY      = 11,
};

/* Return status codes for NINPIAN_SEL_SURF_GPU_MARK (out_status):
 *   sid == 0 (probe): 0 = display surf-sync enabled, 1 = disabled.
 *   sid != 0, pending == 1:
 *     0 = marked pending, surface NOT yet confirmed as a display swapchain
 *         (e.g., CGDisplayCreateImage / CGWindowListCreateImage / SCStream /
 *         ToDesk / OBS capture or 1st cold frame; WindowServer MUST wait for
 *         GPU completion before returning).
 *     2 = marked pending AND confirmed display swapchain surface presented on
 *         NinpiaDisplayPipe (safe for WindowServer early Scheduled / async flip). */
#define NINPIA_SURF_MARK_OK                 0u
#define NINPIA_SURF_MARK_DISABLED           1u
#define NINPIA_SURF_MARK_DISPLAY_SWAPCHAIN  2u

/* phxn_info.flags */
#define NINPIAN_INFO_HUNG         (1u << 0)
#define NINPIAN_INFO_S1B_POSITIVE (1u << 1)
#define NINPIAN_INFO_NATIVE_BOOT  (1u << 2)
#define NINPIAN_INFO_VCN          (1u << 3)
#define NINPIAN_INFO_VM_BATCH     (1u << 7)
#define NINPIAN_INFO_COMP_READY   (1u << 8)

/* NINPIAN_SEL_BOCREATE scalar out [3] placement bits */
#define NINPIAN_PLACED_CPU_MAPPABLE (1u << 0)
#define NINPIAN_PLACED_ZEROED       (1u << 1)
#define NINPIAN_PLACED_HI_POOL      (1u << 2)

/* phxn_cs_in.flags */
#define NINPIAN_CS_HAS_FENCE (1u << 0)

/* AMDGPU DRM-compatible constants accepted by NinpiaKMD */
#define NINPIA_AMDGPU_GEM_DOMAIN_GTT                 0x2u
#define NINPIA_AMDGPU_GEM_DOMAIN_VRAM                0x4u
#define NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED (1u << 0)
#define NINPIA_AMDGPU_GEM_CREATE_NO_CPU_ACCESS       (1u << 1)
#define NINPIA_AMDGPU_GEM_CREATE_CP_MQD_GFX9         (1u << 8)
#define NINPIA_AMDGPU_GEM_CREATE_ENCRYPTED           (1u << 10)
#define NINPIA_AMDGPU_GEM_CREATE_PREEMPTIBLE         (1u << 11)

#define NINPIA_AMDGPU_VA_OP_MAP     1u
#define NINPIA_AMDGPU_VA_OP_UNMAP   2u
#define NINPIA_AMDGPU_VA_OP_CLEAR   3u
#define NINPIA_AMDGPU_VA_OP_REPLACE 4u
#define NINPIA_AMDGPU_VA_OP_BO_FREE 5u

#define NINPIAN_VM_BATCH_MAX        16u

#define NINPIA_AMDGPU_VM_PAGE_EXECUTABLE (1u << 3)
#define NINPIA_AMDGPU_VM_PAGE_PRT        (1u << 4)

#define NINPIA_AMDGPU_CTX_OP_ALLOC_CTX    1u
#define NINPIA_AMDGPU_CTX_OP_FREE_CTX     2u
#define NINPIA_AMDGPU_CTX_OP_QUERY_STATE2 4u

#define NINPIA_AMDGPU_HW_IP_GFX     0u
#define NINPIA_AMDGPU_HW_IP_COMPUTE 1u
#define NINPIA_AMDGPU_HW_IP_VCN_ENC 7u

#define NINPIA_AMDGPU_IB_FLAG_CE                    (1u << 0)
#define NINPIA_AMDGPU_IB_FLAG_PREAMBLE              (1u << 1)
#define NINPIA_AMDGPU_IB_FLAG_PREEMPT               (1u << 2)
#define NINPIA_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE  (1u << 3)
#define NINPIA_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID (1u << 4)
#define NINPIA_AMDGPU_IB_FLAGS_SECURE               (1u << 5)
#define NINPIA_AMDGPU_IB_FLAG_EMIT_MEM_SYNC         (1u << 6)

#define NINPIA_AMDGPU_IB_MAX_DWORDS 0xFFFFFu

/* N48N IPC structures */
struct phxn_gem_create_in {
    uint64_t bo_size;
    uint64_t alignment;
    uint64_t domains;
    uint64_t domain_flags;
};

struct phxn_gem_va {
    uint32_t handle;
    uint32_t _pad;
    uint32_t operation;
    uint32_t flags;
    uint64_t va_address;
    uint64_t offset_in_bo;
    uint64_t map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out;
    uint32_t num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
};

struct phxn_gem_va_batch {
    uint32_t count;      /* 1..NINPIAN_VM_BATCH_MAX */
    uint32_t flags;      /* must be 0 */
    uint64_t reserved;
    struct phxn_gem_va ops[NINPIAN_VM_BATCH_MAX];
};

struct phxn_ctx {
    uint32_t op;
    uint32_t flags;
    uint32_t ctx_id;
    int32_t  priority;
};

struct phxn_cs_ib {
    uint32_t _pad;
    uint32_t flags;
    uint64_t va_start;
    uint32_t ib_bytes;
    uint32_t ip_type;
    uint32_t ip_instance;
    uint32_t ring;
};

struct phxn_cs_in {
    uint32_t abi;
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint64_t reserved;
};

struct phxn_info {
    uint32_t abi_version;
    uint32_t kext_build;
    uint32_t flags;
    uint32_t vmid;
    uint32_t gb_addr_config;
    uint32_t gc_version;
    uint32_t ring_size_dw;
    uint32_t max_ibs;
    uint64_t vram_vis_total;
    uint64_t vram_vis_free;
    uint64_t vram_hi_total;
    uint64_t vram_hi_free;
    uint64_t gtt_cap;
    uint64_t gtt_used;
    uint64_t gtt_max_bo;
    uint64_t pt_cap;
    uint64_t pt_used;
    uint64_t seq_emitted;
    uint64_t seq_retired;
    uint64_t va_low_first;
    uint64_t va_low_last;
    uint64_t va_high_first;
    uint64_t va_high_last;
    uint32_t max_bos;
    uint32_t fence_slots;
    uint32_t pci_device_id;
    uint32_t pci_revision_id;
    uint32_t reserved[6];
};

/* Phoenix GPU topology (NINPIAN_SEL_TOPOLOGY = 30) */
#define NINPIA_TOPOLOGY_VERSION       1u
#define NINPIA_TOPOLOGY_CAPTURED      1u
#define NINPIA_TOPOLOGY_RUNTIME_READY 2u

struct ninpia_topology {
    uint32_t version;
    uint32_t flags;
    uint32_t vendor;
    uint32_t device;
    uint32_t revision;
    uint32_t subvendor;
    uint32_t subdevice;
    uint32_t num_shader_engines;
    uint32_t num_shader_arrays_per_engine;
    uint32_t num_cu_per_sh;
    uint32_t num_rb_pipes;
    uint32_t enabled_rb_pipes_mask;
    uint32_t cu_active_number;
    uint32_t cu_bitmap[4][4];
    uint32_t reserved[3];
};

static inline int ninpia_topology_valid(const struct ninpia_topology *p) {
    if (!p || p->version != NINPIA_TOPOLOGY_VERSION || !(p->flags & NINPIA_TOPOLOGY_CAPTURED) ||
        (p->flags & ~(NINPIA_TOPOLOGY_CAPTURED | NINPIA_TOPOLOGY_RUNTIME_READY)) ||
        p->vendor != 0x1002u || p->device > 0xffffu || p->revision > 0xffu ||
        p->subvendor > 0xffffu || p->subdevice > 0xffffu ||
        !p->num_shader_engines || p->num_shader_engines > 4u ||
        !p->num_shader_arrays_per_engine || p->num_shader_arrays_per_engine > 4u ||
        !p->num_cu_per_sh || p->num_cu_per_sh > 32u ||
        !p->num_rb_pipes || p->num_rb_pipes > 32u || !p->enabled_rb_pipes_mask ||
        p->reserved[0] || p->reserved[1] || p->reserved[2]) {
        return 0;
    }
    uint32_t cu_mask = 0xffffffffu >> (32u - p->num_cu_per_sh);
    uint32_t rb_mask = 0xffffffffu >> (32u - p->num_rb_pipes);
    if (p->enabled_rb_pipes_mask & ~rb_mask) {
        return 0;
    }
    uint32_t count = 0;
    for (unsigned se = 0; se < 4u; ++se) {
        for (unsigned sa = 0; sa < 4u; ++sa) {
            uint32_t m = p->cu_bitmap[se][sa];
            if (m & ~cu_mask) {
                return 0;
            }
            if ((se >= p->num_shader_engines || sa >= p->num_shader_arrays_per_engine) && m) {
                return 0;
            }
            while (m) {
                m &= m - 1u;
                ++count;
            }
        }
    }
    return count != 0u && count == p->cu_active_number;
}

NINPIA_STATIC_ASSERT(sizeof(struct phxn_gem_create_in) == 32, "phxn_gem_create_in must be 32 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct phxn_gem_va) == 64, "phxn_gem_va must be 64 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct phxn_gem_va_batch) == 1040, "phxn_gem_va_batch must be 1040 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct phxn_ctx) == 16, "phxn_ctx must be 16 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct phxn_cs_ib) == 32, "phxn_cs_ib must be 32 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct phxn_cs_in) == 32, "phxn_cs_in must be 32 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct phxn_info) == 192, "phxn_info must be 192 bytes");
NINPIA_STATIC_ASSERT(sizeof(struct ninpia_topology) == 128, "ninpia_topology must be 128 bytes");

#endif /* NINPIA_METAL_NATIVE_ABI_H */
