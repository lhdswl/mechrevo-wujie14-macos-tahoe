/*
 * ninpia_gfx_compiler.h — Public C11/C++20 API for compiling Metal/AIR & built-in
 *                      NIR graphics shaders (GFX11 NGG VS + PS) via Mesa 26.2 ACO.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO LLVM. ZERO libdrm. ZERO libelf.
 *
 * Unified GFX11 Resource Table ABI (canonical 64-bit GPU VA pointer):
 *   VS (NGG merged ES/GS):
 *     s[0:1] = SPI_SHADER_USER_DATA_ADDR_LO/HI_GS (0xB208/0xB20C) [hardware system slot]
 *     s2..s7 = gs_tg_info, merged_wave_info, tess_offchip_offset, gs_attr_offset, null, null
 *     s[8:9] = SPI_SHADER_USER_DATA_GS_0..1 (0xB230/0xB234) = res_table_va (user_sgpr 0..1)
 *   PS:
 *     s[0:1] = SPI_SHADER_USER_DATA_PS_0..1 (0xB030/0xB034) = res_table_va (user_sgpr 0..1)
 *
 *   Layout at res_table_va:
 *     +0    + slot * 8      (slot 0..31):   uint64_t canonical buffer GPU VA
 *     +256  + slot * 8      (slot 0..31):   uint64_t buffer byte size
 *     +512  + tex_slot * 32 (slot 0..127):  uint32_t[8] 256-bit GFX11 Image SRD
 *     +4608 + samp_slot * 16(slot 0..15):   uint32_t[4] 128-bit GFX11 Sampler SRD
 *     +4864                 (16 bytes):     uint32_t[4] 128-bit GFX11 Attr Ring SRD (NGG VS)
 *     +4928 + ismp * 16     (slot 0..15):   uint32_t[4] 128-bit GFX11 Inline constexpr Sampler SRD
 *     +5184 + mrt * 32      (slot 0..7):    uint32_t[8] 256-bit GFX11 FB-fetch [[color(0..7)]] SRD (PS)
 *     +5440 + slot * 4      (slot 0..31):   uint32_t dynamic vertex attribute stride (VS)
 */

#ifndef NINPIA_METAL_PHX_GFX_COMPILER_H
#define NINPIA_METAL_PHX_GFX_COMPILER_H

#include "ninpia_metal/ninpia_compiler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_GFX_MAX_BUF_SLOTS      32u
#define NINPIA_GFX_MAX_TEX_SLOTS         128u
#define NINPIA_GFX_MAX_SAMP_SLOTS        16u
#define NINPIA_GFX_MAX_INLINE_SAMP_SLOTS 16u
#define NINPIA_GFX_MAX_VARYINGS          32u
#define NINPIA_GFX_MAX_VERTEX_ATTRS      31u
#define NINPIA_VTX_STRIDE_DYNAMIC        0xFFFFFFFFu
#define NINPIA_GFX_IMAGE_MASK_WORDS      4u

