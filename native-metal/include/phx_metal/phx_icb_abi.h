/*
 * phx_icb_abi.h — Shared binary layout for PhxNativeMetal Indirect Command
 *                 Buffers (M9A). Shared by CPU indirect encoders, AIR->NIR
 *                 GPU-encoding intrinsics, and PM4 command expansion.
 */
#ifndef PHX_METAL_ICB_ABI_H
#define PHX_METAL_ICB_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PHX_ICB_MAGIC                0x50485849u /* 'PHXI' */
#define PHX_ICB_HEADER_BYTES         256u
#define PHX_ICB_SLOT_SHIFT           10u
#define PHX_ICB_SLOT_SIZE            (1u << PHX_ICB_SLOT_SHIFT) /* 1024 bytes */
#define PHX_ICB_MAX_BUFS             32u
#define PHX_ICB_MAX_TG_MEM           32u
#define PHX_ICB_MAX_COMMANDS         65536u
#define PHX_ICB_STRIDE_UNSET         0xFFFFFFFFu
#define PHX_ICB_DEFAULT_RAW_BUF_SIZE 0x7FFFFFFFull

/* PhxIcbSlot.cmd_type */
#define PHX_ICB_CMD_EMPTY            0u
#define PHX_ICB_CMD_DRAW             1u
#define PHX_ICB_CMD_DRAW_INDEXED     2u
#define PHX_ICB_CMD_DISPATCH_TG      3u
#define PHX_ICB_CMD_DISPATCH_THREADS 4u
#define PHX_ICB_CMD_DRAW_PATCHES     5u
#define PHX_ICB_CMD_DRAW_IDX_PATCHES 6u
#define PHX_ICB_CMD_DRAW_MESH_TG     7u
#define PHX_ICB_CMD_DRAW_MESH_TH     8u

/* PhxIcbSlot.flags */
#define PHX_ICB_FLAG_BARRIER         (1u << 0)
#define PHX_ICB_FLAG_HAS_PSO         (1u << 1)
#define PHX_ICB_FLAG_HAS_DSS         (1u << 2)
#define PHX_ICB_FLAG_HAS_DEPTH_BIAS  (1u << 3)
#define PHX_ICB_FLAG_HAS_DEPTH_CLIP  (1u << 4)
#define PHX_ICB_FLAG_HAS_CULL        (1u << 5)
#define PHX_ICB_FLAG_HAS_WINDING     (1u << 6)
#define PHX_ICB_FLAG_HAS_FILL        (1u << 7)
#define PHX_ICB_FLAG_HAS_STAGE_IN    (1u << 8)
#define PHX_ICB_FLAG_INDEX_U32       (1u << 9)

/* Byte offsets into PhxIcbHeader (at icb_gpu_va + 0) */
#define PHX_ICB_HDR_OFF_MAX_CMDS     0u
#define PHX_ICB_HDR_OFF_CMD_TYPES    4u
#define PHX_ICB_HDR_OFF_MAGIC        8u

/* Byte offsets into PhxIcbSlot (at icb_gpu_va + 256 + idx * 1024) */
#define PHX_ICB_OFF_CMD_TYPE         0u
#define PHX_ICB_OFF_FLAGS            4u
#define PHX_ICB_OFF_PSO_ID           8u
#define PHX_ICB_OFF_PRIM_TYPE        16u
#define PHX_ICB_OFF_COUNT_OR_GX      20u
#define PHX_ICB_OFF_START_OR_GY      24u
#define PHX_ICB_OFF_INST_OR_GZ       28u
#define PHX_ICB_OFF_BASE_INST_OR_TX  32u
#define PHX_ICB_OFF_TY               36u
#define PHX_ICB_OFF_TZ               40u
#define PHX_ICB_OFF_INDEX_MAX_COUNT  44u
#define PHX_ICB_OFF_INDEX_BUF_VA     48u
#define PHX_ICB_OFF_BUF_MASK         56u
#define PHX_ICB_OFF_FS_OR_TG_MASK    60u
#define PHX_ICB_OFF_STRIDE_MASK      64u
#define PHX_ICB_OFF_CULL_MODE        68u
#define PHX_ICB_OFF_FRONT_WINDING    72u
#define PHX_ICB_OFF_FILL_MODE        76u
#define PHX_ICB_OFF_DEPTH_CLIP_MODE  80u
#define PHX_ICB_OFF_DEPTH_BIAS       84u
#define PHX_ICB_OFF_DEPTH_SLOPE      88u
#define PHX_ICB_OFF_DEPTH_CLAMP      92u
#define PHX_ICB_OFF_DSS_ID           96u
#define PHX_ICB_OFF_EXTRA_A          104u
#define PHX_ICB_OFF_EXTRA_B          108u
#define PHX_ICB_OFF_EXTRA_VA         112u
#define PHX_ICB_OFF_RESERVED         120u
#define PHX_ICB_OFF_BUF_VA           128u  /* uint64_t[32] (256B): VS or Kernel buffers */
#define PHX_ICB_OFF_FS_BUF_VA        384u  /* uint64_t[32] (256B): FS buffers (render) */
#define PHX_ICB_OFF_TG_MEM_LEN       384u  /* uint32_t[32] (128B): TG mem lengths (compute) */
#define PHX_ICB_OFF_STAGE_IN_ORIGIN  512u  /* uint32_t[3]  ( 12B): stage-in origin (compute) */
#define PHX_ICB_OFF_STAGE_IN_SIZE    524u  /* uint32_t[3]  ( 12B): stage-in size (compute) */
#define PHX_ICB_OFF_BUF_STRIDE       640u  /* uint32_t[32] (128B): dynamic attr stride */
#define PHX_ICB_OFF_BUF_SIZE         768u  /* uint32_t[32] (128B): VS/Kernel buf size */
#define PHX_ICB_OFF_FS_BUF_SIZE      896u  /* uint32_t[32] (128B): FS buf size */

