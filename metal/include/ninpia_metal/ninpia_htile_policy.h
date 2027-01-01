/*
 * ninpia_htile_policy.h — Pure-C GFX11.0.3 (RDNA 3 / Phoenix) HTILE Hi-Z +
 *                         Fast Depth Clear eligibility and encoding policy.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef NINPIA_METAL_HTILE_POLICY_H
#define NINPIA_METAL_HTILE_POLICY_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GFX11 HTILE Z-only (TILE_STENCIL_DISABLE=1) dword layout:
 *   [ 3: 0] zmask (0 = fast-cleared via DB_DEPTH_CLEAR, 0xF = uncompressed)
 *   [17: 4] minz  (14-bit quantized [0..0x3FFF])
 *   [31:18] maxz  (14-bit quantized [0..0x3FFF]) */
#define NINPIA_HTILE_Z_UNCOMPRESSED 0xFFFC000Fu /* zmask=0xF, minz=0, maxz=0x3FFF */
#define NINPIA_HTILE_Z_CLEAR_1_0    0xFFFFFFF0u /* zmask=0x0, minz=0x3FFF, maxz=0x3FFF */
#define NINPIA_HTILE_Z_CLEAR_0_0    0x00000000u /* zmask=0x0, minz=0, maxz=0 */

/* Encode a GFX11 Z-only HTILE fast-clear dword for clear_depth in [0, 1].
 * NaN clamps to 1.0 (Metal default clearDepth); values < 0 clamp to 0.0, > 1 to 1.0. */
static inline uint32_t ninpia_htile_clear_dword(double clear_depth)
{
    double d = clear_depth;
    if (!(d == d)) { /* NaN */
        d = 1.0;
    } else if (d < 0.0) {
        d = 0.0;
    } else if (d > 1.0) {
        d = 1.0;
    }
    const uint32_t q = (uint32_t)llround(d * 16383.0) & 0x3FFFu;
    return (q << 18) | (q << 4);
}

/* Recommended GFX11 APU (4 RB) DB_RENDER_CONTROL.MAX_ALLOWED_TILES_IN_WAVE[23:20]:
 *   1x / 2x MSAA -> 0 (unlimited)
 *   4x MSAA      -> 15
 *   8x MSAA      -> 7 */
static inline uint32_t ninpia_htile_max_tiles_in_wave(uint32_t samples)
{
    if (samples >= 8u) {
        return 7u;
    }
    if (samples >= 4u) {
        return 15u;
    }
    return 0u;
}

/* Recommended GFX11 DB_RENDER_OVERRIDE2 (0x28010) for HTILE depth targets:
 *   CENTROID_COMPUTATION_MODE[28:27] = 1
 *   DECOMPRESS_Z_ON_FLUSH[8]         = (samples >= 4) */
static inline uint32_t ninpia_htile_db_render_override2(uint32_t samples)
{
    uint32_t v = (1u << 27);
    if (samples >= 4u) {
        v |= (1u << 8);
    }
    return v;
}

typedef struct {
    bool     disabled;            /* Kill-switch: NINPIA_NO_HTILE=1 */
    bool     is_memoryless;       /* MTLStorageModeMemoryless */
    bool     is_private;          /* MTLStorageModePrivate */
    bool     has_render_target;   /* (usage & MTLTextureUsageRenderTarget) != 0 */
    bool     has_shader_read;     /* (usage & MTLTextureUsageShaderRead) != 0 */
    bool     has_shader_write;    /* (usage & MTLTextureUsageShaderWrite) != 0 */
    bool     has_pixel_fmt_view;  /* (usage & MTLTextureUsagePixelFormatView) != 0 */
    bool     usage_is_unknown;    /* usage == MTLTextureUsageUnknown (0) */
    bool     is_heap_backed;      /* Sub-allocated from MTLHeap */
    bool     is_2d_or_msaa;       /* MTLTextureType2D or MTLTextureType2DMultisample */
    bool     fmt_supported;       /* Depth32Float / Depth16Unorm / Depth32Float_Stencil8 */
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t samples;
} ninpia_htile_elig_t;

static inline bool ninpia_htile_is_eligible(const ninpia_htile_elig_t *e)
{
    if (!e || e->disabled) {
        return false;
    }
    if (!e->is_memoryless && !e->is_private) {
        return false;
    }
    if (e->is_heap_backed || !e->is_2d_or_msaa || !e->fmt_supported) {
        return false;
    }
    if (e->usage_is_unknown || !e->has_render_target ||
        e->has_shader_read || e->has_shader_write || e->has_pixel_fmt_view) {
        return false;
    }
    if (e->mip_levels != 1u || e->array_layers != 1u) {
        return false;
    }
    if (e->width < 32u || e->height < 32u || e->width > 16384u || e->height > 16384u) {
        return false;
    }
    if (e->samples != 1u && e->samples != 2u && e->samples != 4u && e->samples != 8u) {
        return false;
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_HTILE_POLICY_H */
