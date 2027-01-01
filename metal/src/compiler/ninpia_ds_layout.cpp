/*
 * ninpia_ds_layout.cpp — Compute GFX11.0.3 (Phoenix) depth/stencil layouts via
 *                     Mesa 26.2 ac_addrlib_create + ac_compute_surface.
 */

#include "ninpia_metal/ninpia_ds_layout.h"
#include "ninpia_metal/gfx11_gfx_regs.h"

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
static constexpr uint32_t kNinpiaMaxArrayLayers = 2048u;
static constexpr uint32_t kNinpiaMaxMipLevels = 15u;
static constexpr uint32_t kNinpiaDefaultGbAddrConfig = 0x00000242u; /* amdgpu_devices.c:2608 */
static constexpr uint32_t kNinpiaChipExternalRev = 0x0Au;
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

struct DsLayoutKey {
    ninpia_ds_format_t fmt;
    uint32_t width;
    uint32_t height;
    uint32_t array_layers;
    uint32_t num_levels;
    uint32_t samples;
    bool is_cube;
    bool want_htile;
    uint32_t cfg;
};

static bool ds_layout_keys_equal(const DsLayoutKey &a, const DsLayoutKey &b)
{
    return a.fmt == b.fmt &&
           a.width == b.width &&
           a.height == b.height &&
           a.array_layers == b.array_layers &&
           a.num_levels == b.num_levels &&
           a.samples == b.samples &&
           a.is_cube == b.is_cube &&
           a.want_htile == b.want_htile &&
           a.cfg == b.cfg;
}

struct DsLayoutEntry {
    DsLayoutKey key;
    ninpia_ds_layout_t layout;
    uint64_t last_use;
    bool valid;
};

struct DsLayoutCache {
    std::mutex mutex;
    uint64_t clock = 0u;
    AddrlibEntry addrlibs[kAddrlibCacheSlots] = {};
    DsLayoutEntry layouts[kLayoutCacheEntries] = {};

