/*
 * ninpia_color_layout.cpp — Compute GFX11.0.3 (Phoenix) tiled color surface layouts
 *                        via Mesa 26.2 ac_addrlib_create + ac_compute_surface.
 *
 * Verified against Mesa 26.2 (85fda3b3):
 *   - ac_surface.h:54,60,64  (RADEON_SURF_DISABLE_DCC, NO_RENDER_TARGET, NO_FMASK)
 *   - ac_surface.c:2438-2444 (GFX11 shifts pipeBankXor << 2 into surf.tile_swizzle)
 *   - ac_surface.c:2704-2711 (AddrSurfInfoIn.flags.color / flags.texture)
 */

#include "ninpia_metal/ninpia_color_layout.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

extern "C" {
#include "ac_gpu_info.h"
#include "ac_surface.h"
#include "amd_family.h"
#include "amdgfxregs.h"
#include "drm-uapi/amdgpu_drm.h"
#include "drm-uapi/drm_fourcc.h"
}

static constexpr uint32_t kNinpiaMaxDim = 16384u;
static constexpr uint32_t kNinpiaMaxDepth = 2048u;
static constexpr uint32_t kNinpiaMaxArrayLayers = 2048u;
static constexpr uint32_t kNinpiaDefaultGbAddrConfig = 0x00000242u; /* amdgpu_devices.c:2608 */
static constexpr uint32_t kNinpiaChipExternalRev = 0x0Au;
static constexpr uint32_t kNinpiaSw64KbSX = 25u; /* ADDR_SW_64KB_S_X (thick 3D) */
static constexpr uint32_t kNinpiaSw64KbRX = 27u; /* ADDR_SW_64KB_R_X (RT + view3dAs2dArray + MSAA/Cube) */
static constexpr size_t kAddrlibCacheSlots = 4u;
static constexpr size_t kLayoutCacheEntries = 64u;

static void fill_phoenix_radeon_info(uint32_t cfg, struct radeon_info *info)
{
    std::memset(info, 0, sizeof(*info));

    info->family = CHIP_PHOENIX;
    info->gfx_level = GFX11;
    info->family_id = AMDGPU_FAMILY_GC_11_0_1;
    info->chip_external_rev = kNinpiaChipExternalRev;
    info->gb_addr_config = cfg;
    info->has_graphics = true;
    info->has_image_opcodes = true;
    info->has_dedicated_vram = false;
    info->num_se = 1;
    info->max_sa_per_se = 2;
    info->num_tile_pipes = 1u << G_0098F8_NUM_PIPES(cfg);
    info->max_render_backends = 4;
    info->enabled_rb_mask = 0xFu;
    info->tcc_cache_line_size = 128;
}

struct AddrlibEntry {
    uint32_t cfg;
    struct radeon_info info;
    struct ac_addrlib *addrlib;
    uint64_t last_use;
    bool valid;
};

struct ColorLayoutKey {
    uint32_t bpe;
    uint32_t blk_w;
    uint32_t blk_h;
    ninpia_tex_dim_t dim;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_layers;
    uint32_t num_levels;
    uint32_t samples;
    uint32_t cfg;
    bool is_render_target;
    bool want_dcc;
};

static bool color_layout_keys_equal(const ColorLayoutKey &a, const ColorLayoutKey &b)
{
    return a.bpe == b.bpe &&
           a.blk_w == b.blk_w &&
           a.blk_h == b.blk_h &&
           a.dim == b.dim &&
           a.width == b.width &&
           a.height == b.height &&
           a.depth == b.depth &&
           a.array_layers == b.array_layers &&
           a.num_levels == b.num_levels &&
           a.samples == b.samples &&
           a.cfg == b.cfg &&
           a.is_render_target == b.is_render_target &&
           a.want_dcc == b.want_dcc;
}

struct ColorLayoutEntry {
    ColorLayoutKey key;
    ninpia_color_layout_v2_t layout;
    uint64_t last_use;
    bool valid;
};

struct ColorLayoutCache {
    std::mutex mutex;
    uint64_t clock = 0u;
    AddrlibEntry addrlibs[kAddrlibCacheSlots] = {};
    ColorLayoutEntry layouts[kLayoutCacheEntries] = {};

    ~ColorLayoutCache()
    {
        for (size_t i = 0u; i < kAddrlibCacheSlots; ++i) {
            if (addrlibs[i].addrlib != nullptr) {
                ac_addrlib_destroy(addrlibs[i].addrlib);
                addrlibs[i].addrlib = nullptr;
            }
            addrlibs[i].valid = false;
        }
    }
};

static ColorLayoutCache g_color_layout_cache;

