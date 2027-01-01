/*
 * gfx11_gfx.h — Bounds-checked AMD GFX11.0.3 (RDNA3 / Phoenix) graphics PM4
 *               command builder, Image 2D SRD builder, and Sampler SRD builder.
 */

#ifndef NINPIA_METAL_GFX11_GFX_H
#define NINPIA_METAL_GFX11_GFX_H

#include <stdbool.h>
#include <stdint.h>

#include "gfx11_gfx_regs.h"
#include "gfx11_pm4.h"
#include "ninpia_htile_policy.h"
#include "ninpia_msaa_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Formats, filtering, and addressing enums
 * -------------------------------------------------------------------------- */
typedef enum {
    GFX11_FMT_BGRA8_UNORM   = 0,
    GFX11_FMT_RGBA8_UNORM   = 1,
    GFX11_FMT_RGBA16_FLOAT  = 2,
    GFX11_FMT_BGRA8_SRGB    = 3,
    GFX11_FMT_RGBA8_SRGB    = 4,
    GFX11_FMT_R8_UNORM      = 5,
    GFX11_FMT_RG8_UNORM     = 6,
    GFX11_FMT_R16_UNORM     = 7,
    GFX11_FMT_RG16_UNORM    = 8,
    GFX11_FMT_R16_FLOAT     = 9,
    GFX11_FMT_RG16_FLOAT    = 10,
    GFX11_FMT_R32_FLOAT     = 11,
    GFX11_FMT_R32_UINT      = 12,
    GFX11_FMT_RG32_FLOAT    = 13,
    GFX11_FMT_RGBA16_UNORM  = 14,
    GFX11_FMT_RGBA32_FLOAT  = 15,
    GFX11_FMT_RGB10A2_UNORM = 16,
    GFX11_FMT_BGR10A2_UNORM = 17,
    GFX11_FMT_A8_UNORM      = 18,
    GFX11_FMT_R8_SNORM      = 19,
    GFX11_FMT_R8_UINT       = 20,
    GFX11_FMT_R8_SINT       = 21,
    GFX11_FMT_RG8_SNORM     = 22,
    GFX11_FMT_RG8_UINT      = 23,
    GFX11_FMT_RG8_SINT      = 24,
    GFX11_FMT_RGBA8_SNORM   = 25,
    GFX11_FMT_RGBA8_UINT    = 26,
    GFX11_FMT_RGBA8_SINT    = 27,
    GFX11_FMT_R16_SNORM     = 28,
    GFX11_FMT_R16_UINT      = 29,
    GFX11_FMT_R16_SINT      = 30,
    GFX11_FMT_RG16_SNORM    = 31,
    GFX11_FMT_RG16_UINT     = 32,
    GFX11_FMT_RG16_SINT     = 33,
    GFX11_FMT_RGBA16_SNORM  = 34,
    GFX11_FMT_RGBA16_UINT   = 35,
    GFX11_FMT_RGBA16_SINT   = 36,
    GFX11_FMT_R32_SINT      = 37,
    GFX11_FMT_RG32_UINT     = 38,
    GFX11_FMT_RG32_SINT     = 39,
    GFX11_FMT_RGBA32_UINT   = 40,
    GFX11_FMT_RGBA32_SINT   = 41,
    GFX11_FMT_RG11B10_FLOAT = 42,
    GFX11_FMT_RGB9E5_FLOAT  = 43,
    GFX11_FMT_RGB10A2_UINT  = 44,
    GFX11_FMT_R8_SRGB       = 45,
    GFX11_FMT_RG8_SRGB      = 46,
    /* M8A: Hardware 4x4 block-compressed formats (BC1-BC7, sampleable only) */
    GFX11_FMT_BC1_RGBA      = 47,
    GFX11_FMT_BC1_RGBA_SRGB = 48,
    GFX11_FMT_BC2_RGBA      = 49,
    GFX11_FMT_BC2_RGBA_SRGB = 50,
    GFX11_FMT_BC3_RGBA      = 51,
    GFX11_FMT_BC3_RGBA_SRGB = 52,
    GFX11_FMT_BC4_R_UNORM   = 53,
    GFX11_FMT_BC4_R_SNORM   = 54,
    GFX11_FMT_BC5_RG_UNORM  = 55,
    GFX11_FMT_BC5_RG_SNORM  = 56,
    GFX11_FMT_BC6H_RGB_FLOAT  = 57,
    GFX11_FMT_BC6H_RGB_UFLOAT = 58,
    GFX11_FMT_BC7_RGBA_UNORM  = 59,
    GFX11_FMT_BC7_RGBA_SRGB   = 60,
} gfx11_color_format_t;

