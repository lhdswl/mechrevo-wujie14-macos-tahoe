/*
 * NinpiaKmdAbi.h — Clean-room macOS IOUserClient ABI v1 for NinpiaKMD.kext.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Transport: IOServiceOpen(NinpiaKMD, task, NINPIA_UC_TYPE)
 *            IOConnectCallMethod(conn, selector, ...)
 * CPU BO map: IOConnectMapMemory64(conn, memoryType = bo_handle, ...)
 */
#ifndef NINPIA_KMD_ABI_H
#define NINPIA_KMD_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_SERVICE_NAME     "NinpiaKMD"
#define NINPIA_UC_TYPE          0x4E504741u /* 'NPGA' */
#define NINPIA_ABI_MAJOR        1u
#define NINPIA_ABI_MINOR        13u

#define NINPIA_MAX_BOS          4096u
#define NINPIA_MAX_CTXS         64u
#define NINPIA_MAX_IBS          64u
#define NINPIA_FENCE_SLOTS      16u
#define NINPIA_WAIT_CAP_NS      2000000000ull
#define NINPIA_SEQ_LATEST       0xFFFFFFFFFFFFFFFFull

/* IOUserClient method selectors */
enum NinpiaKmdSelector {
    NINPIA_SEL_HANDSHAKE       = 0,  /* out: [0] major|(minor<<16) [1] kmd_build [2] flags [3] vmid */
    NINPIA_SEL_DEVICE_INFO     = 1,  /* struct out: NinpiaDeviceInfo */
    NINPIA_SEL_READ_REGS       = 2,  /* root: in [0] start_dw [1] count -> struct out u32[] */
    NINPIA_SEL_BO_ALLOC        = 3,  /* struct in: NinpiaBoAllocIn -> out [0] handle [1] size [2] va_hint [3] flags */
    NINPIA_SEL_BO_FREE         = 4,  /* in: [0] handle */
    NINPIA_SEL_VM_MAP          = 5,  /* struct in: NinpiaVmMapIn */
    NINPIA_SEL_CTX_CTL         = 6,  /* struct in/out: NinpiaCtxCtl */
    NINPIA_SEL_SUBMIT          = 7,  /* struct in: NinpiaSubmitIn + NinpiaIbDesc[] -> out [0] seq */
    NINPIA_SEL_WAIT_SEQ        = 8,  /* in: [0] seq [1] timeout_ns -> out [0] retired_seq [1] timed_out */
    NINPIA_SEL_BO_IMPORT_HOST  = 9,  /* in: [0] host_va [1] size [2] flags -> out [0] handle [1] size [2] 0 [3] flags */
    NINPIA_SEL_SURF_MARK       = 10, /* in: [0] iosurface_id [1] state (1=busy, 0=ready) -> out [0] rc */
    NINPIA_SEL_TOPOLOGY        = 11, /* struct out: NinpiaTopologyInfo */
    /* Seatbelt-silent batch VM_MAP/UNMAP/BO_FREE selector (in WebKit.GPU x86_64 silent allowlist) */
    NINPIA_SEL_VM_MAP_BATCH    = 14, /* struct in: NinpiaVmBatchIn -> out [0] completed [1] first_err_idx */
    /* Seatbelt-silent IOAccelNinpiaProxy aliases (avoids WebKit.GPU Seatbelt report rule on sel 3) */
    NINPIA_SEL_PROXY_BO_ALLOC  = 15, /* proxy alias -> NINPIA_SEL_BO_ALLOC (3) */
    NINPIA_SEL_PROXY_BO_IMPORT = 16, /* proxy alias -> NINPIA_SEL_BO_IMPORT_HOST (9) */
    /* Privileged hardware control (root only) */
    NINPIA_SEL_PRIV_WRITE_REG  = 100, /* in: [0] reg_dw [1] val [2] no_readback -> out [0] readback */
    NINPIA_SEL_PRIV_SMU_MSG    = 101, /* in: [0] msg_id [1] arg -> out [0] resp [1] arg_after */
    NINPIA_SEL_PRIV_VRAM_RW    = 102, /* in: [0] op(0=rd,1=wr) [1] off [2] val_or_cnt -> struct out u32[] */
    NINPIA_SEL_PRIV_DOORBELL   = 103, /* in: [0] db_byte_off [1] val_lo [2] val_hi */
    NINPIA_SEL_PRIV_PSP_CTL    = 104, /* in: [0] op [1..5] args -> out [0..3] status/resp */
    NINPIA_SEL_PRIV_FW_STAGE   = 105, /* in: [0] off; struct in: bytes (<=4096) */
    NINPIA_SEL_PRIV_ADOPT_RING = 106, /* in: [0] ring_off [1] ring_dw [2] wb_off [3] db_off [4] wptr [5] fence_off_and_q */
    NINPIA_SEL_PRIV_CLAIM_GPU  = 107, /* in: [0] enable (1=publish ninpia-gpu-ready & registerService) */
    NINPIA_SEL_PRIV_SYSMEM     = 108, /* in: [0] op [1] arg1 [2] arg2 -> out [0] phys [1] len_or_val */
    NINPIA_SEL_PRIV_ADOPT_VCN  = 109  /* in: [0] enable (1=adopt live VCN 4.0.2 ring, 0=disable) */
};