static struct ac_addrlib *get_addrlib_locked(ColorLayoutCache &cache,
                                             uint32_t cfg,
                                             const struct radeon_info **out_info)
{
    const uint64_t stamp = ++cache.clock;
    size_t victim = 0u;
    uint64_t oldest_use = UINT64_MAX;
    bool found_free = false;

    for (size_t i = 0u; i < kAddrlibCacheSlots; ++i) {
        AddrlibEntry &entry = cache.addrlibs[i];
        if (entry.valid && entry.cfg == cfg) {
            entry.last_use = stamp;
            *out_info = &entry.info;
            return entry.addrlib;
        }
        if (!entry.valid && !found_free) {
            victim = i;
            found_free = true;
        } else if (!found_free && entry.last_use < oldest_use) {
            oldest_use = entry.last_use;
            victim = i;
        }
    }

    struct radeon_info info;
    fill_phoenix_radeon_info(cfg, &info);

    uint64_t max_align = 0u;
    struct ac_addrlib *addrlib = ac_addrlib_create(&info, &max_align);
    if (addrlib == nullptr) {
        return nullptr;
    }

    AddrlibEntry &slot = cache.addrlibs[victim];
    if (slot.valid && slot.addrlib != nullptr) {
        ac_addrlib_destroy(slot.addrlib);
    }
    slot.cfg = cfg;
    slot.info = info;
    slot.addrlib = addrlib;
    slot.last_use = stamp;
    slot.valid = true;

    *out_info = &slot.info;
    return slot.addrlib;
}

static bool valid_bpe(uint32_t bpe)
{
    return bpe == 1u || bpe == 2u || bpe == 4u || bpe == 8u || bpe == 16u;
}

static void copy_v2_to_legacy(const ninpia_color_layout_v2_t &src, ninpia_color_layout_t *dst)
{
    std::memset(dst, 0, sizeof(*dst));
    dst->swizzle_mode = src.swizzle_mode;
    dst->surf_size = src.surf_size;
    dst->surf_alignment = src.surf_alignment;
    dst->slice_size = src.slice_size;
    dst->pitch_pixels = src.pitch_pixels;
    dst->epitch = src.epitch;
    dst->tile_swizzle = src.tile_swizzle;
    dst->array_layers = src.array_layers;
    dst->dcc_enabled = src.dcc_enabled;
    dst->dcc_offset = src.dcc_offset;
    dst->dcc_size = src.dcc_size;
    dst->dcc_alignment = src.dcc_alignment;
    dst->dcc_pipe_aligned = src.dcc_pipe_aligned;
    dst->dcc_independent_64b = src.dcc_independent_64b;
    dst->dcc_independent_128b = src.dcc_independent_128b;
    dst->dcc_max_comp_block = src.dcc_max_comp_block;
}

static bool valid_samples(uint32_t samples)
{
    return samples == 1u || samples == 2u || samples == 4u || samples == 8u;
}