typedef struct phx_icb_header {
    uint32_t max_cmds;
    uint32_t command_types;
    uint32_t magic;
    uint32_t pad[61];
} phx_icb_header_t;

typedef struct phx_icb_slot {
    uint32_t cmd_type;         /* +0 */
    uint32_t flags;            /* +4 */
    uint64_t pso_id;           /* +8 */
    uint32_t prim_type;        /* +16 */
    uint32_t count_or_gx;      /* +20 */
    uint32_t start_or_gy;      /* +24 (baseVertex as uint32_t for drawIndexed) */
    uint32_t inst_or_gz;       /* +28 */
    uint32_t base_inst_or_tx;  /* +32 */
    uint32_t ty;               /* +36 */
    uint32_t tz;               /* +40 */
    uint32_t index_max_count;  /* +44 */
    uint64_t index_buf_va;     /* +48 */
    uint32_t buf_mask;         /* +56 */
    uint32_t fs_or_tg_mask;    /* +60 */
    uint32_t stride_mask;      /* +64 */
    uint32_t cull_mode;        /* +68 */
    uint32_t front_winding;    /* +72 */
    uint32_t fill_mode;        /* +76 */
    uint32_t depth_clip_mode;  /* +80 */
    float    depth_bias;       /* +84 */
    float    depth_bias_slope; /* +88 */
    float    depth_bias_clamp; /* +92 */
    uint64_t dss_id;           /* +96 */
    uint32_t extra_a;          /* +104 */
    uint32_t extra_b;          /* +108 */
    uint64_t extra_va;         /* +112 */
    uint64_t reserved;         /* +120 */
    uint64_t buf_va[PHX_ICB_MAX_BUFS]; /* +128..+383 */
    union {
        uint64_t fs_buf_va[PHX_ICB_MAX_BUFS]; /* +384..+639 */
        struct {
            uint32_t tg_mem_len[PHX_ICB_MAX_TG_MEM]; /* +384..+511 */
            uint32_t stage_in_origin[3];             /* +512..+523 */
            uint32_t stage_in_size[3];               /* +524..+535 */
            uint32_t compute_pad[26];                /* +536..+639 */
        } compute;
    } stage2;
    uint32_t buf_stride[PHX_ICB_MAX_BUFS];  /* +640..+767 */
    uint32_t buf_size[PHX_ICB_MAX_BUFS];    /* +768..+895 */
    uint32_t fs_buf_size[PHX_ICB_MAX_BUFS]; /* +896..+1023 */
} phx_icb_slot_t;

#ifdef __cplusplus
static_assert(sizeof(phx_icb_header_t) == PHX_ICB_HEADER_BYTES, "phx_icb_header_t size mismatch");
static_assert(sizeof(phx_icb_slot_t) == PHX_ICB_SLOT_SIZE, "phx_icb_slot_t size mismatch");
static_assert(offsetof(phx_icb_slot_t, buf_va) == PHX_ICB_OFF_BUF_VA, "buf_va offset");
static_assert(offsetof(phx_icb_slot_t, stage2.fs_buf_va) == PHX_ICB_OFF_FS_BUF_VA, "fs_buf_va offset");
static_assert(offsetof(phx_icb_slot_t, stage2.compute.tg_mem_len) == PHX_ICB_OFF_TG_MEM_LEN, "tg_mem_len offset");
static_assert(offsetof(phx_icb_slot_t, stage2.compute.stage_in_origin) == PHX_ICB_OFF_STAGE_IN_ORIGIN, "stage_in_origin offset");
static_assert(offsetof(phx_icb_slot_t, stage2.compute.stage_in_size) == PHX_ICB_OFF_STAGE_IN_SIZE, "stage_in_size offset");
static_assert(offsetof(phx_icb_slot_t, buf_stride) == PHX_ICB_OFF_BUF_STRIDE, "buf_stride offset");
static_assert(offsetof(phx_icb_slot_t, buf_size) == PHX_ICB_OFF_BUF_SIZE, "buf_size offset");
static_assert(offsetof(phx_icb_slot_t, fs_buf_size) == PHX_ICB_OFF_FS_BUF_SIZE, "fs_buf_size offset");
#endif

#ifdef __cplusplus
}
#endif

#endif /* PHX_METAL_ICB_ABI_H */
