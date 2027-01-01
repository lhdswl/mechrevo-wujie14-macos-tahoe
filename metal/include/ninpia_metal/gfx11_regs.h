/*
 * gfx11_regs.h — Authoritative AMD GFX11.0.3 (RDNA3 / Phoenix) PM4, SH register,
 *                GCR, and Buffer SRD bitfield definitions.
 *
 * Every offset and bitfield in this header is verified against:
 *   - Mesa commit 85fda3b36405bcaea8bffc64aa4f2651dc90770d:
 *       src/amd/common/sid.h
 *       src/amd/packets/pm4_it_opcodes_gfx11.h
 *       src/amd/packets/cp_pm4_table_data_gfx11.json
 *       src/amd/registers/pkt3.json
 *       src/amd/registers/gfx11.json
 *       src/amd/registers/gfx11-rsrc.json
 *       src/amd/registers/gfx8.json (SQ_SEL_XYZW01)
 *       src/amd/common/ac_cmdbuf_cp.c
 *       src/amd/common/ac_descriptors.c
 *       src/amd/vulkan/radv_cp_dma.c
 *       src/amd/vulkan/radv_device.c
 *       src/amd/vulkan/radv_shader.c
 *   - Linux kernel:
 *       drivers/gpu/drm/amd/include/asic_reg/gc/gc_11_0_0_offset.h
 *   - NinpiaKMD GFX11 ring/cache bring-up
 */

#ifndef NINPIA_METAL_GFX11_REGS_H
#define NINPIA_METAL_GFX11_REGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Canonical 48-bit GPU Virtual Address helper (GFX11 CP requires sign-ext
 * of bit 47 into bits [63:48]).
 * -------------------------------------------------------------------------- */
#define GFX11_VA_BIT47 (1ULL << 47)
#define GFX11_VA_CANONICAL_MASK 0xFFFF000000000000ULL

static inline uint64_t gfx11_canonical_va(uint64_t va)
{
    return (va & GFX11_VA_BIT47) ? (va | GFX11_VA_CANONICAL_MASK)
                                 : (va & ~GFX11_VA_CANONICAL_MASK);
}

/* --------------------------------------------------------------------------
 * PM4 Packet Type 3 Header encoding (Mesa sid.h:272-300)
 *   [31:30] packet type = 3
 *   [29:16] count       = (total_dwords - 2), 14-bit (0x3FFF for header-only NOP)
 *   [15:8]  opcode
 *   [0]     predicate
 * -------------------------------------------------------------------------- */
#define GFX11_PKT_TYPE_3                3u
#define GFX11_PKT3_COUNT_MAX            0x3FFFu

#define GFX11_PKT3(op, count, pred)                                             \
    (((GFX11_PKT_TYPE_3 & 0x3u) << 30) |                                        \
     (((uint32_t)(count) & 0x3FFFu) << 16) |                                    \
     (((uint32_t)(op) & 0xFFu) << 8) |                                          \
     ((uint32_t)(pred) & 0x1u))

/* Shader type bit in PKT3 header word (Mesa sid.h:282 PKT3_SHADER_TYPE_S(1)).
 * Required on PKT3_DISPATCH_DIRECT when submitted on the universal GFX ring. */
#define GFX11_PKT3_SHADER_TYPE_COMPUTE  (1u << 1)

/* Header-only NOP pad (Mesa sid.h:300) */
#define GFX11_PKT3_NOP_PAD              GFX11_PKT3(GFX11_PKT3_NOP, 0x3FFFu, 0u)

/* PM4 IT opcodes (Mesa sid.h & pm4_it_opcodes_gfx11.h)
 * Note: Phoenix (GFX11.0.3) is an APU — use PKT3_SET_SH_REG (0x76), NOT
 * PKT3_SET_SH_REG_PAIRS_PACKED (0xBB, GFX11 dGPU only). */
#define GFX11_PKT3_NOP                  0x10u
#define GFX11_PKT3_DISPATCH_DIRECT      0x15u
#define GFX11_PKT3_WRITE_DATA           0x37u
#define GFX11_PKT3_WAIT_REG_MEM         0x3Cu
#define GFX11_PKT3_INDIRECT_BUFFER      0x3Fu
#define GFX11_PKT3_COPY_DATA            0x40u
#define GFX11_PKT3_EVENT_WRITE          0x46u
#define GFX11_PKT3_RELEASE_MEM          0x49u
#define GFX11_PKT3_DMA_DATA             0x50u
#define GFX11_PKT3_ACQUIRE_MEM          0x58u
#define GFX11_PKT3_SET_SH_REG           0x76u