static int compute_gfx11_color_layout_v2_impl(uint32_t bpe,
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
                                              bool allow_dcc,
                                              uint32_t gb_addr_config,
                                              ninpia_color_layout_v2_t *out)
{
    if (out == nullptr) {
        return -EINVAL;
    }
    std::memset(out, 0, sizeof(*out));

    if (!valid_bpe(bpe)) {
        return -EINVAL;
    }
    if (width == 0u || width > kNinpiaMaxDim) {
        return -EINVAL;
    }
    if (num_levels == 0u || num_levels > NINPIA_COLOR_MAX_MIP_LEVELS) {
        return -EINVAL;
    }
    if (!valid_samples(samples)) {
        return -EINVAL;
    }

    bool is_1d = false;
    bool is_3d = false;
    bool is_cube = false;
    bool is_array = false;
    uint32_t eff_height = height;
    uint32_t eff_depth = 1u;
    uint32_t eff_layers = array_layers;

    switch (dim) {
    case NINPIA_TEX_DIM_1D:
        if (height != 1u || depth != 1u || array_layers != 1u || samples != 1u) {
            return -EINVAL;
        }
        is_1d = true;
        break;
    case NINPIA_TEX_DIM_1D_ARRAY:
        if (height != 1u || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers || samples != 1u) {
            return -EINVAL;
        }
        is_1d = true;
        is_array = true;
        break;
    case NINPIA_TEX_DIM_2D:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers) {
            return -EINVAL;
        }
        if (samples > 1u && num_levels > 1u) {
            return -EINVAL;
        }
        if (array_layers > 1u) {
            is_array = true;
        }
        break;
    case NINPIA_TEX_DIM_2D_ARRAY:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers || samples != 1u) {
            return -EINVAL;
        }
        is_array = true;
        break;
    case NINPIA_TEX_DIM_3D:
        if (height == 0u || height > kNinpiaMaxDim ||
            depth == 0u || depth > kNinpiaMaxDepth ||
            array_layers != 1u || samples != 1u) {
            return -EINVAL;
        }
        is_3d = true;
        eff_depth = depth;
        break;
    case NINPIA_TEX_DIM_CUBE:
        if (height != width || depth != 1u ||
            (array_layers != 1u && array_layers != 6u) || samples != 1u) {
            return -EINVAL;
        }
        is_cube = true;
        eff_layers = 6u;
        break;
    case NINPIA_TEX_DIM_CUBE_ARRAY:
        if (height != width || depth != 1u ||
            array_layers < 6u || array_layers > 2046u || (array_layers % 6u) != 0u ||
            samples != 1u) {
            return -EINVAL;
        }
        /* ac_surface.c:2751 hardcodes numSlices = 6 when is_cube == true, so
         * back CubeArray as a 2D array with 6*N slices (matching NinpiaMTL/Metal). */
        is_array = true;
        break;
    case NINPIA_TEX_DIM_2D_MSAA:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers ||
            num_levels != 1u) {
            return -EINVAL;
        }
        if (array_layers > 1u) {
            is_array = true;
        }
        break;
    default:
        return -EINVAL;
    }

    /* CRITICAL INVARIANT: Force DCC disabled whenever num_levels > 1 ||
     * samples > 1 || dim != NINPIA_TEX_DIM_2D || array_layers > 1 || blk_w > 1. */
    const bool is_bc = (blk_w > 1u || blk_h > 1u);
    const bool want_dcc = !is_bc && allow_dcc && is_render_target &&
                          (dim == NINPIA_TEX_DIM_2D) &&
                          (num_levels == 1u) &&
                          (samples == 1u) &&
                          (eff_layers == 1u) &&
                          (bpe == 4u || bpe == 8u || bpe == 16u);

    uint64_t surf_flags = RADEON_SURF_NO_FMASK;
    if (!want_dcc) {
        surf_flags |= RADEON_SURF_DISABLE_DCC;
    }
    if (!is_render_target || is_bc) {
        surf_flags |= RADEON_SURF_NO_RENDER_TARGET;
    }
    if (is_bc) {
        /* Keep tile_swizzle == 0 deterministically for BC surfaces so NBC
         * compute blit views always match the texture's exact pipeBankXor. */
        surf_flags |= RADEON_SURF_SHAREABLE;
    }

    const uint32_t cfg = (gb_addr_config != 0u) ? gb_addr_config : kNinpiaDefaultGbAddrConfig;
    const ColorLayoutKey key = {
        bpe, blk_w, blk_h, dim, width, eff_height, eff_depth, eff_layers,
        num_levels, samples, cfg, is_render_target, want_dcc
    };

    std::lock_guard<std::mutex> lock(g_color_layout_cache.mutex);

    size_t victim = 0u;
    uint64_t oldest_use = UINT64_MAX;
    bool found_free = false;

    for (size_t i = 0u; i < kLayoutCacheEntries; ++i) {
        ColorLayoutEntry &entry = g_color_layout_cache.layouts[i];
        if (entry.valid && color_layout_keys_equal(entry.key, key)) {
            entry.last_use = ++g_color_layout_cache.clock;
            *out = entry.layout;
            return 0;
        }
        if (!entry.valid && !found_free) {
            victim = i;
            found_free = true;
        } else if (!found_free && entry.last_use < oldest_use) {
            oldest_use = entry.last_use;
            victim = i;
        }
    }

    const struct radeon_info *info = nullptr;
    struct ac_addrlib *addrlib = get_addrlib_locked(g_color_layout_cache, cfg, &info);
    if (addrlib == nullptr) {
        return -ENOMEM;
    }

    struct ac_surf_config config;
    std::memset(&config, 0, sizeof(config));
    config.info.width = width;
    config.info.height = eff_height;
    config.info.depth = eff_depth;
    config.info.samples = static_cast<uint8_t>(samples);
    config.info.storage_samples = static_cast<uint8_t>(samples);
    config.info.levels = static_cast<uint8_t>(num_levels);
    config.info.array_size = static_cast<uint16_t>(is_3d ? 1u : eff_layers);
    config.is_1d = is_1d;
    config.is_3d = is_3d;
    config.is_cube = is_cube;
    config.is_array = is_array;
    config.blk_w = static_cast<uint8_t>(blk_w);
    config.blk_h = static_cast<uint8_t>(blk_h);
    config.bpe = static_cast<uint8_t>(bpe);
    config.surf_flags = surf_flags;
    config.modifier = DRM_FORMAT_MOD_INVALID;

    struct radeon_surf surf;
    std::memset(&surf, 0, sizeof(surf));
    int r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
    if (r != 0) {
        return -EIO;
    }

    const bool requires_tiled = (dim == NINPIA_TEX_DIM_3D ||
                                 dim == NINPIA_TEX_DIM_CUBE ||
                                 dim == NINPIA_TEX_DIM_CUBE_ARRAY ||
                                 dim == NINPIA_TEX_DIM_2D_MSAA ||
                                 (is_bc && (num_levels > 1u || eff_layers > 1u)));
    if (requires_tiled && surf.u.gfx9.swizzle_mode == 0u) {
        /* addrlib with opt4space=1 degrades tiny 1x1 Cube/3D surfaces to
         * ADDR_SW_LINEAR, which GFX11 3D/Cube SRDs cannot represent. Force
         * ADDR_SW_64KB_R_X first (supports RT, view3dAs2dArray, 2D-slice UAV,
         * Cube, and MSAA), falling back to ADDR_SW_64KB_S_X for non-RT 3D. */
        config.surf_flags |= RADEON_SURF_FORCE_SWIZZLE_MODE;
        config.gfx9.swizzle_mode = kNinpiaSw64KbRX;
        std::memset(&surf, 0, sizeof(surf));
        r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
        if ((r != 0 || surf.u.gfx9.swizzle_mode == 0u) && is_3d && !is_render_target) {
            config.gfx9.swizzle_mode = kNinpiaSw64KbSX;
            std::memset(&surf, 0, sizeof(surf));
            r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
        }
        if (r != 0 || surf.u.gfx9.swizzle_mode == 0u) {
            return -EIO;
        }
    }

    if (surf.total_size == 0u || surf.alignment_log2 >= 63u) {
        return -EOVERFLOW;
    }

    const uint64_t align = uint64_t{1} << surf.alignment_log2;
    const uint64_t slice_size = surf.u.gfx9.surf_slice_size;
    if (slice_size == 0u || slice_size > surf.total_size) {
        return -EIO;
    }
    if (!is_3d) {
        if (slice_size > (UINT64_MAX / static_cast<uint64_t>(eff_layers))) {
            return -EOVERFLOW;
        }
        if ((static_cast<uint64_t>(eff_layers) * slice_size) > surf.total_size) {
            return -EIO;
        }
    }
    if (surf.u.gfx9.swizzle_mode > 31u) {
        return -EIO;
    }
    if ((surf.total_size & 3u) != 0u) {
        return -EIO;
    }

    ninpia_color_layout_v2_t result;
    std::memset(&result, 0, sizeof(result));
    result.swizzle_mode = surf.u.gfx9.swizzle_mode;
    result.surf_size = surf.total_size;
    result.surf_alignment = (align < 256u) ? 256u : align;
    result.slice_size = slice_size;
    result.pitch_pixels = surf.u.gfx9.surf_pitch;
    result.epitch = surf.u.gfx9.epitch;
    result.tile_swizzle = surf.tile_swizzle; /* Already pipeBankXor << 2 on GFX11 */
    result.dim = dim;
    result.width = width;
    result.height = eff_height;
    result.depth = eff_depth;
    result.array_layers = eff_layers;
    result.num_levels = num_levels;
    result.samples = samples;
    result.is_linear = (surf.u.gfx9.swizzle_mode == 0u);
    result.blk_w = blk_w;
    result.blk_h = blk_h;
    result.base_mip_width = surf.u.gfx9.base_mip_width;
    result.base_mip_height = surf.u.gfx9.base_mip_height;

    for (uint32_t lvl = 0u; lvl < num_levels; ++lvl) {
        uint32_t mw = width >> lvl;
        uint32_t mh = eff_height >> lvl;
        uint32_t md = eff_depth >> lvl;
        result.mips[lvl].width = (mw == 0u) ? 1u : mw;
        result.mips[lvl].height = (mh == 0u) ? 1u : mh;
        result.mips[lvl].depth = (md == 0u) ? 1u : md;
        if (result.is_linear) {
            result.mips[lvl].offset = surf.u.gfx9.offset[lvl];
            result.mips[lvl].pitch_pixels = surf.u.gfx9.pitch[lvl];
        } else {
            result.mips[lvl].offset = 0u;
            result.mips[lvl].pitch_pixels = 0u;
        }
    }

    if (want_dcc &&
        surf.meta_offset != 0u &&
        surf.meta_size != 0u &&
        surf.meta_alignment_log2 >= 8u &&
        surf.meta_alignment_log2 < 63u &&
        surf.meta_offset <= surf.total_size &&
        static_cast<uint64_t>(surf.meta_size) <= (surf.total_size - surf.meta_offset)) {
        result.dcc_enabled = true;
        result.dcc_offset = surf.meta_offset;
        result.dcc_size = static_cast<uint64_t>(surf.meta_size);
        result.dcc_alignment = uint64_t{1} << surf.meta_alignment_log2;
        result.dcc_pipe_aligned = surf.u.gfx9.color.dcc.pipe_aligned;
        result.dcc_independent_64b = surf.u.gfx9.color.dcc.independent_64B_blocks;
        result.dcc_independent_128b = surf.u.gfx9.color.dcc.independent_128B_blocks;
        result.dcc_max_comp_block = surf.u.gfx9.color.dcc.max_compressed_block_size;
    }

    ColorLayoutEntry &slot = g_color_layout_cache.layouts[victim];
    slot.key = key;
    slot.layout = result;
    slot.last_use = ++g_color_layout_cache.clock;
    slot.valid = true;

    *out = result;
    return 0;
}