typedef enum {
    GFX11_FILTER_NEAREST = 0,
    GFX11_FILTER_LINEAR  = 1,
} gfx11_sampler_filter_t;

typedef enum {
    GFX11_WRAP_CLAMP_TO_EDGE        = 0,
    GFX11_WRAP_REPEAT               = 1,
    GFX11_WRAP_MIRROR_REPEAT        = 2,
    GFX11_WRAP_MIRROR_CLAMP_TO_EDGE = 3,
    GFX11_WRAP_CLAMP_TO_BORDER      = 4,
} gfx11_sampler_wrap_t;

typedef enum {
    GFX11_BORDER_TRANS_BLACK  = 0,
    GFX11_BORDER_OPAQUE_BLACK = 1,
    GFX11_BORDER_OPAQUE_WHITE = 2,
    GFX11_BORDER_CUSTOM       = 3,
} gfx11_sampler_border_t;

typedef enum {
    GFX11_IMG_DIM_DEFAULT    = 0, /* Zero-init: legacy is_array ? 2D_ARRAY : 2D */
    GFX11_IMG_DIM_1D         = 1,
    GFX11_IMG_DIM_1D_ARRAY   = 2,
    GFX11_IMG_DIM_2D         = 3,
    GFX11_IMG_DIM_2D_ARRAY   = 4,
    GFX11_IMG_DIM_3D         = 5,
    GFX11_IMG_DIM_CUBE       = 6,
    GFX11_IMG_DIM_CUBE_ARRAY = 7,
    GFX11_IMG_DIM_2D_MSAA    = 8,
} gfx11_img_dim_t;

/* --------------------------------------------------------------------------
 * State descriptors
 * -------------------------------------------------------------------------- */
typedef struct {
    bool    enable;
    uint8_t write_mask;       /* MRT0 RGBA mask, bits [3:0] */
    uint8_t src_rgb;          /* GFX11_BLEND_* (0..18) */
    uint8_t dst_rgb;          /* GFX11_BLEND_* (0..18) */
    uint8_t op_rgb;           /* GFX11_COMB_* (0..4) */
    uint8_t src_a;            /* GFX11_BLEND_* (0..18) */
    uint8_t dst_a;            /* GFX11_BLEND_* (0..18) */
    uint8_t op_a;             /* GFX11_COMB_* (0..4) */
    float   const_color[4];   /* RGBA blend constant color */
    bool    emit_const_color; /* Emit CB_BLEND_RED..ALPHA */
    bool    force_opt_none;   /* Force SX_MRT_BLEND_OPT_NONE even when !enable (e.g. A2C) */
} gfx11_blend_state_t;