/* Device feature flags (bit-exact with userspace transport) */
#define NINPIA_DEV_F_HUNG          (1u << 0)
#define NINPIA_DEV_F_S1B_POS       (1u << 1)
#define NINPIA_DEV_F_NATIVE_BOOT   (1u << 2)
#define NINPIA_DEV_F_VCN_READY     (1u << 3)
#define NINPIA_DEV_F_IRQ_MSI       (1u << 4)
#define NINPIA_DEV_F_TLB_DEFER     (1u << 5)
#define NINPIA_DEV_F_PTE_FRAG      (1u << 6)
#define NINPIA_DEV_F_VM_BATCH      (1u << 7)
#define NINPIA_DEV_F_COMP_READY    (1u << 8)

/* Memory domains & BO flags */
#define NINPIA_DOMAIN_GTT          0x2u
#define NINPIA_DOMAIN_VRAM         0x4u
#define NINPIA_BO_F_CPU_ACCESS     (1u << 0)
#define NINPIA_BO_F_NO_CPU_ACCESS  (1u << 1)
#define NINPIA_BO_F_CONTIG_HINT    (1u << 2)
#define NINPIA_BO_F_READONLY       (1u << 3)

#define NINPIA_PLACED_CPU_MAP      (1u << 0)
#define NINPIA_PLACED_ZEROED       (1u << 1)
#define NINPIA_PLACED_CONTIG       (1u << 2)

/* VM operations & page flags */
#define NINPIA_VM_OP_MAP           1u
#define NINPIA_VM_OP_UNMAP         2u
#define NINPIA_VM_OP_CLEAR         3u
#define NINPIA_VM_OP_REPLACE       4u
#define NINPIA_VM_OP_BO_FREE       5u

#define NINPIA_VM_BATCH_MAX        16u

#define NINPIA_VM_F_READABLE       (1u << 0)
#define NINPIA_VM_F_WRITEABLE      (1u << 1)
#define NINPIA_VM_F_EXECUTABLE     (1u << 3)
#define NINPIA_VM_F_PRT            (1u << 4)

/* Context operations */
#define NINPIA_CTX_OP_ALLOC        1u
#define NINPIA_CTX_OP_FREE         2u
#define NINPIA_CTX_OP_QUERY        4u

/* Hardware IP engines */
#define NINPIA_IP_GFX              0u
#define NINPIA_IP_COMPUTE          1u
#define NINPIA_IP_VCN_UNIFIED      7u

#define NINPIA_SUBMIT_F_HAS_FENCE  (1u << 0)

struct NinpiaBoAllocIn {
    uint64_t size;
    uint64_t alignment;
    uint64_t domains;
    uint64_t flags;
};