/* --------------------------------------------------------------------------
 * PKT3_WRITE_DATA (0x37) word 2 fields (cp_pm4_table_data_gfx11.json)
 * -------------------------------------------------------------------------- */
#define GFX11_WRITE_DATA_DST_SEL(x)       (((uint32_t)(x) & 0xFu) << 8)
#define   GFX11_WRITE_DATA_DST_REG        0u
#define   GFX11_WRITE_DATA_DST_TC_L2      2u
#define   GFX11_WRITE_DATA_DST_GDS        3u
#define   GFX11_WRITE_DATA_DST_MEM        5u
#define GFX11_WRITE_DATA_ADDR_INCR        (1u << 16) /* 0=increment, 1=fixed */
#define GFX11_WRITE_DATA_WR_CONFIRM       (1u << 20)
#define GFX11_WRITE_DATA_CACHE_POLICY(x)  (((uint32_t)(x) & 0x3u) << 25)
#define GFX11_WRITE_DATA_ENGINE_SEL(x)    (((uint32_t)(x) & 0x3u) << 30)
#define   GFX11_WRITE_DATA_ENGINE_ME      0u

/* --------------------------------------------------------------------------
 * PKT3_DMA_DATA (0x50) fields (cp_pm4_table_data_gfx11.json & radv_cp_dma.c)
 *
 * CRITICAL GFX11 LIMIT (radv_cp_dma.c:35-42):
 *   On GFX11, CP DMA max byte count per packet is 32767, aligned down to
 *   SI_CPDMA_ALIGNMENT (32) = 32736 bytes (0x7FE0).
 * -------------------------------------------------------------------------- */
#define GFX11_CP_DMA_ALIGNMENT          32u
#define GFX11_CP_DMA_MAX_BYTES          (32767u & ~(GFX11_CP_DMA_ALIGNMENT - 1u)) /* 32736 */

/* DMA_DATA word 2 (control/header) */
#define GFX11_DMA_DATA_ENGINE(x)        (((uint32_t)(x) & 0x1u) << 0)  /* 0=ME (MEG only) */
#define GFX11_DMA_DATA_SRC_CACHE(x)     (((uint32_t)(x) & 0x3u) << 13) /* 0=LRU */
#define GFX11_DMA_DATA_DST_SEL(x)       (((uint32_t)(x) & 0x3u) << 20)
#define   GFX11_DMA_DATA_DST_ADDR       0u /* dst_addr_using_das (memory when DAS=0) */
#define   GFX11_DMA_DATA_DST_GDS        1u
#define   GFX11_DMA_DATA_DST_NOWHERE    2u
#define   GFX11_DMA_DATA_DST_L2         3u /* dst_addr_using_l2 */
#define GFX11_DMA_DATA_DST_CACHE(x)     (((uint32_t)(x) & 0x3u) << 25) /* 0=LRU */
#define GFX11_DMA_DATA_SRC_SEL(x)       (((uint32_t)(x) & 0x3u) << 29)
#define   GFX11_DMA_DATA_SRC_ADDR       0u /* src_addr_using_sas (memory when SAS=0) */
#define   GFX11_DMA_DATA_SRC_GDS        1u
#define   GFX11_DMA_DATA_SRC_DATA       2u /* immediate 32-bit value in src_addr_lo_or_data */
#define   GFX11_DMA_DATA_SRC_L2         3u /* src_addr_using_l2 */
#define GFX11_DMA_DATA_CP_SYNC          (1u << 31) /* MEG sync; MEC always syncs */

/* DMA_DATA word 7 (command) */
#define GFX11_DMA_DATA_BYTE_COUNT(x)    ((uint32_t)(x) & 0x03FFFFFFu)
#define GFX11_DMA_DATA_SAS_MEM          (0u << 26)
#define GFX11_DMA_DATA_DAS_MEM          (0u << 27)
#define GFX11_DMA_DATA_SAIC_NO_INCR     (1u << 28)
#define GFX11_DMA_DATA_DAIC_NO_INCR     (1u << 29)
#define GFX11_DMA_DATA_RAW_WAIT         (1u << 30)
#define GFX11_DMA_DATA_DIS_WC           (1u << 31)