typedef struct {
    uint64_t z_va;           /* 256B-aligned when z_format != 0 */
    uint64_t s_va;           /* 256B-aligned when s_format != 0 */
    uint32_t width;          /* 1..16384 when z or s valid */
    uint32_t height;         /* 1..16384 when z or s valid */
    uint32_t z_format;       /* GFX11_DB_Z_* (0..3) */
    uint32_t z_swizzle_mode; /* GFX11 SW_MODE (0..31) */
    uint32_t s_format;       /* GFX11_DB_STENCIL_* (0..1) */
    uint32_t s_swizzle_mode; /* GFX11 SW_MODE (0..31) */
    bool     z_read_only;
    bool     s_read_only;
    uint32_t num_samples;    /* 0 or 1 = single-sample; 2 or 4 = MSAA */
    uint32_t mip_level;      /* DB_DEPTH_VIEW.MIPID (0..14) */
    uint32_t max_mip;        /* DB_Z_INFO.MAXMIP (0 = mip_level, else >= mip_level, <= 14) */
    uint32_t slice_start;    /* DB_DEPTH_VIEW.SLICE_START (0..8191) */
    uint32_t slice_max;      /* DB_DEPTH_VIEW.SLICE_MAX (0 = slice_start, else >= slice_start, <= 8191) */
    bool     htile_enabled;  /* GFX11 HTILE Hi-Z + Fast Z Clear (TILE_STENCIL_DISABLE=1) */
    bool     htile_decompress; /* DB_RENDER_CONTROL.DECOMPRESS_ENABLE=1 for Z expand pass */
    uint64_t htile_va;       /* 256B-aligned canonical GPU VA when htile_enabled=true */
    float    clear_depth;    /* DB_DEPTH_CLEAR (0x2802C) IEEE-754 float32 when htile_enabled=true */
    uint8_t  clear_stencil;  /* DB_STENCIL_CLEAR (0x28028) when htile_enabled=true */
} gfx11_depth_target_t;

typedef struct {
    bool    z_test_enable;
    bool    z_write_enable;
    uint8_t z_func;          /* 0..7 (V_028800_FRAG_*) */
    bool    stencil_enable;
    bool    backface_enable;
    uint8_t s_func_f;        /* 0..7 */
    uint8_t s_fail_f;        /* 0..15 (V_02842C_STENCIL_*) */
    uint8_t s_zpass_f;       /* 0..15 */
    uint8_t s_zfail_f;       /* 0..15 */
    uint8_t s_func_b;        /* 0..7 */
    uint8_t s_fail_b;        /* 0..15 */
    uint8_t s_zpass_b;       /* 0..15 */
    uint8_t s_zfail_b;       /* 0..15 */
    uint8_t s_read_mask;
    uint8_t s_write_mask;
    uint8_t s_ref_f;
    uint8_t s_ref_b;
    uint8_t s_read_mask_b;   /* Back-face read mask when has_back_masks=true */
    uint8_t s_write_mask_b;  /* Back-face write mask when has_back_masks=true */
    bool    has_back_masks;
} gfx11_depth_stencil_state_t;

typedef struct {
    uint64_t             base_va;      /* Must be non-zero, 256-byte aligned */
    uint32_t             width;        /* 1..16384 */
    uint32_t             height;       /* 1..16384 */
    uint32_t             pitch_pixels; /* Linear: >= width, pitch*bpe mult of 256; Tiled: 0 or <= 16384 */
    gfx11_color_format_t format;
    uint32_t             swizzle_mode; /* 0 = SW_LINEAR (default), else GFX11 SW_MODE (1..31) */
    uint32_t             epitch;       /* Optional addrlib epitch (GFX9-only; unused by GFX11 CB) */
    uint32_t             tile_swizzle; /* 0 for linear; GFX11 pipe_bank_xor << 2 OR'd with (va >> 8) */
    bool                 dcc_enabled;
    uint64_t             dcc_meta_va;
    uint64_t             dcc_meta_alignment; /* power of 2, >= 256 */
    uint8_t              dcc_pipe_aligned;
    uint8_t              dcc_independent_64b;
    uint8_t              dcc_independent_128b;
    uint8_t              dcc_max_comp_block;
    uint32_t             num_samples;  /* 0 or 1 = single-sample; 2 or 4 = MSAA */
    uint32_t             mip_level;    /* CB_COLOR_VIEW.MIP_LEVEL (0..14) */
    uint32_t             max_mip;      /* CB_COLOR_ATTRIB2.MAX_MIP (0 = mip_level, else >= mip_level, <= 14) */
    uint32_t             slice_start;  /* CB_COLOR_VIEW.SLICE_START (0..8191) */
    uint32_t             slice_max;    /* CB_COLOR_VIEW.SLICE_MAX (0 = slice_start, else >= slice_start, <= 8191) */
} gfx11_color_target_t;