    ~DsLayoutCache()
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

static DsLayoutCache g_ds_layout_cache;

static struct ac_addrlib *get_addrlib_locked(DsLayoutCache &cache,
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

extern "C" int ninpia_compute_gfx11_ds_layout_v3(ninpia_ds_format_t fmt,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t array_layers,
                                              uint32_t num_levels,
                                              uint32_t samples,
                                              bool is_cube,
                                              bool allow_htile,
                                              uint32_t gb_addr_config,
                                              ninpia_ds_layout_t *out)
{
    if (out == nullptr) {
        return -EINVAL;
    }
    std::memset(out, 0, sizeof(*out));

    if (width == 0u || height == 0u || width > kNinpiaMaxDim || height > kNinpiaMaxDim) {
        return -EINVAL;
    }
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        return -EINVAL;
    }
    if (num_levels == 0u || num_levels > kNinpiaMaxMipLevels) {
        return -EINVAL;
    }
    if (samples > 1u && num_levels > 1u) {
        return -EINVAL;
    }
    if (array_layers == 0u || array_layers > kNinpiaMaxArrayLayers) {
        return -EINVAL;
    }
    uint32_t eff_layers = array_layers;
    bool addr_is_cube = false;
    bool addr_is_array = false;
    if (is_cube) {
        if (width != height || samples != 1u) {
            return -EINVAL;
        }
        if (eff_layers == 1u) {
            eff_layers = 6u;
        }
        if (eff_layers == 6u) {
            addr_is_cube = true;
        } else if ((eff_layers % 6u) == 0u && eff_layers <= 2046u) {
            addr_is_array = true;
        } else {
            return -EINVAL;
        }
    } else if (eff_layers > 1u) {
        addr_is_array = true;
    }

    const bool want_htile = allow_htile &&
                            !is_cube &&
                            (eff_layers == 1u) &&
                            (num_levels == 1u) &&
                            (width >= 32u && height >= 32u) &&
                            (fmt == NINPIA_DS_FMT_D32_FLOAT ||
                             fmt == NINPIA_DS_FMT_D16_UNORM ||
                             fmt == NINPIA_DS_FMT_D32_FLOAT_S8_UINT);

    uint64_t surf_flags = want_htile ? 0ull : RADEON_SURF_NO_HTILE;
    uint8_t bpe = 0u;
    uint32_t z_fmt = GFX11_DB_Z_INVALID;
    uint32_t s_fmt = GFX11_DB_STENCIL_INVALID;
    bool has_z = false;
    bool has_s = false;

    switch (fmt) {
    case NINPIA_DS_FMT_D32_FLOAT:
        surf_flags |= RADEON_SURF_ZBUFFER;
        bpe = 4u;
        z_fmt = GFX11_DB_Z_32_FLOAT;
        has_z = true;
        break;
    case NINPIA_DS_FMT_D16_UNORM:
        surf_flags |= RADEON_SURF_ZBUFFER;
        bpe = 2u;
        z_fmt = GFX11_DB_Z_16;
        has_z = true;
        break;
    case NINPIA_DS_FMT_S8_UINT:
        surf_flags |= RADEON_SURF_SBUFFER;
        bpe = 1u;
        s_fmt = GFX11_DB_STENCIL_8;
        has_s = true;
        break;
    case NINPIA_DS_FMT_D32_FLOAT_S8_UINT:
    case NINPIA_DS_FMT_D24_UNORM_S8_UINT:
        /* GFX11 has no native Z24; back D24Unorm_Stencil8 with D32_FLOAT + S8_UINT. */
        surf_flags |= RADEON_SURF_ZBUFFER | RADEON_SURF_SBUFFER;
        bpe = 4u;
        z_fmt = GFX11_DB_Z_32_FLOAT;
        s_fmt = GFX11_DB_STENCIL_8;
        has_z = true;
        has_s = true;
        break;
    case NINPIA_DS_FMT_INVALID:
    default:
        return -EINVAL;
    }

    const uint32_t cfg = (gb_addr_config != 0u) ? gb_addr_config : kNinpiaDefaultGbAddrConfig;
    const DsLayoutKey key = { fmt, width, height, eff_layers, num_levels, samples, is_cube, want_htile, cfg };

    std::lock_guard<std::mutex> lock(g_ds_layout_cache.mutex);

    size_t victim = 0u;
    uint64_t oldest_use = UINT64_MAX;
    bool found_free = false;

    for (size_t i = 0u; i < kLayoutCacheEntries; ++i) {
        DsLayoutEntry &entry = g_ds_layout_cache.layouts[i];
        if (entry.valid && ds_layout_keys_equal(entry.key, key)) {
            entry.last_use = ++g_ds_layout_cache.clock;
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
    struct ac_addrlib *addrlib = get_addrlib_locked(g_ds_layout_cache, cfg, &info);
    if (addrlib == nullptr) {
        return -ENOMEM;
    }

    struct ac_surf_config config;
    std::memset(&config, 0, sizeof(config));
    config.info.width = width;
    config.info.height = height;
    config.info.depth = 1u;
    config.info.samples = static_cast<uint8_t>(samples);
    config.info.storage_samples = static_cast<uint8_t>(samples);
    config.info.levels = static_cast<uint8_t>(num_levels);
    config.info.array_size = static_cast<uint16_t>(eff_layers);
    config.is_cube = addr_is_cube;
    config.is_array = addr_is_array;
    config.blk_w = 1u;
    config.blk_h = 1u;
    config.bpe = bpe;
    config.surf_flags = surf_flags;
    config.modifier = DRM_FORMAT_MOD_INVALID;

    struct radeon_surf surf;
    std::memset(&surf, 0, sizeof(surf));
    const int r = ac_compute_surface(addrlib, info, &config, RADEON_SURF_MODE_2D, &surf);
    if (r != 0) {
        return -EIO;
    }

    if (surf.total_size == 0u || surf.alignment_log2 >= 63u) {
        return -EOVERFLOW;
    }

    const uint64_t align = uint64_t{1} << surf.alignment_log2;
    const uint64_t plane_end = (surf.surf_size != 0u) ? surf.surf_size : surf.total_size;
    const uint64_t s_off = has_s ? surf.u.gfx9.zs.stencil_offset : 0u;

    if (plane_end == 0u || plane_end > surf.total_size) {
        return -EIO;
    }
    if (has_s && ((s_off & 0xFFu) != 0u || s_off >= plane_end)) {
        return -EIO;
    }
    if (has_z && has_s &&
        (surf.u.gfx9.surf_slice_size == 0u || surf.u.gfx9.surf_slice_size > s_off)) {
        return -EIO;
    }

    ninpia_ds_layout_t result;
    std::memset(&result, 0, sizeof(result));
    result.total_size = surf.total_size;
    result.alignment = (align < 256u) ? 256u : align;
    result.z_format = z_fmt;
    result.s_format = s_fmt;
    result.array_layers = eff_layers;
    result.num_levels = num_levels;
    result.samples = samples;
    result.base_mip_width = surf.u.gfx9.base_mip_width ? surf.u.gfx9.base_mip_width : width;
    result.base_mip_height = surf.u.gfx9.base_mip_height ? surf.u.gfx9.base_mip_height : height;

    /* CRITICAL: Use plane_end (surf.surf_size), NOT surf.total_size, because addrlib
     * appends HTILE metadata after surf.surf_size inside surf.total_size! */
    if (has_z && has_s) {
        result.z_offset = 0u;
        result.z_size = s_off;
        result.z_slice_size = surf.u.gfx9.surf_slice_size;
        result.z_pitch_pixels = surf.u.gfx9.surf_pitch;
        result.z_epitch = surf.u.gfx9.epitch;
        result.z_swizzle_mode = surf.u.gfx9.swizzle_mode;
        result.s_offset = s_off;
        result.s_size = plane_end - s_off;
        result.s_slice_size = (eff_layers > 0u) ? (result.s_size / eff_layers) : result.s_size;
        result.s_epitch = surf.u.gfx9.zs.stencil_epitch;
        result.s_swizzle_mode = surf.u.gfx9.zs.stencil_swizzle_mode;
    } else if (has_z) {
        result.z_offset = 0u;
        result.z_size = plane_end;
        result.z_slice_size = surf.u.gfx9.surf_slice_size;
        result.z_pitch_pixels = surf.u.gfx9.surf_pitch;
        result.z_epitch = surf.u.gfx9.epitch;
        result.z_swizzle_mode = surf.u.gfx9.swizzle_mode;
        result.s_offset = 0u;
        result.s_size = 0u;
        result.s_slice_size = 0u;
        result.s_swizzle_mode = 0u;
    } else {
        result.z_offset = 0u;
        result.z_size = 0u;
        result.z_slice_size = 0u;
        result.z_swizzle_mode = 0u;
        result.s_offset = s_off;
        result.s_size = plane_end - s_off;
        result.s_slice_size = (eff_layers > 0u) ? (result.s_size / eff_layers) : result.s_size;
        result.s_epitch = surf.u.gfx9.zs.stencil_epitch;
        result.s_swizzle_mode = surf.u.gfx9.zs.stencil_swizzle_mode;
    }
    if ((has_z && (result.z_size & 3u) != 0u) || (has_s && (result.s_size & 3u) != 0u)) {
        return -EIO;
    }

    if (want_htile && surf.meta_size > 0u && surf.meta_offset >= plane_end &&
        surf.meta_offset <= surf.total_size &&
        surf.meta_size <= (surf.total_size - surf.meta_offset) &&
        (surf.meta_offset & 0xFFu) == 0u &&
        (surf.meta_size & 3u) == 0u &&
        surf.meta_alignment_log2 < 63u) {
        const uint64_t h_align = uint64_t{1} << surf.meta_alignment_log2;
        result.htile_enabled = true;
        result.htile_offset = surf.meta_offset;
        result.htile_size = surf.meta_size;
        result.htile_alignment = (h_align < 256u) ? 256u : h_align;
        result.htile_slice_size = surf.meta_slice_size ? surf.meta_slice_size : surf.meta_size;
        if (result.htile_alignment > result.alignment) {
            result.alignment = result.htile_alignment;
        }
    }

    DsLayoutEntry &slot = g_ds_layout_cache.layouts[victim];
    slot.key = key;
    slot.layout = result;
    slot.last_use = ++g_ds_layout_cache.clock;
    slot.valid = true;

    *out = result;
    return 0;
}

extern "C" int ninpia_compute_gfx11_ds_layout_v2(ninpia_ds_format_t fmt,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t array_layers,
                                              uint32_t num_levels,
                                              uint32_t samples,
                                              bool is_cube,
                                              uint32_t gb_addr_config,
                                              ninpia_ds_layout_t *out)
{
    return ninpia_compute_gfx11_ds_layout_v3(fmt, width, height, array_layers, num_levels,
                                             samples, is_cube, false, gb_addr_config, out);
}

extern "C" int ninpia_compute_gfx11_ds_layout_ex(ninpia_ds_format_t fmt,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t samples,
                                              uint32_t gb_addr_config,
                                              ninpia_ds_layout_t *out)
{
    return ninpia_compute_gfx11_ds_layout_v2(fmt, width, height, 1u, 1u, samples,
                                          false, gb_addr_config, out);
}

extern "C" int ninpia_compute_gfx11_ds_layout(ninpia_ds_format_t fmt,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t gb_addr_config,
                                           ninpia_ds_layout_t *out)
{
    return ninpia_compute_gfx11_ds_layout_v2(fmt, width, height, 1u, 1u, 1u,
                                          false, gb_addr_config, out);
}