#define NINPIA_RES_TABLE_BUF_VA_OFF           0u     /*  32 * 8B  =  256B */
#define NINPIA_RES_TABLE_BUF_SIZE_OFF         256u   /*  32 * 8B  =  256B */
#define NINPIA_RES_TABLE_TEX_SRD_OFF          512u   /* 128 * 32B = 4096B */
#define NINPIA_RES_TABLE_SAMP_SRD_OFF         4608u  /*  16 * 16B =  256B */
#define NINPIA_RES_TABLE_ATTR_SRD_OFF         4864u  /*   1 * 16B =   16B */
#define NINPIA_RES_TABLE_INLINE_SAMP_SRD_OFF  4928u  /*  16 * 16B =  256B */
#define NINPIA_RES_TABLE_FBFETCH_SRD_OFF      5184u  /*   8 * 32B =  256B (32B aligned) */
#define NINPIA_RES_TABLE_VTX_STRIDE_OFF       5440u  /*  32 * 4B  =  128B (VS-only) */
#define NINPIA_RES_TABLE_DYN_TG_BASE_OFF      5440u  /*  32 * 4B  =  128B (CS-only alias: dynamic [[threadgroup(0..31)]] LDS byte bases) */
#define NINPIA_RES_TABLE_TESS_INFO_OFF        5568u  /*  M9C tess info (VS-only): u64 vtxVA, u64 cpIdxVA, u32 numCP, u32 cpIdxType */
#define NINPIA_RES_TABLE_COMPUTE_STAGE_IN_OFF 5568u  /*  v73 Compute [[stage_in]] alias (CS-only): u32 origin[3], u32 has_region, u32 size[3], u32 pad */
#define NINPIA_RES_TABLE_COMPUTE_GRID_OFF     5600u  /*  Compute/Object dispatchThreads: u32 gridThreads[3], u32 pad (0 on uniform) */
#define NINPIA_RES_TABLE_IMAGEBLOCK_OFF       5616u  /*  M12A Compute imageblock: u32 width, u32 height, u32 dyn_shared_base, u32 stride */
#define NINPIA_RES_TABLE_MIN_BYTES            5632u

typedef enum ninpia_vertex_format {
    NINPIA_VTX_FMT_INVALID       = 0,
    NINPIA_VTX_FMT_FLOAT         = 1,
    NINPIA_VTX_FMT_FLOAT2        = 2,
    NINPIA_VTX_FMT_FLOAT3        = 3,
    NINPIA_VTX_FMT_FLOAT4        = 4,
    NINPIA_VTX_FMT_HALF2         = 5,
    NINPIA_VTX_FMT_HALF4         = 6,
    NINPIA_VTX_FMT_UCHAR4_NORM   = 7,
    NINPIA_VTX_FMT_UINT          = 8,
    NINPIA_VTX_FMT_UINT2         = 9,
    NINPIA_VTX_FMT_UINT4         = 10,
    NINPIA_VTX_FMT_INT           = 11,
    NINPIA_VTX_FMT_INT2          = 12,
    NINPIA_VTX_FMT_INT4          = 13,
    /* M7C expanded Mac2 vertex formats */
    NINPIA_VTX_FMT_HALF          = 14,
    NINPIA_VTX_FMT_HALF3         = 15,
    NINPIA_VTX_FMT_UINT3         = 16,
    NINPIA_VTX_FMT_INT3          = 17,
    NINPIA_VTX_FMT_UCHAR         = 18,
    NINPIA_VTX_FMT_UCHAR2        = 19,
    NINPIA_VTX_FMT_UCHAR3        = 20,
    NINPIA_VTX_FMT_UCHAR4        = 21,
    NINPIA_VTX_FMT_CHAR          = 22,
    NINPIA_VTX_FMT_CHAR2         = 23,
    NINPIA_VTX_FMT_CHAR3         = 24,
    NINPIA_VTX_FMT_CHAR4         = 25,
    NINPIA_VTX_FMT_UCHAR_NORM    = 26,
    NINPIA_VTX_FMT_UCHAR2_NORM   = 27,
    NINPIA_VTX_FMT_UCHAR3_NORM   = 28,
    NINPIA_VTX_FMT_CHAR_NORM     = 29,
    NINPIA_VTX_FMT_CHAR2_NORM    = 30,
    NINPIA_VTX_FMT_CHAR3_NORM    = 31,
    NINPIA_VTX_FMT_CHAR4_NORM    = 32,
    NINPIA_VTX_FMT_USHORT        = 33,
    NINPIA_VTX_FMT_USHORT2       = 34,
    NINPIA_VTX_FMT_USHORT3       = 35,
    NINPIA_VTX_FMT_USHORT4       = 36,
    NINPIA_VTX_FMT_SHORT         = 37,
    NINPIA_VTX_FMT_SHORT2        = 38,
    NINPIA_VTX_FMT_SHORT3        = 39,
    NINPIA_VTX_FMT_SHORT4        = 40,
    NINPIA_VTX_FMT_USHORT_NORM   = 41,
    NINPIA_VTX_FMT_USHORT2_NORM  = 42,
    NINPIA_VTX_FMT_USHORT3_NORM  = 43,
    NINPIA_VTX_FMT_USHORT4_NORM  = 44,
    NINPIA_VTX_FMT_SHORT_NORM    = 45,
    NINPIA_VTX_FMT_SHORT2_NORM   = 46,
    NINPIA_VTX_FMT_SHORT3_NORM   = 47,
    NINPIA_VTX_FMT_SHORT4_NORM   = 48,
    NINPIA_VTX_FMT_UCHAR4_NORM_BGRA = 49,
    NINPIA_VTX_FMT_UINT1010102_NORM = 50,
    NINPIA_VTX_FMT_INT1010102_NORM  = 51,
} ninpia_vertex_format_t;