typedef struct {
    uint64_t pgm_va;                     /* Must be non-zero, 256-byte aligned */
    uint32_t pgm_rsrc1;                  /* SPI_SHADER_PGM_RSRC1_GS (0xB228) */
    uint32_t pgm_rsrc2;                  /* SPI_SHADER_PGM_RSRC2_GS (0xB22C) */
    uint32_t pgm_rsrc3;                  /* SPI_SHADER_PGM_RSRC3_GS (0xB21C); 0 -> CU_EN(0xFFFF)|WAVE_LIMIT(0x3F) */
    uint32_t pgm_rsrc4;                  /* SPI_SHADER_PGM_RSRC4_GS (0xB204) */
    uint32_t max_vert_out;               /* VGT_GS_MAX_VERT_OUT (0x28B38), <= 2047 */
    uint32_t ge_max_output_per_subgroup; /* GE_MAX_OUTPUT_PER_SUBGROUP (0x287FC) */
    uint32_t ge_ngg_subgrp_cntl;         /* GE_NGG_SUBGRP_CNTL (0x28B4C) */
    uint32_t ge_cntl;                    /* GE_CNTL (0x3096C) */
    uint32_t ge_pc_alloc;                /* GE_PC_ALLOC (0x30980) */
    uint32_t pa_cl_vs_out_cntl;          /* PA_CL_VS_OUT_CNTL (0x2881C) */
    uint32_t spi_vs_out_config;          /* SPI_VS_OUT_CONFIG (0x286C4) */
    uint32_t spi_shader_pos_format;      /* SPI_SHADER_POS_FORMAT (0x2870C); 0 -> POS0_4COMP */
    uint32_t vgt_gs_out_prim_type;       /* VGT_GS_OUT_PRIM_TYPE (uconfig 0x30998), default GFX11_OUTPRIM_TRISTRIP */
    uint32_t vgt_primitiveid_en;         /* VGT_PRIMITIVEID_EN (0x28A84) */
    bool     wave32;                     /* Sets VGT_SHADER_STAGES_EN.GS_W32_EN */
    bool     passthrough;                /* Sets PRIMGEN_PASSTHRU_EN */
    bool     passthrough_no_msg;         /* Sets PRIMGEN_PASSTHRU_NO_MSG */
    bool     is_mesh;                    /* M9D: GFX11 NGG Fast-Launch-2 Mesh Shader */
    uint32_t spi_shader_idx_format;      /* 0 -> 1COMP, else explicit (e.g. 2COMP) */
    uint32_t spi_shader_gs_meshlet_dim;  /* SPI_SHADER_GS_MESHLET_DIM (0xB2B0) */
    uint32_t spi_shader_gs_meshlet_exp_alloc; /* SPI_SHADER_GS_MESHLET_EXP_ALLOC (0xB2B4) */
    uint32_t user_data[16];              /* SPI_SHADER_USER_DATA_GS_0..15 (0xB230..0xB26C) */
    uint32_t num_user_data;              /* 0..16 */
} gfx11_ngg_state_t;