/* --------------------------------------------------------------------------
 * GCR_CNTL for PKT3_ACQUIRE_MEM (0x58) word 8 (Mesa registers/pkt3.json:254-272)
 * -------------------------------------------------------------------------- */
#define GFX11_GCR_GLI_INV(x)            (((uint32_t)(x) & 0x3u) << 0)
#define   GFX11_GCR_GLI_NOP             0u
#define   GFX11_GCR_GLI_ALL             1u
#define GFX11_GCR_GL1_RANGE(x)          (((uint32_t)(x) & 0x3u) << 2)
#define GFX11_GCR_GLM_WB                (1u << 4)
#define GFX11_GCR_GLM_INV               (1u << 5)
#define GFX11_GCR_GLK_WB                (1u << 6)
#define GFX11_GCR_GLK_INV               (1u << 7)
#define GFX11_GCR_GLV_INV               (1u << 8)
#define GFX11_GCR_GL1_INV               (1u << 9)
#define GFX11_GCR_GL2_US                (1u << 10)
#define GFX11_GCR_GL2_RANGE(x)          (((uint32_t)(x) & 0x3u) << 11)
#define GFX11_GCR_GL2_DISCARD           (1u << 13)
#define GFX11_GCR_GL2_INV               (1u << 14)
#define GFX11_GCR_GL2_WB                (1u << 15)
#define GFX11_GCR_SEQ(x)                (((uint32_t)(x) & 0x3u) << 16)
#define GFX11_GCR_RANGE_IS_PA           (1u << 18)
#define GFX11_GCR_CNTL_MASK             0x0007FFFFu

/* Verified GFX11 full compute cache inv+wb:
 * GLI_ALL | GLM_WB | GLM_INV | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB = 0xC3B1 */
#define GFX11_GCR_CNTL_COMPUTE_ALL                                              \
    (GFX11_GCR_GLI_INV(GFX11_GCR_GLI_ALL) | GFX11_GCR_GLM_WB |                  \
     GFX11_GCR_GLM_INV | GFX11_GCR_GLK_INV | GFX11_GCR_GLV_INV |                \
     GFX11_GCR_GL1_INV | GFX11_GCR_GL2_INV | GFX11_GCR_GL2_WB)

/* Inter-dispatch L0/L1 invalidation keeping unified GL2 cache hot on GFX11:
 * GLK_INV | GLV_INV | GL1_INV = 0x0380 */
#define GFX11_GCR_CNTL_COMPUTE_L1_ONLY                                          \
    (GFX11_GCR_GLK_INV | GFX11_GCR_GLV_INV | GFX11_GCR_GL1_INV)

/* Intra-IB metadata + L0/L1 flush/invalidate keeping unified GL2 cache hot:
 * GLM_WB | GLM_INV | GLK_INV | GLV_INV | GL1_INV = 0x03B0 */
#define GFX11_GCR_CNTL_HOT_GL2_META                                             \
    (GFX11_GCR_GLM_WB | GFX11_GCR_GLM_INV | GFX11_GCR_GLK_INV |                 \
     GFX11_GCR_GLV_INV | GFX11_GCR_GL1_INV)

/* --------------------------------------------------------------------------
 * PKT3_RELEASE_MEM (0x49) bits (Mesa pkt3.json:295-309, cp_pm4_table_data_gfx11.json)
 * -------------------------------------------------------------------------- */
/* Word 2 (dw[1]): event & GCR cache ops */
#define GFX11_REL_EVENT_TYPE(x)         ((uint32_t)(x) & 0x3Fu)
#define GFX11_REL_EVENT_INDEX(x)        (((uint32_t)(x) & 0xFu) << 8)
#define GFX11_REL_GCR_GLM_WB            (1u << 12)
#define GFX11_REL_GCR_GLM_INV           (1u << 13)
#define GFX11_REL_GCR_GLV_INV           (1u << 14)
#define GFX11_REL_GCR_GL1_INV           (1u << 15)
#define GFX11_REL_GCR_GL2_INV           (1u << 20)
#define GFX11_REL_GCR_GL2_WB            (1u << 21)
#define GFX11_REL_GCR_SEQ(x)            (((uint32_t)(x) & 0x3u) << 22)
#define GFX11_REL_GCR_GLK_WB            (1u << 24)
/* Word 3 (dw[2]): destination / interrupt / data selection */
#define GFX11_REL_DST_SEL(x)            (((uint32_t)(x) & 0x3u) << 16)
#define GFX11_REL_INT_SEL(x)            (((uint32_t)(x) & 0x7u) << 24)
#define GFX11_REL_DATA_SEL(x)           (((uint32_t)(x) & 0x7u) << 29)
#define   GFX11_REL_DATA_SEL_TIMESTAMP  3u
#define   GFX11_REL_EVENT_BOP_TS        40u /* V_028A90_BOTTOM_OF_PIPE_TS */