typedef enum ninpia_vertex_step {
    NINPIA_VTX_STEP_CONSTANT                = 0,
    NINPIA_VTX_STEP_PER_VERTEX              = 1,
    NINPIA_VTX_STEP_PER_INSTANCE            = 2,
    NINPIA_VTX_STEP_PER_PATCH               = 3,
    NINPIA_VTX_STEP_PER_PATCH_CONTROL_POINT = 4,
} ninpia_vertex_step_t;

typedef struct ninpia_vertex_attr {
    uint32_t location;     /* [[attribute(location)]] 0..15 */
    uint32_t buffer_index; /* res_table buffer slot 0..31 */
    uint32_t offset;       /* byte offset within vertex record */
    uint32_t stride;       /* byte stride between records (0 OK for CONSTANT) */
    uint32_t step_rate;    /* for PER_INSTANCE; 0 treated as 1 */
    ninpia_vertex_format_t format;
    ninpia_vertex_step_t   step_func;
} ninpia_vertex_attr_t;

typedef struct ninpia_vertex_input_desc {
    ninpia_vertex_attr_t attrs[NINPIA_GFX_MAX_VERTEX_ATTRS];
    uint32_t num_attrs;
} ninpia_vertex_input_desc_t;

typedef struct ninpia_compiled_vs {
    uint32_t *code;
    uint32_t code_dw;
    uint32_t rsrc1, rsrc2, rsrc3, rsrc4; /* GFX11 NGG SPI_SHADER_PGM_RSRC*_GS */
    uint32_t num_sgprs, num_vgprs, lds_bytes, user_sgpr_count;
    uint32_t num_pos_exports, num_param_exports;
    uint32_t param_slots[32]; /* VARYING_SLOT_* exported in param index order */
    uint32_t spi_vs_out_config, pa_cl_vs_out_cntl, spi_shader_pos_format;
    uint32_t vgt_gs_max_vert_out, ge_max_output_per_subgroup, ge_ngg_subgrp_cntl;
    uint32_t ge_cntl; /* GFX11 GE_CNTL (0x3096C) derived from ngg_info */
    bool uses_base_vertex;   /* true -> USER_DATA_GS_2 holds base_vertex */
    bool uses_base_instance; /* true -> next USER_DATA_GS holds start_instance */
    uint32_t inline_sampler_srds[NINPIA_GFX_MAX_INLINE_SAMP_SLOTS][4];
    uint32_t num_inline_samplers;
    char *disasm;
    char error_msg[256];
    /* M7B extensions (appended to preserve prefix ABI layout). */
    uint32_t vgt_gs_out_prim_type; /* V_028A6C_POINTLIST(0) / LINESTRIP(1) / TRISTRIP(2) */
    uint32_t num_verts_per_prim;   /* 1 (Point), 2 (Line), 3 (Triangle) */
    bool uses_point_size;          /* true -> VARYING_SLOT_PSIZ exported */
    /* M7C/M8 extensions */
    uint32_t scratch_bytes_per_wave;
    uint32_t image_write_mask[NINPIA_GFX_IMAGE_MASK_WORDS];
    bool uses_images;
    bool from_cache;
    char param_names[32][64];      /* AIR semantic field names matching param_slots[] */
    /* M9C Tessellation metadata (0=none, 1=quad, 2=triangle) */
    uint32_t patch_type;
    uint32_t patch_control_points;
    /* M9D Mesh Shader metadata (GFX11 NGG Fast-Launch-2) */
    bool is_mesh;
    uint32_t num_prim_param_exports;
    uint32_t param_prim_mask;            /* bitmask over param_slots[0..31] */
    uint32_t mesh_wg_size[3];
    uint32_t mesh_max_vertices;
    uint32_t mesh_max_primitives;
    uint32_t spi_shader_idx_format;
    uint32_t spi_shader_gs_meshlet_dim;
    uint32_t spi_shader_gs_meshlet_exp_alloc;
    uint32_t payload_size;
    bool uses_grid_size;
    /* M12D: Compact resource-table allocation bounds (64B-aligned, <= NINPIA_RES_TABLE_MIN_BYTES) */
    uint16_t res_table_bytes;
    uint16_t res_table_tex_slots;
    /* M13C: True if VS/MS writes storage buffers, global memory, atomics, or images (pre-NGG). */
    bool writes_memory;
    /* M14C: GFX11 NGG Passthrough No-Msg & GE_PC_ALLOC oversubscription. */
    bool ngg_passthrough;
    uint32_t ge_pc_alloc;
} ninpia_compiled_vs_t;