typedef struct {
    uint64_t pgm_va;               /* Must be non-zero, 256-byte aligned */
    uint32_t pgm_rsrc1;            /* SPI_SHADER_PGM_RSRC1_PS (0xB028) */
    uint32_t pgm_rsrc2;            /* SPI_SHADER_PGM_RSRC2_PS (0xB02C) */
    uint32_t pgm_rsrc3;            /* SPI_SHADER_PGM_RSRC3_PS (0xB01C); 0 -> CU_EN(0xFFFF)|WAVE_LIMIT(0x3F)|LDS_GROUP_SIZE(1) */
    uint32_t pgm_rsrc4;            /* SPI_SHADER_PGM_RSRC4_PS (0xB004) */
    uint32_t spi_ps_input_ena;     /* SPI_PS_INPUT_ENA (0x286CC) */
    uint32_t spi_ps_input_addr;    /* SPI_PS_INPUT_ADDR (0x286D0) */
    uint32_t spi_ps_in_control;    /* SPI_PS_IN_CONTROL (0x286D8) */
    uint32_t ps_input_cntl[32];    /* SPI_PS_INPUT_CNTL_0..31 (0x28644..0x286C0) */
    uint32_t num_ps_inputs;        /* 0..32 */
    uint32_t spi_shader_z_format;  /* SPI_SHADER_Z_FORMAT (0x28710) */
    uint32_t spi_shader_col_format;/* SPI_SHADER_COL_FORMAT (0x28714) */
    uint32_t cb_shader_mask;       /* CB_SHADER_MASK (0x2823C) */
    uint32_t db_shader_control;    /* DB_SHADER_CONTROL (0x2880C) */
    uint32_t pa_sc_shader_control; /* PA_SC_SHADER_CONTROL (0x28C40) */
    uint32_t pa_sc_aa_config;      /* PA_SC_AA_CONFIG (0x28BE0) */
    uint32_t user_data[16];        /* SPI_SHADER_USER_DATA_PS_0..15 (0xB030..0xB06C) */
    uint32_t num_user_data;        /* 0..16 */
} gfx11_ps_state_t;

typedef struct {
    uint64_t             base_va;      /* Must be non-zero, 256-byte aligned */
    uint32_t             width;        /* 1..16384 */
    uint32_t             height;       /* 1..16384 */
    uint32_t             pitch_pixels; /* Linear: >= width, pitch*bpe mult of 256; Tiled: 0 or <= 16384 */
    gfx11_color_format_t format;
    uint32_t             array_layers; /* 0 or 1 for 2D; 1..2048 when is_array=true */
    bool                 is_array;     /* true -> SQ_RSRC_IMG_2D_ARRAY (natural 256B linear pitch) */
    uint32_t             swizzle_mode; /* 0 = SW_LINEAR (default), else GFX11 SW_MODE (1..31) */
    uint32_t             epitch;       /* Optional addrlib epitch (GFX9-only; unused by GFX11 SRD) */
    uint32_t             tile_swizzle; /* 0 for linear; GFX11 pipe_bank_xor << 2 OR'd with (va >> 8) */
    bool                 dcc_enabled;
    uint64_t             dcc_meta_va;
    uint64_t             dcc_meta_alignment; /* power of 2, >= 256 */
    uint8_t              dcc_pipe_aligned;
    uint8_t              dcc_independent_64b;
    uint8_t              dcc_independent_128b;
    uint8_t              dcc_max_comp_block;
    bool                 dcc_write_compress_enable;
    gfx11_img_dim_t      dim;          /* 0 = legacy is_array ? 2D_ARRAY : 2D */
    uint32_t             depth;        /* 3D depth (0/1 for non-3D; 1..2048 for 3D) */
    uint32_t             base_array;   /* BASE_ARRAY (0..16383); first slice for UAV 3D */
    uint32_t             base_level;   /* BASE_LEVEL (0..14) */
    uint32_t             num_levels;   /* Total mip levels (0 or 1 = single; 1..15) */
    uint32_t             last_level;   /* 0 = num_levels - 1 (or 0); else explicit last_level */
    uint32_t             num_samples;  /* 0 or 1 = single-sample; 2 or 4 = MSAA */
    bool                 uav3d;        /* 3D storage image: sets ARRAY_PITCH(1) in Word 5 */
    bool                 is_storage;   /* Cube/CubeArray storage image -> SQ_RSRC_IMG_2D_ARRAY */
    bool                 has_swizzle;  /* Compose swizzle[0..3] (GFX11_SQ_SEL_*) on top of format swizzle */
    uint8_t              swizzle[4];
} gfx11_image2d_desc_t;

