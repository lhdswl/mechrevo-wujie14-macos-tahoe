/*
 * ninpia_color_layout.h — GFX11.0.3 (Phoenix) tiled color surface layout helper
 *                      backed by Mesa 26.2 addrlib (ac_compute_surface).
 */

#ifndef NINPIA_METAL_PHX_COLOR_LAYOUT_H
#define NINPIA_METAL_PHX_COLOR_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_COLOR_MAX_MIP_LEVELS 15u

typedef enum {
    NINPIA_TEX_DIM_1D         = 0,
    NINPIA_TEX_DIM_1D_ARRAY   = 1,
    NINPIA_TEX_DIM_2D         = 2,
    NINPIA_TEX_DIM_2D_ARRAY   = 3,
    NINPIA_TEX_DIM_3D         = 4,
    NINPIA_TEX_DIM_CUBE       = 5,
    NINPIA_TEX_DIM_CUBE_ARRAY = 6,
    NINPIA_TEX_DIM_2D_MSAA    = 7,
} ninpia_tex_dim_t;

typedef struct {
    uint64_t offset;       /* Byte offset within slice (linear only; 0 for tiled HW-managed mips) */
    uint32_t width;        /* Minified width for this mip level */
    uint32_t height;       /* Minified height for this mip level */
    uint32_t depth;        /* Minified depth for this mip level (1 for non-3D) */
    uint32_t pitch_pixels; /* Mip level pitch in pixels (linear only; 0 for tiled HW-managed mips) */
} ninpia_color_mip_t;

typedef struct {
    uint32_t        swizzle_mode;   /* 0 = linear, else GFX11 SW_MODE */
    uint64_t        surf_size;      /* Total allocation size in bytes */
    uint64_t        surf_alignment; /* Required base VA alignment in bytes (>= 256) */
    uint64_t        slice_size;     /* Single array slice size in bytes */
    uint32_t        pitch_pixels;   /* Surface pitch in pixels (addrlib surf_pitch) */
    uint32_t        epitch;         /* addrlib epitch (GFX9-only HW field; informational on GFX11) */
    uint32_t        tile_swizzle;   /* GFX11 pipe_bank_xor << 2, OR'd directly with (va >> 8) */
    ninpia_tex_dim_t   dim;
    uint32_t        width;
    uint32_t        height;
    uint32_t        depth;          /* 3D depth (1 for non-3D) */
    uint32_t        array_layers;   /* Total slices/layers (6 for CUBE, 6*N for CUBE_ARRAY) */
    uint32_t        num_levels;     /* Number of mip levels (1..15) */
    uint32_t        samples;        /* Sample count (1, 2, or 4) */
    bool            is_linear;
    uint32_t        blk_w;          /* 1 for uncompressed, 4 for BC1-BC7 */
    uint32_t        blk_h;          /* 1 for uncompressed, 4 for BC1-BC7 */
    uint32_t        base_mip_width; /* addrlib base_mip_width (for BC SRD/NBC) */
    uint32_t        base_mip_height;
    bool            dcc_enabled;
    uint64_t        dcc_offset;
    uint64_t        dcc_size;
    uint64_t        dcc_alignment;
    uint8_t         dcc_pipe_aligned;
    uint8_t         dcc_independent_64b;
    uint8_t         dcc_independent_128b;
    uint8_t         dcc_max_comp_block; /* V_028C78_MAX_BLOCK_SIZE_*: 0=64B, 1=128B, 2=256B */
    ninpia_color_mip_t mips[NINPIA_COLOR_MAX_MIP_LEVELS];
} ninpia_color_layout_v2_t;

typedef struct {
    uint32_t swizzle_mode;   /* 0 = linear, else GFX11 SW_MODE (e.g. 27 = SW_64KB_R_X, 25 = SW_64KB_S_X) */
    uint64_t surf_size;      /* Total allocation size in bytes */
    uint64_t surf_alignment; /* Required base VA alignment in bytes (>= 256) */
    uint64_t slice_size;     /* Single array slice size in bytes */
    uint32_t pitch_pixels;   /* Surface pitch in pixels (addrlib surf_pitch) */
    uint32_t epitch;         /* addrlib epitch (GFX9-only HW field; informational on GFX11) */
    uint32_t tile_swizzle;   /* GFX11 pipe_bank_xor << 2, OR'd directly with (va >> 8) */
    uint32_t array_layers;   /* Number of array layers (1..2048) */
    bool     dcc_enabled;
    uint64_t dcc_offset;
    uint64_t dcc_size;
    uint64_t dcc_alignment;
    uint8_t  dcc_pipe_aligned;
    uint8_t  dcc_independent_64b;
    uint8_t  dcc_independent_128b;
    uint8_t  dcc_max_comp_block; /* V_028C78_MAX_BLOCK_SIZE_*: 0=64B, 1=128B, 2=256B */
} ninpia_color_layout_t;

/* Computes non-DCC, non-FMASK 2D (or 2D array) single-sample tiled color
 * surface layout for GFX11.0.3 (Phoenix).
 * bpe must be one of {1, 2, 4, 8, 16}.
 * width/height must be in 1..16384; array_layers must be in 1..2048.
 * gb_addr_config == 0 uses Phoenix default 0x00000242u.
 * Returns 0 on success, negative errno on error. */
int ninpia_compute_gfx11_color_layout(uint32_t bpe,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t array_layers,
                                   bool is_render_target,
                                   uint32_t gb_addr_config,
                                   ninpia_color_layout_t *out);