extern "C" int ninpia_compute_gfx11_color_layout_v2(uint32_t bpe,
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
                                                 ninpia_color_layout_v2_t *out)
{
    return compute_gfx11_color_layout_v2_impl(
        bpe, 1u, 1u, dim, width, height, depth, array_layers,
        num_levels, samples, is_render_target, allow_dcc, gb_addr_config, out);
}

extern "C" int ninpia_compute_gfx11_bc_layout_v2(uint32_t bpe,
                                              ninpia_tex_dim_t dim,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t depth,
                                              uint32_t array_layers,
                                              uint32_t num_levels,
                                              uint32_t gb_addr_config,
                                              ninpia_color_layout_v2_t *out)
{
    if (bpe != 8u && bpe != 16u) {
        return -EINVAL;
    }
    return compute_gfx11_color_layout_v2_impl(
        bpe, 4u, 4u, dim, width, height, depth, array_layers,
        num_levels, 1u, /*is_render_target=*/false, /*allow_dcc=*/false,
        gb_addr_config, out);
}

extern "C" int ninpia_compute_gfx11_bc_nbc_view(uint32_t bpe,
                                             ninpia_tex_dim_t dim,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t depth,
                                             uint32_t array_layers,
                                             uint32_t num_levels,
                                             uint32_t level,
                                             uint32_t slice,
                                             uint32_t gb_addr_config,
                                             ninpia_bc_nbc_view_t *out)
{
    if (out == nullptr) {
        return -EINVAL;
    }
    std::memset(out, 0, sizeof(*out));
    if ((bpe != 8u && bpe != 16u) || width == 0u || width > kNinpiaMaxDim ||
        num_levels == 0u || num_levels > NINPIA_COLOR_MAX_MIP_LEVELS ||
        level >= num_levels) {
        return -EINVAL;
    }
    bool is_1d = false, is_3d = false, is_cube = false, is_array = false;
    uint32_t eff_height = height;
    uint32_t eff_depth = 1u;
    uint32_t eff_layers = array_layers;
    switch (dim) {
    case NINPIA_TEX_DIM_2D:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u || array_layers == 0u) return -EINVAL;
        if (array_layers > 1u) is_array = true;
        break;
    case NINPIA_TEX_DIM_2D_ARRAY:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u || array_layers == 0u) return -EINVAL;
        is_array = true;
        break;
    case NINPIA_TEX_DIM_3D:
        if (height == 0u || height > kNinpiaMaxDim || depth == 0u || depth > kNinpiaMaxDepth) return -EINVAL;
        is_3d = true;
        eff_depth = depth;
        eff_layers = 1u;
        break;
    case NINPIA_TEX_DIM_CUBE:
        if (height != width || depth != 1u) return -EINVAL;
        is_cube = true;
        eff_layers = 6u;
        break;
    case NINPIA_TEX_DIM_CUBE_ARRAY:
        if (height != width || depth != 1u || array_layers < 6u || (array_layers % 6u) != 0u) return -EINVAL;
        is_array = true;
        break;
    default:
        return -EINVAL;
    }
    if (!is_3d && slice >= eff_layers) {
        return -EINVAL;
    }

    const uint32_t cfg = (gb_addr_config != 0u) ? gb_addr_config : kNinpiaDefaultGbAddrConfig;
    std::lock_guard<std::mutex> lock(g_color_layout_cache.mutex);
    const struct radeon_info *info = nullptr;
    struct ac_addrlib *addrlib = get_addrlib_locked(g_color_layout_cache, cfg, &info);
    if (!addrlib) {
        return -ENOMEM;
    }

    struct ac_surf_config config;
    std::memset(&config, 0, sizeof(config));
    config.info.width = width;
    config.info.height = eff_height;
    config.info.depth = eff_depth;
    config.info.samples = 1u;
    config.info.storage_samples = 1u;
    config.info.levels = static_cast<uint8_t>(num_levels);
    config.info.array_size = static_cast<uint16_t>(is_3d ? 1u : eff_layers);
    config.is_1d = is_1d;
    config.is_3d = is_3d;
    config.is_cube = is_cube;
    config.is_array = is_array;
    config.blk_w = 4u;
    config.blk_h = 4u;
    config.bpe = static_cast<uint8_t>(bpe);
    config.surf_flags = RADEON_SURF_NO_FMASK | RADEON_SURF_DISABLE_DCC |
                        RADEON_SURF_NO_RENDER_TARGET | RADEON_SURF_SHAREABLE;
    config.modifier = DRM_FORMAT_MOD_INVALID;

    struct radeon_surf surf;
    std::memset(&surf, 0, sizeof(surf));
    int r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
    if (r != 0) {
        return -EIO;
    }
    const bool requires_tiled = (dim == NINPIA_TEX_DIM_3D || dim == NINPIA_TEX_DIM_CUBE ||
                                 dim == NINPIA_TEX_DIM_CUBE_ARRAY || num_levels > 1u ||
                                 eff_layers > 1u);
    if (requires_tiled && surf.u.gfx9.swizzle_mode == 0u) {
        config.surf_flags |= RADEON_SURF_FORCE_SWIZZLE_MODE;
        config.gfx9.swizzle_mode = kNinpiaSw64KbRX;
        std::memset(&surf, 0, sizeof(surf));
        r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
        if ((r != 0 || surf.u.gfx9.swizzle_mode == 0u) && is_3d) {
            config.gfx9.swizzle_mode = kNinpiaSw64KbSX;
            std::memset(&surf, 0, sizeof(surf));
            r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
        }
        if (r != 0 || surf.u.gfx9.swizzle_mode == 0u) {
            return -EIO;
        }
    }

    if (surf.u.gfx9.swizzle_mode == 0u) {
        /* Linear BC surface: compute exact block-space offset & dimensions directly. */
        const uint32_t mw = (width >> level) ? (width >> level) : 1u;
        const uint32_t mh = (eff_height >> level) ? (eff_height >> level) : 1u;
        out->valid = true;
        out->width = (mw + 3u) / 4u;
        out->height = (mh + 3u) / 4u;
        out->level = 0u;
        out->num_levels = 1u;
        out->swizzle_mode = 0u;
        out->tile_swizzle = 0u;
        out->base_address_offset =
            surf.u.gfx9.offset[level] + static_cast<uint64_t>(slice) * surf.u.gfx9.surf_slice_size;
        return 0;
    }

    struct ac_surf_nbc_view nbc;
    std::memset(&nbc, 0, sizeof(nbc));
    ac_surface_compute_nbc_view(addrlib, info, &surf, &config.info, level, slice, &nbc);
    if (!nbc.valid) {
        return -EIO;
    }
    out->valid = true;
    out->width = nbc.width;
    out->height = nbc.height;
    out->level = nbc.level;
    out->num_levels = nbc.num_levels;
    out->swizzle_mode = surf.u.gfx9.swizzle_mode;
    /* GFX11 Addr2ComputeNonBlockCompressedView returns slice pipeBankXor in
     * 256B units (matching PIPE_INTERLEAVE_SIZE=256B / desc[0] = (va>>8)|swz). */
    out->tile_swizzle = static_cast<uint32_t>(nbc.tile_swizzle);
    out->base_address_offset = nbc.base_address_offset;
    return 0;
}