typedef struct {
    bool                 has_rt;
    gfx11_color_format_t format;
    uint8_t              write_mask;   /* RGBA mask, bits [3:0] */
} gfx11_rbplus_mrt_t;

typedef struct {
    gfx11_sampler_filter_t min_filter;
    gfx11_sampler_filter_t mag_filter;
    gfx11_sampler_wrap_t   wrap_u;
    gfx11_sampler_wrap_t   wrap_v;
    bool                   unnormalized_coords;
    gfx11_sampler_border_t border_color;
    gfx11_sampler_wrap_t   wrap_w;
    bool                   has_wrap_w;
    uint8_t                mip_filter;
    float                  min_lod;
    float                  max_lod;
    bool                   has_lod_clamp;
    bool                   enable_cube_wrap;
    uint8_t                compare_func;   /* 0..7 (V_008F30_SQ_TEX_DEPTH_COMPARE_*) */
    bool                   compare_enable;
    uint8_t                max_anisotropy; /* 0 or 1 = off; 2..16 = anisotropic */
    uint16_t               border_color_ptr; /* 0..4095 custom TA_BC table index when GFX11_BORDER_CUSTOM */
} gfx11_sampler_desc_t;

/* --------------------------------------------------------------------------
 * Low-level graphics PM4 emitters (return 0 or negative errno, all-or-nothing)
 * -------------------------------------------------------------------------- */
int pm4_emit_set_context_reg(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                             const uint32_t *vals, uint32_t count);
int pm4_emit_set_context_reg_1(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                               uint32_t val);

int pm4_emit_set_uconfig_reg(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                             const uint32_t *vals, uint32_t count);
int pm4_emit_set_uconfig_reg_1(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                               uint32_t val);

int pm4_emit_context_control(pm4_cmdbuf_t *cb, bool load_enable,
                             bool shadow_enable);
int pm4_emit_clear_state(pm4_cmdbuf_t *cb);
int pm4_emit_event_write(pm4_cmdbuf_t *cb, uint32_t event_type,
                         uint32_t event_index);
int pm4_emit_pfp_sync_me(pm4_cmdbuf_t *cb);

/* Flushes & invalidates CB/DB/DCC/L1/L2 caches using Mesa 26.2 GFX11 PWS
 * RELEASE_MEM + ACQUIRE_MEM(PWS CP_PFP) + PFP_SYNC_ME (20 dwords total). */
int pm4_emit_gfx_flush_cb_db(pm4_cmdbuf_t *cb);

/* Intra-IB Hot-GL2 variant of CB/DB/DCC flush & L0/L1 invalidation (20 dwords total):
 * flushes CB/DB/metadata into unified GL2 and invalidates shader L0/L1/GLK/GLM
 * WITHOUT evicting GL2 (omits GL2_WB | GL2_INV) so subsequent passes/shaders hit hot GL2. */
int pm4_emit_gfx_flush_cb_db_hot_gl2(pm4_cmdbuf_t *cb);

/* Non-PWS memory-fence variant of CB/DB/DCC/L1/L2 flush & wait (19 dwords total):
 * EVENT_WRITE(FLUSH_AND_INV_CB_META) + RELEASE_MEM(VALUE_32BIT -> fence_va) +
 * WAIT_REG_MEM(PFP, EQUAL, fence_va, fence_val) + PFP_SYNC_ME. */
int pm4_emit_gfx_flush_cb_db_mem(pm4_cmdbuf_t *cb, uint64_t fence_va,
                                 uint32_t fence_val);