typedef struct ninpia_compiled_ps {
    uint32_t *code;
    uint32_t code_dw;
    uint32_t rsrc1, rsrc2, rsrc3, rsrc4; /* GFX11 SPI_SHADER_PGM_RSRC*_PS */
    uint32_t num_sgprs, num_vgprs, user_sgpr_count, wave_size;
    uint32_t spi_ps_input_ena, spi_ps_input_addr, spi_ps_in_control;
    uint32_t spi_ps_input_cntl[32];
    uint32_t num_ps_inputs;
    uint32_t spi_shader_col_format, cb_shader_mask, db_shader_control;
    bool writes_color0, uses_textures, uses_fb_fetch;
    uint32_t inline_sampler_srds[NINPIA_GFX_MAX_INLINE_SAMP_SLOTS][4];
    uint32_t num_inline_samplers;
    char *disasm;
    char error_msg[256];
    /* M7B extensions (appended to preserve prefix ABI layout). */
    uint32_t writes_mrt_mask;      /* bitmask of written FRAG_RESULT_DATA0..7 */
    uint32_t sample_count;         /* effective rasterization sample count (1, 2, 4, 8) */
    /* M7C/M8 extensions */
    uint32_t scratch_bytes_per_wave;
    uint32_t image_write_mask[NINPIA_GFX_IMAGE_MASK_WORDS]; /* bitmask of texture slots 0..127 written via image_store/atomic */
    uint8_t fb_fetch_mask;         /* bitmask of [[color(0..7)]] fetched by PS */
    bool uses_images;
    bool dual_src_blend;
    bool from_cache;
    uint32_t spi_shader_z_format;  /* GFX11 SPI_SHADER_Z_FORMAT (0x28710) */
    /* M12D: Compact resource-table allocation bounds (64B-aligned, <= NINPIA_RES_TABLE_MIN_BYTES) */
    uint16_t res_table_bytes;
    uint16_t res_table_tex_slots;
    /* M13C: True if PS writes storage buffers, global memory, atomics, or images. */
    bool writes_memory;
} ninpia_compiled_ps_t;