/* --------------------------------------------------------------------------
 * PKT3_COPY_DATA (0x40) bits (Mesa sid.h:99-115, ac_cmdbuf_cp.c:236-263)
 * -------------------------------------------------------------------------- */
#define GFX11_COPY_DATA_SRC_SEL(x)      ((uint32_t)(x) & 0xFu)
#define   GFX11_COPY_DATA_SRC_TIMESTAMP 9u  /* COPY_DATA_TIMESTAMP */
#define GFX11_COPY_DATA_DST_SEL(x)      (((uint32_t)(x) & 0xFu) << 8)
#define   GFX11_COPY_DATA_DST_MEM       5u  /* COPY_DATA_DST_MEM */
#define GFX11_COPY_DATA_COUNT_SEL       (1u << 16) /* 64-bit */
#define GFX11_COPY_DATA_WR_CONFIRM      (1u << 20)

/* Compute uconfig border color table base (Mesa amdgfxregs.h / ac_cmdbuf.c:43) */
#define GFX11_REG_TA_CS_BC_BASE_ADDR    0x30E00u
#define GFX11_REG_TA_CS_BC_BASE_ADDR_HI 0x30E04u

/* --------------------------------------------------------------------------
 * SH Register space & GFX11 Compute registers (byte offsets)
 * Verified against Mesa gfx11.json, ac_cmdbuf.c, and Linux gc_11_0_0_offset.h
 * (GC_BASE__INST0_SEG0 = 0x1260 dw -> byte_off = (0x1260 + reg) * 4).
 * -------------------------------------------------------------------------- */
#define GFX11_SH_REG_OFFSET                     0xB000u
#define GFX11_SH_REG_END                        0xC000u

#define GFX11_REG_COMPUTE_DISPATCH_INITIATOR    0xB800u
#define GFX11_REG_COMPUTE_DIM_X                 0xB804u
#define GFX11_REG_COMPUTE_DIM_Y                 0xB808u
#define GFX11_REG_COMPUTE_DIM_Z                 0xB80Cu
#define GFX11_REG_COMPUTE_START_X               0xB810u
#define GFX11_REG_COMPUTE_START_Y               0xB814u
#define GFX11_REG_COMPUTE_START_Z               0xB818u
#define GFX11_REG_COMPUTE_NUM_THREAD_X          0xB81Cu
#define GFX11_REG_COMPUTE_NUM_THREAD_Y          0xB820u
#define GFX11_REG_COMPUTE_NUM_THREAD_Z          0xB824u
#define GFX11_REG_COMPUTE_PGM_LO                0xB830u
#define GFX11_REG_COMPUTE_PGM_HI                0xB834u
#define GFX11_REG_COMPUTE_DISPATCH_SCRATCH_BASE_LO 0xB840u
#define GFX11_REG_COMPUTE_DISPATCH_SCRATCH_BASE_HI 0xB844u
#define GFX11_REG_COMPUTE_PGM_RSRC1             0xB848u
#define GFX11_REG_COMPUTE_PGM_RSRC2             0xB84Cu
#define GFX11_REG_COMPUTE_RESOURCE_LIMITS       0xB854u
#define GFX11_REG_COMPUTE_STATIC_THREAD_MGMT_SE0 0xB858u
#define GFX11_REG_COMPUTE_STATIC_THREAD_MGMT_SE1 0xB85Cu
#define GFX11_REG_COMPUTE_TMPRING_SIZE          0xB860u
#define GFX11_REG_COMPUTE_STATIC_THREAD_MGMT_SE2 0xB864u
#define GFX11_REG_COMPUTE_STATIC_THREAD_MGMT_SE3 0xB868u
#define GFX11_REG_COMPUTE_PGM_RSRC3             0xB8A0u
#define GFX11_REG_COMPUTE_USER_DATA_0           0xB900u
#define GFX11_REG_COMPUTE_USER_DATA(n)          (0xB900u + ((uint32_t)(n) * 4u))