/* Intra-IB Hot-GL2 non-PWS memory-fence CB/DB/DCC flush & L0/L1 invalidation (19 dwords):
 * omits GL2_WB | GL2_INV so subsequent passes/shaders hit unified GL2 directly. */
int pm4_emit_gfx_flush_cb_db_mem_hot_gl2(pm4_cmdbuf_t *cb, uint64_t fence_va,
                                         uint32_t fence_val);

/* GFX11 GE Attribute Ring setup with mandatory BOTTOM_OF_PIPE_TS EOP idle wait
 * before reprogramming 0x31110..0x3111C (Mesa radv_queue.c:616-624; 23 dwords total):
 * RELEASE_MEM(BOTTOM_OF_PIPE_TS, VALUE_32BIT -> fence_va)(8) +
 * WAIT_REG_MEM(PFP, MEM_SPACE, EQUAL)(7) +
 * SET_UCONFIG_REG(0x31110..0x3111C)(6) + PFP_SYNC_ME(2). */
int pm4_emit_gfx11_attr_ring_eop(pm4_cmdbuf_t *cb, uint64_t attr_va,
                                 uint32_t attr_size, uint64_t fence_va,
                                 uint32_t fence_val);

/* Pads a GFX IB to an 8-dword (32-byte) boundary with PKT3_NOP_PAD (0xFFFF1000),
 * matching Mesa ac_gpu_info.c:465 (ib_pad_dw_mask = 0x7). */
int pm4_pad_ib_8dw(pm4_cmdbuf_t *cb);

/* --------------------------------------------------------------------------
 * High-level GFX11.0.3 graphics state & draw emitters
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_preamble(pm4_cmdbuf_t *cb);

/* Programs GFX11 custom border color base address (256B-aligned canonical GPU VA):
 *   - pm4_emit_gfx11_border_color_base: TA_BC_BASE_ADDR/HI (context reg 0x28080/0x28084)
 *   - pm4_emit_compute_border_color_base: TA_CS_BC_BASE_ADDR/HI (uconfig reg 0x30E00/0x30E04) */
int pm4_emit_gfx11_border_color_base(pm4_cmdbuf_t *cb, uint64_t border_color_va);
int pm4_emit_compute_border_color_base(pm4_cmdbuf_t *cb, uint64_t border_color_va);

int pm4_emit_gfx11_viewport_scissor(pm4_cmdbuf_t *cb, uint32_t width,
                                    uint32_t height, bool flip_y);

int pm4_emit_gfx11_color_target0(pm4_cmdbuf_t *cb,
                                 const gfx11_color_target_t *ct);

int pm4_emit_gfx11_color_target_mrt(pm4_cmdbuf_t *cb, uint32_t mrt_idx,
                                    const gfx11_color_target_t *ct);

int pm4_emit_gfx11_ngg_state(pm4_cmdbuf_t *cb, const gfx11_ngg_state_t *gs);
int pm4_emit_gfx11_ngg_state_diff(pm4_cmdbuf_t *cb, const gfx11_ngg_state_t *gs,
                                  const gfx11_ngg_state_t *prev);

int pm4_emit_gfx11_ps_state(pm4_cmdbuf_t *cb, const gfx11_ps_state_t *ps);
int pm4_emit_gfx11_ps_state_diff(pm4_cmdbuf_t *cb, const gfx11_ps_state_t *ps,
                                 const gfx11_ps_state_t *prev);

int pm4_emit_gfx11_draw_index_auto(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                   uint32_t vertex_count,
                                   uint32_t instance_count);

int pm4_emit_gfx11_draw_index_auto_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                      uint32_t vertex_count,
                                      uint32_t instance_count,
                                      bool emit_prim_type,
                                      bool emit_num_instances);

int pm4_emit_gfx11_draw_indexed(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                bool is_u32, uint64_t index_va,
                                uint32_t max_index_count,
                                uint32_t index_count,
                                uint32_t instance_count);