struct NinpiaVmMapIn {
    uint32_t handle;
    uint32_t reserved0;
    uint32_t op;
    uint32_t flags;
    uint64_t gpu_va;
    uint64_t bo_offset;
    uint64_t map_size;
    uint64_t timeline_point;
    uint32_t timeline_handle;
    uint32_t num_deps;
    uint64_t deps_ptr;
};

struct NinpiaVmBatchIn {
    uint32_t count;      /* 1..NINPIA_VM_BATCH_MAX */
    uint32_t flags;      /* reserved, must be 0 */
    uint64_t reserved;
    struct NinpiaVmMapIn ops[NINPIA_VM_BATCH_MAX];
};

struct NinpiaCtxCtl {
    uint32_t op;
    uint32_t flags;
    uint32_t ctx_id;
    int32_t  priority;
};

struct NinpiaIbDesc {
    uint32_t reserved0;
    uint32_t flags;
    uint64_t va_start;
    uint32_t ib_bytes;
    uint32_t ip_type;
    uint32_t ip_instance;
    uint32_t ring;
};

struct NinpiaSubmitIn {
    uint32_t abi_version;
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint64_t reserved;
};

struct NinpiaDeviceInfo {
    uint32_t abi_version;
    uint32_t kmd_build;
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

struct NinpiaTopologyInfo {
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

/* SMU 13.0.4 DriverIf v8 SmuMetrics_t layout (public AMD smu13_driver_if_v13_0_4.h) */
struct NinpiaSmu1304Metrics {
    uint16_t GfxclkFrequency, SocclkFrequency, VclkFrequency, DclkFrequency, MemclkFrequency, spare;
    uint16_t GfxActivity, UvdActivity;
    uint16_t Voltage[2], Current[2], Power[2];
    uint16_t CoreFrequency[8], CorePower[8], CoreTemperature[8];
    uint16_t L3Frequency, L3Temperature;
    uint16_t GfxTemperature, SocTemperature, ThrottlerStatus;
    uint16_t CurrentSocketPower, StapmOpnLimit, StapmCurrentLimit;
    uint32_t ApuPower, dGpuPower;
    uint16_t VddTdcValue, SocTdcValue, VddEdcValue, SocEdcValue;
    uint16_t InfrastructureCpuMaxFreq, InfrastructureGfxMaxFreq;
    uint16_t SkinTemp, DeviceState, CurTemp, FilterAlphaValue;
    uint16_t AverageGfxclkFrequency, AverageFclkFrequency, AverageGfxActivity, AverageSocclkFrequency;
    uint16_t AverageVclkFrequency, AverageVcnActivity, AverageDRAMReads, AverageDRAMWrites;
    uint16_t AverageSocketPower, AverageCorePower;
    uint16_t AverageCoreC0Residency[8];
    uint32_t MetricsCounter;
};

#ifdef __cplusplus
static_assert(sizeof(NinpiaBoAllocIn) == 32, "NinpiaBoAllocIn must be 32 B");
static_assert(sizeof(NinpiaVmMapIn) == 64, "NinpiaVmMapIn must be 64 B");
static_assert(sizeof(NinpiaVmBatchIn) == 1040, "NinpiaVmBatchIn must be 1040 B");
static_assert(sizeof(NinpiaCtxCtl) == 16, "NinpiaCtxCtl must be 16 B");
static_assert(sizeof(NinpiaIbDesc) == 32, "NinpiaIbDesc must be 32 B");
static_assert(sizeof(NinpiaSubmitIn) == 32, "NinpiaSubmitIn must be 32 B");
static_assert(sizeof(NinpiaDeviceInfo) == 192, "NinpiaDeviceInfo must be 192 B");
static_assert(sizeof(NinpiaTopologyInfo) == 128, "NinpiaTopologyInfo must be 128 B");
static_assert(sizeof(NinpiaSmu1304Metrics) == 160, "NinpiaSmu1304Metrics must be 160 B");
}
#endif

#endif /* NINPIA_KMD_ABI_H */