typedef struct ninpia_vs_compile_opts {
    const ninpia_vertex_input_desc_t *vtx_desc;
    const ninpia_func_const_t *func_consts;
    uint32_t num_func_consts;
    uint32_t num_verts_per_prim;
    const uint8_t *const *extra_mtlbs;
    const size_t *extra_mtlb_lens;
    uint32_t num_extra_mtlbs;
    const ninpia_linked_func_t *linked_funcs;
    uint32_t num_linked_funcs;
    bool capture_disasm;
    bool bypass_cache;
    const char *cache_dir;
    /* M10B: Optional MTLBinaryArchive lookup/record hooks. */
    ninpia_archive_lookup_fn archive_lookup;
    void *archive_lookup_ctx;
    ninpia_archive_store_fn archive_store;
    void *archive_store_ctx;
    bool fail_on_archive_miss;
    /* v62: Optional precomputed 32-byte SHA-256 of the primary AIR MTLB slice. */
    const uint8_t *mtlb_sha256;
} ninpia_vs_compile_opts_t;

typedef struct ninpia_ps_compile_opts {
    const uint32_t *vs_param_slots;
    const char (*vs_param_names)[64];
    uint32_t num_vs_params;
    uint32_t vs_param_prim_mask;  /* M9D: bit p = vs_param_slots[p] is per-primitive (PRIM_ATTR) */
    const ninpia_func_const_t *func_consts;
    uint32_t num_func_consts;
    const uint32_t *mrt_col_fmts; /* NULL or 8 entries */
    uint32_t sample_count;
    const uint8_t *const *extra_mtlbs;
    const size_t *extra_mtlb_lens;
    uint32_t num_extra_mtlbs;
    const ninpia_linked_func_t *linked_funcs;
    uint32_t num_linked_funcs;
    bool dual_src_blend;
    uint8_t a8_mrt_mask;          /* bit i = MRT i is MTLPixelFormatA8Unorm (alpha -> red) */
    bool capture_disasm;
    bool bypass_cache;
    const char *cache_dir;
    /* M10B: Optional MTLBinaryArchive lookup/record hooks. */
    ninpia_archive_lookup_fn archive_lookup;
    void *archive_lookup_ctx;
    ninpia_archive_store_fn archive_store;
    void *archive_store_ctx;
    bool fail_on_archive_miss;
    /* v62: Optional precomputed 32-byte SHA-256 of the primary AIR MTLB slice. */
    const uint8_t *mtlb_sha256;
} ninpia_ps_compile_opts_t;

int ninpia_compile_metallib_vertex_v5(const uint8_t *mtlb,
                                   size_t mtlb_size,
                                   const char *func_name,
                                   const ninpia_vs_compile_opts_t *opts,
                                   ninpia_compiled_vs_t *out_vs);

/* M9D: Compile an Apple AIR [[mesh]] shader to GFX11 NGG Fast-Launch-2 ISA. */
typedef struct ninpia_mesh_compile_opts {
    uint32_t workgroup_size[3];
    const ninpia_func_const_t *func_consts;
    uint32_t num_func_consts;
    const uint8_t *const *extra_mtlbs;
    const size_t *extra_mtlb_lens;
    uint32_t num_extra_mtlbs;
    const ninpia_linked_func_t *linked_funcs;
    uint32_t num_linked_funcs;
    bool capture_disasm;
    bool bypass_cache;
    const char *cache_dir;
    /* M10B: Optional MTLBinaryArchive lookup/record hooks. */
    ninpia_archive_lookup_fn archive_lookup;
    void *archive_lookup_ctx;
    ninpia_archive_store_fn archive_store;
    void *archive_store_ctx;
    bool fail_on_archive_miss;
    /* v62: Optional precomputed 32-byte SHA-256 of the primary AIR MTLB slice. */
    const uint8_t *mtlb_sha256;
} ninpia_mesh_compile_opts_t;

int ninpia_compile_metallib_mesh(const uint8_t *mtlb,
                              size_t mtlb_size,
                              const char *func_name,
                              const ninpia_mesh_compile_opts_t *opts,
                              ninpia_compiled_vs_t *out_ms);

int ninpia_compile_metallib_fragment_v6(const uint8_t *mtlb,
                                     size_t mtlb_size,
                                     const char *func_name,
                                     const ninpia_ps_compile_opts_t *opts,
                                     ninpia_compiled_ps_t *out_ps);