/* COMPUTE_DISPATCH_INITIATOR (0xB800) bits (Mesa gfx11.json) */
#define GFX11_CDI_COMPUTE_SHADER_EN     (1u << 0)
#define GFX11_CDI_PARTIAL_TG_EN         (1u << 1)
#define GFX11_CDI_FORCE_START_AT_000    (1u << 2)
#define GFX11_CDI_USE_THREAD_DIMENSIONS (1u << 5)
#define GFX11_CDI_ORDER_MODE            (1u << 6)
#define GFX11_CDI_SCALAR_L1_INV_VOL     (1u << 10)
#define GFX11_CDI_VECTOR_L1_INV_VOL     (1u << 11)
#define GFX11_CDI_TUNNEL_ENABLE         (1u << 13)
#define GFX11_CDI_CS_W32_EN             (1u << 15)
#define GFX11_CDI_DISABLE_DISP_PREMPT   (1u << 17)

/* COMPUTE_PGM_RSRC1 (0xB848) bits (Mesa gfx11.json & radv_shader.c:2305,2445) */
#define GFX11_RSRC1_VGPRS(x)            (((uint32_t)(x) & 0x3Fu) << 0)  /* wave32: (n-1)/8 */
#define GFX11_RSRC1_SGPRS(x)            (((uint32_t)(x) & 0xFu) << 6)   /* unused on GFX10+ */
#define GFX11_RSRC1_PRIORITY(x)         (((uint32_t)(x) & 0x3u) << 10)
#define GFX11_RSRC1_FLOAT_MODE(x)       (((uint32_t)(x) & 0xFFu) << 12)
#define GFX11_RSRC1_PRIV                (1u << 20)
#define GFX11_RSRC1_DX10_CLAMP          (1u << 21)
#define GFX11_RSRC1_IEEE_MODE           (1u << 23)
#define GFX11_RSRC1_BULKY               (1u << 24)
#define GFX11_RSRC1_FP16_OVFL           (1u << 26)
#define GFX11_RSRC1_WGP_MODE            (1u << 29)
#define GFX11_RSRC1_MEM_ORDERED         (1u << 30)
#define GFX11_RSRC1_FWD_PROGRESS        (1u << 31)

/* COMPUTE_PGM_RSRC2 (0xB84C) bits (Mesa gfx11.json & radv_shader.c:2447) */
#define GFX11_RSRC2_SCRATCH_EN          (1u << 0)
#define GFX11_RSRC2_USER_SGPR(x)        (((uint32_t)(x) & 0x1Fu) << 1)
#define GFX11_RSRC2_TRAP_PRESENT        (1u << 6)
#define GFX11_RSRC2_TGID_X_EN           (1u << 7)
#define GFX11_RSRC2_TGID_Y_EN           (1u << 8)
#define GFX11_RSRC2_TGID_Z_EN           (1u << 9)
#define GFX11_RSRC2_TG_SIZE_EN          (1u << 10)
#define GFX11_RSRC2_TIDIG_COMP_CNT(x)   (((uint32_t)(x) & 0x3u) << 11)  /* 0=x, 1=xy, 2=xyz */
#define GFX11_RSRC2_EXCP_EN_MSB(x)      (((uint32_t)(x) & 0x3u) << 13)
#define GFX11_RSRC2_LDS_SIZE(x)         (((uint32_t)(x) & 0x1FFu) << 15)
#define GFX11_RSRC2_EXCP_EN(x)          (((uint32_t)(x) & 0x7Fu) << 24)

/* COMPUTE_TMPRING_SIZE (0xB860) bits (Mesa amdgfxregs.h:9083-9087) */
#define GFX11_TMPRING_WAVES(x)          (((uint32_t)(x) & 0xFFFu) << 0)
#define GFX11_TMPRING_WAVESIZE(x)       (((uint32_t)(x) & 0x3FFFFu) << 12)

/* COMPUTE_RESOURCE_LIMITS (0xB854) bits (Mesa amdgfxregs.h:9049-9067 & ac_gpu_info.c:2452-2478) */
#define GFX11_CRLIM_WAVES_PER_SH(x)     (((uint32_t)(x) & 0x3FFu) << 0)
#define GFX11_CRLIM_SIMD_DEST_CNTL      (1u << 22)
#define GFX11_CRLIM_FORCE_SIMD_DIST     (1u << 23)
#define GFX11_CRLIM_CU_GROUP_COUNT(x)   (((uint32_t)(x) & 0x7u) << 24)