extern "C" int ninpia_compute_gfx11_color_layout_ex(uint32_t bpe,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 uint32_t array_layers,
                                                 bool is_render_target,
                                                 bool allow_dcc,
                                                 uint32_t gb_addr_config,
                                                 ninpia_color_layout_t *out)
{
    if (out == nullptr) {
        return -EINVAL;
    }
    std::memset(out, 0, sizeof(*out));
    ninpia_color_layout_v2_t v2;
    const int rc = ninpia_compute_gfx11_color_layout_v2(
        bpe, NINPIA_TEX_DIM_2D, width, height, 1u, array_layers, 1u, 1u,
        is_render_target, allow_dcc, gb_addr_config, &v2);
    if (rc != 0) {
        return rc;
    }
    copy_v2_to_legacy(v2, out);
    return 0;
}

extern "C" int ninpia_compute_gfx11_color_layout(uint32_t bpe,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t array_layers,
                                              bool is_render_target,
                                              uint32_t gb_addr_config,
                                              ninpia_color_layout_t *out)
{
    return ninpia_compute_gfx11_color_layout_ex(bpe, width, height, array_layers,
                                             is_render_target, false,
                                             gb_addr_config, out);
}

extern "C" int ninpia_compute_gfx11_sparse_layout(uint32_t bpe,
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
                                               ninpia_sparse_layout_t *out)
{
    if (!out) return -EINVAL;
    std::memset(out, 0, sizeof(*out));
    if (!valid_bpe(bpe) || width == 0u || width > kNinpiaMaxDim ||
        num_levels == 0u || num_levels > NINPIA_COLOR_MAX_MIP_LEVELS ||
        !valid_samples(samples) || (blk_w != 1u && blk_w != 4u) ||
        blk_h != blk_w || (blk_w > 1u && samples > 1u)) {
        return -EINVAL;
    }

    bool is_3d = false, is_cube = false, is_array = false;
    uint32_t eff_height = height;
    uint32_t eff_depth = 1u;
    uint32_t eff_layers = array_layers;
    switch (dim) {
    case NINPIA_TEX_DIM_2D:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers ||
            (samples > 1u && num_levels > 1u)) return -EINVAL;
        if (array_layers > 1u) is_array = true;
        break;
    case NINPIA_TEX_DIM_2D_ARRAY:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers || samples != 1u) return -EINVAL;
        is_array = true;
        break;
    case NINPIA_TEX_DIM_3D:
        if (height == 0u || height > kNinpiaMaxDim || depth == 0u || depth > kNinpiaMaxDepth || samples != 1u) return -EINVAL;
        is_3d = true;
        eff_depth = depth;
        eff_layers = 1u;
        break;
    case NINPIA_TEX_DIM_CUBE:
        if (height != width || depth != 1u || samples != 1u) return -EINVAL;
        is_cube = true;
        eff_layers = 6u;
        break;
    case NINPIA_TEX_DIM_CUBE_ARRAY:
        if (height != width || depth != 1u || array_layers < 6u || array_layers > 2046u ||
            (array_layers % 6u) != 0u || samples != 1u) return -EINVAL;
        is_array = true;
        break;
    case NINPIA_TEX_DIM_2D_MSAA:
        if (height == 0u || height > kNinpiaMaxDim || depth != 1u ||
            array_layers == 0u || array_layers > kNinpiaMaxArrayLayers || num_levels != 1u) return -EINVAL;
        if (array_layers > 1u) is_array = true;
        break;
    default:
        return -ENOTSUP;
    }

    const bool is_bc = (blk_w > 1u || blk_h > 1u);
    uint64_t surf_flags = RADEON_SURF_PRT | RADEON_SURF_DISABLE_DCC |
                          RADEON_SURF_NO_FMASK | RADEON_SURF_SHAREABLE;
    if (!is_render_target || is_bc) {
        surf_flags |= RADEON_SURF_NO_RENDER_TARGET;
    }

    const uint32_t cfg = (gb_addr_config != 0u) ? gb_addr_config : kNinpiaDefaultGbAddrConfig;
    std::lock_guard<std::mutex> lock(g_color_layout_cache.mutex);
    const struct radeon_info *info = nullptr;
    struct ac_addrlib *addrlib = get_addrlib_locked(g_color_layout_cache, cfg, &info);
    if (!addrlib) return -ENOMEM;

    struct ac_surf_config config;
    std::memset(&config, 0, sizeof(config));
    config.info.width = width;
    config.info.height = eff_height;
    config.info.depth = eff_depth;
    config.info.samples = static_cast<uint8_t>(samples);
    config.info.storage_samples = static_cast<uint8_t>(samples);
    config.info.levels = static_cast<uint8_t>(num_levels);
    config.info.array_size = static_cast<uint16_t>(is_3d ? 1u : eff_layers);
    config.is_1d = false;
    config.is_3d = is_3d;
    config.is_cube = is_cube;
    config.is_array = is_array;
    config.blk_w = static_cast<uint8_t>(blk_w);
    config.blk_h = static_cast<uint8_t>(blk_h);
    config.bpe = static_cast<uint8_t>(bpe);
    config.surf_flags = surf_flags;
    config.modifier = DRM_FORMAT_MOD_INVALID;

    struct radeon_surf surf;
    std::memset(&surf, 0, sizeof(surf));
    int r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
    if (r != 0 || surf.u.gfx9.swizzle_mode == 0u) {
        config.surf_flags |= RADEON_SURF_FORCE_SWIZZLE_MODE;
        config.gfx9.swizzle_mode = (is_3d && !is_render_target) ? kNinpiaSw64KbSX : kNinpiaSw64KbRX;
        std::memset(&surf, 0, sizeof(surf));
        r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
        if (r != 0 || surf.u.gfx9.swizzle_mode == 0u) {
            return -EIO;
        }
    }
    if (surf.total_size == 0u || surf.prt_tile_width == 0u || surf.prt_tile_height == 0u) {
        return -EIO;
    }

    const uint64_t align = (surf.alignment_log2 < 63u) ? (uint64_t{1} << surf.alignment_log2) : 65536ull;
    const uint64_t total_va = (surf.total_size + NINPIA_SPARSE_TILE_BYTES - 1ull) & ~(NINPIA_SPARSE_TILE_BYTES - 1ull);
    const uint64_t slice_sz = surf.u.gfx9.surf_slice_size ? surf.u.gfx9.surf_slice_size : total_va;

    ninpia_color_layout_v2_t &c = out->color;
    c.swizzle_mode = surf.u.gfx9.swizzle_mode;
    c.surf_size = total_va;
    c.surf_alignment = (align < NINPIA_SPARSE_TILE_BYTES) ? NINPIA_SPARSE_TILE_BYTES : align;
    c.slice_size = slice_sz;
    c.pitch_pixels = surf.u.gfx9.surf_pitch;
    c.epitch = surf.u.gfx9.epitch;
    c.tile_swizzle = 0u; /* PRT requires pipeBankXor == 0 */
    c.dim = dim;
    c.width = width;
    c.height = eff_height;
    c.depth = eff_depth;
    c.array_layers = eff_layers;
    c.num_levels = num_levels;
    c.samples = samples;
    c.is_linear = false;
    c.blk_w = blk_w;
    c.blk_h = blk_h;
    c.base_mip_width = surf.u.gfx9.base_mip_width;
    c.base_mip_height = surf.u.gfx9.base_mip_height;

    out->tile_width_blks = surf.prt_tile_width;
    out->tile_height_blks = surf.prt_tile_height;
    out->tile_depth_blks = surf.prt_tile_depth ? surf.prt_tile_depth : 1u;
    out->tile_width_texels = out->tile_width_blks * blk_w;
    out->tile_height_texels = out->tile_height_blks * blk_h;
    out->tile_depth_texels = out->tile_depth_blks;
    out->first_mip_in_tail = (surf.first_mip_tail_level < num_levels)
                                 ? surf.first_mip_tail_level
                                 : num_levels;
    out->total_va_bytes = total_va;

    for (uint32_t lvl = 0u; lvl < num_levels; ++lvl) {
        uint32_t mw = width >> lvl;
        uint32_t mh = eff_height >> lvl;
        uint32_t md = eff_depth >> lvl;
        c.mips[lvl].width = mw ? mw : 1u;
        c.mips[lvl].height = mh ? mh : 1u;
        c.mips[lvl].depth = md ? md : 1u;
        out->prt_level_offset[lvl] = surf.u.gfx9.prt_level_offset[lvl];
        out->prt_level_pitch[lvl] = surf.u.gfx9.prt_level_pitch[lvl];
    }

    if (out->first_mip_in_tail < num_levels) {
        /* On GFX10/11 64 KiB PRT surfaces, all tail mip levels pack into one 64 KiB macro-block
         * at prt_level_offset[first_mip_in_tail] & ~65535 (preceding higher mip levels). */
        out->tail_size_bytes = NINPIA_SPARSE_TILE_BYTES;
    } else {
        out->tail_size_bytes = 0ull;
    }

    return 0;
}