/* Extended GFX11.0.3 color layout query with optional DCC metadata layout.
 * DCC is only requested when allow_dcc && is_render_target && array_layers == 1
 * && (bpe == 4 || bpe == 8). All dcc_* fields remain zero when DCC is disabled. */
int ninpia_compute_gfx11_color_layout_ex(uint32_t bpe,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t array_layers,
                                      bool is_render_target,
                                      bool allow_dcc,
                                      uint32_t gb_addr_config,
                                      ninpia_color_layout_t *out);

/* Full GFX11.0.3 color layout query supporting 1D/1DArray/2D/2DArray/3D/Cube/
 * CubeArray/2D_MSAA, mipmaps (1..15), and samples in {1, 2, 4}.
 * CRITICAL INVARIANT: DCC is forced disabled whenever
 *   num_levels > 1 || samples > 1 || dim != NINPIA_TEX_DIM_2D || array_layers > 1.
 * gb_addr_config == 0 uses Phoenix default 0x00000242u.
 * Returns 0 on success, negative errno on error. */
int ninpia_compute_gfx11_color_layout_v2(uint32_t bpe,
                                      ninpia_tex_dim_t dim,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t depth,
                                      uint32_t array_layers,
                                      uint32_t num_levels,
                                      uint32_t samples,
                                      bool is_render_target,
                                      bool allow_dcc,
                                      uint32_t gb_addr_config,
                                      ninpia_color_layout_v2_t *out);

typedef struct {
    bool     valid;
    uint32_t width;               /* Block-space width for raw RG32_UINT/RGBA32_UINT view */
    uint32_t height;              /* Block-space height */
    uint32_t level;               /* Adjusted view mip level (0 when offset folded) */
    uint32_t num_levels;          /* Adjusted max_mip + 1 */
    uint32_t swizzle_mode;        /* GFX11 SW_MODE */
    uint32_t tile_swizzle;        /* Adjusted tile_swizzle (pipeBankXor << 2) */
    uint64_t base_address_offset; /* Byte offset to add to base texture VA */
} ninpia_bc_nbc_view_t;

/* Full GFX11.0.3 block-compressed (BC1-BC7, 4x4) layout query.
 * bpe must be 8 (BC1/BC4) or 16 (BC2/BC3/BC5/BC6H/BC7). DCC is always disabled. */
int ninpia_compute_gfx11_bc_layout_v2(uint32_t bpe,
                                   ninpia_tex_dim_t dim,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t depth,
                                   uint32_t array_layers,
                                   uint32_t num_levels,
                                   uint32_t gb_addr_config,
                                   ninpia_color_layout_v2_t *out);

/* Compute Non-Block-Compressed (NBC) view parameters via Mesa ac_surface_compute_nbc_view
 * so compute blit kernels can access any mip/slice of a tiled BC texture as raw
 * RG32_UINT (8B) or RGBA32_UINT (16B) texels (even for NPOT mipmaps). */
int ninpia_compute_gfx11_bc_nbc_view(uint32_t bpe,
                                  ninpia_tex_dim_t dim,
                                  uint32_t width,
                                  uint32_t height,
                                  uint32_t depth,
                                  uint32_t array_layers,
                                  uint32_t num_levels,
                                  uint32_t level,
                                  uint32_t slice,
                                  uint32_t gb_addr_config,
                                  ninpia_bc_nbc_view_t *out);

/* M9B: GFX11.0.3 Sparse (PRT 64 KiB tile) texture layout query backed by Mesa addrlib. */
#define NINPIA_SPARSE_TILE_BYTES 65536ull

typedef struct {
    ninpia_color_layout_v2_t color;
    uint32_t tile_width_texels;  /* Metal tile size in texels (prt_tile_width * blk_w) */
    uint32_t tile_height_texels; /* Metal tile size in texels (prt_tile_height * blk_h) */
    uint32_t tile_depth_texels;  /* Metal tile size in texels (prt_tile_depth) */
    uint32_t tile_width_blks;    /* Hardware blockWidth (in elements or 4x4 BC blocks) */
    uint32_t tile_height_blks;   /* Hardware blockHeight */
    uint32_t tile_depth_blks;    /* Hardware blockSlices */
    uint32_t first_mip_in_tail;  /* First mip level packed in mip tail (== num_levels if none) */
    uint64_t tail_size_bytes;    /* Mip tail byte size per slice (multiple of 64 KiB, or 0) */
    uint64_t total_va_bytes;     /* Total 64 KiB-aligned VA reservation size */
    uint64_t prt_level_offset[NINPIA_COLOR_MAX_MIP_LEVELS]; /* Byte offset of level within slice */
    uint32_t prt_level_pitch[NINPIA_COLOR_MAX_MIP_LEVELS];  /* Pitch in elements/blocks */
} ninpia_sparse_layout_t;

int ninpia_compute_gfx11_sparse_layout(uint32_t bpe,
                                    uint32_t blk_w,
                                    uint32_t blk_h,
                                    ninpia_tex_dim_t dim,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t depth,
                                    uint32_t array_layers,
                                    uint32_t num_levels,
                                    uint32_t samples,
                                    bool is_render_target,
                                    uint32_t gb_addr_config,
                                    ninpia_sparse_layout_t *out);

int ninpia_compute_gfx11_sparse_tile_size(uint32_t bpe,
                                       uint32_t blk_w,
                                       uint32_t blk_h,
                                       ninpia_tex_dim_t dim,
                                       uint32_t samples,
                                       uint32_t gb_addr_config,
                                       uint32_t *out_w,
                                       uint32_t *out_h,
                                       uint32_t *out_d);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_PHX_COLOR_LAYOUT_H */