/* Built-in NIR NGG VS + PS for centered RGB gradient triangle. */
int ninpia_compile_builtin_triangle_vs_ps(bool capture_disasm,
                                       ninpia_compiled_vs_t *out_vs,
                                       ninpia_compiled_ps_t *out_ps);

/* Built-in NIR NGG VS + PS for textured quad [-0.8, 0.8]^2 (tex slot 0, samp slot 0). */
int ninpia_compile_builtin_textured_quad_vs_ps(bool capture_disasm,
                                            ninpia_compiled_vs_t *out_vs,
                                            ninpia_compiled_ps_t *out_ps);

/* Built-in empty PS for depth/stencil-only render pipelines (fragmentFunction == nil). */
int ninpia_compile_builtin_null_ps(bool capture_disasm,
                                ninpia_compiled_ps_t *out_ps);

/* Compile an Apple AIR metallib vertex function with optional [[stage_in]]
 * vertex input descriptor, function specialization constants, NGG input
 * primitive vertex count (1=Point, 2=Line, 3=Triangle), and companion dynamic
 * metallib archives for cross-archive helper resolution. */
int ninpia_compile_metallib_vertex_v4(const uint8_t *mtlb,
                                   size_t mtlb_size,
                                   const char *func_name,
                                   const ninpia_vertex_input_desc_t *vtx_desc,
                                   const ninpia_func_const_t *func_consts,
                                   uint32_t num_func_consts,
                                   uint32_t num_verts_per_prim,
                                   const uint8_t *const *extra_mtlbs,
                                   const size_t *extra_mtlb_lens,
                                   uint32_t num_extra_mtlbs,
                                   bool capture_disasm,
                                   ninpia_compiled_vs_t *out_vs);

/* Compile an Apple AIR metallib vertex function with optional [[stage_in]]
 * vertex input descriptor, function specialization constants, and NGG input
 * primitive vertex count (1=Point, 2=Line, 3=Triangle). */
int ninpia_compile_metallib_vertex_v3(const uint8_t *mtlb,
                                   size_t mtlb_size,
                                   const char *func_name,
                                   const ninpia_vertex_input_desc_t *vtx_desc,
                                   const ninpia_func_const_t *func_consts,
                                   uint32_t num_func_consts,
                                   uint32_t num_verts_per_prim,
                                   bool capture_disasm,
                                   ninpia_compiled_vs_t *out_vs);

/* Compile an Apple AIR metallib vertex function with optional [[stage_in]]
 * vertex input descriptor and function specialization constants (triangles). */
int ninpia_compile_metallib_vertex_v2(const uint8_t *mtlb,
                                   size_t mtlb_size,
                                   const char *func_name,
                                   const ninpia_vertex_input_desc_t *vtx_desc,
                                   const ninpia_func_const_t *func_consts,
                                   uint32_t num_func_consts,
                                   bool capture_disasm,
                                   ninpia_compiled_vs_t *out_vs);

/* Compile an Apple AIR metallib vertex function with optional [[stage_in]]
 * vertex input descriptor lowering to GFX11.0.3 NGG ISA via ACO. */
int ninpia_compile_metallib_vertex_ex(const uint8_t *mtlb,
                                   size_t mtlb_size,
                                   const char *func_name,
                                   const ninpia_vertex_input_desc_t *vtx_desc,
                                   bool capture_disasm,
                                   ninpia_compiled_vs_t *out_vs);

/* Compile an Apple AIR metallib vertex function to GFX11.0.3 NGG ISA via ACO. */
int ninpia_compile_metallib_vertex(const uint8_t *mtlb,
                                size_t mtlb_size,
                                const char *func_name,
                                bool capture_disasm,
                                ninpia_compiled_vs_t *out_vs);

