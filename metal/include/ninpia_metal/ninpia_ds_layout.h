/*
 * ninpia_ds_layout.h — GFX11.0.3 (Phoenix) depth/stencil surface layout helper
 *                   backed by Mesa 26.2 addrlib (ac_compute_surface).
 */

#ifndef NINPIA_METAL_PHX_DS_LAYOUT_H
#define NINPIA_METAL_PHX_DS_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NINPIA_DS_FMT_INVALID           = 0,
    NINPIA_DS_FMT_D32_FLOAT         = 1,
    NINPIA_DS_FMT_D16_UNORM         = 2,
    NINPIA_DS_FMT_S8_UINT           = 3,
    NINPIA_DS_FMT_D32_FLOAT_S8_UINT = 4,
    NINPIA_DS_FMT_D24_UNORM_S8_UINT = 5, /* Backed by GFX11 D32_FLOAT + S8_UINT */
} ninpia_ds_format_t;

typedef struct {
    uint64_t total_size;
    uint64_t alignment;
    uint64_t z_offset;
    uint64_t z_size;
    uint64_t s_offset;
    uint64_t s_size;
    uint32_t z_format;       /* V_028040_Z_* */
    uint32_t z_swizzle_mode; /* GFX11 SW_MODE */
    uint32_t s_format;       /* V_028044_STENCIL_* */
    uint32_t s_swizzle_mode; /* GFX11 SW_MODE */
    uint64_t z_slice_size;
    uint64_t s_slice_size;
    uint32_t z_pitch_pixels;
    uint32_t z_epitch;
    uint32_t s_epitch;
    uint32_t array_layers;
    uint32_t num_levels;
    uint32_t samples;
    uint32_t base_mip_width;
    uint32_t base_mip_height;
    /* GFX11 HTILE Hi-Z + Fast Depth Clear metadata */
    bool     htile_enabled;
    uint64_t htile_offset;
    uint64_t htile_size;
    uint64_t htile_alignment;
    uint64_t htile_slice_size;
} ninpia_ds_layout_t;

/* Computes non-HTILE 2D single-sample depth/stencil layout for GFX11.0.3.
 * gb_addr_config == 0 uses Phoenix default 0x00000242u.
 * Returns 0 on success, negative errno on error. */
int ninpia_compute_gfx11_ds_layout(ninpia_ds_format_t fmt,
                                uint32_t width,
                                uint32_t height,
                                uint32_t gb_addr_config,
                                ninpia_ds_layout_t *out);

/* Extended GFX11.0.3 depth/stencil layout query supporting MSAA samples in {1, 2, 4, 8}.
 * gb_addr_config == 0 uses Phoenix default 0x00000242u.
 * Returns 0 on success, negative errno on error. */
int ninpia_compute_gfx11_ds_layout_ex(ninpia_ds_format_t fmt,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t samples,
                                   uint32_t gb_addr_config,
                                   ninpia_ds_layout_t *out);

/* Full GFX11.0.3 depth/stencil layout query supporting array_layers (1..2048),
 * mipmaps (1..15), MSAA samples in {1, 2, 4, 8}, Cube/CubeArray, and D24S8.
 * Returns 0 on success, negative errno on error. */
int ninpia_compute_gfx11_ds_layout_v2(ninpia_ds_format_t fmt,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t array_layers,
                                   uint32_t num_levels,
                                   uint32_t samples,
                                   bool is_cube,
                                   uint32_t gb_addr_config,
                                   ninpia_ds_layout_t *out);

/* Extended layout query with optional GFX11 HTILE metadata allocation.
 * When allow_htile == true on eligible 1-mip 1-slice Z surfaces, populates
 * htile_enabled / htile_offset / htile_size / htile_alignment / htile_slice_size
 * while keeping z_size and s_size strictly bounded by surf.surf_size. */
int ninpia_compute_gfx11_ds_layout_v3(ninpia_ds_format_t fmt,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t array_layers,
                                   uint32_t num_levels,
                                   uint32_t samples,
                                   bool is_cube,
                                   bool allow_htile,
                                   uint32_t gb_addr_config,
                                   ninpia_ds_layout_t *out);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_PHX_DS_LAYOUT_H */