extern "C" int ninpia_compute_gfx11_sparse_tile_size(uint32_t bpe,
                                                  uint32_t blk_w,
                                                  uint32_t blk_h,
                                                  ninpia_tex_dim_t dim,
                                                  uint32_t samples,
                                                  uint32_t gb_addr_config,
                                                  uint32_t *out_w,
                                                  uint32_t *out_h,
                                                  uint32_t *out_d)
{
    if (!out_w || !out_h || !out_d) return -EINVAL;
    ninpia_sparse_layout_t sl{};
    const uint32_t probe_d = (dim == NINPIA_TEX_DIM_3D) ? 64u : 1u;
    const uint32_t probe_l = (dim == NINPIA_TEX_DIM_CUBE || dim == NINPIA_TEX_DIM_CUBE_ARRAY) ? 6u : 1u;
    int rc = ninpia_compute_gfx11_sparse_layout(bpe, blk_w, blk_h, dim,
                                             1024u, 1024u, probe_d, probe_l,
                                             1u, samples ? samples : 1u,
                                             /*is_render_target=*/false,
                                             gb_addr_config, &sl);
    if (rc != 0) return rc;
    *out_w = sl.tile_width_texels;
    *out_h = sl.tile_height_texels;
    *out_d = sl.tile_depth_texels;
    return 0;
}