/* Compile an Apple AIR metallib fragment function with optional function
 * specialization constants, per-MRT SPI_SHADER_COL_FORMAT selection
 * (mrt_col_fmts == NULL or entry 0u defaults to V_028714_SPI_SHADER_32_ABGR=9u;
 * supports all V_028714_SPI_SHADER_* formats 0..9), rasterization
 * sample_count (0u defaults to 1u; supports 1, 2, 4, 8), and companion dynamic
 * metallib archives for cross-archive helper resolution. */
int ninpia_compile_metallib_fragment_v5(const uint8_t *mtlb,
                                     size_t mtlb_size,
                                     const char *func_name,
                                     const uint32_t *vs_param_slots,
                                     uint32_t num_vs_params,
                                     const ninpia_func_const_t *func_consts,
                                     uint32_t num_func_consts,
                                     const uint32_t mrt_col_fmts[8],
                                     uint32_t sample_count,
                                     const uint8_t *const *extra_mtlbs,
                                     const size_t *extra_mtlb_lens,
                                     uint32_t num_extra_mtlbs,
                                     bool capture_disasm,
                                     ninpia_compiled_ps_t *out_ps);

/* Compile an Apple AIR metallib fragment function with optional function
 * specialization constants, per-MRT SPI_SHADER_COL_FORMAT selection
 * (mrt_col_fmts == NULL or entry 0u defaults to V_028714_SPI_SHADER_32_ABGR=9u;
 * supports all V_028714_SPI_SHADER_* formats 0..9), and rasterization
 * sample_count (0u defaults to 1u; supports 1, 2, 4, 8) to GFX11.0.3 PS ISA. */
int ninpia_compile_metallib_fragment_v4(const uint8_t *mtlb,
                                     size_t mtlb_size,
                                     const char *func_name,
                                     const uint32_t *vs_param_slots,
                                     uint32_t num_vs_params,
                                     const ninpia_func_const_t *func_consts,
                                     uint32_t num_func_consts,
                                     const uint32_t mrt_col_fmts[8],
                                     uint32_t sample_count,
                                     bool capture_disasm,
                                     ninpia_compiled_ps_t *out_ps);

/* Compile an Apple AIR metallib fragment function with optional function
 * specialization constants and color0 SPI_SHADER_COL_FORMAT selection
 * (0u defaults to V_028714_SPI_SHADER_32_ABGR=9u; also supports
 * V_028714_SPI_SHADER_FP16_ABGR=4u) to GFX11.0.3 PS ISA via ACO. */
int ninpia_compile_metallib_fragment_v3(const uint8_t *mtlb,
                                     size_t mtlb_size,
                                     const char *func_name,
                                     const uint32_t *vs_param_slots,
                                     uint32_t num_vs_params,
                                     const ninpia_func_const_t *func_consts,
                                     uint32_t num_func_consts,
                                     uint32_t color0_spi_col_fmt,
                                     bool capture_disasm,
                                     ninpia_compiled_ps_t *out_ps);

/* Compile an Apple AIR metallib fragment function with optional function
 * specialization constants to GFX11.0.3 PS ISA via ACO. */
int ninpia_compile_metallib_fragment_v2(const uint8_t *mtlb,
                                     size_t mtlb_size,
                                     const char *func_name,
                                     const uint32_t *vs_param_slots,
                                     uint32_t num_vs_params,
                                     const ninpia_func_const_t *func_consts,
                                     uint32_t num_func_consts,
                                     bool capture_disasm,
                                     ninpia_compiled_ps_t *out_ps);

/* Compile an Apple AIR metallib fragment function to GFX11.0.3 PS ISA via ACO. */
int ninpia_compile_metallib_fragment(const uint8_t *mtlb,
                                  size_t mtlb_size,
                                  const char *func_name,
                                  const uint32_t *vs_param_slots,
                                  uint32_t num_vs_params,
                                  bool capture_disasm,
                                  ninpia_compiled_ps_t *out_ps);

void ninpia_compiled_vs_free(ninpia_compiled_vs_t *vs);
void ninpia_compiled_ps_free(ninpia_compiled_ps_t *ps);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_PHX_GFX_COMPILER_H */