/* Compute Mesa-NinpiaMTL-aligned COMPUTE_RESOURCE_LIMITS for GFX11.0.3 (12 CUs / 1 SE):
 *  - SIMD_DEST_CNTL=1 when waves_per_tg is a multiple of 4 (even 4-SIMD WGP spread)
 *  - CU_GROUP_COUNT=1 (2 threadgroups/CU) when waves_per_tg == 1 (L0 cache locality) */
static inline uint32_t gfx11_compute_resource_limits(uint32_t tg_threads, uint32_t wave_size)
{
    const uint32_t ws = (wave_size == 64u) ? 64u : 32u;
    const uint32_t waves = (tg_threads > 0u) ? ((tg_threads + ws - 1u) / ws) : 1u;
    uint32_t lim = ((waves % 4u) == 0u) ? GFX11_CRLIM_SIMD_DEST_CNTL : 0u;
    if (waves == 1u) {
        lim |= GFX11_CRLIM_CU_GROUP_COUNT(1u);
    }
    return lim;
}

/* COMPUTE_PGM_RSRC3 (0xB8A0) bits (Mesa gfx11.json) */
#define GFX11_RSRC3_SHARED_VGPR_CNT(x)  (((uint32_t)(x) & 0xFu) << 0)
#define GFX11_RSRC3_INST_PREF_SIZE(x)   (((uint32_t)(x) & 0x3Fu) << 4)
#define GFX11_RSRC3_TRAP_ON_START       (1u << 10)
#define GFX11_RSRC3_TRAP_ON_END         (1u << 11)
#define GFX11_RSRC3_IMAGE_OP            (1u << 31)

/* --------------------------------------------------------------------------
 * GFX11 128-bit Buffer SRD (SQ_BUF_RSRC_WORD0..3)
 * Verified against Mesa gfx11-rsrc.json:151-182,255-275, gfx8.json (SQ_SEL),
 * and ac_descriptors.c:811-904.
 * -------------------------------------------------------------------------- */
#define GFX11_SQ_SEL_0                  0u
#define GFX11_SQ_SEL_1                  1u
#define GFX11_SQ_SEL_X                  4u
#define GFX11_SQ_SEL_Y                  5u
#define GFX11_SQ_SEL_Z                  6u
#define GFX11_SQ_SEL_W                  7u

#define GFX11_FORMAT_32_UINT            20u
#define GFX11_FORMAT_32_SINT            21u
#define GFX11_FORMAT_32_FLOAT           22u

#define GFX11_BUF_OOB_STRUCT_WITH_OFF   0u
#define GFX11_BUF_OOB_STRUCTURED        1u
#define GFX11_BUF_OOB_DISABLED          2u
#define GFX11_BUF_OOB_RAW               3u

#define GFX11_BUF_WORD1_BASE_HI(x)      ((uint32_t)(x) & 0xFFFFu)
#define GFX11_BUF_WORD1_STRIDE(x)       (((uint32_t)(x) & 0x3FFFu) << 16)
#define GFX11_BUF_WORD1_SWIZZLE_EN(x)   (((uint32_t)(x) & 0x3u) << 30)

#define GFX11_BUF_WORD3_DST_SEL_X(x)    (((uint32_t)(x) & 0x7u) << 0)
#define GFX11_BUF_WORD3_DST_SEL_Y(x)    (((uint32_t)(x) & 0x7u) << 3)
#define GFX11_BUF_WORD3_DST_SEL_Z(x)    (((uint32_t)(x) & 0x7u) << 6)
#define GFX11_BUF_WORD3_DST_SEL_W(x)    (((uint32_t)(x) & 0x7u) << 9)
#define GFX11_BUF_WORD3_FORMAT(x)       (((uint32_t)(x) & 0x3Fu) << 12)
#define GFX11_BUF_WORD3_INDEX_STRIDE(x) (((uint32_t)(x) & 0x3u) << 21)
#define GFX11_BUF_WORD3_ADD_TID_EN(x)   (((uint32_t)(x) & 0x1u) << 23)
#define GFX11_BUF_WORD3_OOB_SELECT(x)   (((uint32_t)(x) & 0x3u) << 28)
#define GFX11_BUF_WORD3_TYPE(x)         (((uint32_t)(x) & 0x3u) << 30) /* must be 0 for buffer */

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_GFX11_REGS_H */