int pm4_emit_gfx11_draw_indexed_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                   bool is_u32, uint64_t index_va,
                                   uint32_t max_index_count,
                                   uint32_t index_count,
                                   uint32_t instance_count,
                                   bool emit_reset_indx,
                                   bool emit_prim_type,
                                   bool emit_index_type,
                                   bool emit_num_instances);

int pm4_emit_gfx11_draw_indirect_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                    uint64_t indirect_va,
                                    uint32_t vtx_base_sgpr_reg,
                                    uint32_t inst_base_sgpr_reg);

int pm4_emit_gfx11_draw_indexed_indirect_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                            bool is_u32, uint64_t index_va,
                                            uint32_t max_index_count,
                                            uint64_t indirect_va,
                                            uint32_t vtx_base_sgpr_reg,
                                            uint32_t inst_base_sgpr_reg);

int pm4_emit_gfx11_draw_indirect(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                 uint64_t indirect_va,
                                 uint32_t vtx_base_sgpr_reg,
                                 bool has_base_instance);

int pm4_emit_gfx11_draw_indexed_indirect(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                         bool is_u32, uint64_t index_va,
                                         uint32_t max_index_count,
                                         uint64_t indirect_va,
                                         uint32_t vtx_base_sgpr_reg,
                                         bool has_base_instance);

int pm4_emit_gfx11_dispatch_mesh_direct(pm4_cmdbuf_t *cb,
                                        uint32_t grid_x,
                                        uint32_t grid_y,
                                        uint32_t grid_z);

int pm4_emit_gfx11_dispatch_mesh_indirect(pm4_cmdbuf_t *cb,
                                          uint64_t indirect_va,
                                          uint32_t xyz_dim_sgpr_reg);

int pm4_emit_gfx11_blend_state(pm4_cmdbuf_t *cb,
                               const gfx11_blend_state_t *bs);

int pm4_emit_gfx11_blend_state_mrt(pm4_cmdbuf_t *cb,
                                   const gfx11_blend_state_t *bs,
                                   uint32_t num_mrts);

int pm4_emit_gfx11_rbplus_state(pm4_cmdbuf_t *cb, bool has_rt,
                                gfx11_color_format_t fmt,
                                uint32_t spi_col_fmt, uint8_t write_mask);

int pm4_emit_gfx11_rbplus_state_mrt(pm4_cmdbuf_t *cb,
                                    const gfx11_rbplus_mrt_t *mrts,
                                    uint32_t num_mrts,
                                    uint32_t spi_col_fmt);

/* Returns PA_SC_AA_CONFIG for supported sample counts (1 -> 0, 2, 4, 8), with optional custom MSAA state. */
uint32_t gfx11_pa_sc_aa_config_for_samples_ex(uint32_t samples,
                                              const ninpia_custom_msaa_t *custom);
uint32_t gfx11_pa_sc_aa_config_for_samples(uint32_t samples);

int pm4_emit_gfx11_msaa_state_ex(pm4_cmdbuf_t *cb,
                                 uint32_t samples,
                                 const ninpia_custom_msaa_t *custom);
int pm4_emit_gfx11_msaa_state(pm4_cmdbuf_t *cb, uint32_t samples);

int pm4_emit_gfx11_depth_target(pm4_cmdbuf_t *cb,
                                const gfx11_depth_target_t *dt);

int pm4_emit_gfx11_depth_stencil_state(pm4_cmdbuf_t *cb,
                                       const gfx11_depth_stencil_state_t *ds);

/* --------------------------------------------------------------------------
 * GFX11 Image 2D & Sampler SRD builders (return 0 or -EINVAL)
 * -------------------------------------------------------------------------- */
int gfx11_make_image2d_srd(uint32_t srd[8], const gfx11_image2d_desc_t *desc);
int gfx11_make_sampler_srd(uint32_t srd[4], const gfx11_sampler_desc_t *desc);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_GFX11_GFX_H */
