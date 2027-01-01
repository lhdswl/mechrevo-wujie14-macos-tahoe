/*
 * ninpia_aco_pipeline.cpp — Full Apple AIR -> Mesa NIR -> AMD ACO -> GFX11.0.3
 *                        compute shader compiler implementing ninpia_compiler.h.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO LLVM. ZERO libdrm. ZERO libelf.
 *
 * Compute Resource Table ABI (unified with ninpia_gfx_compiler.h):
 *   COMPUTE_USER_DATA_0..1 (s[0:1]) = res_table_va (canonical 64-bit GPU VA)
 *     +0    + slot * 8      (slot 0..31): uint64_t canonical GPU VA for [[buffer(slot)]]
 *     +256  + slot * 8      (slot 0..31): uint64_t byte size for [[buffer(slot)]]
 *     +512  + tex_slot * 32 (slot 0..15): uint32_t[8] 256-bit GFX11 Image SRD
 *     +1024 + samp_slot * 16(slot 0..15): uint32_t[4] 128-bit GFX11 Sampler SRD
 *   COMPUTE_USER_DATA_2..4 (s[2:4]) = num_work_groups[0..2] (only if shader reads grid size)
 *
 * System SGPRs (immediately following user SGPRs):
 *   workgroup_id_{x,y,z} (enabled per GFX11_RSRC2_TGID_{X,Y,Z}_EN)
 *   tg_size              (enabled if GFX11_RSRC2_TG_SIZE_EN)
 *
 * System VGPRs:
 *   v0 = packed local_invocation_id (x | (y << 10) | (z << 20))
 */

#include "ninpia_metal/gfx11_gfx_regs.h"
#include "ninpia_metal/gfx11_regs.h"
#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_shader_cache.h"

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"
#include "air_to_nir_internal.hpp"

/* Mesa 26.2 (85fda3b3) headers — NEVER wrap in extern "C" in C++ files. */
#include "amd/common/ac_binary.h"
#include "amd/common/ac_gpu_info.h"
#include "amd/common/ac_shader_args.h"
#include "amd/common/ac_shader_util.h"
#include "amd/common/nir/ac_nir.h"
#include "amd/compiler/aco_interface.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/memstream.h"
#include "util/ralloc.h"

#include <CommonCrypto/CommonDigest.h>

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static_assert(sizeof(nir_instr_type) == 1, "ENUM_PACKED mismatch with Mesa libnir.a!");

extern bool ninpia_m15b_opt_enabled();

namespace {

constexpr const char *kCompilerRev = "phx-aco-mesa-85fda3b3-gfx1103-v52";
constexpr uint32_t kGfx11PrefetchDist    = 3u;    /* Mesa ac_gpu_info.c:1635 (GFX11) */
constexpr uint32_t kBufSizeTableOff      = 256u;  /*  32 * 8 bytes */
constexpr uint32_t kTexSrdTableOff       = 512u;  /* 128 * 32 bytes */
constexpr uint32_t kSampSrdTableOff      = 4608u; /*  16 * 16 bytes */
constexpr uint32_t kInlineSampTableOff   = 4928u; /*  16 * 16 bytes */
constexpr uint32_t kVtxStrideTableOff    = 5440u; /* +128 -> 5568 stage aux info */
constexpr uint32_t kComputeGridOff       = 5600u; /* u32 gridThreads[3], u32 pad (0 on uniform) */
constexpr uint32_t kResTableMinBytes     = 5632u;
constexpr uint32_t kMaxTexSlots          = 128u;
constexpr uint32_t kMaxSampSlots         = 16u;

uint32_t map_air_wrap_to_gfx11(uint32_t air_addr) {
    switch (air_addr) {
    case 0u: return GFX11_TEX_CLAMP_BORDER; /* clamp_to_zero / clamp_to_border */
    case 1u: return GFX11_TEX_CLAMP_LAST_TEXEL;
    case 2u: return GFX11_TEX_WRAP;
    case 3u: return GFX11_TEX_MIRROR;
    case 4u: return GFX11_TEX_CLAMP_BORDER;
    case 5u: return GFX11_TEX_MIRROR_ONCE_LAST_TEXEL;
    default: return GFX11_TEX_CLAMP_LAST_TEXEL;
    }
}

uint32_t map_air_filter_to_gfx11(uint32_t air_filter) {
    return (air_filter == 1u) ? GFX11_TEX_XY_FILTER_BILINEAR : GFX11_TEX_XY_FILTER_POINT;
}

uint32_t map_air_border_to_gfx11(uint32_t air_border) {
    switch (air_border) {
    case 1u: return GFX11_TEX_BORDER_OPAQUE_BLACK;
    case 2u: return GFX11_TEX_BORDER_OPAQUE_WHITE;
    default: return GFX11_TEX_BORDER_TRANS_BLACK;
    }
}

uint32_t map_air_mip_filter_to_gfx11(uint32_t air_mip) {
    switch (air_mip) {
    case 1u: return GFX11_TEX_MIP_FILTER_POINT;
    case 2u: return GFX11_TEX_MIP_FILTER_LINEAR;
    default: return GFX11_TEX_MIP_FILTER_NONE;
    }
}

uint32_t encode_gfx11_lod_fixed8(float lod) {
    if (!(lod >= 0.0f)) return 0u; /* handles negative and NaN */
    const float clamped = (lod > 15.0f) ? 15.0f : lod;
    const uint32_t fixed = static_cast<uint32_t>(clamped * 256.0f);
    return (fixed > 0xFFFu) ? 0xFFFu : fixed;
}

static uint32_t map_air_inline_cmp_to_gfx11(uint32_t c) {
    /* air_to_nir_cabi.h: 0=never, 1=less, 2=leq, 3=gt, 4=geq, 5=eq, 6=neq, 7=always, 8=none */
    switch (c) {
    case 0u: return 0u; /* NEVER */
    case 1u: return 1u; /* LESS */
    case 2u: return 3u; /* LESSEQUAL */
    case 3u: return 4u; /* GREATER */
    case 4u: return 6u; /* GREATEREQUAL */
    case 5u: return 2u; /* EQUAL */
    case 6u: return 5u; /* NOTEQUAL */
    case 7u: return 7u; /* ALWAYS */
    default: return 0u;
    }
}

void encode_air_inline_sampler_srd(const NmAirInlineSamplerInfo &si, uint32_t srd[4]) {
    const uint32_t clamp_x = map_air_wrap_to_gfx11(si.address_s);
    const uint32_t clamp_y = map_air_wrap_to_gfx11(si.address_t);
    const uint32_t clamp_z = map_air_wrap_to_gfx11(si.address_r);
    uint32_t mag_f = map_air_filter_to_gfx11(si.mag_filter);
    uint32_t min_f = map_air_filter_to_gfx11(si.min_filter);
    const uint32_t mip_f = map_air_mip_filter_to_gfx11(si.mip_filter);
    const uint32_t border_type = map_air_border_to_gfx11(si.border_color);
    const bool has_mip = (mip_f != GFX11_TEX_MIP_FILTER_NONE);
    const uint32_t min_lod_u = has_mip ? encode_gfx11_lod_fixed8(si.lod_min) : 0u;
    uint32_t max_lod_u = has_mip ? encode_gfx11_lod_fixed8(si.lod_max) : 0u;
    if (max_lod_u < min_lod_u) max_lod_u = min_lod_u;
    uint32_t aniso_ratio = 0u;
    if (si.max_anisotropy >= 16u) aniso_ratio = 4u;
    else if (si.max_anisotropy >= 8u) aniso_ratio = 3u;
    else if (si.max_anisotropy >= 4u) aniso_ratio = 2u;
    else if (si.max_anisotropy >= 2u) aniso_ratio = 1u;
    if (aniso_ratio > 0u) {
        min_f = (si.min_filter != 0u) ? GFX11_TEX_XY_FILTER_ANISO_BILINEAR : GFX11_TEX_XY_FILTER_ANISO_POINT;
        mag_f = (si.mag_filter != 0u) ? GFX11_TEX_XY_FILTER_ANISO_BILINEAR : GFX11_TEX_XY_FILTER_ANISO_POINT;
    }
    const uint32_t perf_mip = aniso_ratio ? (aniso_ratio + 6u) : 0u;
    const uint32_t cmp_func = (si.compare_func < 8u) ? map_air_inline_cmp_to_gfx11(si.compare_func) : 0u;
    srd[0] = GFX11_SAMP_W0_CLAMP_X(clamp_x) |
             GFX11_SAMP_W0_CLAMP_Y(clamp_y) |
             GFX11_SAMP_W0_CLAMP_Z(clamp_z) |
             GFX11_SAMP_W0_MAX_ANISO_RATIO(aniso_ratio) |
             GFX11_SAMP_W0_DEPTH_COMPARE_FUNC(cmp_func) |
             ((si.unnormalized_coords != 0u) ? GFX11_SAMP_W0_FORCE_UNNORMALIZED : 0u) |
             GFX11_SAMP_W0_ANISO_THRESHOLD(aniso_ratio >> 1) |
             GFX11_SAMP_W0_ANISO_BIAS(aniso_ratio) |
             GFX11_SAMP_W0_TRUNC_COORD |
             GFX11_SAMP_W0_DISABLE_CUBE_WRAP;
    srd[1] = GFX11_SAMP_W1_MIN_LOD(min_lod_u) |
             GFX11_SAMP_W1_MAX_LOD(max_lod_u) |
             GFX11_SAMP_W1_PERF_MIP(perf_mip);
    srd[2] = GFX11_SAMP_W2_XY_MAG_FILTER(mag_f) |
             GFX11_SAMP_W2_XY_MIN_FILTER(min_f) |
             GFX11_SAMP_W2_MIP_FILTER(mip_f) |
             (aniso_ratio ? 0u : GFX11_SAMP_W2_ANISO_OVERRIDE);
    srd[3] = GFX11_SAMP_W3_BORDER_COLOR_TYPE(border_type);
}

constexpr uint32_t kCacheFlagAllowFp16    = (1u << 0);
constexpr uint32_t kCacheFlagCaptureDisasm = (1u << 1);
constexpr uint32_t kCacheFlagCaptureNir    = (1u << 2);
constexpr uint32_t kCacheFlagIsObject      = (1u << 3);
constexpr uint32_t kCacheFlagNoWmma        = (1u << 4);
constexpr uint32_t kCacheFlagNoLsVec       = (1u << 5);
constexpr uint32_t kCacheFlagNoPackedOpt   = (1u << 6);
constexpr uint32_t kCacheFlagPartialTg     = (1u << 7);
constexpr uint32_t kCacheFlagWave64Pol     = (1u << 8);
constexpr uint32_t kCacheFlagWave32Pol     = (1u << 10);
constexpr uint32_t kCacheFlagNoM15BOpt     = (1u << 11);

struct NinpiaCompilerImpl {
    std::string cache_dir;
    bool has_cache = false;
    ac_compiler_info comp_info{};
};

void set_err(ninpia_compiled_shader_t *out, const char *fmt, ...) {
    if (!out) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out->error_msg, sizeof(out->error_msg), fmt, ap);
    va_end(ap);
}

void sha256_bytes(const void *data, size_t len, uint8_t out[32]) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const uint8_t *p = static_cast<const uint8_t *>(data);
    while (len > 0u) {
        const CC_LONG chunk = static_cast<CC_LONG>(std::min<size_t>(len, 0x40000000u));
        CC_SHA256_Update(&ctx, p, chunk);
        p += chunk;
        len -= static_cast<size_t>(chunk);
    }
    CC_SHA256_Final(out, &ctx);
}

/* Populate ac_compiler_info matching Mesa 26.2 ac_gpu_info.c:ac_fill_compiler_info()
 * for AMD Radeon 780M Phoenix (GFX11.0.3 / CHIP_GFX1103_R1). */
ac_compiler_info make_gfx1103_compiler_info() {
    ac_compiler_info info{};
    info.gfx_level = GFX11;
    info.max_waves_per_simd = 16;
    info.num_physical_sgprs_per_simd = 108 * 16;
    info.num_physical_wave64_vgprs_per_simd = 512;
    info.num_simd_per_compute_unit = 2;
    info.min_sgpr_alloc = 108;
    info.max_sgpr_alloc = 108;
    info.sgpr_alloc_granularity = 108;
    info.wave64_vgpr_alloc_granularity = 512 / 64; /* 8 */
    info.min_wave64_vgpr_alloc = 8;
    info.max_vgpr_alloc = 256;
    info.lds_size_per_workgroup = 65536;
    info.has_lds_bank_count_16 = 0;
    info.has_sram_ecc_enabled = 0;
    info.has_point_sample_accel = 0;
    info.has_fast_fma32 = 1;
    info.has_fma_mix = 1;
    info.has_mad32 = 0;
    info.has_packed_math_16bit = 1;
    info.has_accelerated_dot_product = 1;
    info.has_image_bvh_intersect_ray = 1;
    info.has_ngg_passthru_no_msg = 1;
    info.local_invocation_ids_packed = 1;
    info.has_fmask = 0;
    info.has_3d_cube_border_color_mipmap = 1;
    info.conformant_trunc_coord = 0;
    info.has_attr_ring = 1;
    info.has_attr_ring_wait_bug = 1;
    info.has_smem_with_null_prt_bug = 1;
    return info;
}

uint32_t map_air_bind_kind(uint32_t k) {
    switch (k) {
    case NM_AIR_BIND_BUFFER_DEVICE:      return NINPIA_BIND_BUFFER_DEVICE;
    case NM_AIR_BIND_BUFFER_CONSTANT:    return NINPIA_BIND_CONSTANT;
    case NM_AIR_BIND_BUFFER_THREADGROUP: return NINPIA_BIND_THREADGROUP;
    case NM_AIR_BIND_TEXTURE:            return NINPIA_BIND_TEXTURE;
    case NM_AIR_BIND_SAMPLER:            return NINPIA_BIND_SAMPLER;
    case NM_AIR_BIND_INLINE_SAMPLER:     return NINPIA_BIND_INLINE_SAMPLER;
    case NM_AIR_BIND_ARGUMENT_BUFFER:    return NINPIA_BIND_ARGUMENT_BUFFER;
    default:                             return 0u;
    }
}

struct BufIoLowerState {
    const ac_shader_args *args = nullptr;
    ac_arg buf_table_arg{};
    bool uses_textures = false;
    bool uses_images = false;
    bool uses_global_size = false;
    uint32_t res_table_bytes = 0u;
    uint32_t res_table_tex_slots = 0u;
    /* M15B: Entry-block hoisted res_table pointer & constant-slot buffer VA/size cache
     * to eliminate redundant in-loop s_load_dwordx2 + s_waitcnt lgkmcnt(0) stalls. */
    nir_function_impl *cached_impl = nullptr;
    nir_def *cached_table_va = nullptr;
    nir_def *cached_base_va[NINPIA_MAX_BUF_SLOTS]{};
    nir_def *cached_buf_size[NINPIA_MAX_BUF_SLOTS]{};
    bool had_error = false;
    std::string error;

    void ensure_impl_cache(nir_function_impl *impl) {
        if (cached_impl != impl) {
            cached_impl = impl;
            cached_table_va = nullptr;
            memset(cached_base_va, 0, sizeof(cached_base_va));
            memset(cached_buf_size, 0, sizeof(cached_buf_size));
        }
    }

    void note_res_range(uint32_t end_off) {
        if (end_off > res_table_bytes) {
            res_table_bytes = std::min(end_off, kResTableMinBytes);
        }
    }
    void note_tex_slots(uint32_t count) {
        if (count > res_table_tex_slots) {
            res_table_tex_slots = std::min(count, kMaxTexSlots);
        }
    }
};

static inline uint16_t finalize_res_table_bytes(uint32_t raw_bytes) {
    if (raw_bytes == 0u) return 64u;
    const uint32_t aligned = (raw_bytes + 63u) & ~63u;
    return static_cast<uint16_t>(std::min(aligned, kResTableMinBytes));
}

/* Clamp/validate a resource slot index against limit. */
nir_def *sanitize_res_slot(nir_builder *b, BufIoLowerState *st,
                           nir_def *slot_def, uint32_t limit, const char *kind) {
    nir_def *slot_u32 = slot_def;
    if (slot_u32->bit_size != 32u) {
        slot_u32 = nir_u2u32(b, slot_u32);
    }
    if (nir_src_is_const(nir_src_for_ssa(slot_u32))) {
        const uint32_t cslot = nir_src_as_uint(nir_src_for_ssa(slot_u32));
        if (cslot >= limit) {
            st->had_error = true;
            st->error = std::string(kind) + " slot index " + std::to_string(cslot) +
                        " exceeds table limit (" + std::to_string(limit) + ")";
        }
    }
    return nir_umin(b, slot_u32, nir_imm_int(b, limit - 1u));
}

/* Clamp/validate Metal buffer slot index against NINPIA_MAX_BUF_SLOTS (32). */
nir_def *sanitize_buf_slot(nir_builder *b, BufIoLowerState *st, nir_def *slot_def) {
    return sanitize_res_slot(b, st, slot_def, NINPIA_MAX_BUF_SLOTS, "buffer");
}

nir_def *load_global_const_desc(nir_builder *b, nir_def *addr,
                                unsigned num_components, unsigned align_mul) {
    struct _nir_load_global_constant_indices idx{};
    idx.access = static_cast<gl_access_qualifier>(
        ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    idx.align_mul = align_mul;
    idx.align_offset = 0u;
    return _nir_build_load_global_constant(b, num_components, 32u, addr, idx);
}

nir_def *load_tex_srd(nir_builder *b, BufIoLowerState *st, uint32_t tex_slot, nir_def *dyn_off) {
    if (dyn_off != nullptr) {
        st->note_tex_slots(kMaxTexSlots);
        st->note_res_range(kTexSrdTableOff + kMaxTexSlots * 32u);
    } else {
        const uint32_t clamped = std::min(tex_slot, kMaxTexSlots - 1u);
        st->note_tex_slots(clamped + 1u);
        st->note_res_range(kTexSrdTableOff + (clamped + 1u) * 32u);
    }
    nir_def *slot = nir_imm_int(b, tex_slot);
    if (dyn_off) slot = nir_iadd(b, slot, dyn_off);
    nir_def *slot_u32 = sanitize_res_slot(b, st, slot, kMaxTexSlots, "texture");
    nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
    nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 5), kTexSrdTableOff);
    return load_global_const_desc(b, nir_iadd(b, table_va, off), 8u, 32u);
}

nir_def *load_samp_srd(nir_builder *b, BufIoLowerState *st, uint32_t samp_slot, nir_def *dyn_off) {
    nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
    if (dyn_off == nullptr && samp_slot >= 16u && samp_slot < 32u) {
        st->note_res_range(kInlineSampTableOff + (samp_slot - 16u + 1u) * 16u);
        nir_def *off = nir_imm_int64(b, static_cast<uint64_t>(kInlineSampTableOff) +
                                            static_cast<uint64_t>(samp_slot - 16u) * 16ull);
        return load_global_const_desc(b, nir_iadd(b, table_va, off), 4u, 16u);
    }
    nir_def *slot = nir_imm_int(b, samp_slot);
    if (dyn_off) {
        st->note_res_range(kInlineSampTableOff + 16u * 16u);
        slot = nir_iadd(b, slot, dyn_off);
        nir_def *slot_u32 = (slot->bit_size == 32u) ? slot : nir_u2u32(b, slot);
        nir_def *is_inline = nir_uge_imm(b, slot_u32, 16u);
        nir_def *bound_idx = nir_umin(b, slot_u32, nir_imm_int(b, kMaxSampSlots - 1u));
        nir_def *inline_idx = nir_umin(b, nir_iadd_imm(b, slot_u32, -16), nir_imm_int(b, 15u));
        nir_def *bound_off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, bound_idx), 4), kSampSrdTableOff);
        nir_def *inline_off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, inline_idx), 4), kInlineSampTableOff);
        nir_def *off = nir_bcsel(b, is_inline, inline_off, bound_off);
        return load_global_const_desc(b, nir_iadd(b, table_va, off), 4u, 16u);
    }
    const uint32_t clamped = std::min(samp_slot, kMaxSampSlots - 1u);
    st->note_res_range(kSampSrdTableOff + (clamped + 1u) * 16u);
    nir_def *slot_u32 = sanitize_res_slot(b, st, slot, kMaxSampSlots, "sampler");
    nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 4), kSampSrdTableOff);
    return load_global_const_desc(b, nir_iadd(b, table_va, off), 4u, 16u);
}

bool tex_op_needs_sampler(nir_texop op) {
    switch (op) {
    case nir_texop_tex:
    case nir_texop_txb:
    case nir_texop_txl:
    case nir_texop_txd:
    case nir_texop_lod:
    case nir_texop_tg4:
        return true;
    default:
        return false;
    }
}

bool is_supported_compute_sampler_dim(enum glsl_sampler_dim dim) {
    switch (dim) {
    case GLSL_SAMPLER_DIM_1D:
    case GLSL_SAMPLER_DIM_2D:
    case GLSL_SAMPLER_DIM_3D:
    case GLSL_SAMPLER_DIM_CUBE:
    case GLSL_SAMPLER_DIM_MS:
    case GLSL_SAMPLER_DIM_BUF:
        return true;
    default:
        return false;
    }
}

bool is_supported_compute_tex_op(nir_texop op, bool is_gather_implicit_lod) {
    switch (op) {
    case nir_texop_tex: /* lowered to nir_texop_txl(lod=0.0f) per Metal compute spec */
    case nir_texop_txl:
    case nir_texop_txd:
    case nir_texop_txf:
    case nir_texop_txf_ms:
    case nir_texop_txs:
    case nir_texop_query_levels:
    case nir_texop_texture_samples:
        return true;
    case nir_texop_tg4:
        return !is_gather_implicit_lod;
    default:
        return false;
    }
}

bool resolve_compute_image_deref(nir_builder *b, nir_def *deref_ssa,
                                 uint32_t &out_slot, nir_def *&out_dyn_off,
                                 enum glsl_sampler_dim &out_dim, bool &out_array,
                                 std::string &out_err) {
    out_dyn_off = nullptr;
    nir_deref_instr *deref = nir_src_as_deref(nir_src_for_ssa(deref_ssa));
    if (!deref) {
        out_err = "image_deref_* missing deref instruction";
        return false;
    }
    uint32_t const_off = 0u;
    nir_def *dyn_off = nullptr;
    while (deref && deref->deref_type == nir_deref_type_array) {
        const uint32_t elem_stride =
            (deref->type && glsl_type_is_array(deref->type))
                ? static_cast<uint32_t>(glsl_get_aoa_size(deref->type))
                : 1u;
        if (nir_src_is_const(deref->arr.index)) {
            const_off += static_cast<uint32_t>(nir_src_as_uint(deref->arr.index)) * elem_stride;
        } else {
            nir_def *idx = deref->arr.index.ssa;
            if (idx->bit_size != 32u) idx = nir_u2u32(b, idx);
            nir_def *term = (elem_stride > 1u) ? nir_imul_imm(b, idx, static_cast<int>(elem_stride)) : idx;
            dyn_off = dyn_off ? nir_iadd(b, dyn_off, term) : term;
        }
        deref = nir_deref_instr_parent(deref);
    }
    if (!deref || deref->deref_type != nir_deref_type_var) {
        out_err = "image_deref_* unsupported deref chain in compute";
        return false;
    }
    nir_variable *var = nir_deref_instr_get_variable(deref);
    const glsl_type *img_type = (var && var->type) ? glsl_without_array(var->type) : nullptr;
    if (!var || !img_type || !glsl_type_is_image(img_type)) {
        out_err = "image_deref_* missing valid image variable";
        return false;
    }
    out_dim = glsl_get_sampler_dim(img_type);
    out_array = glsl_sampler_type_is_array(img_type);
    const uint32_t base_slot = static_cast<uint32_t>(var->data.binding) + const_off;
    if (base_slot >= kMaxTexSlots) {
        out_err = "image binding " + std::to_string(base_slot) +
                  " exceeds table limit (" + std::to_string(kMaxTexSlots) + ")";
        return false;
    }
    out_slot = base_slot;
    out_dyn_off = dyn_off;
    return true;
}

bool validate_compute_image_intrinsic(const nir_intrinsic_instr *intr, std::string &err) {
    switch (intr->intrinsic) {
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_size:
    case nir_intrinsic_image_samples:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap: {
        const enum glsl_sampler_dim dim = nir_intrinsic_image_dim(intr);
        const bool is_array = nir_intrinsic_image_array(intr);
        if (!is_supported_compute_sampler_dim(dim)) {
            err = std::string(nir_intrinsic_infos[intr->intrinsic].name) +
                  " unsupported image dim (dim=" +
                  std::to_string(static_cast<int>(dim)) +
                  " array=" + std::to_string(is_array ? 1 : 0) + ")";
            return false;
        }
        if (nir_src_is_const(intr->src[0])) {
            const uint32_t slot = nir_src_as_uint(intr->src[0]);
            if (slot >= kMaxTexSlots) {
                err = std::string(nir_intrinsic_infos[intr->intrinsic].name) +
                      " slot index " + std::to_string(slot) +
                      " exceeds table limit (" + std::to_string(kMaxTexSlots) + ")";
                return false;
            }
        }
        if (intr->intrinsic == nir_intrinsic_image_store) {
            const unsigned data_bs = intr->src[3].ssa->bit_size;
            if (data_bs != 16u && data_bs != 32u) {
                err = "image_store only supports 16-bit or 32-bit data in compute";
                return false;
            }
        }
        return true;
    }
    case nir_intrinsic_image_deref_load:
    case nir_intrinsic_image_deref_store:
    case nir_intrinsic_image_deref_size:
    case nir_intrinsic_image_deref_samples:
    case nir_intrinsic_image_deref_atomic:
    case nir_intrinsic_image_deref_atomic_swap: {
        const nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
        while (d && d->deref_type == nir_deref_type_array) {
            d = nir_deref_instr_parent(d);
        }
        if (!d || d->deref_type != nir_deref_type_var) {
            err = "image_deref_* unsupported deref chain in compute";
            return false;
        }
        const nir_variable *var = nir_deref_instr_get_variable(d);
        const glsl_type *img_type = (var && var->type) ? glsl_without_array(var->type) : nullptr;
        if (!var || !img_type || !glsl_type_is_image(img_type)) {
            err = "image_deref_* missing valid image variable";
            return false;
        }
        const enum glsl_sampler_dim dim = glsl_get_sampler_dim(img_type);
        const bool is_array = glsl_sampler_type_is_array(img_type);
        if (!is_supported_compute_sampler_dim(dim)) {
            err = std::string(nir_intrinsic_infos[intr->intrinsic].name) +
                  " unsupported image dim (dim=" +
                  std::to_string(static_cast<int>(dim)) +
                  " array=" + std::to_string(is_array ? 1 : 0) + ")";
            return false;
        }
        if (intr->intrinsic == nir_intrinsic_image_deref_store) {
            const unsigned data_bs = intr->src[3].ssa->bit_size;
            if (data_bs != 16u && data_bs != 32u) {
                err = "image_deref_store only supports 16-bit or 32-bit data in compute";
                return false;
            }
        }
        return true;
    }
    case nir_intrinsic_bindless_image_load:
    case nir_intrinsic_bindless_image_store:
    case nir_intrinsic_bindless_image_size:
    case nir_intrinsic_bindless_image_samples:
    case nir_intrinsic_bindless_image_atomic:
    case nir_intrinsic_bindless_image_atomic_swap: {
        const nir_def *h = intr->src[0].ssa;
        if (!h || !((h->num_components == 1u && h->bit_size == 64u) ||
                    (h->num_components == 8u && h->bit_size == 32u))) {
            err = std::string("unsupported bindless image handle shape in compute: ") +
                  nir_intrinsic_infos[intr->intrinsic].name;
            return false;
        }
        const enum glsl_sampler_dim dim = nir_intrinsic_image_dim(intr);
        const bool is_array = nir_intrinsic_image_array(intr);
        if (!is_supported_compute_sampler_dim(dim)) {
            err = std::string(nir_intrinsic_infos[intr->intrinsic].name) +
                  " unsupported image dim (dim=" +
                  std::to_string(static_cast<int>(dim)) +
                  " array=" + std::to_string(is_array ? 1 : 0) + ")";
            return false;
        }
        if (intr->intrinsic == nir_intrinsic_bindless_image_store) {
            const unsigned data_bs = intr->src[3].ssa->bit_size;
            if (data_bs != 16u && data_bs != 32u) {
                err = "bindless_image_store only supports 16-bit or 32-bit data in compute";
                return false;
            }
        }
        return true;
    }
    default:
        return true;
    }
}

nir_def *as_u32_vec(nir_builder *b, nir_def *v) {
    if (v->bit_size == 32u) return v;
    return nir_u2u32(b, v);
}

bool lower_compute_tex_and_images_cb(nir_builder *b, nir_instr *instr, void *data) {
    auto *st = static_cast<BufIoLowerState *>(data);
    if (st->had_error) return false;

    if (instr->type == nir_instr_type_tex) {
        nir_tex_instr *tex = nir_instr_as_tex(instr);
        if (!is_supported_compute_sampler_dim(tex->sampler_dim)) {
            st->had_error = true;
            st->error = "compute texture unsupported dim (dim=" +
                        std::to_string(static_cast<int>(tex->sampler_dim)) +
                        " array=" + std::to_string(tex->is_array ? 1 : 0) + ")";
            return false;
        }
        b->cursor = nir_before_instr(instr);
        if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF) {
            tex->sampler_dim = GLSL_SAMPLER_DIM_1D;
            tex->is_array = false;
            if (tex->op == nir_texop_txf &&
                nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0) {
                nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_int(b, 0));
            }
        }
        if (!is_supported_compute_tex_op(tex->op, tex->is_gather_implicit_lod)) {
            st->had_error = true;
            st->error = "unsupported compute nir_texop (" +
                        std::to_string(static_cast<int>(tex->op)) + ")";
            return false;
        }

        st->uses_textures = true;
        bool changed = false;

        /* Metal compute sample() defaults to explicit level 0 (no implicit derivatives in CS). */
        if (tex->op == nir_texop_tex) {
            tex->op = nir_texop_txl;
            if (nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0) {
                nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_float(b, 0.0f));
            }
            changed = true;
        }

        const int tex_off_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_offset);
        const int tex_hdl_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
        if (tex_hdl_idx < 0) {
            nir_def *dyn_off = (tex_off_idx >= 0) ? tex->src[tex_off_idx].src.ssa : nullptr;
            nir_def *srd = load_tex_srd(b, st, tex->texture_index, dyn_off);
            if (tex_off_idx >= 0) {
                nir_tex_instr_remove_src(tex, static_cast<unsigned>(tex_off_idx));
                tex->texture_non_uniform = true;
            }
            nir_tex_instr_add_src(tex, nir_tex_src_texture_handle, srd);
            changed = true;
        } else if (tex->src[tex_hdl_idx].src.ssa->num_components == 1u &&
                   tex->src[tex_hdl_idx].src.ssa->bit_size == 64u) {
            /* M8C Tier 2 Argument Buffer: 64-bit gpuResourceID points to 32B Image SRD. */
            nir_def *srd = load_global_const_desc(b, tex->src[tex_hdl_idx].src.ssa, 8u, 32u);
            nir_src_rewrite(&tex->src[tex_hdl_idx].src, srd);
            tex->texture_non_uniform = true;
            changed = true;
        }

        if (tex_op_needs_sampler(tex->op)) {
            const int samp_off_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset);
            const int samp_hdl_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle);
            if (samp_hdl_idx < 0) {
                nir_def *dyn_off = (samp_off_idx >= 0) ? tex->src[samp_off_idx].src.ssa : nullptr;
                nir_def *srd = load_samp_srd(b, st, tex->sampler_index, dyn_off);
                if (samp_off_idx >= 0) {
                    nir_tex_instr_remove_src(tex, static_cast<unsigned>(samp_off_idx));
                    tex->sampler_non_uniform = true;
                }
                nir_tex_instr_add_src(tex, nir_tex_src_sampler_handle, srd);
                changed = true;
            } else if (tex->src[samp_hdl_idx].src.ssa->num_components == 1u &&
                       tex->src[samp_hdl_idx].src.ssa->bit_size == 64u) {
                /* M8C Tier 2 Argument Buffer: 64-bit gpuResourceID points to 16B Sampler SRD. */
                nir_def *srd = load_global_const_desc(b, tex->src[samp_hdl_idx].src.ssa, 4u, 16u);
                nir_src_rewrite(&tex->src[samp_hdl_idx].src, srd);
                tex->sampler_non_uniform = true;
                changed = true;
            }
        }
        return changed;
    }

    if (instr->type != nir_instr_type_intrinsic) return false;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    if (!validate_compute_image_intrinsic(intr, st->error)) {
        st->had_error = true;
        return false;
    }

    if (intr->intrinsic == nir_intrinsic_bindless_image_load ||
        intr->intrinsic == nir_intrinsic_bindless_image_store ||
        intr->intrinsic == nir_intrinsic_bindless_image_size ||
        intr->intrinsic == nir_intrinsic_bindless_image_samples ||
        intr->intrinsic == nir_intrinsic_bindless_image_atomic ||
        intr->intrinsic == nir_intrinsic_bindless_image_atomic_swap) {
        if (intr->src[0].ssa->num_components == 1u && intr->src[0].ssa->bit_size == 64u) {
            b->cursor = nir_before_instr(instr);
            st->uses_images = true;
            if (nir_intrinsic_image_dim(intr) == GLSL_SAMPLER_DIM_BUF) {
                nir_intrinsic_set_image_dim(intr, GLSL_SAMPLER_DIM_1D);
                nir_intrinsic_set_image_array(intr, false);
            }
            nir_def *srd = load_global_const_desc(b, intr->src[0].ssa, 8u, 32u);
            nir_src_rewrite(&intr->src[0], srd);
            nir_intrinsic_set_access(
                intr, static_cast<gl_access_qualifier>(nir_intrinsic_access(intr) | ACCESS_NON_UNIFORM));
            if (intr->intrinsic == nir_intrinsic_bindless_image_samples) {
                return true;
            } else if (intr->intrinsic == nir_intrinsic_bindless_image_size) {
                nir_src_rewrite(&intr->src[1], as_u32_vec(b, intr->src[1].ssa));
            } else {
                nir_src_rewrite(&intr->src[1], as_u32_vec(b, intr->src[1].ssa));
                nir_src_rewrite(&intr->src[2], as_u32_vec(b, intr->src[2].ssa));
                if (intr->intrinsic == nir_intrinsic_bindless_image_load) {
                    nir_src_rewrite(&intr->src[3], as_u32_vec(b, intr->src[3].ssa));
                } else if (intr->intrinsic == nir_intrinsic_bindless_image_store) {
                    nir_src_rewrite(&intr->src[4], as_u32_vec(b, intr->src[4].ssa));
                }
            }
            return true;
        }
        return false;
    }

    b->cursor = nir_before_instr(instr);
    uint32_t slot = 0u;
    nir_def *dyn_off = nullptr;
    enum glsl_sampler_dim dim = GLSL_SAMPLER_DIM_2D;
    bool is_array = false;
    switch (intr->intrinsic) {
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_size:
    case nir_intrinsic_image_samples:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap:
        if (nir_src_is_const(intr->src[0])) {
            slot = nir_src_as_uint(intr->src[0]);
        } else {
            slot = 0u;
            dyn_off = intr->src[0].ssa;
        }
        dim = nir_intrinsic_image_dim(intr);
        is_array = nir_intrinsic_image_array(intr);
        break;
    case nir_intrinsic_image_deref_load:
    case nir_intrinsic_image_deref_store:
    case nir_intrinsic_image_deref_size:
    case nir_intrinsic_image_deref_samples:
    case nir_intrinsic_image_deref_atomic:
    case nir_intrinsic_image_deref_atomic_swap:
        if (!resolve_compute_image_deref(b, intr->src[0].ssa, slot, dyn_off, dim, is_array, st->error)) {
            st->had_error = true;
            return false;
        }
        break;
    default:
        return false;
    }

    st->uses_images = true;
    if (dim == GLSL_SAMPLER_DIM_BUF) {
        dim = GLSL_SAMPLER_DIM_1D;
        is_array = false;
    }
    nir_def *srd = load_tex_srd(b, st, slot, dyn_off);
    const enum pipe_format fmt = nir_intrinsic_format(intr);
    const enum gl_access_qualifier acc = static_cast<enum gl_access_qualifier>(
        nir_intrinsic_access(intr) | (dyn_off ? ACCESS_NON_UNIFORM : 0));

    if (intr->intrinsic == nir_intrinsic_image_load ||
        intr->intrinsic == nir_intrinsic_image_deref_load) {
        nir_def *coord = as_u32_vec(b, intr->src[1].ssa);
        nir_def *sample_idx = as_u32_vec(b, intr->src[2].ssa);
        nir_def *lod = as_u32_vec(b, intr->src[3].ssa);
        struct _nir_bindless_image_load_indices idx{};
        idx.image_dim = dim;
        idx.image_array = is_array;
        idx.format = fmt;
        idx.access = acc;
        idx.dest_type = nir_intrinsic_dest_type(intr);
        nir_def *res = _nir_build_bindless_image_load(
            b, intr->def.num_components, intr->def.bit_size, srd, coord, sample_idx, lod, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }
    if (intr->intrinsic == nir_intrinsic_image_store ||
        intr->intrinsic == nir_intrinsic_image_deref_store) {
        nir_def *coord = as_u32_vec(b, intr->src[1].ssa);
        nir_def *sample_idx = as_u32_vec(b, intr->src[2].ssa);
        nir_def *data_val = intr->src[3].ssa;
        nir_def *lod = as_u32_vec(b, intr->src[4].ssa);
        struct _nir_bindless_image_store_indices idx{};
        idx.image_dim = dim;
        idx.image_array = is_array;
        idx.format = fmt;
        idx.access = acc;
        idx.src_type = nir_intrinsic_src_type(intr);
        _nir_build_bindless_image_store(b, srd, coord, sample_idx, data_val, lod, idx);
        nir_instr_remove(&intr->instr);
        return true;
    }
    if (intr->intrinsic == nir_intrinsic_image_atomic ||
        intr->intrinsic == nir_intrinsic_image_deref_atomic) {
        nir_def *coord = as_u32_vec(b, intr->src[1].ssa);
        nir_def *sample_idx = as_u32_vec(b, intr->src[2].ssa);
        nir_def *data_val = intr->src[3].ssa;
        struct _nir_bindless_image_atomic_indices idx{};
        idx.image_dim = dim;
        idx.image_array = is_array;
        idx.format = fmt;
        idx.access = acc;
        idx.atomic_op = nir_intrinsic_atomic_op(intr);
        nir_def *res = _nir_build_bindless_image_atomic(
            b, intr->def.bit_size, srd, coord, sample_idx, data_val, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }
    if (intr->intrinsic == nir_intrinsic_image_atomic_swap ||
        intr->intrinsic == nir_intrinsic_image_deref_atomic_swap) {
        nir_def *coord = as_u32_vec(b, intr->src[1].ssa);
        nir_def *sample_idx = as_u32_vec(b, intr->src[2].ssa);
        nir_def *cmp_val = intr->src[3].ssa;
        nir_def *swap_val = intr->src[4].ssa;
        struct _nir_bindless_image_atomic_swap_indices idx{};
        idx.image_dim = dim;
        idx.image_array = is_array;
        idx.format = fmt;
        idx.access = acc;
        idx.atomic_op = nir_intrinsic_atomic_op(intr);
        nir_def *res = _nir_build_bindless_image_atomic_swap(
            b, intr->def.bit_size, srd, coord, sample_idx, cmp_val, swap_val, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }

    if (intr->intrinsic == nir_intrinsic_image_samples ||
        intr->intrinsic == nir_intrinsic_image_deref_samples) {
        struct _nir_bindless_image_samples_indices idx{};
        idx.image_dim = dim;
        idx.image_array = is_array;
        idx.format = fmt;
        idx.access = acc;
        nir_def *res = _nir_build_bindless_image_samples(b, 32u, srd, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }

    /* image_size / image_deref_size */
    nir_def *lod = as_u32_vec(b, intr->src[1].ssa);
    struct _nir_bindless_image_size_indices idx{};
    idx.image_dim = dim;
    idx.image_array = is_array;
    idx.format = fmt;
    idx.access = acc;
    nir_def *res = _nir_build_bindless_image_size(
        b, intr->def.num_components, intr->def.bit_size, srd, lod, idx);
    nir_def_rewrite_uses(&intr->def, res);
    nir_instr_remove(&intr->instr);
    return true;
}

/* ac_nir_lower_resinfo replaces bindless_image_size and nir_texop_txs with
 * bindless_image_descriptor_amd / nir_texop_descriptor_amd, which ACO does not
 * handle directly. Since our src[0] is already the 256-bit vec8 Image SRD,
 * fold them to identity. */
bool lower_descriptor_amd_identity_cb(nir_builder * /*b*/, nir_instr *instr, void * /*data*/) {
    if (instr->type == nir_instr_type_intrinsic) {
        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
        if (intr->intrinsic == nir_intrinsic_bindless_image_descriptor_amd) {
            nir_def_rewrite_uses(&intr->def, intr->src[0].ssa);
            nir_instr_remove(&intr->instr);
            return true;
        }
    } else if (instr->type == nir_instr_type_tex) {
        nir_tex_instr *tex = nir_instr_as_tex(instr);
        if (tex->op == nir_texop_descriptor_amd && tex->num_srcs >= 1u) {
            nir_def_rewrite_uses(&tex->def, tex->src[0].src.ssa);
            nir_instr_remove(&tex->instr);
            return true;
        }
    }
    return false;
}

nir_def *get_hoisted_buf_table_va(nir_builder *b, BufIoLowerState *st) {
    st->ensure_impl_cache(b->impl);
    if (!st->cached_table_va) {
        nir_builder eb = nir_builder_at(nir_before_impl(b->impl));
        st->cached_table_va = nir_pack_64_2x32(&eb, ac_nir_load_arg(&eb, st->args, st->buf_table_arg));
    }
    return st->cached_table_va;
}

/* Load 64-bit canonical buffer VA from buf_table_va + slot * 8. */
nir_def *load_buf_base_va(nir_builder *b, BufIoLowerState *st, nir_def *slot_def) {
    if (nir_src_is_const(nir_src_for_ssa(slot_def))) {
        const uint64_t raw_slot = nir_src_as_uint(nir_src_for_ssa(slot_def));
        if (raw_slot >= NINPIA_MAX_BUF_SLOTS) {
            st->had_error = true;
            st->error = "buffer slot index " + std::to_string(raw_slot) +
                        " exceeds table limit (" + std::to_string(NINPIA_MAX_BUF_SLOTS) + ")";
        }
        const uint32_t cslot = static_cast<uint32_t>(
            std::min<uint64_t>(raw_slot, NINPIA_MAX_BUF_SLOTS - 1u));
        st->note_res_range((cslot + 1u) * 8u);
        if (ninpia_m15b_opt_enabled()) {
            nir_def *table_va = get_hoisted_buf_table_va(b, st);
            if (!st->cached_base_va[cslot]) {
                nir_builder eb = nir_builder_at(nir_after_instr(nir_def_instr(table_va)));
                nir_def *entry_addr = (cslot == 0u)
                    ? table_va
                    : nir_iadd_imm(&eb, table_va, static_cast<uint64_t>(cslot) * 8ull);
                struct _nir_load_global_constant_indices idx{};
                idx.access = static_cast<gl_access_qualifier>(
                    ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
                idx.align_mul = 8;
                idx.align_offset = 0;
                st->cached_base_va[cslot] = _nir_build_load_global_constant(&eb, 1, 64, entry_addr, idx);
            }
            return st->cached_base_va[cslot];
        }
    } else {
        st->note_res_range(NINPIA_MAX_BUF_SLOTS * 8u);
    }
    nir_def *table_va = ninpia_m15b_opt_enabled()
        ? get_hoisted_buf_table_va(b, st)
        : nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
    nir_def *slot_u32 = sanitize_buf_slot(b, st, slot_def);
    nir_def *slot_off = nir_ishl_imm(b, nir_u2u64(b, slot_u32), 3);
    nir_def *entry_addr = nir_iadd(b, table_va, slot_off);
    struct _nir_load_global_constant_indices idx{};
    idx.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    idx.align_mul = 8;
    idx.align_offset = 0;
    return _nir_build_load_global_constant(b, 1, 64, entry_addr, idx);
}

/* Load uint32_t byte size from buf_table_va + 256 + slot * 8. */
nir_def *load_buf_size_u32(nir_builder *b, BufIoLowerState *st, nir_def *slot_def) {
    if (nir_src_is_const(nir_src_for_ssa(slot_def))) {
        const uint64_t raw_slot = nir_src_as_uint(nir_src_for_ssa(slot_def));
        if (raw_slot >= NINPIA_MAX_BUF_SLOTS) {
            st->had_error = true;
            st->error = "buffer slot index " + std::to_string(raw_slot) +
                        " exceeds table limit (" + std::to_string(NINPIA_MAX_BUF_SLOTS) + ")";
        }
        const uint32_t cslot = static_cast<uint32_t>(
            std::min<uint64_t>(raw_slot, NINPIA_MAX_BUF_SLOTS - 1u));
        st->note_res_range(kBufSizeTableOff + (cslot + 1u) * 8u);
        if (ninpia_m15b_opt_enabled()) {
            nir_def *table_va = get_hoisted_buf_table_va(b, st);
            if (!st->cached_buf_size[cslot]) {
                nir_builder eb = nir_builder_at(nir_after_instr(nir_def_instr(table_va)));
                nir_def *entry_addr = nir_iadd_imm(
                    &eb, table_va,
                    static_cast<uint64_t>(kBufSizeTableOff) + static_cast<uint64_t>(cslot) * 8ull);
                struct _nir_load_global_constant_indices idx{};
                idx.access = static_cast<gl_access_qualifier>(
                    ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
                idx.align_mul = 8;
                idx.align_offset = 0;
                st->cached_buf_size[cslot] = _nir_build_load_global_constant(&eb, 1, 32, entry_addr, idx);
            }
            return st->cached_buf_size[cslot];
        }
    } else {
        st->note_res_range(kBufSizeTableOff + NINPIA_MAX_BUF_SLOTS * 8u);
    }
    nir_def *table_va = ninpia_m15b_opt_enabled()
        ? get_hoisted_buf_table_va(b, st)
        : nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
    nir_def *slot_u32 = sanitize_buf_slot(b, st, slot_def);
    nir_def *slot_off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 3), kBufSizeTableOff);
    nir_def *entry_addr = nir_iadd(b, table_va, slot_off);
    struct _nir_load_global_constant_indices idx{};
    idx.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    idx.align_mul = 8;
    idx.align_offset = 0;
    return _nir_build_load_global_constant(b, 1, 32, entry_addr, idx);
}

nir_def *make_buf_elem_addr(nir_builder *b, BufIoLowerState *st,
                            nir_def *slot_def, nir_def *byte_off_def) {
    nir_def *base = load_buf_base_va(b, st, slot_def);
    nir_def *off64 = byte_off_def;
    if (off64->bit_size < 64u) {
        off64 = nir_u2u64(b, off64);
    }
    return nir_iadd(b, base, off64);
}

bool lower_metal_buf_io_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data) {
    auto *st = static_cast<BufIoLowerState *>(data);
    b->cursor = nir_before_instr(&intr->instr);

    switch (intr->intrinsic) {
    case nir_intrinsic_load_ubo: {
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[0].ssa, intr->src[1].ssa);
        const unsigned nc = intr->def.num_components;
        const unsigned bs = intr->def.bit_size;
        const unsigned amul = nir_intrinsic_align_mul(intr);
        const unsigned aoff = nir_intrinsic_align_offset(intr);
        struct _nir_load_global_constant_indices idx{};
        idx.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
        idx.align_mul = amul ? amul : std::max(1u, bs / 8u);
        idx.align_offset = aoff;
        nir_def *val = _nir_build_load_global_constant(b, nc, bs, addr, idx);
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_ssbo: {
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[0].ssa, intr->src[1].ssa);
        const unsigned nc = intr->def.num_components;
        const unsigned bs = intr->def.bit_size;
        const unsigned amul = nir_intrinsic_align_mul(intr);
        const unsigned aoff = nir_intrinsic_align_offset(intr);
        const gl_access_qualifier acc = nir_intrinsic_access(intr);
        nir_def *val = nullptr;
        if (acc & ACCESS_NON_WRITEABLE) {
            struct _nir_load_global_constant_indices idx{};
            idx.access = acc;
            idx.align_mul = amul ? amul : std::max(1u, bs / 8u);
            idx.align_offset = aoff;
            val = _nir_build_load_global_constant(b, nc, bs, addr, idx);
        } else {
            struct _nir_load_global_indices idx{};
            idx.access = acc;
            idx.align_mul = amul ? amul : std::max(1u, bs / 8u);
            idx.align_offset = aoff;
            val = _nir_build_load_global(b, nc, bs, addr, idx);
        }
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_store_ssbo: {
        nir_def *val = intr->src[0].ssa;
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[1].ssa, intr->src[2].ssa);
        const unsigned amul = nir_intrinsic_align_mul(intr);
        const unsigned aoff = nir_intrinsic_align_offset(intr);
        const unsigned wmask = nir_intrinsic_write_mask(intr);
        const gl_access_qualifier acc = nir_intrinsic_access(intr);
        struct _nir_store_global_indices idx{};
        idx.write_mask = wmask;
        idx.access = acc;
        idx.align_mul = amul ? amul : std::max(1u, val->bit_size / 8u);
        idx.align_offset = aoff;
        _nir_build_store_global(b, val, addr, idx);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_ssbo_atomic: {
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[0].ssa, intr->src[1].ssa);
        nir_def *val = intr->src[2].ssa;
        struct _nir_global_atomic_indices idx{};
        idx.atomic_op = nir_intrinsic_atomic_op(intr);
        nir_def *res = _nir_build_global_atomic(b, intr->def.bit_size, addr, val, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_ssbo_atomic_swap: {
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[0].ssa, intr->src[1].ssa);
        nir_def *cmp = intr->src[2].ssa;
        nir_def *nw  = intr->src[3].ssa;
        struct _nir_global_atomic_swap_indices idx{};
        idx.atomic_op = nir_intrinsic_atomic_op(intr);
        nir_def *res = _nir_build_global_atomic_swap(b, intr->def.bit_size, addr, cmp, nw, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_get_ssbo_size: {
        nir_def *sz = load_buf_size_u32(b, st, intr->src[0].ssa);
        nir_def_rewrite_uses(&intr->def, sz);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_ssbo_address: {
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[0].ssa, intr->src[1].ssa);
        nir_def_rewrite_uses(&intr->def, addr);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_push_constant: {
        st->note_res_range(kResTableMinBytes);
        const uint32_t base_off = nir_intrinsic_base(intr);
        nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
        nir_def *off = nir_iadd_imm(b, nir_u2u64(b, intr->src[0].ssa),
                                    static_cast<uint64_t>(kVtxStrideTableOff) +
                                        static_cast<uint64_t>(base_off));
        nir_def *addr = nir_iadd(b, table_va, off);
        struct _nir_load_global_constant_indices idx{};
        idx.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
        idx.align_mul = 4u;
        idx.align_offset = 0u;
        nir_def *val = _nir_build_load_global_constant(b, intr->def.num_components, intr->def.bit_size, addr, idx);
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_global_size: {
        st->uses_global_size = true;
        st->note_res_range(kComputeGridOff + 16u);
        nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
        nir_def *addr = nir_iadd_imm(b, table_va, kComputeGridOff);
        nir_def *val4 = load_global_const_desc(b, addr, 4u, 16u);
        nir_def *val = (intr->def.num_components < 4u)
                           ? nir_channels(b, val4, (1u << intr->def.num_components) - 1u)
                           : val4;
        if (intr->def.bit_size == 64u) {
            val = nir_u2u64(b, val);
        }
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_vulkan_descriptor:
    case nir_intrinsic_vulkan_resource_index:
    case nir_intrinsic_load_ubo_vec4:
        st->had_error = true;
        st->error = std::string("unsupported descriptor intrinsic: ") +
                    nir_intrinsic_infos[intr->intrinsic].name;
        return false;
    default:
        return false;
    }
}

/* v73: Compute [[stage_in]] attribute descriptor decoding & NIR lowering
 * (MTLStageInputOutputDescriptor + setStageInRegion:). Uses the exact same
 * ninpia_vertex_format_t numeric IDs as ninpia_aco_gfx.cpp and reads optional
 * stageInRegion { origin[3], has_region, size[3], pad } at res_table + 5568
 * via load_push_constant(base = 128u). */
enum class CsAttrDecodeKind {
    Float32,
    Half16,
    UInt32,
    Int32,
    UChar,
    Char,
    UCharNorm,
    CharNorm,
    UChar4NormBGRA,
    UShort,
    Short,
    UShortNorm,
    ShortNorm,
    UInt1010102Norm,
    Int1010102Norm,
};

struct CsAttrFmtInfo {
    uint32_t elem_bytes = 0u;
    uint32_t elem_align = 1u;
    uint32_t load_nc = 0u;
    uint32_t load_bs = 32u;
    uint32_t comps = 0u;
    bool is_float = false;
    bool is_signed = false;
    CsAttrDecodeKind kind = CsAttrDecodeKind::Float32;
};

bool get_cs_stage_in_fmt_info(uint32_t fmt, CsAttrFmtInfo &out) {
    out = CsAttrFmtInfo{};
    switch (static_cast<ninpia_vertex_format_t>(fmt)) {
    case NINPIA_VTX_FMT_FLOAT:           out = { 4u, 4u, 1u, 32u, 1u, true,  false, CsAttrDecodeKind::Float32 }; return true;
    case NINPIA_VTX_FMT_FLOAT2:          out = { 8u, 4u, 2u, 32u, 2u, true,  false, CsAttrDecodeKind::Float32 }; return true;
    case NINPIA_VTX_FMT_FLOAT3:          out = {12u, 4u, 3u, 32u, 3u, true,  false, CsAttrDecodeKind::Float32 }; return true;
    case NINPIA_VTX_FMT_FLOAT4:          out = {16u, 4u, 4u, 32u, 4u, true,  false, CsAttrDecodeKind::Float32 }; return true;
    case NINPIA_VTX_FMT_HALF:            out = { 2u, 2u, 1u, 16u, 1u, true,  false, CsAttrDecodeKind::Half16 }; return true;
    case NINPIA_VTX_FMT_HALF2:           out = { 4u, 2u, 2u, 16u, 2u, true,  false, CsAttrDecodeKind::Half16 }; return true;
    case NINPIA_VTX_FMT_HALF3:           out = { 6u, 2u, 3u, 16u, 3u, true,  false, CsAttrDecodeKind::Half16 }; return true;
    case NINPIA_VTX_FMT_HALF4:           out = { 8u, 2u, 4u, 16u, 4u, true,  false, CsAttrDecodeKind::Half16 }; return true;
    case NINPIA_VTX_FMT_UINT:            out = { 4u, 4u, 1u, 32u, 1u, false, false, CsAttrDecodeKind::UInt32 }; return true;
    case NINPIA_VTX_FMT_UINT2:           out = { 8u, 4u, 2u, 32u, 2u, false, false, CsAttrDecodeKind::UInt32 }; return true;
    case NINPIA_VTX_FMT_UINT3:           out = {12u, 4u, 3u, 32u, 3u, false, false, CsAttrDecodeKind::UInt32 }; return true;
    case NINPIA_VTX_FMT_UINT4:           out = {16u, 4u, 4u, 32u, 4u, false, false, CsAttrDecodeKind::UInt32 }; return true;
    case NINPIA_VTX_FMT_INT:             out = { 4u, 4u, 1u, 32u, 1u, false, true,  CsAttrDecodeKind::Int32 }; return true;
    case NINPIA_VTX_FMT_INT2:            out = { 8u, 4u, 2u, 32u, 2u, false, true,  CsAttrDecodeKind::Int32 }; return true;
    case NINPIA_VTX_FMT_INT3:            out = {12u, 4u, 3u, 32u, 3u, false, true,  CsAttrDecodeKind::Int32 }; return true;
    case NINPIA_VTX_FMT_INT4:            out = {16u, 4u, 4u, 32u, 4u, false, true,  CsAttrDecodeKind::Int32 }; return true;
    case NINPIA_VTX_FMT_UCHAR:           out = { 1u, 1u, 1u,  8u, 1u, false, false, CsAttrDecodeKind::UChar }; return true;
    case NINPIA_VTX_FMT_UCHAR2:          out = { 2u, 1u, 2u,  8u, 2u, false, false, CsAttrDecodeKind::UChar }; return true;
    case NINPIA_VTX_FMT_UCHAR3:          out = { 3u, 1u, 3u,  8u, 3u, false, false, CsAttrDecodeKind::UChar }; return true;
    case NINPIA_VTX_FMT_UCHAR4:          out = { 4u, 1u, 4u,  8u, 4u, false, false, CsAttrDecodeKind::UChar }; return true;
    case NINPIA_VTX_FMT_CHAR:            out = { 1u, 1u, 1u,  8u, 1u, false, true,  CsAttrDecodeKind::Char }; return true;
    case NINPIA_VTX_FMT_CHAR2:           out = { 2u, 1u, 2u,  8u, 2u, false, true,  CsAttrDecodeKind::Char }; return true;
    case NINPIA_VTX_FMT_CHAR3:           out = { 3u, 1u, 3u,  8u, 3u, false, true,  CsAttrDecodeKind::Char }; return true;
    case NINPIA_VTX_FMT_CHAR4:           out = { 4u, 1u, 4u,  8u, 4u, false, true,  CsAttrDecodeKind::Char }; return true;
    case NINPIA_VTX_FMT_UCHAR_NORM:      out = { 1u, 1u, 1u,  8u, 1u, true,  false, CsAttrDecodeKind::UCharNorm }; return true;
    case NINPIA_VTX_FMT_UCHAR2_NORM:     out = { 2u, 1u, 2u,  8u, 2u, true,  false, CsAttrDecodeKind::UCharNorm }; return true;
    case NINPIA_VTX_FMT_UCHAR3_NORM:     out = { 3u, 1u, 3u,  8u, 3u, true,  false, CsAttrDecodeKind::UCharNorm }; return true;
    case NINPIA_VTX_FMT_UCHAR4_NORM:     out = { 4u, 1u, 4u,  8u, 4u, true,  false, CsAttrDecodeKind::UCharNorm }; return true;
    case NINPIA_VTX_FMT_CHAR_NORM:       out = { 1u, 1u, 1u,  8u, 1u, true,  true,  CsAttrDecodeKind::CharNorm }; return true;
    case NINPIA_VTX_FMT_CHAR2_NORM:      out = { 2u, 1u, 2u,  8u, 2u, true,  true,  CsAttrDecodeKind::CharNorm }; return true;
    case NINPIA_VTX_FMT_CHAR3_NORM:      out = { 3u, 1u, 3u,  8u, 3u, true,  true,  CsAttrDecodeKind::CharNorm }; return true;
    case NINPIA_VTX_FMT_CHAR4_NORM:      out = { 4u, 1u, 4u,  8u, 4u, true,  true,  CsAttrDecodeKind::CharNorm }; return true;
    case NINPIA_VTX_FMT_UCHAR4_NORM_BGRA:out = { 4u, 1u, 4u,  8u, 4u, true,  false, CsAttrDecodeKind::UChar4NormBGRA }; return true;
    case NINPIA_VTX_FMT_USHORT:          out = { 2u, 2u, 1u, 16u, 1u, false, false, CsAttrDecodeKind::UShort }; return true;
    case NINPIA_VTX_FMT_USHORT2:         out = { 4u, 2u, 2u, 16u, 2u, false, false, CsAttrDecodeKind::UShort }; return true;
    case NINPIA_VTX_FMT_USHORT3:         out = { 6u, 2u, 3u, 16u, 3u, false, false, CsAttrDecodeKind::UShort }; return true;
    case NINPIA_VTX_FMT_USHORT4:         out = { 8u, 2u, 4u, 16u, 4u, false, false, CsAttrDecodeKind::UShort }; return true;
    case NINPIA_VTX_FMT_SHORT:           out = { 2u, 2u, 1u, 16u, 1u, false, true,  CsAttrDecodeKind::Short }; return true;
    case NINPIA_VTX_FMT_SHORT2:          out = { 4u, 2u, 2u, 16u, 2u, false, true,  CsAttrDecodeKind::Short }; return true;
    case NINPIA_VTX_FMT_SHORT3:          out = { 6u, 2u, 3u, 16u, 3u, false, true,  CsAttrDecodeKind::Short }; return true;
    case NINPIA_VTX_FMT_SHORT4:          out = { 8u, 2u, 4u, 16u, 4u, false, true,  CsAttrDecodeKind::Short }; return true;
    case NINPIA_VTX_FMT_USHORT_NORM:     out = { 2u, 2u, 1u, 16u, 1u, true,  false, CsAttrDecodeKind::UShortNorm }; return true;
    case NINPIA_VTX_FMT_USHORT2_NORM:    out = { 4u, 2u, 2u, 16u, 2u, true,  false, CsAttrDecodeKind::UShortNorm }; return true;
    case NINPIA_VTX_FMT_USHORT3_NORM:    out = { 6u, 2u, 3u, 16u, 3u, true,  false, CsAttrDecodeKind::UShortNorm }; return true;
    case NINPIA_VTX_FMT_USHORT4_NORM:    out = { 8u, 2u, 4u, 16u, 4u, true,  false, CsAttrDecodeKind::UShortNorm }; return true;
    case NINPIA_VTX_FMT_SHORT_NORM:      out = { 2u, 2u, 1u, 16u, 1u, true,  true,  CsAttrDecodeKind::ShortNorm }; return true;
    case NINPIA_VTX_FMT_SHORT2_NORM:     out = { 4u, 2u, 2u, 16u, 2u, true,  true,  CsAttrDecodeKind::ShortNorm }; return true;
    case NINPIA_VTX_FMT_SHORT3_NORM:     out = { 6u, 2u, 3u, 16u, 3u, true,  true,  CsAttrDecodeKind::ShortNorm }; return true;
    case NINPIA_VTX_FMT_SHORT4_NORM:     out = { 8u, 2u, 4u, 16u, 4u, true,  true,  CsAttrDecodeKind::ShortNorm }; return true;
    case NINPIA_VTX_FMT_UINT1010102_NORM:out = { 4u, 4u, 1u, 32u, 4u, true,  false, CsAttrDecodeKind::UInt1010102Norm }; return true;
    case NINPIA_VTX_FMT_INT1010102_NORM: out = { 4u, 4u, 1u, 32u, 4u, true,  true,  CsAttrDecodeKind::Int1010102Norm }; return true;
    default:
        return false;
    }
}

bool lower_compute_stage_in(nir_shader *nir,
                            const ninpia_compute_stage_in_desc_t *desc,
                            std::string &out_err) {
    std::vector<nir_intrinsic_instr *> attr_loads;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_input) {
                    attr_loads.push_back(intr);
                }
            }
        }
    }
    if (attr_loads.empty()) return true;
    if (!desc || desc->num_attrs == 0u) {
        out_err = "compute kernel uses [[stage_in]] attributes without MTLStageInputOutputDescriptor";
        return false;
    }
    if (desc->num_attrs > NINPIA_MAX_STAGE_IN_ATTRS) {
        out_err = "compute stage_in num_attrs exceeds limit";
        return false;
    }

    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_builder b = nir_builder_create(impl);

    auto load_stage_in_u32 = [&](uint32_t word_idx) -> nir_def * {
        struct _nir_load_push_constant_indices pc{};
        /* NINPIA_RES_TABLE_VTX_STRIDE_OFF(5440) + 128 == NINPIA_RES_TABLE_COMPUTE_STAGE_IN_OFF(5568). */
        pc.base = 128u + word_idx * 4u;
        pc.range = 4u;
        return _nir_build_load_push_constant(&b, 1u, 32u, nir_imm_int(&b, 0), pc);
    };

    for (nir_intrinsic_instr *intr : attr_loads) {
        const nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
        if (sem.location < VERT_ATTRIB_GENERIC0) {
            out_err = "unsupported non-generic compute stage_in location " + std::to_string(sem.location);
            return false;
        }
        const uint32_t attr_loc = static_cast<uint32_t>(sem.location - VERT_ATTRIB_GENERIC0);
        const ninpia_stage_in_attr_t *attr = nullptr;
        for (uint32_t ai = 0u; ai < desc->num_attrs; ++ai) {
            if (desc->attrs[ai].location == attr_loc) {
                attr = &desc->attrs[ai];
                break;
            }
        }
        if (!attr) {
            out_err = "missing compute stage_in attribute descriptor for location " + std::to_string(attr_loc);
            return false;
        }
        if (attr->buffer_index >= NINPIA_MAX_BUF_SLOTS) {
            out_err = "compute stage_in buffer_index out of range at location " + std::to_string(attr_loc);
            return false;
        }
        const unsigned comp_off = nir_intrinsic_component(intr);
        const unsigned out_nc = intr->def.num_components;
        const unsigned out_bs = intr->def.bit_size;
        if (comp_off + out_nc > 4u || (out_bs != 8u && out_bs != 16u && out_bs != 32u)) {
            out_err = "unsupported compute stage_in shape at location " + std::to_string(attr_loc);
            return false;
        }
        CsAttrFmtInfo fi{};
        if (!get_cs_stage_in_fmt_info(attr->format, fi)) {
            out_err = "unsupported compute stage_in format (" + std::to_string(attr->format) +
                      ") at location " + std::to_string(attr_loc);
            return false;
        }

        b.cursor = nir_before_instr(&intr->instr);

        nir_def *elem_idx = nullptr;
        nir_def *region_ok = nir_imm_true(&b);
        const uint32_t rate = (attr->step_rate == 0u) ? 1u : attr->step_rate;
        switch (static_cast<ninpia_stage_in_step_t>(attr->step_func)) {
        case NINPIA_CS_STEP_CONSTANT:
            elem_idx = nir_imm_int(&b, 0);
            break;
        case NINPIA_CS_STEP_GRID_X:
        case NINPIA_CS_STEP_GRID_Y: {
            const uint32_t axis = (attr->step_func == NINPIA_CS_STEP_GRID_Y) ? 1u : 0u;
            nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32u), axis);
            nir_def *orig = load_stage_in_u32(axis);
            nir_def *has_reg = nir_ine_imm(&b, load_stage_in_u32(3u), 0);
            nir_def *rsize = load_stage_in_u32(4u + axis);
            nir_def *reg_in = nir_ior(&b, nir_inot(&b, has_reg),
                                      nir_ior(&b, nir_ieq_imm(&b, rsize, 0), nir_ult(&b, gid, rsize)));
            region_ok = reg_in;
            nir_def *coord = nir_iadd(&b, gid, orig);
            elem_idx = (rate > 1u) ? nir_udiv_imm(&b, coord, rate) : coord;
            break;
        }
        case NINPIA_CS_STEP_GRID_X_INDEXED:
        case NINPIA_CS_STEP_GRID_Y_INDEXED: {
            if (desc->index_type != 1u && desc->index_type != 2u) {
                out_err = "indexed compute stage_in requires indexType uint16 or uint32";
                return false;
            }
            if (desc->index_buffer_index >= NINPIA_MAX_BUF_SLOTS) {
                out_err = "compute stage_in indexBufferIndex out of range";
                return false;
            }
            const uint32_t axis = (attr->step_func == NINPIA_CS_STEP_GRID_Y_INDEXED) ? 1u : 0u;
            nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32u), axis);
            nir_def *orig = load_stage_in_u32(axis);
            nir_def *has_reg = nir_ine_imm(&b, load_stage_in_u32(3u), 0);
            nir_def *rsize = load_stage_in_u32(4u + axis);
            region_ok = nir_ior(&b, nir_inot(&b, has_reg),
                                nir_ior(&b, nir_ieq_imm(&b, rsize, 0), nir_ult(&b, gid, rsize)));
            nir_def *coord = nir_iadd(&b, gid, orig);
            const uint32_t ib_shift = (desc->index_type == 1u) ? 1u : 2u;
            const uint32_t ib_bytes = (desc->index_type == 1u) ? 2u : 4u;
            nir_def *ib_off64 = nir_ishl_imm(&b, nir_u2u64(&b, coord), ib_shift);
            nir_def *ib_end64 = nir_iadd_imm(&b, ib_off64, ib_bytes);
            struct _nir_get_ssbo_size_indices ib_sz_idx{};
            nir_def *ib_sz64 = nir_u2u64(&b, _nir_build_get_ssbo_size(
                &b, 32u, nir_imm_int(&b, static_cast<int>(desc->index_buffer_index)), ib_sz_idx));
            nir_def *ib_ok = nir_iand(&b, region_ok,
                                      nir_iand(&b, nir_uge(&b, ib_end64, ib_off64),
                                                   nir_uge(&b, ib_sz64, ib_end64)));
            nir_if *ib_if = nir_push_if(&b, ib_ok);
            struct _nir_load_ubo_indices ib_ubo{};
            ib_ubo.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            ib_ubo.align_mul = ib_bytes;
            ib_ubo.range = ~0u;
            nir_def *raw_idx = _nir_build_load_ubo(
                &b, 1u, ib_bytes * 8u,
                nir_imm_int(&b, static_cast<int>(desc->index_buffer_index)),
                nir_u2u32(&b, ib_off64), ib_ubo);
            nir_def *idx_u32 = (ib_bytes == 2u) ? nir_u2u32(&b, raw_idx) : raw_idx;
            nir_push_else(&b, ib_if);
            nir_def *idx_zero = nir_imm_int(&b, 0);
            nir_pop_if(&b, ib_if);
            nir_def *fetched = nir_if_phi(&b, idx_u32, idx_zero);
            region_ok = ib_ok;
            elem_idx = (rate > 1u) ? nir_udiv_imm(&b, fetched, rate) : fetched;
            break;
        }
        default:
            out_err = "invalid compute stage_in step_func at location " + std::to_string(attr_loc);
            return false;
        }

        nir_def *idx64 = nir_u2u64(&b, elem_idx);
        nir_def *stride64 = nir_imm_int64(&b, static_cast<uint64_t>(attr->stride));
        uint32_t align_mul = 1u;
        const uint32_t combined_align = attr->offset | attr->stride;
        if (fi.elem_align >= 4u && (combined_align & 3u) == 0u) align_mul = 4u;
        else if (fi.elem_align >= 2u && (combined_align & 1u) == 0u) align_mul = 2u;

        nir_def *byte_off64 = nir_iadd_imm(&b, nir_imul(&b, idx64, stride64),
                                           static_cast<uint64_t>(attr->offset));
        nir_def *end_off64 = nir_iadd_imm(&b, byte_off64, static_cast<uint64_t>(fi.elem_bytes));

        struct _nir_get_ssbo_size_indices sz_idx{};
        nir_def *buf_size64 = nir_u2u64(&b, _nir_build_get_ssbo_size(
            &b, 32u, nir_imm_int(&b, static_cast<int>(attr->buffer_index)), sz_idx));
        nir_def *in_bounds = nir_iand(&b, region_ok,
                                      nir_iand(&b, nir_uge(&b, end_off64, byte_off64),
                                                   nir_uge(&b, buf_size64, end_off64)));

        nir_if *nif = nir_push_if(&b, in_bounds);
        nir_def *byte_off32 = nir_u2u32(&b, byte_off64);
        struct _nir_load_ubo_indices ubo_idx{};
        ubo_idx.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
        ubo_idx.align_mul = align_mul;
        ubo_idx.align_offset = 0u;
        ubo_idx.range_base = 0u;
        ubo_idx.range = ~0u;
        nir_def *loaded = _nir_build_load_ubo(
            &b, fi.load_nc, fi.load_bs,
            nir_imm_int(&b, static_cast<int>(attr->buffer_index)), byte_off32, ubo_idx);
        nir_push_else(&b, nif);
        nir_def *zero = nir_imm_zero(&b, fi.load_nc, fi.load_bs);
        nir_pop_if(&b, nif);
        nir_def *raw = nir_if_phi(&b, loaded, zero);

        const nir_alu_type dst_type = nir_intrinsic_dest_type(intr);
        const nir_alu_type dst_base = nir_alu_type_get_base_type(dst_type);
        const bool dst_is_float =
            (dst_base == nir_type_float) ||
            (dst_base == nir_type_invalid && fi.is_float);
        const bool dst_is_sint =
            (dst_base == nir_type_int) ||
            (dst_base == nir_type_invalid && !fi.is_float && fi.is_signed);

        nir_def *one32 = dst_is_float ? nir_imm_float(&b, 1.0f) : nir_imm_int(&b, 1);
        nir_def *zero32 = nir_imm_int(&b, 0);
        nir_def *comps[4] = {zero32, zero32, zero32, one32};

        switch (fi.kind) {
        case CsAttrDecodeKind::Float32:
            for (unsigned c = 0u; c < fi.comps; ++c) comps[c] = nir_channel(&b, raw, c);
            break;
        case CsAttrDecodeKind::UInt32:
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, raw, c);
                comps[c] = dst_is_float ? nir_u2f32(&b, v) : v;
            }
            break;
        case CsAttrDecodeKind::Int32:
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, raw, c);
                comps[c] = dst_is_float ? nir_i2f32(&b, v) : v;
            }
            break;
        case CsAttrDecodeKind::Half16: {
            nir_def *f32 = nir_f2f32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) comps[c] = nir_channel(&b, f32, c);
            break;
        }
        case CsAttrDecodeKind::UChar:
        case CsAttrDecodeKind::UShort: {
            nir_def *u32 = nir_u2u32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, u32, c);
                comps[c] = dst_is_float ? nir_u2f32(&b, v) : v;
            }
            break;
        }
        case CsAttrDecodeKind::Char:
        case CsAttrDecodeKind::Short: {
            nir_def *i32 = nir_i2i32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, i32, c);
                comps[c] = dst_is_float ? nir_i2f32(&b, v) : v;
            }
            break;
        }
        case CsAttrDecodeKind::UCharNorm: {
            constexpr float kInv255 = 1.0f / 255.0f;
            nir_def *u32 = nir_u2u32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c)
                comps[c] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, c)), kInv255);
            break;
        }
        case CsAttrDecodeKind::UChar4NormBGRA: {
            constexpr float kInv255 = 1.0f / 255.0f;
            nir_def *u32 = nir_u2u32(&b, raw);
            comps[0] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 2u)), kInv255);
            comps[1] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 1u)), kInv255);
            comps[2] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 0u)), kInv255);
            comps[3] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 3u)), kInv255);
            break;
        }
        case CsAttrDecodeKind::CharNorm: {
            constexpr float kInv127 = 1.0f / 127.0f;
            nir_def *i32 = nir_i2i32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c)
                comps[c] = nir_fmax(&b, nir_fmul_imm(&b, nir_i2f32(&b, nir_channel(&b, i32, c)), kInv127),
                                    nir_imm_float(&b, -1.0f));
            break;
        }
        case CsAttrDecodeKind::UShortNorm: {
            constexpr float kInv65535 = 1.0f / 65535.0f;
            nir_def *u32 = nir_u2u32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c)
                comps[c] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, c)), kInv65535);
            break;
        }
        case CsAttrDecodeKind::ShortNorm: {
            constexpr float kInv32767 = 1.0f / 32767.0f;
            nir_def *i32 = nir_i2i32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c)
                comps[c] = nir_fmax(&b, nir_fmul_imm(&b, nir_i2f32(&b, nir_channel(&b, i32, c)), kInv32767),
                                    nir_imm_float(&b, -1.0f));
            break;
        }
        case CsAttrDecodeKind::UInt1010102Norm: {
            constexpr float kInv1023 = 1.0f / 1023.0f;
            constexpr float kInv3 = 1.0f / 3.0f;
            comps[0] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw,  0u, 10u)), kInv1023);
            comps[1] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw, 10u, 10u)), kInv1023);
            comps[2] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw, 20u, 10u)), kInv1023);
            comps[3] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw, 30u,  2u)), kInv3);
            break;
        }
        case CsAttrDecodeKind::Int1010102Norm: {
            constexpr float kInv511 = 1.0f / 511.0f;
            comps[0] = nir_fmax(&b, nir_fmul_imm(&b, nir_i2f32(&b, nir_ibfe_imm(&b, raw,  0u, 10u)), kInv511), nir_imm_float(&b, -1.0f));
            comps[1] = nir_fmax(&b, nir_fmul_imm(&b, nir_i2f32(&b, nir_ibfe_imm(&b, raw, 10u, 10u)), kInv511), nir_imm_float(&b, -1.0f));
            comps[2] = nir_fmax(&b, nir_fmul_imm(&b, nir_i2f32(&b, nir_ibfe_imm(&b, raw, 20u, 10u)), kInv511), nir_imm_float(&b, -1.0f));
            comps[3] = nir_fmax(&b, nir_i2f32(&b, nir_ibfe_imm(&b, raw, 30u, 2u)), nir_imm_float(&b, -1.0f));
            break;
        }
        }

        if (fi.is_float && !dst_is_float) {
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = dst_is_sint ? nir_f2i32(&b, comps[c]) : nir_f2u32(&b, comps[c]);
            }
        }

        nir_def *out_vec[4]{};
        for (unsigned i = 0u; i < out_nc; ++i) {
            out_vec[i] = comps[comp_off + i];
        }
        nir_def *res = nir_vec(&b, out_vec, out_nc);
        if (out_bs == 16u) {
            if (dst_is_float) res = nir_f2f16(&b, res);
            else if (dst_is_sint) res = nir_i2i16(&b, res);
            else res = nir_u2u16(&b, res);
        } else if (out_bs == 8u) {
            if (dst_is_sint) res = nir_i2i8(&b, res);
            else res = nir_u2u8(&b, res);
        }

        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
    }

    nir_progress(true, impl, nir_metadata_none);
    return true;
}

struct SysValUsage {
    bool uses_block_id[3] = {false, false, false};
    bool uses_thread_id[3] = {false, false, false};
    bool uses_local_invocation_idx = false;
    bool uses_grid_size = false;
    bool has_barrier = false;
    bool has_device_barrier = false;
    bool has_global_writes = false;
    bool uses_fp16 = false;
    bool uses_shared_mem = false;
    bool uses_subgroup_ops = false;
    bool uses_ray_tracing = false;
    bool has_unsupported_image_or_tex = false;
    std::string unsupported_op;
};

bool is_subgroup_or_quad_intrinsic(nir_intrinsic_op op) {
    switch (op) {
    case nir_intrinsic_load_subgroup_size:
    case nir_intrinsic_load_subgroup_invocation:
    case nir_intrinsic_load_subgroup_id:
    case nir_intrinsic_load_num_subgroups:
    case nir_intrinsic_load_subgroup_eq_mask:
    case nir_intrinsic_load_subgroup_ge_mask:
    case nir_intrinsic_load_subgroup_gt_mask:
    case nir_intrinsic_load_subgroup_le_mask:
    case nir_intrinsic_load_subgroup_lt_mask:
    case nir_intrinsic_elect:
    case nir_intrinsic_vote_any:
    case nir_intrinsic_vote_all:
    case nir_intrinsic_vote_feq:
    case nir_intrinsic_vote_ieq:
    case nir_intrinsic_ballot:
    case nir_intrinsic_ballot_relaxed:
    case nir_intrinsic_ballot_bitfield_extract:
    case nir_intrinsic_ballot_bit_count_reduce:
    case nir_intrinsic_ballot_bit_count_inclusive:
    case nir_intrinsic_ballot_bit_count_exclusive:
    case nir_intrinsic_ballot_find_lsb:
    case nir_intrinsic_ballot_find_msb:
    case nir_intrinsic_inverse_ballot:
    case nir_intrinsic_read_invocation:
    case nir_intrinsic_read_first_invocation:
    case nir_intrinsic_shuffle:
    case nir_intrinsic_shuffle_xor:
    case nir_intrinsic_shuffle_up:
    case nir_intrinsic_shuffle_down:
    case nir_intrinsic_rotate:
    case nir_intrinsic_reduce:
    case nir_intrinsic_inclusive_scan:
    case nir_intrinsic_exclusive_scan:
    case nir_intrinsic_quad_broadcast:
    case nir_intrinsic_quad_swap_horizontal:
    case nir_intrinsic_quad_swap_vertical:
    case nir_intrinsic_quad_swap_diagonal:
    case nir_intrinsic_quad_swizzle_amd:
    case nir_intrinsic_quad_vote_any:
    case nir_intrinsic_quad_vote_all:
    case nir_intrinsic_first_invocation:
    case nir_intrinsic_last_invocation:
    case nir_intrinsic_masked_swizzle_amd:
    case nir_intrinsic_write_invocation_amd:
    case nir_intrinsic_mbcnt_amd:
    case nir_intrinsic_dpp16_shift_amd:
    case nir_intrinsic_lane_permute_16_amd:
    case nir_intrinsic_is_subgroup_invocation_lt_amd:
    case nir_intrinsic_is_helper_invocation:
    case nir_intrinsic_cmat_muladd_amd:
        return true;
    default:
        return false;
    }
}

void scan_nir_usage(nir_shader *nir, SysValUsage &u) {
    u.uses_shared_mem = (nir->info.shared_size > 0u);
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_alu) {
                    const nir_alu_instr *alu = nir_instr_as_alu(instr);
                    if (alu->def.bit_size == 16u) u.uses_fp16 = true;
                } else if (instr->type == nir_instr_type_tex) {
                    const nir_tex_instr *tex = nir_instr_as_tex(instr);
                    if (!is_supported_compute_sampler_dim(tex->sampler_dim)) {
                        u.has_unsupported_image_or_tex = true;
                        u.unsupported_op = "nir_tex_instr unsupported dim (dim=" +
                                           std::to_string(static_cast<int>(tex->sampler_dim)) +
                                           " array=" + std::to_string(tex->is_array ? 1 : 0) + ")";
                    } else if (!is_supported_compute_tex_op(tex->op, tex->is_gather_implicit_lod)) {
                        u.has_unsupported_image_or_tex = true;
                        u.unsupported_op = "unsupported compute nir_texop (" +
                                           std::to_string(static_cast<int>(tex->op)) + ")";
                    }
                } else if (instr->type == nir_instr_type_intrinsic) {
                    const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                    if (nir_intrinsic_infos[intr->intrinsic].has_dest && intr->def.bit_size == 16u) {
                        u.uses_fp16 = true;
                    }
                    if (is_subgroup_or_quad_intrinsic(intr->intrinsic)) {
                        u.uses_subgroup_ops = true;
                    }
                    switch (intr->intrinsic) {
                    case nir_intrinsic_load_workgroup_id:
                        u.uses_block_id[0] = true;
                        u.uses_block_id[1] = true;
                        u.uses_block_id[2] = true;
                        break;
                    case nir_intrinsic_load_local_invocation_id:
                        u.uses_thread_id[0] = true;
                        u.uses_thread_id[1] = true;
                        u.uses_thread_id[2] = true;
                        break;
                    case nir_intrinsic_load_local_invocation_index:
                    case nir_intrinsic_load_subgroup_id:
                    case nir_intrinsic_load_num_subgroups:
                        u.uses_local_invocation_idx = true;
                        break;
                    case nir_intrinsic_load_num_workgroups:
                        u.uses_grid_size = true;
                        break;
                    case nir_intrinsic_barrier: {
                        u.has_barrier = true;
                        const mesa_scope mscope = nir_intrinsic_memory_scope(intr);
                        const nir_variable_mode mmodes = nir_intrinsic_memory_modes(intr);
                        if (mscope >= SCOPE_DEVICE ||
                            (mmodes & (nir_var_mem_ssbo | nir_var_mem_global | nir_var_image))) {
                            u.has_device_barrier = true;
                        }
                        break;
                    }
                    case nir_intrinsic_store_ssbo:
                    case nir_intrinsic_ssbo_atomic:
                    case nir_intrinsic_ssbo_atomic_swap:
                    case nir_intrinsic_store_global:
                    case nir_intrinsic_global_atomic:
                    case nir_intrinsic_global_atomic_swap:
                    case nir_intrinsic_store_global_amd:
                    case nir_intrinsic_global_atomic_amd:
                    case nir_intrinsic_global_atomic_swap_amd:
                        u.has_global_writes = true;
                        break;
                    case nir_intrinsic_bvh64_intersect_ray_amd:
                        u.uses_ray_tracing = true;
                        break;
                    case nir_intrinsic_load_shared:
                    case nir_intrinsic_store_shared:
                    case nir_intrinsic_shared_atomic:
                    case nir_intrinsic_shared_atomic_swap:
                        u.uses_shared_mem = true;
                        break;
                    case nir_intrinsic_image_store:
                    case nir_intrinsic_image_deref_store:
                    case nir_intrinsic_bindless_image_store:
                    case nir_intrinsic_image_atomic:
                    case nir_intrinsic_image_atomic_swap:
                    case nir_intrinsic_image_deref_atomic:
                    case nir_intrinsic_image_deref_atomic_swap:
                    case nir_intrinsic_bindless_image_atomic:
                    case nir_intrinsic_bindless_image_atomic_swap:
                        u.has_global_writes = true;
                        /* fallthrough to validate */
                    case nir_intrinsic_image_load:
                    case nir_intrinsic_image_size:
                    case nir_intrinsic_image_deref_load:
                    case nir_intrinsic_image_deref_size:
                    case nir_intrinsic_bindless_image_load:
                    case nir_intrinsic_bindless_image_size:
                    case nir_intrinsic_image_samples:
                    case nir_intrinsic_image_deref_samples:
                    case nir_intrinsic_bindless_image_samples: {
                        std::string ierr;
                        if (!validate_compute_image_intrinsic(intr, ierr)) {
                            u.has_unsupported_image_or_tex = true;
                            u.unsupported_op = ierr;
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }
            }
        }
    }

    /* Tighten thread_id components when workgroup_size is fixed. */
    if (!nir->info.workgroup_size_variable && u.uses_thread_id[0]) {
        u.uses_thread_id[0] = nir->info.workgroup_size[0] > 1u;
        u.uses_thread_id[1] = nir->info.workgroup_size[1] > 1u;
        u.uses_thread_id[2] = nir->info.workgroup_size[2] > 1u;
    }
}

/* Refine which workgroup_id components are actually consumed after NIR opts. */
void refine_workgroup_id_usage(nir_shader *nir, SysValUsage &u) {
    bool any_wgi = false;
    bool comp_used[3] = {false, false, false};
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_workgroup_id) continue;
                any_wgi = true;
                const unsigned mask = nir_def_components_read(&intr->def);
                for (unsigned c = 0; c < 3; ++c) {
                    if (mask & (1u << c)) comp_used[c] = true;
                }
            }
        }
    }
    if (any_wgi) {
        u.uses_block_id[0] = comp_used[0];
        u.uses_block_id[1] = comp_used[1];
        u.uses_block_id[2] = comp_used[2];
    } else {
        u.uses_block_id[0] = false;
        u.uses_block_id[1] = false;
        u.uses_block_id[2] = false;
    }
}

bool loop_has_nested_loop(nir_loop *lp) {
    nir_foreach_block_in_cf_node(b, &lp->cf_node) {
        if (b->cf_node.parent && b->cf_node.parent->type == nir_cf_node_loop &&
            nir_cf_node_as_loop(b->cf_node.parent) != lp) {
            return true;
        }
    }
    return false;
}

/* Bottom-up unroller for exact-trip-count and 2-terminator complex_unroll loops
 * that indirectly index large (>256 B) function_temp arrays (e.g. Apple MPS
 * NHWC convolution tiles with runtime-guarded epilogues). Unrolling innermost-
 * first lets outer loops see exact body cost and promotes worst-case stack
 * arrays into scalar VGPR SSA values (0 B/wave scratch). */
bool mark_indirect_temp_loops_unroll(nir_shader *nir) {
    bool changed = false;
    nir_foreach_function_impl(impl, nir) {
        uint64_t total_instrs = 0u;
        nir_foreach_block(b, impl) {
            nir_foreach_instr(ins, b) {
                (void)ins;
                ++total_instrs;
            }
        }
        if (total_instrs > 98304ull) continue;
        uint64_t projected_instrs = total_instrs;
        nir_metadata_require(impl, nir_metadata_loop_analysis,
                             nir->options->force_indirect_unrolling,
                             nir->options->force_indirect_unrolling_sampler);
        nir_foreach_block(b, impl) {
            if (!b->cf_node.parent || b->cf_node.parent->type != nir_cf_node_loop) continue;
            nir_loop *lp = nir_cf_node_as_loop(b->cf_node.parent);
            if (b != nir_loop_first_block(lp)) continue;
            if (lp->control != nir_loop_control_none) continue;
            if (!lp->info || lp->info->guessed_trip_count) continue;
            const bool exact = lp->info->exact_trip_count_known;
            const bool complex_ok = (lp->info->limiting_terminator != nullptr &&
                                     !lp->info->limiting_terminator->exact_trip_count_unknown &&
                                     list_length(&lp->info->loop_terminator_list) <= 2u);
            if (!exact && !complex_ok) continue;
            const unsigned tc = lp->info->max_trip_count;
            if (tc > 32u) continue;
            const bool breaks_after_first = (tc == 1u || (exact && tc <= 1u));
            if (loop_has_nested_loop(lp) && !breaks_after_first) continue;

            unsigned max_temp_bytes = 0u;
            nir_foreach_block_in_cf_node(lb, &lp->cf_node) {
                nir_foreach_instr(ins, lb) {
                    if (ins->type != nir_instr_type_deref) continue;
                    nir_deref_instr *d = nir_instr_as_deref(ins);
                    if (d->deref_type != nir_deref_type_array || nir_src_is_const(d->arr.index)) {
                        continue;
                    }
                    if (!nir_deref_mode_must_be(d, nir_var_function_temp)) continue;
                    nir_variable *v = nir_deref_instr_get_variable(d);
                    unsigned sz = 0u, al = 0u;
                    if (v) glsl_get_natural_size_align_bytes(v->type, &sz, &al);
                    if (sz > max_temp_bytes) {
                        max_temp_bytes = sz;
                    }
                }
            }
            if (max_temp_bytes <= 256u) continue;
            const uint64_t added =
                static_cast<uint64_t>(lp->info->instr_cost) * static_cast<uint64_t>(tc);
            const uint64_t total_cap = (max_temp_bytes >= 4096u) ? 98304ull : 32768ull;
            const uint64_t loop_cap  = (max_temp_bytes >= 4096u) ? 65536ull : 16384ull;
            if (added > loop_cap || projected_instrs + added > total_cap) {
                continue;
            }
            lp->control = nir_loop_control_unroll;
            projected_instrs += added;
            changed = true;
        }
    }
    return changed;
}

std::string summarize_big_temp_loops(nir_shader *nir) {
    uint64_t total_instrs = 0u;
    uint32_t big_vars = 0u;
    uint32_t found_loops = 0u;
    bool has_outside_ind = false;
    std::string out;

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_function_temp_variable(v, impl) {
            unsigned sz = 0u, al = 0u;
            glsl_get_natural_size_align_bytes(v->type, &sz, &al);
            if (sz >= 4096u) ++big_vars;
        }
        if (big_vars == 0u) continue;
        nir_foreach_block(b, impl) {
            nir_foreach_instr(ins, b) {
                (void)ins;
                ++total_instrs;
            }
        }
        nir_metadata_require(impl, nir_metadata_loop_analysis,
                             nir->options->force_indirect_unrolling,
                             nir->options->force_indirect_unrolling_sampler);
        nir_foreach_block(b, impl) {
            const bool in_loop = (b->cf_node.parent && b->cf_node.parent->type == nir_cf_node_loop);
            if (!in_loop) {
                nir_foreach_instr(ins, b) {
                    if (ins->type != nir_instr_type_deref) continue;
                    nir_deref_instr *d = nir_instr_as_deref(ins);
                    if (d->deref_type != nir_deref_type_array || nir_src_is_const(d->arr.index)) continue;
                    if (!nir_deref_mode_must_be(d, nir_var_function_temp)) continue;
                    nir_variable *v = nir_deref_instr_get_variable(d);
                    unsigned sz = 0u, al = 0u;
                    if (v) glsl_get_natural_size_align_bytes(v->type, &sz, &al);
                    if (sz >= 4096u) has_outside_ind = true;
                }
                continue;
            }
            nir_loop *lp = nir_cf_node_as_loop(b->cf_node.parent);
            if (b != nir_loop_first_block(lp) || found_loops >= 2u) continue;
            bool has_big = false;
            nir_foreach_block_in_cf_node(lb, &lp->cf_node) {
                nir_foreach_instr(ins, lb) {
                    if (ins->type != nir_instr_type_deref) continue;
                    nir_deref_instr *d = nir_instr_as_deref(ins);
                    if (d->deref_type != nir_deref_type_array || nir_src_is_const(d->arr.index)) continue;
                    if (!nir_deref_mode_must_be(d, nir_var_function_temp)) continue;
                    nir_variable *v = nir_deref_instr_get_variable(d);
                    unsigned sz = 0u, al = 0u;
                    if (v) glsl_get_natural_size_align_bytes(v->type, &sz, &al);
                    if (sz >= 4096u) { has_big = true; break; }
                }
                if (has_big) break;
            }
            if (!has_big) continue;
            const unsigned tc = lp->info ? lp->info->max_trip_count : 0u;
            const int ex = (lp->info && lp->info->exact_trip_count_known) ? 1 : 0;
            const int lu = (lp->info && lp->info->limiting_terminator)
                               ? (lp->info->limiting_terminator->exact_trip_count_unknown ? 1 : 0)
                               : 2;
            const unsigned nlt = lp->info ? list_length(&lp->info->loop_terminator_list) : 0u;
            const unsigned cost = lp->info ? lp->info->instr_cost : 0u;
            const int nest = loop_has_nested_loop(lp) ? 1 : 0;
            char lbuf[96];
            snprintf(lbuf, sizeof(lbuf), " [tc=%u ex=%d lu=%d nlt=%u cost=%u nest=%d ctrl=%d]",
                     tc, ex, lu, nlt, cost, nest, static_cast<int>(lp->control));
            out += lbuf;
            ++found_loops;
        }
    }
    if (big_vars == 0u) return "";
    char hbuf[64];
    snprintf(hbuf, sizeof(hbuf), "tot=%llu bv=%u",
             static_cast<unsigned long long>(total_instrs), big_vars);
    if (found_loops == 0u && has_outside_ind) {
        return std::string(hbuf) + " no_loop";
    }
    return std::string(hbuf) + out;
}

bool same_ssa_or_const(nir_def *a, nir_def *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->num_components != b->num_components || a->bit_size != b->bit_size) return false;
    if (nir_def_is_const(a) && nir_def_is_const(b)) {
        return nir_instrs_equal(nir_def_instr(a), nir_def_instr(b));
    }
    return false;
}

/* Greatest-fixed-point O(V+E) elimination for redundant multi-node phi cycles
 * (e.g. 3-node loop-header/if-merge cycles where Mesa's nir_opt_remove_phis
 * only handles 1- and 2-node cycles). Strictly monotonic transitions prevent
 * oscillation between distinct equal load_const instructions. */
bool opt_redundant_phi_cycles(nir_shader *nir) {
    bool shader_progress = false;
    nir_foreach_function_impl(impl, nir) {
        nir_metadata_require(impl, nir_metadata_dominance);
        nir_index_ssa_defs(impl);
        std::vector<nir_phi_instr *> phis;
        std::vector<uint32_t> def_to_phi(impl->ssa_alloc, UINT32_MAX);
        nir_foreach_block(blk, impl) {
            if (nir_block_is_unreachable(blk)) continue;
            nir_foreach_phi(phi, blk) {
                if (phi->def.index < def_to_phi.size()) {
                    def_to_phi[phi->def.index] = static_cast<uint32_t>(phis.size());
                }
                phis.push_back(phi);
            }
        }
        if (phis.empty()) {
            nir_no_progress(impl);
            continue;
        }

        std::vector<std::vector<size_t>> phi_users(phis.size());
        for (size_t i = 0u; i < phis.size(); ++i) {
            nir_foreach_phi_src(src, phis[i]) {
                const unsigned sidx = src->src.ssa->index;
                if (sidx < def_to_phi.size()) {
                    const uint32_t pidx = def_to_phi[sidx];
                    if (pidx != UINT32_MAX && pidx != i) {
                        phi_users[pidx].push_back(i);
                    }
                }
            }
        }

        enum class PhiLatKind : uint8_t { Top, Def, Bottom };
        struct PhiLat {
            PhiLatKind kind = PhiLatKind::Top;
            nir_def *def = nullptr;
        };
        auto meet = [](PhiLat a, PhiLat b) -> PhiLat {
            if (a.kind == PhiLatKind::Top) return b;
            if (b.kind == PhiLatKind::Top) return a;
            if (a.kind == PhiLatKind::Bottom || b.kind == PhiLatKind::Bottom) {
                return {PhiLatKind::Bottom, nullptr};
            }
            if (same_ssa_or_const(a.def, b.def)) return a;
            return {PhiLatKind::Bottom, nullptr};
        };

        std::vector<PhiLat> st(phis.size());
        std::vector<size_t> wl(phis.size());
        std::vector<uint8_t> in_wl(phis.size(), 1u);
        for (size_t i = 0u; i < phis.size(); ++i) wl[i] = i;

        size_t wl_head = 0u;
        while (wl_head < wl.size()) {
            const size_t i = wl[wl_head++];
            in_wl[i] = 0u;
            if (st[i].kind == PhiLatKind::Bottom) continue;

            PhiLat cur{};
            nir_foreach_phi_src(src, phis[i]) {
                nir_def *s = src->src.ssa;
                if (nir_def_is_undef(s)) continue;
                PhiLat in_lat{};
                const uint32_t pidx =
                    (s->index < def_to_phi.size()) ? def_to_phi[s->index] : UINT32_MAX;
                if (pidx != UINT32_MAX) {
                    in_lat = st[pidx];
                } else if (nir_def_instr(s)->type == nir_instr_type_phi) {
                    in_lat = {PhiLatKind::Bottom, nullptr};
                } else {
                    in_lat = {PhiLatKind::Def, s};
                }
                cur = meet(cur, in_lat);
                if (cur.kind == PhiLatKind::Bottom) break;
            }

            if (cur.kind == PhiLatKind::Def && cur.def && !nir_def_is_const(cur.def)) {
                nir_block *rep_blk = nir_def_block(cur.def);
                nir_block *phi_blk = phis[i]->instr.block;
                if (rep_blk == phi_blk || !nir_block_dominates(rep_blk, phi_blk)) {
                    cur = {PhiLatKind::Bottom, nullptr};
                }
            }

            if (st[i].kind == PhiLatKind::Def && cur.kind == PhiLatKind::Def &&
                !same_ssa_or_const(cur.def, st[i].def)) {
                cur = {PhiLatKind::Bottom, nullptr};
            }
            if (cur.kind == PhiLatKind::Top ||
                (st[i].kind == PhiLatKind::Def && cur.kind == PhiLatKind::Def)) {
                continue;
            }

            st[i] = cur;
            for (size_t u : phi_users[i]) {
                if (!in_wl[u] && st[u].kind != PhiLatKind::Bottom) {
                    wl.push_back(u);
                    in_wl[u] = 1u;
                }
            }
        }

        bool impl_progress = false;
        nir_builder b = nir_builder_create(impl);
        for (size_t i = 0u; i < phis.size(); ++i) {
            if (st[i].kind != PhiLatKind::Def || !st[i].def) continue;
            nir_phi_instr *phi = phis[i];
            nir_def *rep = st[i].def;
            if (rep->bit_size != phi->def.bit_size ||
                rep->num_components != phi->def.num_components) {
                continue;
            }
            nir_block *rep_blk = nir_def_block(rep);
            nir_block *phi_blk = phi->instr.block;
            const bool dom_ok = (rep_blk != phi_blk && nir_block_dominates(rep_blk, phi_blk));
            if (!dom_ok) {
                if (!nir_def_is_const(rep)) continue;
                nir_load_const_instr *lc = nir_def_as_load_const(rep);
                b.cursor = nir_before_impl(impl);
                rep = nir_build_imm(&b, lc->def.num_components, lc->def.bit_size, lc->value);
            }
            nir_def_replace(&phi->def, rep);
            impl_progress = true;
        }
        if (impl_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            shader_progress = true;
        } else {
            nir_no_progress(impl);
        }
    }
    return shader_progress;
}

static bool ninpia_profile_compile_enabled() {
    static const bool enabled = []() {
        const char *e = getenv("NINPIA_PROFILE_COMPILE");
        return e && e[0] == '1' && e[1] == '\0';
    }();
    return enabled;
}

static inline uint64_t ninpia_prof_now_ns() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

#define NINPIA_PROF_PASS(tag, stmt) do { \
    if (ninpia_profile_compile_enabled()) { \
        const uint64_t _p0 = ninpia_prof_now_ns(); \
        stmt; \
        const double _ms = static_cast<double>(ninpia_prof_now_ns() - _p0) / 1e6; \
        if (_ms >= 5.0) { \
            fprintf(stderr, "  [phx-prof] %-36s %8.1f ms\n", (tag), _ms); \
        } \
    } else { \
        stmt; \
    } \
} while (0)

static uint64_t count_nir_instrs(nir_shader *nir) {
    uint64_t total = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(b, impl) {
            nir_foreach_instr(ins, b) {
                (void)ins;
                ++total;
            }
        }
    }
    return total;
}

void run_nir_opt_loop(nir_shader *nir, bool unroll_ind_temps = false) {
    const bool prof = ninpia_profile_compile_enabled();
    const uint64_t init_instrs = count_nir_instrs(nir);
    bool huge_shader = (init_instrs >= 49152ull);
    int max_iters = 16;
    if (huge_shader) {
        max_iters = unroll_ind_temps ? 4 : 2;
    } else if (unroll_ind_temps) {
        max_iters = 64;
    }
    uint64_t prev_instrs = init_instrs;
    bool progress = false;
    for (int iter = 0; iter < max_iters; ++iter) {
        const uint64_t it_t0 = prof ? ninpia_prof_now_ns() : 0ull;
        const uint64_t it_in = prof ? count_nir_instrs(nir) : 0ull;
        progress = false;
        NINPIA_PROF_PASS("  loop:copy_prop", NIR_PASS(progress, nir, nir_opt_copy_prop));
        NINPIA_PROF_PASS("  loop:dce", NIR_PASS(progress, nir, nir_opt_dce));
        NINPIA_PROF_PASS("  loop:dead_cf", NIR_PASS(progress, nir, nir_opt_dead_cf));
        if (unroll_ind_temps) {
            NINPIA_PROF_PASS("  loop:vars_to_ssa", NIR_PASS(progress, nir, nir_lower_vars_to_ssa));
        }
        NIR_PASS(_, nir, nir_remove_dead_derefs);
        if (!huge_shader) {
            NIR_PASS(progress, nir, nir_opt_loop);
            bool unrolled_any = false;
            if (unroll_ind_temps && mark_indirect_temp_loops_unroll(nir)) {
                progress = true;
                unrolled_any = true;
            }
            if (nir_opt_loop_unroll(nir)) {
                progress = true;
                unrolled_any = true;
            }
            if (unrolled_any) {
                const uint64_t post_unroll = count_nir_instrs(nir);
                if (post_unroll >= 49152ull) {
                    huge_shader = true;
                    prev_instrs = post_unroll;
                    if (max_iters > iter + 3) max_iters = iter + 3;
                }
            }
        } else if (unroll_ind_temps && iter == 0) {
            /* Single-pass loop canonicalization without quadratic nir_opt_loop_unroll
             * (which rescans all blocks via nir_rematerialize_derefs per unrolled loop). */
            NINPIA_PROF_PASS("  loop:opt_loop", NIR_PASS(progress, nir, nir_opt_loop));
        }
        NINPIA_PROF_PASS("  loop:opt_if", NIR_PASS(progress, nir, nir_opt_if, nir_opt_if_optimize_phi_true_false));
        NINPIA_PROF_PASS("  loop:cse", NIR_PASS(progress, nir, nir_opt_cse));
        NINPIA_PROF_PASS("  loop:algebraic", NIR_PASS(progress, nir, nir_opt_algebraic));
        NINPIA_PROF_PASS("  loop:const_fold", NIR_PASS(progress, nir, nir_opt_constant_folding));
        NINPIA_PROF_PASS("  loop:undef", NIR_PASS(progress, nir, nir_opt_undef));
        NINPIA_PROF_PASS("  loop:remove_phis", NIR_PASS(progress, nir, nir_opt_remove_phis));
        if (opt_redundant_phi_cycles(nir)) {
            progress = true;
        }
        if (prof) {
            const uint64_t it_out = count_nir_instrs(nir);
            const double it_ms = static_cast<double>(ninpia_prof_now_ns() - it_t0) / 1e6;
            if (it_ms >= 20.0) {
                fprintf(stderr, "    [phx-prof] iter=%d prog=%d instrs %llu -> %llu (%.1f ms)\n",
                        iter, (int)progress,
                        static_cast<unsigned long long>(it_in),
                        static_cast<unsigned long long>(it_out), it_ms);
            }
        }
        if (!progress) break;
        if (huge_shader) {
            const uint64_t cur_instrs = count_nir_instrs(nir);
            /* M14A: Check convergence after EVERY iteration on huge shaders (>=48K instrs)
             * so follow-up loops stop immediately once instruction reduction drops below 2%
             * (1% for initial unroll loop after iter 0), avoiding multi-second no-op sweeps. */
            const uint64_t min_denom = unroll_ind_temps ? (iter == 0 ? 400ull : 100ull) : 50ull;
            if (cur_instrs >= prev_instrs ||
                (prev_instrs - cur_instrs) * min_denom < prev_instrs) {
                break;
            }
            prev_instrs = cur_instrs;
        }
    }
}

char *nir_to_string(nir_shader *nir) {
    char *data = nullptr;
    size_t sz = 0;
    u_memstream mem{};
    if (!u_memstream_open(&mem, &data, &sz)) return nullptr;
    FILE *f = u_memstream_get(&mem);
    nir_print_shader(nir, f);
    fputc('\0', f);
    u_memstream_close(&mem);
    return data; /* allocated via malloc, free() compatible */
}

struct NirGuard {
    nir_shader *ptr = nullptr;
    explicit NirGuard(nir_shader *p) : ptr(p) {}
    ~NirGuard() {
        if (ptr) ralloc_free(ptr);
    }
    NirGuard(const NirGuard &) = delete;
    NirGuard &operator=(const NirGuard &) = delete;
    nir_shader *get() const { return ptr; }
    void reset() {
        if (ptr) {
            ralloc_free(ptr);
            ptr = nullptr;
        }
    }
};

struct MallocGuard {
    char *ptr = nullptr;
    explicit MallocGuard(char *p = nullptr) : ptr(p) {}
    ~MallocGuard() { free(ptr); }
    MallocGuard(const MallocGuard &) = delete;
    MallocGuard &operator=(const MallocGuard &) = delete;
    char *release() {
        char *p = ptr;
        ptr = nullptr;
        return p;
    }
    void reset(char *p = nullptr) {
        free(ptr);
        ptr = p;
    }
};

struct AcoCapture {
    ac_shader_config config{};
    std::vector<uint32_t> code;
    std::string disasm;
    uint32_t exec_size = 0;
    bool called = false;
    bool oom = false;
};

void aco_binary_cb(void **priv_ptr, const struct ac_shader_config *config,
                   const char * /*llvm_ir_str*/, unsigned /*llvm_ir_size*/,
                   const char *disasm_str, unsigned disasm_size,
                   struct amd_stats * /*stats*/, uint32_t exec_size,
                   const uint32_t *code, uint32_t code_dw,
                   const struct aco_symbol * /*symbols*/, unsigned /*num_symbols*/,
                   const struct ac_shader_debug_info * /*debug_info*/,
                   unsigned /*debug_info_count*/) {
    auto *cap = static_cast<AcoCapture *>(*priv_ptr);
    if (!cap) return;
    try {
        cap->called = true;
        if (config) cap->config = *config;
        cap->exec_size = exec_size;
        if (code && code_dw > 0u) {
            cap->code.assign(code, code + code_dw);
        }
        if (disasm_str && disasm_size > 0u) {
            size_t len = disasm_size;
            while (len > 0u && disasm_str[len - 1u] == '\0') --len;
            cap->disasm.assign(disasm_str, len);
        }
    } catch (...) {
        cap->oom = true;
        cap->code.clear();
        cap->disasm.clear();
    }
}

bool check_nir_supported_compute_post_lower(nir_shader *nir, std::string &err) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_load_const) {
                    const nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                    if (lc->def.num_components > 1u) {
                        err = "unlowered vector load_const before ACO (num_components=" +
                              std::to_string(lc->def.num_components) + ", bit_size=" +
                              std::to_string(lc->def.bit_size) + ")";
                        return false;
                    }
                    continue;
                }
                if (instr->type == nir_instr_type_alu) {
                    const nir_alu_instr *alu = nir_instr_as_alu(instr);
                    switch (alu->op) {
                    case nir_op_pack_32_2x16:
                    case nir_op_pack_64_2x32:
                    case nir_op_pack_64_4x16:
                        err = std::string("unlowered pack ALU op before ACO: ") +
                              nir_op_infos[alu->op].name;
                        return false;
                    default:
                        break;
                    }
                    continue;
                }
                if (instr->type == nir_instr_type_tex) {
                    const nir_tex_instr *tex = nir_instr_as_tex(instr);
                    if (tex->op == nir_texop_descriptor_amd) {
                        err = "unlowered nir_texop_descriptor_amd before ACO";
                        return false;
                    }
                    if (nir_tex_instr_src_index(const_cast<nir_tex_instr *>(tex),
                                                nir_tex_src_texture_handle) < 0) {
                        err = "unlowered nir_tex_instr missing texture handle before ACO";
                        return false;
                    }
                    if (tex_op_needs_sampler(tex->op) &&
                        nir_tex_instr_src_index(const_cast<nir_tex_instr *>(tex),
                                                nir_tex_src_sampler_handle) < 0) {
                        err = "unlowered nir_tex_instr missing sampler handle before ACO";
                        return false;
                    }
                    continue;
                }
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                case nir_intrinsic_load_deref:
                case nir_intrinsic_store_deref:
                case nir_intrinsic_copy_deref: {
                    unsigned dmode = 0u;
                    const char *vname = "?";
                    if (intr->src[0].ssa) {
                        nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
                        if (d) {
                            dmode = static_cast<unsigned>(d->modes);
                            nir_variable *v = nir_deref_instr_get_variable(d);
                            if (v && v->name) vname = v->name;
                        }
                    }
                    char buf[160];
                    snprintf(buf, sizeof(buf),
                             "unlowered compute intrinsic before ACO: %s (mode=0x%x, var=%s)",
                             nir_intrinsic_infos[intr->intrinsic].name, dmode, vname);
                    err = buf;
                    return false;
                }
                case nir_intrinsic_load_base_workgroup_id:
                case nir_intrinsic_load_global_size:
                case nir_intrinsic_load_base_vertex:
                case nir_intrinsic_image_load:
                case nir_intrinsic_image_store:
                case nir_intrinsic_image_size:
                case nir_intrinsic_image_atomic:
                case nir_intrinsic_image_atomic_swap:
                case nir_intrinsic_image_samples:
                case nir_intrinsic_image_deref_load:
                case nir_intrinsic_image_deref_store:
                case nir_intrinsic_image_deref_size:
                case nir_intrinsic_image_deref_atomic:
                case nir_intrinsic_image_deref_atomic_swap:
                case nir_intrinsic_image_deref_samples:
                case nir_intrinsic_bindless_image_size:
                case nir_intrinsic_bindless_image_samples:
                case nir_intrinsic_bindless_image_descriptor_amd:
                    err = std::string("unlowered compute intrinsic before ACO: ") +
                          nir_intrinsic_infos[intr->intrinsic].name;
                    return false;
                default:
                    break;
                }
            }
        }
    }
    return true;
}

const nm::air::MtlbFunctionEntry *find_mtlb_function(const nm::air::MtlbArchive &archive,
                                                     const char *func_name,
                                                     bool allow_base_fallback = true) {
    if (!func_name || func_name[0] == '\0') return nullptr;
    for (const auto &fn : archive.functions) {
        if (fn.name == func_name) return &fn;
    }
    if (!allow_base_fallback) return nullptr;
    /* Match Itanium base name as fallback if caller passed unmangled name. */
    for (const auto &fn : archive.functions) {
        if (nm::air::extract_itanium_base_name(fn.name) == func_name) return &fn;
    }
    if (archive.functions.size() == 1u && archive.functions[0].name == "*") {
        return &archive.functions[0];
    }
    return nullptr;
}

const nm::air::AirEntryPointMeta *find_air_entry(const nm::air::AirModule &mod,
                                                 const char *func_name,
                                                 nm::air::AirStage want_stage = nm::air::AirStage::Compute) {
    for (const auto &ep : mod.entries) {
        if (ep.stage != want_stage) continue;
        if (ep.func_name == func_name) return &ep;
    }
    for (const auto &ep : mod.entries) {
        if (ep.stage != want_stage) continue;
        if (nm::air::extract_itanium_base_name(ep.func_name) == func_name) return &ep;
    }
    /* Single-entry bitcode module fallback. */
    const nm::air::AirEntryPointMeta *only = nullptr;
    size_t count = 0;
    for (const auto &ep : mod.entries) {
        if (ep.stage == want_stage) {
            only = &ep;
            ++count;
        }
    }
    return (count == 1u) ? only : nullptr;
}

int shared_type_size_align(const struct glsl_type *type, unsigned *size, unsigned *align) {
    glsl_get_natural_size_align_bytes(type, size, align);
    return 0;
}

/* -------------------------------------------------------------------------
 * M11B: Post-SROA / post-unroll NIR pass fusing vec2 sgm8x8 MMA placeholders
 * (emitted by air_to_nir in WMMA-native coalesced lane layout) into RDNA 3
 * GFX11 hardware v_wmma_{f32,f16,bf16}_16x16x16_{f16,bf16} instructions.
 *
 * Running AFTER nir_opt_loop_unroll + nir_lower_vars_to_ssa means array-based
 * Metal GEMMs (simdgroup_matrix c[4][4], a[4], b[4] in MLX / llama.cpp / MPS)
 * have all allocas eliminated and inner tile loops unrolled into flat SSA,
 * allowing 32 MMAs (4x4x2) to fuse cleanly into 4x v_wmma with A/B pack reuse.
 * ------------------------------------------------------------------------- */
struct NinpiaWmmaLaneBits {
    nir_def *sg_lane = nullptr;
    nir_def *b0_u32 = nullptr;
    nir_def *b1_u32 = nullptr;
    nir_def *b2_u32 = nullptr;
    nir_def *b3_u32 = nullptr;
    nir_def *b0 = nullptr;
    nir_def *b1 = nullptr;
    nir_def *b3 = nullptr;
    nir_def *b4 = nullptr;
    nir_def *a_base_row = nullptr;
};

NinpiaWmmaLaneBits wmma_make_lane_bits(nir_builder *b) {
    NinpiaWmmaLaneBits lb{};
    lb.sg_lane = nir_iand_imm(b, nir_load_subgroup_invocation(b), 31);
    lb.b0_u32 = nir_iand_imm(b, lb.sg_lane, 1);
    lb.b1_u32 = nir_iand_imm(b, nir_ushr_imm(b, lb.sg_lane, 1), 1);
    lb.b2_u32 = nir_iand_imm(b, nir_ushr_imm(b, lb.sg_lane, 2), 1);
    lb.b3_u32 = nir_iand_imm(b, nir_ushr_imm(b, lb.sg_lane, 3), 1);
    lb.b0 = nir_i2b(b, lb.b0_u32);
    lb.b1 = nir_i2b(b, lb.b1_u32);
    lb.b3 = nir_i2b(b, lb.b3_u32);
    lb.b4 = nir_i2b(b, nir_iand_imm(b, lb.sg_lane, 16));
    lb.a_base_row = nir_ior(b,
        nir_ior(b, nir_ishl_imm(b, lb.b0_u32, 4), nir_ishl_imm(b, lb.b2_u32, 3)),
        lb.b1_u32);
    return lb;
}

nir_def *wmma_pair_cols_a8x8(nir_builder *b, const NinpiaWmmaLaneBits &lb, nir_def *m_vec2) {
    nir_def *mp = nir_pack_32_2x16(b, m_vec2);
    nir_def *mp1 = _nir_build_shuffle_xor(b, mp, nir_imm_int(b, 1));
    nir_def *lo0 = nir_unpack_32_2x16_split_x(b, mp);
    nir_def *lo1 = nir_unpack_32_2x16_split_x(b, mp1);
    nir_def *hi0 = nir_unpack_32_2x16_split_y(b, mp);
    nir_def *hi1 = nir_unpack_32_2x16_split_y(b, mp1);
    nir_def *even_p = nir_pack_32_2x16(b, nir_vec2(b, lo0, lo1));
    nir_def *odd_p  = nir_pack_32_2x16(b, nir_vec2(b, hi1, hi0));
    return nir_bcsel(b, lb.b0, odd_p, even_p);
}

void wmma_pack_A_16x8(nir_builder *b, const NinpiaWmmaLaneBits &lb,
                      nir_def *a_top, nir_def *a_bot, nir_def *out_8[8]) {
    if (!a_top && !a_bot) {
        nir_def *z16 = nir_imm_intN_t(b, 0, 16);
        for (int k = 0; k < 8; ++k) out_8[k] = z16;
        return;
    }
    nir_def *pairs[4]{};
    if (a_top && !a_bot) {
        nir_def *p_top = wmma_pair_cols_a8x8(b, lb, a_top);
        for (int j = 0; j < 4; ++j) {
            nir_def *idx = (j == 0) ? lb.a_base_row : nir_ior_imm(b, lb.a_base_row, j << 1);
            pairs[j] = _nir_build_shuffle(b, p_top, idx);
        }
    } else {
        nir_def *p_top = a_top ? wmma_pair_cols_a8x8(b, lb, a_top) : nir_imm_int(b, 0);
        nir_def *p_bot = wmma_pair_cols_a8x8(b, lb, a_bot);
        nir_def *p_bot_x2 = _nir_build_shuffle_xor(b, p_bot, nir_imm_int(b, 2));
        nir_def *m02 = nir_bcsel(b, lb.b1, p_bot_x2, p_top);
        nir_def *m13 = nir_bcsel(b, lb.b1, p_top, p_bot_x2);
        nir_def *idx0 = nir_ior(b, lb.a_base_row, nir_ishl_imm(b, lb.b3_u32, 1));
        nir_def *idx1 = nir_ixor(b, idx0, nir_imm_int(b, 2));
        nir_def *idx2 = nir_ior_imm(b, idx0, 4);
        nir_def *idx3 = nir_ixor(b, idx2, nir_imm_int(b, 2));
        pairs[0] = _nir_build_shuffle(b, m02, idx0);
        pairs[1] = _nir_build_shuffle(b, m13, idx1);
        pairs[2] = _nir_build_shuffle(b, m02, idx2);
        pairs[3] = _nir_build_shuffle(b, m13, idx3);
    }
    for (int j = 0; j < 4; ++j) {
        out_8[2 * j + 0] = nir_unpack_32_2x16_split_x(b, pairs[j]);
        out_8[2 * j + 1] = nir_unpack_32_2x16_split_y(b, pairs[j]);
    }
}

void wmma_pack_B_8x16(nir_builder *b, const NinpiaWmmaLaneBits &lb,
                      nir_def *b_left, nir_def *b_right, nir_def *out_8[8]) {
    if (!b_left && !b_right) {
        nir_def *z16 = nir_imm_intN_t(b, 0, 16);
        for (int k = 0; k < 8; ++k) out_8[k] = z16;
        return;
    }
    nir_def *z32 = nir_imm_int(b, 0);
    nir_def *bpl = b_left ? nir_pack_32_2x16(b, b_left) : z32;
    nir_def *bpr = b_right ? nir_pack_32_2x16(b, b_right) : z32;
    nir_def *bpl_x8 = b_left ? _nir_build_shuffle_xor(b, bpl, nir_imm_int(b, 8)) : z32;
    nir_def *bpr_x8 = b_right ? _nir_build_shuffle_xor(b, bpr, nir_imm_int(b, 8)) : z32;
    nir_def *m02_13 = b_right ? nir_bcsel(b, lb.b3, bpr_x8, bpl) : bpl;
    nir_def *m46_57 = b_right ? nir_bcsel(b, lb.b3, bpr, bpl_x8) : bpl_x8;
    nir_def *x16_lo = _nir_build_shuffle_xor(b, m02_13, nir_imm_int(b, 16));
    nir_def *x16_hi = _nir_build_shuffle_xor(b, m46_57, nir_imm_int(b, 16));
    nir_def *p02 = nir_bcsel(b, lb.b4, x16_lo, m02_13);
    nir_def *p13 = nir_bcsel(b, lb.b4, m02_13, x16_lo);
    nir_def *p46 = nir_bcsel(b, lb.b4, x16_hi, m46_57);
    nir_def *p57 = nir_bcsel(b, lb.b4, m46_57, x16_hi);
    out_8[0] = nir_unpack_32_2x16_split_x(b, p02);
    out_8[1] = nir_unpack_32_2x16_split_x(b, p13);
    out_8[2] = nir_unpack_32_2x16_split_y(b, p02);
    out_8[3] = nir_unpack_32_2x16_split_y(b, p13);
    out_8[4] = nir_unpack_32_2x16_split_x(b, p46);
    out_8[5] = nir_unpack_32_2x16_split_x(b, p57);
    out_8[6] = nir_unpack_32_2x16_split_y(b, p46);
    out_8[7] = nir_unpack_32_2x16_split_y(b, p57);
}

nir_def *wmma_pack_C_16x16(nir_builder *b, const NinpiaWmmaLaneBits &lb,
                           nir_def *c00, nir_def *c01, nir_def *c10, nir_def *c11,
                           bool d_is_f32) {
    nir_def *w[8]{};
    auto pack_half = [&](nir_def *cl, nir_def *cr, int base) {
        if (d_is_f32) {
            nir_def *z32 = nir_imm_int(b, 0);
            if (!cl && !cr) {
                w[base + 0] = w[base + 1] = w[base + 2] = w[base + 3] = z32;
                return;
            }
            nir_def *clx = cl ? nir_channel(b, cl, 0) : z32;
            nir_def *cly = cl ? nir_channel(b, cl, 1) : z32;
            nir_def *crx = cr ? nir_channel(b, cr, 0) : z32;
            nir_def *cry = cr ? nir_channel(b, cr, 1) : z32;
            if (cl && cr) {
                nir_def *clx_x8 = _nir_build_shuffle_xor(b, clx, nir_imm_int(b, 8));
                nir_def *cly_x8 = _nir_build_shuffle_xor(b, cly, nir_imm_int(b, 8));
                nir_def *crx_x8 = _nir_build_shuffle_xor(b, crx, nir_imm_int(b, 8));
                nir_def *cry_x8 = _nir_build_shuffle_xor(b, cry, nir_imm_int(b, 8));
                w[base + 0] = nir_bcsel(b, lb.b3, crx_x8, clx);
                w[base + 1] = nir_bcsel(b, lb.b3, cry_x8, cly);
                w[base + 2] = nir_bcsel(b, lb.b3, crx, clx_x8);
                w[base + 3] = nir_bcsel(b, lb.b3, cry, cly_x8);
            } else if (cl) {
                w[base + 0] = clx;
                w[base + 1] = cly;
                w[base + 2] = _nir_build_shuffle_xor(b, clx, nir_imm_int(b, 8));
                w[base + 3] = _nir_build_shuffle_xor(b, cly, nir_imm_int(b, 8));
            } else {
                w[base + 0] = _nir_build_shuffle_xor(b, crx, nir_imm_int(b, 8));
                w[base + 1] = _nir_build_shuffle_xor(b, cry, nir_imm_int(b, 8));
                w[base + 2] = crx;
                w[base + 3] = cry;
            }
        } else {
            nir_def *z16 = nir_imm_intN_t(b, 0, 16);
            if (!cl && !cr) {
                w[base + 0] = w[base + 1] = w[base + 2] = w[base + 3] = z16;
                return;
            }
            nir_def *pl = cl ? nir_pack_32_2x16(b, cl) : nir_imm_int(b, 0);
            nir_def *pr = cr ? nir_pack_32_2x16(b, cr) : nir_imm_int(b, 0);
            nir_def *p01 = nullptr;
            nir_def *p23 = nullptr;
            if (cl && cr) {
                nir_def *pl_x8 = _nir_build_shuffle_xor(b, pl, nir_imm_int(b, 8));
                nir_def *pr_x8 = _nir_build_shuffle_xor(b, pr, nir_imm_int(b, 8));
                p01 = nir_bcsel(b, lb.b3, pr_x8, pl);
                p23 = nir_bcsel(b, lb.b3, pr, pl_x8);
            } else if (cl) {
                p01 = pl;
                p23 = _nir_build_shuffle_xor(b, pl, nir_imm_int(b, 8));
            } else {
                p01 = _nir_build_shuffle_xor(b, pr, nir_imm_int(b, 8));
                p23 = pr;
            }
            w[base + 0] = nir_unpack_32_2x16_split_x(b, p01);
            w[base + 1] = nir_unpack_32_2x16_split_y(b, p01);
            w[base + 2] = nir_unpack_32_2x16_split_x(b, p23);
            w[base + 3] = nir_unpack_32_2x16_split_y(b, p23);
        }
    };
    pack_half(c00, c01, 0);
    pack_half(c10, c11, 4);
    if (d_is_f32) {
        return nir_vec(b, w, 8);
    }
    nir_def *c16[16]{};
    nir_def *u16 = nir_undef(b, 1, 16);
    for (int i = 0; i < 8; ++i) {
        c16[2 * i + 0] = w[i];
        c16[2 * i + 1] = u16;
    }
    return nir_vec(b, c16, 16);
}

void wmma_unpack_D_16x16(nir_builder *b, const NinpiaWmmaLaneBits &lb, nir_def *wmma_d, bool d_is_f32,
                         bool need00, bool need01, bool need10, bool need11,
                         nir_def *&d00, nir_def *&d01, nir_def *&d10, nir_def *&d11) {
    d00 = d01 = d10 = d11 = nullptr;
    auto unpack_half = [&](int base, bool need_l, bool need_r, nir_def *&dl, nir_def *&dr) {
        if (!need_l && !need_r) return;
        if (d_is_f32) {
            nir_def *e0 = nir_channel(b, wmma_d, static_cast<unsigned>(base + 0));
            nir_def *e1 = nir_channel(b, wmma_d, static_cast<unsigned>(base + 1));
            nir_def *e2 = nir_channel(b, wmma_d, static_cast<unsigned>(base + 2));
            nir_def *e3 = nir_channel(b, wmma_d, static_cast<unsigned>(base + 3));
            if (need_l) {
                nir_def *e2_x8 = _nir_build_shuffle_xor(b, e2, nir_imm_int(b, 8));
                nir_def *e3_x8 = _nir_build_shuffle_xor(b, e3, nir_imm_int(b, 8));
                dl = nir_vec2(b, nir_bcsel(b, lb.b3, e2_x8, e0),
                                 nir_bcsel(b, lb.b3, e3_x8, e1));
            }
            if (need_r) {
                nir_def *e0_x8 = _nir_build_shuffle_xor(b, e0, nir_imm_int(b, 8));
                nir_def *e1_x8 = _nir_build_shuffle_xor(b, e1, nir_imm_int(b, 8));
                dr = nir_vec2(b, nir_bcsel(b, lb.b3, e2, e0_x8),
                                 nir_bcsel(b, lb.b3, e3, e1_x8));
            }
        } else {
            nir_def *e0 = nir_channel(b, wmma_d, static_cast<unsigned>(2 * (base + 0)));
            nir_def *e1 = nir_channel(b, wmma_d, static_cast<unsigned>(2 * (base + 1)));
            nir_def *e2 = nir_channel(b, wmma_d, static_cast<unsigned>(2 * (base + 2)));
            nir_def *e3 = nir_channel(b, wmma_d, static_cast<unsigned>(2 * (base + 3)));
            nir_def *q01 = nir_pack_32_2x16(b, nir_vec2(b, e0, e1));
            nir_def *q23 = nir_pack_32_2x16(b, nir_vec2(b, e2, e3));
            if (need_l) {
                nir_def *q23_x8 = _nir_build_shuffle_xor(b, q23, nir_imm_int(b, 8));
                nir_def *pl = nir_bcsel(b, lb.b3, q23_x8, q01);
                dl = nir_vec2(b, nir_unpack_32_2x16_split_x(b, pl),
                                 nir_unpack_32_2x16_split_y(b, pl));
            }
            if (need_r) {
                nir_def *q01_x8 = _nir_build_shuffle_xor(b, q01, nir_imm_int(b, 8));
                nir_def *pr = nir_bcsel(b, lb.b3, q23, q01_x8);
                dr = nir_vec2(b, nir_unpack_32_2x16_split_x(b, pr),
                                 nir_unpack_32_2x16_split_y(b, pr));
            }
        }
    };
    unpack_half(0, need00, need01, d00, d01);
    unpack_half(4, need10, need11, d10, d11);
}

nir_def *wmma_emit_muladd_16x16x16(nir_builder *b,
                                   nir_def *const a_lo[8], nir_def *const a_hi[8],
                                   nir_def *const b_lo[8], nir_def *const b_hi[8],
                                   nir_def *wmma_c, enum glsl_base_type src_type) {
    nir_def *z16 = nir_imm_intN_t(b, 0, 16);
    nir_def *a16[16]{};
    nir_def *b16[16]{};
    for (int k = 0; k < 8; ++k) {
        a16[k]     = a_lo ? a_lo[k] : z16;
        a16[k + 8] = a_hi ? a_hi[k] : z16;
        b16[k]     = b_lo ? b_lo[k] : z16;
        b16[k + 8] = b_hi ? b_hi[k] : z16;
    }
    nir_def *vecA = nir_vec(b, a16, 16);
    nir_def *vecB = nir_vec(b, b16, 16);
    struct _nir_cmat_muladd_amd_indices idx{};
    idx.src_base_type  = src_type;
    idx.src_base_type2 = src_type;
    return _nir_build_cmat_muladd_amd(b, vecA, vecB, wmma_c, idx);
}

bool is_sgm8x8_wmma_placeholder(const nir_instr *instr) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    return intr->intrinsic == nir_intrinsic_cmat_muladd_amd && intr->def.num_components == 2u;
}

bool is_nir_pure_read_only_for_wmma(const nir_instr *instr) {
    switch (instr->type) {
    case nir_instr_type_alu:
    case nir_instr_type_load_const:
    case nir_instr_type_undef:
    case nir_instr_type_deref:
    case nir_instr_type_phi:
        return true;
    case nir_instr_type_intrinsic: {
        const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
        switch (intr->intrinsic) {
        case nir_intrinsic_load_shared:
        case nir_intrinsic_cmat_load_shared_nv:
        case nir_intrinsic_load_ssbo:
        case nir_intrinsic_load_ubo:
        case nir_intrinsic_load_global:
        case nir_intrinsic_load_global_constant:
        case nir_intrinsic_load_deref:
        case nir_intrinsic_load_push_constant:
        case nir_intrinsic_load_constant:
        case nir_intrinsic_load_subgroup_invocation:
        case nir_intrinsic_load_local_invocation_id:
        case nir_intrinsic_load_local_invocation_index:
        case nir_intrinsic_load_workgroup_id:
        case nir_intrinsic_load_num_workgroups:
        case nir_intrinsic_get_ssbo_size:
        case nir_intrinsic_load_ssbo_address:
            return true;
        default:
            return false;
        }
    }
    default:
        return false;
    }
}

bool nir_instr_uses_any_def(nir_instr *instr, const std::unordered_set<nir_def *> &defs) {
    struct Ctx {
        const std::unordered_set<nir_def *> *defs;
        bool found;
    } ctx{&defs, false};
    nir_foreach_src(instr, [](nir_src *src, void *state) -> bool {
        auto *c = static_cast<Ctx *>(state);
        if (src->ssa && c->defs->count(src->ssa)) {
            c->found = true;
            return false;
        }
        return true;
    }, &ctx);
    return ctx.found;
}

bool nir_def_single_use_as_c(nir_def *d, nir_intrinsic_instr *consumer) {
    unsigned count = 0u;
    nir_foreach_use_including_if(src, d) {
        ++count;
        if (count > 1u) return false;
        if (nir_src_is_if(src) || nir_src_use_instr(src) != &consumer->instr ||
            src != &consumer->src[2]) {
            return false;
        }
    }
    return count == 1u;
}

struct NirDefPairHash {
    size_t operator()(const std::pair<nir_def *, nir_def *> &p) const {
        size_t h1 = std::hash<const void *>{}(p.first);
        size_t h2 = std::hash<const void *>{}(p.second);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2));
    }
};

/* ---- M12C: Direct-Memory Zero-Shuffle WMMA Operand Load Fusion ---- */

nir_intrinsic_instr *ninpia_as_cmat_load_placeholder(nir_def *d) {
    while (d && nir_def_instr(d)->type == nir_instr_type_alu) {
        nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(d));
        if (a->op == nir_op_mov && a->def.num_components == 2u &&
            a->src[0].swizzle[0] == 0u && a->src[0].swizzle[1] == 1u) {
            d = a->src[0].src.ssa;
            continue;
        }
        break;
    }
    if (!d || nir_def_instr(d)->type != nir_instr_type_intrinsic) return nullptr;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(nir_def_instr(d));
    if (intr->intrinsic != nir_intrinsic_cmat_load_shared_nv ||
        intr->def.num_components != 2u || intr->def.bit_size != 16u) {
        return nullptr;
    }
    const unsigned kind = nir_intrinsic_num_matrices(intr);
    return (kind == 1u || kind == 2u) ? intr : nullptr;
}

uint32_t ninpia_known_byte_align(nir_def *d, int depth = 0) {
    if (!d || depth > 8) return 1u;
    nir_instr *ins = nir_def_instr(d);
    if (ins->type == nir_instr_type_load_const) {
        nir_load_const_instr *lc = nir_instr_as_load_const(ins);
        uint64_t v = (lc->def.bit_size == 32u) ? static_cast<uint64_t>(lc->value[0].u32) : lc->value[0].u64;
        if (v == 0ull) return 16u;
        uint64_t a = v & (~v + 1ull);
        return (a >= 16ull) ? 16u : static_cast<uint32_t>(a);
    }
    if (ins->type == nir_instr_type_alu) {
        nir_alu_instr *a = nir_instr_as_alu(ins);
        switch (a->op) {
        case nir_op_mov:
        case nir_op_u2u32:
        case nir_op_u2u64:
        case nir_op_i2i32:
        case nir_op_i2i64:
            return ninpia_known_byte_align(a->src[0].src.ssa, depth + 1);
        case nir_op_iadd:
        case nir_op_isub:
        case nir_op_ior:
            return std::min(ninpia_known_byte_align(a->src[0].src.ssa, depth + 1),
                            ninpia_known_byte_align(a->src[1].src.ssa, depth + 1));
        case nir_op_bcsel:
            return std::min(ninpia_known_byte_align(a->src[1].src.ssa, depth + 1),
                            ninpia_known_byte_align(a->src[2].src.ssa, depth + 1));
        case nir_op_imul: {
            uint32_t a0 = ninpia_known_byte_align(a->src[0].src.ssa, depth + 1);
            uint32_t a1 = ninpia_known_byte_align(a->src[1].src.ssa, depth + 1);
            uint32_t p = a0 * a1;
            return (p >= 16u) ? 16u : p;
        }
        case nir_op_ishl: {
            if (nir_def_instr(a->src[1].src.ssa)->type == nir_instr_type_load_const) {
                uint32_t sh = nir_instr_as_load_const(nir_def_instr(a->src[1].src.ssa))->value[0].u32;
                if (sh >= 4u) return 16u;
                uint32_t p = ninpia_known_byte_align(a->src[0].src.ssa, depth + 1) << sh;
                return (p >= 16u) ? 16u : p;
            }
            return 1u;
        }
        case nir_op_iand: {
            uint32_t best = 1u;
            for (int s = 0; s < 2; ++s) {
                best = std::max(best, ninpia_known_byte_align(a->src[s].src.ssa, depth + 1));
            }
            return best;
        }
        default:
            return 1u;
        }
    }
    return 1u;
}

void ninpia_decompose_addr(nir_def *d, nir_def *&base, int64_t &off) {
    base = d;
    off = 0;
    for (int step = 0; step < 8 && base && nir_def_instr(base)->type == nir_instr_type_alu; ++step) {
        nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(base));
        if (a->op == nir_op_mov) {
            base = a->src[0].src.ssa;
            continue;
        }
        if (a->op == nir_op_iadd) {
            if (nir_def_instr(a->src[1].src.ssa)->type == nir_instr_type_load_const) {
                nir_load_const_instr *lc = nir_instr_as_load_const(nir_def_instr(a->src[1].src.ssa));
                off += (lc->def.bit_size == 32u) ? static_cast<int64_t>(lc->value[0].i32) : lc->value[0].i64;
                base = a->src[0].src.ssa;
                continue;
            }
            if (nir_def_instr(a->src[0].src.ssa)->type == nir_instr_type_load_const) {
                nir_load_const_instr *lc = nir_instr_as_load_const(nir_def_instr(a->src[0].src.ssa));
                off += (lc->def.bit_size == 32u) ? static_cast<int64_t>(lc->value[0].i32) : lc->value[0].i64;
                base = a->src[1].src.ssa;
                continue;
            }
        }
        break;
    }
}

bool ninpia_match_addr_const_delta(nir_intrinsic_instr *l0, nir_intrinsic_instr *l1, int64_t &delta_out) {
    nir_def *b0 = nullptr, *b1 = nullptr;
    int64_t o0 = 0, o1 = 0;
    ninpia_decompose_addr(l0->src[0].ssa, b0, o0);
    ninpia_decompose_addr(l1->src[0].ssa, b1, o1);
    o0 += static_cast<int64_t>(nir_intrinsic_base(l0));
    o1 += static_cast<int64_t>(nir_intrinsic_base(l1));
    if (b0 != b1) return false;
    delta_out = o1 - o0;
    return true;
}

bool ninpia_match_const_u64(nir_def *d, uint64_t &val) {
    if (!d || nir_def_instr(d)->type != nir_instr_type_load_const) return false;
    nir_load_const_instr *lc = nir_instr_as_load_const(nir_def_instr(d));
    val = (lc->def.bit_size == 32u) ? static_cast<uint64_t>(lc->value[0].u32) : lc->value[0].u64;
    return true;
}

nir_def *ninpia_cmat_effective_addr(nir_builder *b, nir_intrinsic_instr *intr, bool is_global) {
    nir_def *a = intr->src[0].ssa;
    const int base = nir_intrinsic_base(intr);
    if (base == 0) return a;
    return is_global ? nir_iadd_imm(b, a, static_cast<int64_t>(base))
                     : nir_iadd_imm(b, a, base);
}

void ninpia_emit_contig_8x16_load(nir_builder *b, bool is_global, nir_def *addr, nir_def *out[8]) {
    if (is_global) {
        struct _nir_load_global_indices gidx{};
        gidx.access = ACCESS_NON_WRITEABLE;
        gidx.align_mul = 2u;
        gidx.align_offset = 0u;
        nir_def *v4 = _nir_build_load_global(b, 4, 32, addr, gidx);
        for (unsigned i = 0; i < 4u; ++i) {
            nir_def *w = nir_channel(b, v4, i);
            out[2u * i + 0u] = nir_unpack_32_2x16_split_x(b, w);
            out[2u * i + 1u] = nir_unpack_32_2x16_split_y(b, w);
        }
        return;
    }
    const uint32_t al = ninpia_known_byte_align(addr);
    struct _nir_load_shared_indices sidx{};
    sidx.base = 0;
    sidx.align_offset = 0u;
    if (al >= 8u) {
        /* RDNA 3 prefers 2x ds_read_b64 (offset0:0 & offset0:8) over ds_read_b128;
         * emitting both directly with base=0/8 avoids ac_nir splitting into v_add_u32 8! */
        sidx.align_mul = 8u;
        nir_def *v2a = _nir_build_load_shared(b, 2, 32, addr, sidx);
        sidx.base = 8;
        nir_def *v2b = _nir_build_load_shared(b, 2, 32, addr, sidx);
        nir_def *ws[4] = {
            nir_channel(b, v2a, 0), nir_channel(b, v2a, 1),
            nir_channel(b, v2b, 0), nir_channel(b, v2b, 1),
        };
        for (unsigned i = 0; i < 4u; ++i) {
            out[2u * i + 0u] = nir_unpack_32_2x16_split_x(b, ws[i]);
            out[2u * i + 1u] = nir_unpack_32_2x16_split_y(b, ws[i]);
        }
    } else if (al >= 4u) {
        sidx.align_mul = 4u;
        for (unsigned i = 0; i < 4u; ++i) {
            sidx.base = static_cast<int>(i * 4u);
            nir_def *w = _nir_build_load_shared(b, 1, 32, addr, sidx);
            out[2u * i + 0u] = nir_unpack_32_2x16_split_x(b, w);
            out[2u * i + 1u] = nir_unpack_32_2x16_split_y(b, w);
        }
    } else {
        sidx.align_mul = 2u;
        for (unsigned i = 0; i < 8u; ++i) {
            sidx.base = static_cast<int>(i * 2u);
            out[i] = _nir_build_load_shared(b, 1, 16, addr, sidx);
        }
    }
}

void ninpia_emit_strided_8x16_load(nir_builder *b, bool is_global, nir_def *base_addr,
                                nir_def *stride_elems, nir_def *out[8]) {
    uint64_t stride_c = 0;
    const bool const_stride = ninpia_match_const_u64(stride_elems, stride_c);
    nir_def *step_b = nullptr;
    if (!const_stride) {
        step_b = is_global ? nir_ishl_imm(b, nir_u2u64(b, stride_elems), 1)
                           : nir_ishl_imm(b, stride_elems, 1);
    }
    for (unsigned k = 0; k < 8u; ++k) {
        if (is_global) {
            nir_def *ka = (k == 0u) ? base_addr
                        : (const_stride ? nir_iadd_imm(b, base_addr, static_cast<int64_t>(k * stride_c * 2ull))
                                        : nir_iadd(b, base_addr, nir_imul_imm(b, step_b, static_cast<int64_t>(k))));
            struct _nir_load_global_indices gidx{};
            gidx.access = ACCESS_NON_WRITEABLE;
            gidx.align_mul = 2u;
            gidx.align_offset = 0u;
            out[k] = _nir_build_load_global(b, 1, 16, ka, gidx);
        } else {
            struct _nir_load_shared_indices sidx{};
            sidx.align_mul = 2u;
            sidx.align_offset = 0u;
            nir_def *ka = base_addr;
            if (const_stride && k * stride_c * 2ull <= 65535ull) {
                sidx.base = static_cast<int>(k * stride_c * 2ull);
            } else if (k > 0u) {
                sidx.base = 0;
                ka = const_stride ? nir_iadd_imm(b, base_addr, static_cast<int>(k * stride_c * 2ull))
                                  : nir_iadd(b, base_addr, nir_imul_imm(b, step_b, static_cast<int>(k)));
            }
            out[k] = _nir_build_load_shared(b, 1, 16, ka, sidx);
        }
    }
}

bool wmma_try_direct_load_slice(nir_builder *b, const NinpiaWmmaLaneBits &lb,
                                const std::unordered_set<nir_instr *> &safe_loads,
                                nir_def *lo_def, nir_def *hi_def,
                                bool is_A, nir_def *out[8]) {
    nir_intrinsic_instr *l0 = ninpia_as_cmat_load_placeholder(lo_def);
    if (!l0 || !safe_loads.count(&l0->instr)) return false;
    nir_intrinsic_instr *l1 = hi_def ? ninpia_as_cmat_load_placeholder(hi_def) : nullptr;
    if (hi_def && (!l1 || !safe_loads.count(&l1->instr))) return false;

    const unsigned kind0 = nir_intrinsic_num_matrices(l0);
    const unsigned lay0  = nir_intrinsic_matrix_layout(l0);
    if (l1 && (nir_intrinsic_num_matrices(l1) != kind0 || nir_intrinsic_matrix_layout(l1) != lay0)) {
        return false;
    }

    const bool is_global = (kind0 == 2u);
    const bool is_row_major = (lay0 == GLSL_MATRIX_LAYOUT_ROW_MAJOR);
    /* For A (16x8): contiguous along K when ROW_MAJOR; strided along K when COL_MAJOR.
     * For B (8x16): contiguous along K when COL_MAJOR (B^T); strided along K when ROW_MAJOR. */
    const bool contig_k = is_A ? is_row_major : !is_row_major;

    nir_def *addr0 = ninpia_cmat_effective_addr(b, l0, is_global);
    nir_def *stride0 = l0->src[1].ssa;
    nir_def *addr1 = l1 ? ninpia_cmat_effective_addr(b, l1, is_global) : nullptr;
    nir_def *stride1 = l1 ? l1->src[1].ssa : nullptr;

    /* Check whether l1 is immediately contiguous with l0 along the 16-lane axis (eliminates bcsel!). */
    bool merged_16 = false;
    if (l1 && stride0 == stride1) {
        int64_t delta = 0;
        if (ninpia_match_addr_const_delta(l0, l1, delta)) {
            if (contig_k) {
                uint64_t sc = 0;
                if (ninpia_match_const_u64(stride0, sc) && delta == static_cast<int64_t>(8ull * sc * 2ull)) {
                    merged_16 = true;
                }
            } else {
                if (delta == 16) {
                    merged_16 = true;
                }
            }
        }
    }

    nir_def *lane16 = nir_iand_imm(b, lb.sg_lane, 15);
    nir_def *lane8  = nir_iand_imm(b, lb.sg_lane, 7);
    nir_def *is_hi  = lb.b3; /* (lane & 8) != 0 */

    nir_def *lane_addr = nullptr;
    nir_def *lane_stride = stride0;
    if (merged_16) {
        if (contig_k) {
            nir_def *off = is_global ? nir_ishl_imm(b, nir_imul(b, nir_u2u64(b, lane16), nir_u2u64(b, stride0)), 1)
                                     : nir_ishl_imm(b, nir_imul(b, lane16, stride0), 1);
            lane_addr = nir_iadd(b, addr0, off);
        } else {
            nir_def *off = is_global ? nir_ishl_imm(b, nir_u2u64(b, lane16), 1)
                                     : nir_ishl_imm(b, lane16, 1);
            lane_addr = nir_iadd(b, addr0, off);
        }
    } else {
        nir_def *sel_base = l1 ? nir_bcsel(b, is_hi, addr1, addr0) : addr0;
        lane_stride = (l1 && stride1 != stride0) ? nir_bcsel(b, is_hi, stride1, stride0) : stride0;
        if (contig_k) {
            nir_def *off = is_global ? nir_ishl_imm(b, nir_imul(b, nir_u2u64(b, lane8), nir_u2u64(b, lane_stride)), 1)
                                     : nir_ishl_imm(b, nir_imul(b, lane8, lane_stride), 1);
            lane_addr = nir_iadd(b, sel_base, off);
        } else {
            nir_def *off = is_global ? nir_ishl_imm(b, nir_u2u64(b, lane8), 1)
                                     : nir_ishl_imm(b, lane8, 1);
            lane_addr = nir_iadd(b, sel_base, off);
        }
    }

    if (contig_k) {
        ninpia_emit_contig_8x16_load(b, is_global, lane_addr, out);
    } else {
        ninpia_emit_strided_8x16_load(b, is_global, lane_addr, lane_stride, out);
    }

    if (!l1) {
        nir_def *z16 = nir_imm_intN_t(b, 0, 16);
        for (unsigned k = 0; k < 8u; ++k) {
            out[k] = nir_bcsel(b, is_hi, z16, out[k]);
        }
    }
    return true;
}

bool ninpia_lower_remaining_cmat_loads(nir_shader *nir) {
    bool any = false;
    nir_foreach_function_impl(impl, nir) {
        bool prog = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_cmat_load_shared_nv) continue;
                const bool is_global = (nir_intrinsic_num_matrices(intr) == 2u);
                const bool is_row_major = (nir_intrinsic_matrix_layout(intr) == GLSL_MATRIX_LAYOUT_ROW_MAJOR);
                nir_builder b = nir_builder_at(nir_before_instr(instr));
                nir_def *lane = nir_load_subgroup_invocation(&b);
                /* WMMA-friendly 8x8 layout: col = lane & 7; r0 = ((lane>>3)&1)*4 + (lane>>4); r1 = r0 | 2 */
                nir_def *col = nir_iand_imm(&b, lane, 7);
                nir_def *r0  = nir_ior(&b, nir_ishl_imm(&b, nir_iand_imm(&b, nir_ushr_imm(&b, lane, 3), 1), 2),
                                           nir_ushr_imm(&b, lane, 4));
                nir_def *r1  = nir_ior_imm(&b, r0, 2);
                nir_def *base_addr = ninpia_cmat_effective_addr(&b, intr, is_global);
                nir_def *stride32  = intr->src[1].ssa;
                nir_def *e0 = nullptr, *e1 = nullptr;
                if (is_global) {
                    nir_def *st64 = nir_u2u64(&b, stride32);
                    nir_def *c64  = nir_u2u64(&b, col);
                    nir_def *r0_64 = nir_u2u64(&b, r0);
                    nir_def *r1_64 = nir_u2u64(&b, r1);
                    nir_def *o0 = is_row_major ? nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, r0_64, st64), c64), 1)
                                               : nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, c64, st64), r0_64), 1);
                    nir_def *o1 = is_row_major ? nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, r1_64, st64), c64), 1)
                                               : nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, c64, st64), r1_64), 1);
                    struct _nir_load_global_indices gidx{};
                    gidx.access = ACCESS_NON_WRITEABLE;
                    gidx.align_mul = 2u;
                    gidx.align_offset = 0u;
                    e0 = _nir_build_load_global(&b, 1, 16, nir_iadd(&b, base_addr, o0), gidx);
                    e1 = _nir_build_load_global(&b, 1, 16, nir_iadd(&b, base_addr, o1), gidx);
                } else {
                    nir_def *o0 = is_row_major ? nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, r0, stride32), col), 1)
                                               : nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, col, stride32), r0), 1);
                    nir_def *o1 = is_row_major ? nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, r1, stride32), col), 1)
                                               : nir_ishl_imm(&b, nir_iadd(&b, nir_imul(&b, col, stride32), r1), 1);
                    struct _nir_load_shared_indices sidx{};
                    sidx.base = 0;
                    sidx.align_mul = 2u;
                    sidx.align_offset = 0u;
                    e0 = _nir_build_load_shared(&b, 1, 16, nir_iadd(&b, base_addr, o0), sidx);
                    e1 = _nir_build_load_shared(&b, 1, 16, nir_iadd(&b, base_addr, o1), sidx);
                }
                nir_def_rewrite_uses(&intr->def, nir_vec2(&b, e0, e1));
                nir_instr_remove(instr);
                prog = true;
            }
        }
        nir_progress(prog, impl, nir_metadata_control_flow);
        any |= prog;
    }
    return any;
}

} // namespace

bool match_u16_src_with_swizzle(nir_def *d, nir_def *&out_vec, uint8_t &out_chan) {
    if (!d || nir_def_instr(d)->type != nir_instr_type_alu) return false;
    nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(d));
    if (a->op == nir_op_u2u32 && a->src[0].src.ssa->bit_size == 16u) {
        out_vec = a->src[0].src.ssa;
        out_chan = a->src[0].swizzle[0];
        return true;
    }
    if (a->op == nir_op_mov && a->def.bit_size == 16u) {
        out_vec = a->src[0].src.ssa;
        out_chan = a->src[0].swizzle[0];
        return true;
    }
    return false;
}

bool match_const_u32(nir_def *d, uint32_t want) {
    if (!d || nir_def_instr(d)->type != nir_instr_type_load_const) return false;
    nir_load_const_instr *lc = nir_instr_as_load_const(nir_def_instr(d));
    return lc->def.bit_size == 32u && lc->value[0].u32 == want;
}

bool ninpia_block_in_loop(nir_block *b, nir_loop *loop) {
    for (nir_cf_node *n = &b->cf_node; n; n = n->parent) {
        if (n == &loop->cf_node) return true;
    }
    return false;
}

bool ninpia_src_in_loop(const nir_src *src, nir_loop *loop) {
    if (nir_src_is_if(src)) {
        for (nir_cf_node *n = &nir_src_use_if(src)->cf_node; n; n = n->parent) {
            if (n == &loop->cf_node) return true;
        }
        return false;
    }
    return ninpia_block_in_loop(nir_src_use_instr(src)->block, loop);
}

nir_def *ninpia_strip_mov_scalar(nir_def *d, uint8_t &ch, std::unordered_set<nir_instr *> *trace = nullptr) {
    while (d && nir_def_instr(d)->type == nir_instr_type_alu) {
        nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(d));
        if (a->op == nir_op_mov) {
            if (trace) trace->insert(&a->instr);
            ch = a->src[0].swizzle[ch];
            d = a->src[0].src.ssa;
            continue;
        }
        if (a->op == nir_op_vec2 && ch < 2u) {
            if (trace) trace->insert(&a->instr);
            const uint8_t sidx = ch;
            ch = a->src[sidx].swizzle[0];
            d = a->src[sidx].src.ssa;
            continue;
        }
        break;
    }
    return d;
}

nir_def *ninpia_phi_src_for_block(nir_phi_instr *phi, nir_block *pred) {
    nir_foreach_phi_src(ps, phi) {
        if (ps->pred == pred) return ps->src.ssa;
    }
    return nullptr;
}

bool ninpia_is_const_zero_def(nir_def *d) {
    if (!d) return true;
    if (nir_def_instr(d)->type == nir_instr_type_load_const) {
        nir_load_const_instr *lc = nir_instr_as_load_const(nir_def_instr(d));
        for (unsigned c = 0; c < lc->def.num_components; ++c) {
            if (lc->value[c].u64 != 0ull) return false;
        }
        return true;
    }
    if (nir_def_instr(d)->type == nir_instr_type_alu) {
        nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(d));
        if (a->op == nir_op_vec2) {
            return ninpia_is_const_zero_def(a->src[0].src.ssa) &&
                   ninpia_is_const_zero_def(a->src[1].src.ssa);
        }
    }
    return false;
}

nir_def *ninpia_wmma_c16_to_vec8(nir_builder *b, nir_def *c16) {
    /* GFX11 v_wmma_{f16,bf16}_16x16x16 stores its 16x16-bit result across 8x32-bit VGPRs
     * (even 16-bit lane in low half, odd 16-bit lane in high half). Keeping the hoisted
     * loop PHI as vec8x32 aliases the exact 8 VGPRs with ZERO v_mov_b16 pack/unpack! */
    nir_def *v[8];
    for (unsigned k = 0; k < 8u; ++k) {
        v[k] = nir_pack_32_2x16_split(b, nir_channel(b, c16, 2u * k),
                                         nir_channel(b, c16, 2u * k + 1u));
    }
    return nir_vec(b, v, 8);
}

nir_def *ninpia_wmma_vec8_to_c16(nir_builder *b, nir_def *v8) {
    nir_def *c16[16];
    for (unsigned k = 0; k < 8u; ++k) {
        nir_def *u = nir_channel(b, v8, k);
        c16[2u * k + 0u] = nir_unpack_32_2x16_split_x(b, u);
        c16[2u * k + 1u] = nir_unpack_32_2x16_split_y(b, u);
    }
    return nir_vec(b, c16, 16);
}

struct NinpiaWmmaLoopInfo {
    bool valid = false;
    bool bottom_tested = false; /* true: exit value is wmma_acc; false: exit value is wmma_phi */
    nir_loop *loop = nullptr;
    nir_block *header_block = nullptr;
    nir_block *pre_block = nullptr;
    nir_block *latch_block = nullptr;
    nir_block *after_loop_block = nullptr;
};

NinpiaWmmaLoopInfo ninpia_analyze_wmma_enclosing_loop(nir_block *block, nir_instr *last_mma_instr) {
    NinpiaWmmaLoopInfo info{};
    /* Find innermost enclosing nir_loop. */
    nir_loop *loop = nullptr;
    for (nir_cf_node *n = block->cf_node.parent; n; n = n->parent) {
        if (n->type == nir_cf_node_loop) {
            loop = nir_cf_node_as_loop(n);
            break;
        }
    }
    if (!loop) return info;
    nir_cf_node *prev_node = nir_cf_node_prev(&loop->cf_node);
    nir_cf_node *next_node = nir_cf_node_next(&loop->cf_node);
    if (!prev_node || prev_node->type != nir_cf_node_block ||
        !next_node || next_node->type != nir_cf_node_block) {
        return info;
    }
    nir_block *pre_block = nir_cf_node_as_block(prev_node);
    nir_block *after_block = nir_cf_node_as_block(next_node);
    nir_block *header_block = nir_loop_first_block(loop);
    if (util_dynarray_num_elements(&header_block->predecessors, nir_block *) != 2u) return info;

    nir_block *latch_block = nullptr;
    bool saw_pre = false;
    util_dynarray_foreach(&header_block->predecessors, nir_block *, p_ptr) {
        nir_block *p = *p_ptr;
        if (p == pre_block) saw_pre = true;
        else if (ninpia_block_in_loop(p, loop)) latch_block = p;
    }
    if (!saw_pre || !latch_block) return info;
    /* Execution block must dominate the latch so WMMA executes exactly once per non-break iteration. */
    if (!nir_block_dominates(block, latch_block)) return info;

    /* Classify every break belonging directly to `loop` (skipping breaks inside inner loops). */
    bool saw_break = false;
    bool any_after = false;
    bool any_before = false;
    auto scan_cf_list = [&](auto &self, struct exec_list *cf_list) -> bool {
        foreach_list_typed(nir_cf_node, node, node, cf_list) {
            if (node->type == nir_cf_node_block) {
                nir_block *b = nir_cf_node_as_block(node);
                if (nir_block_ends_in_break(b)) {
                    saw_break = true;
                    if (b == block) {
                        /* Break is in the exact same block as last_mma: check ordering. */
                        bool seen_mma = false;
                        nir_foreach_instr(ins, b) {
                            if (ins == last_mma_instr) seen_mma = true;
                        }
                        if (seen_mma) any_after = true;
                        else any_before = true;
                    } else if (nir_block_dominates(block, b)) {
                        any_after = true;
                    } else if (nir_block_dominates(b, block)) {
                        return false; /* unreachable / weird */
                    } else {
                        /* Break is in an if-branch before `block` (top-tested loop). */
                        any_before = true;
                    }
                }
            } else if (node->type == nir_cf_node_if) {
                nir_if *nif = nir_cf_node_as_if(node);
                if (!self(self, &nif->then_list) || !self(self, &nif->else_list)) return false;
            }
            /* Do not descend into nested nir_loop (its breaks target the inner loop). */
        }
        return true;
    };
    if (!scan_cf_list(scan_cf_list, &loop->body) || !saw_break) return info;
    if (any_after && any_before) return info; /* Mixed top+bottom breaks: keep safe in-loop pack/unpack */

    info.valid = true;
    info.bottom_tested = any_after;
    info.loop = loop;
    info.header_block = header_block;
    info.pre_block = pre_block;
    info.latch_block = latch_block;
    info.after_loop_block = after_block;
    return info;
}

struct NinpiaLoopAccMatch {
    enum Kind { None, Vec2Phi, PairScalarPhi, PackedU32Phi } kind = None;
    nir_phi_instr *phi0 = nullptr;
    nir_phi_instr *phi1 = nullptr;
    nir_def *pre0 = nullptr;
    nir_def *pre1 = nullptr;
    nir_def *latch0 = nullptr;
    nir_def *latch1 = nullptr;
    nir_def *final_mma = nullptr;
};

bool ninpia_match_packed_u32_from_vec2(nir_def *p, nir_def *target_vec2,
                                    std::unordered_set<nir_instr *> &pack_instrs) {
    if (!p || nir_def_instr(p)->type != nir_instr_type_alu) return false;
    nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(p));
    if (a->op == nir_op_pack_32_2x16 && a->src[0].src.ssa == target_vec2 &&
        a->src[0].swizzle[0] == 0u && a->src[0].swizzle[1] == 1u) {
        pack_instrs.insert(&a->instr);
        return true;
    }
    if (a->op == nir_op_pack_32_2x16_split) {
        uint8_t c0 = a->src[0].swizzle[0], c1 = a->src[1].swizzle[0];
        std::unordered_set<nir_instr *> t0, t1;
        nir_def *b0 = ninpia_strip_mov_scalar(a->src[0].src.ssa, c0, &t0);
        nir_def *b1 = ninpia_strip_mov_scalar(a->src[1].src.ssa, c1, &t1);
        if (b0 == target_vec2 && c0 == 0u && b1 == target_vec2 && c1 == 1u) {
            pack_instrs.insert(&a->instr);
            pack_instrs.insert(t0.begin(), t0.end());
            pack_instrs.insert(t1.begin(), t1.end());
            return true;
        }
    }
    if (a->op == nir_op_ior) {
        auto match_lo = [&](nir_def *d, std::unordered_set<nir_instr *> &tr) -> bool {
            if (!d || nir_def_instr(d)->type != nir_instr_type_alu) return false;
            nir_alu_instr *la = nir_instr_as_alu(nir_def_instr(d));
            if (la->op == nir_op_u2u32 && la->src[0].src.ssa->bit_size == 16u) {
                uint8_t ch = la->src[0].swizzle[0];
                nir_def *b = ninpia_strip_mov_scalar(la->src[0].src.ssa, ch, &tr);
                if (b == target_vec2 && ch == 0u) { tr.insert(&la->instr); return true; }
            }
            if ((la->op == nir_op_extract_u16 && match_const_u32(la->src[1].src.ssa, 0u)) ||
                (la->op == nir_op_iand && (match_const_u32(la->src[1].src.ssa, 0xffffu) ||
                                           match_const_u32(la->src[0].src.ssa, 0xffffu)))) {
                nir_def *in = (la->op == nir_op_iand && match_const_u32(la->src[0].src.ssa, 0xffffu))
                                  ? la->src[1].src.ssa : la->src[0].src.ssa;
                if (nir_def_instr(in)->type == nir_instr_type_alu) {
                    nir_alu_instr *ia = nir_instr_as_alu(nir_def_instr(in));
                    if (ia->op == nir_op_u2u32 && ia->src[0].src.ssa->bit_size == 16u) {
                        uint8_t ch = ia->src[0].swizzle[0];
                        nir_def *b = ninpia_strip_mov_scalar(ia->src[0].src.ssa, ch, &tr);
                        if (b == target_vec2 && ch == 0u) {
                            tr.insert(&la->instr); tr.insert(&ia->instr); return true;
                        }
                    }
                    if (ia->op == nir_op_pack_32_2x16 && ia->src[0].src.ssa == target_vec2 &&
                        ia->src[0].swizzle[0] == 0u && ia->src[0].swizzle[1] == 1u) {
                        tr.insert(&la->instr); tr.insert(&ia->instr); return true;
                    }
                }
            }
            return false;
        };
        auto match_hi = [&](nir_def *d, std::unordered_set<nir_instr *> &tr) -> bool {
            if (!d || nir_def_instr(d)->type != nir_instr_type_alu) return false;
            nir_alu_instr *ha = nir_instr_as_alu(nir_def_instr(d));
            nir_def *in = nullptr;
            if (ha->op == nir_op_insert_u16 && match_const_u32(ha->src[1].src.ssa, 1u)) in = ha->src[0].src.ssa;
            else if (ha->op == nir_op_ishl && match_const_u32(ha->src[1].src.ssa, 16u)) in = ha->src[0].src.ssa;
            if (!in || nir_def_instr(in)->type != nir_instr_type_alu) return false;
            nir_alu_instr *ia = nir_instr_as_alu(nir_def_instr(in));
            if (ia->op == nir_op_u2u32 && ia->src[0].src.ssa->bit_size == 16u) {
                uint8_t ch = ia->src[0].swizzle[0];
                nir_def *b = ninpia_strip_mov_scalar(ia->src[0].src.ssa, ch, &tr);
                if (b == target_vec2 && ch == 1u) {
                    tr.insert(&ha->instr); tr.insert(&ia->instr); return true;
                }
            }
            if (ia->op == nir_op_extract_u16 && match_const_u32(ia->src[1].src.ssa, 1u)) {
                nir_def *in2 = ia->src[0].src.ssa;
                if (nir_def_instr(in2)->type == nir_instr_type_alu) {
                    nir_alu_instr *ia2 = nir_instr_as_alu(nir_def_instr(in2));
                    if (ia2->op == nir_op_pack_32_2x16 && ia2->src[0].src.ssa == target_vec2 &&
                        ia2->src[0].swizzle[0] == 0u && ia2->src[0].swizzle[1] == 1u) {
                        tr.insert(&ha->instr); tr.insert(&ia->instr); tr.insert(&ia2->instr); return true;
                    }
                }
            }
            return false;
        };
        for (int side = 0; side < 2; ++side) {
            std::unordered_set<nir_instr *> tl, th;
            if (match_lo(a->src[side].src.ssa, tl) && match_hi(a->src[1 - side].src.ssa, th)) {
                pack_instrs.insert(&a->instr);
                pack_instrs.insert(tl.begin(), tl.end());
                pack_instrs.insert(th.begin(), th.end());
                return true;
            }
        }
    }
    return false;
}

bool ninpia_match_loop_acc(const NinpiaWmmaLoopInfo &li, nir_def *c_in,
                        nir_intrinsic_instr *first_mma, nir_intrinsic_instr *final_mma,
                        bool d_is_f32, NinpiaLoopAccMatch &out) {
    out = NinpiaLoopAccMatch{};
    out.final_mma = &final_mma->def;
    std::unordered_set<nir_instr *> unpack_instrs;
    std::unordered_set<nir_instr *> pack_instrs;

    auto is_header_phi = [&](nir_def *d) -> nir_phi_instr * {
        if (!d || nir_def_instr(d)->type != nir_instr_type_phi) return nullptr;
        nir_phi_instr *p = nir_instr_as_phi(nir_def_instr(d));
        return (p->instr.block == li.header_block) ? p : nullptr;
    };

    /* 1. Try direct Vec2Phi (32-bit or 16-bit). */
    {
        nir_def *cur = c_in;
        std::unordered_set<nir_instr *> tr;
        if (nir_def_instr(cur)->type == nir_instr_type_alu) {
            nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(cur));
            if (a->op == nir_op_mov && a->src[0].swizzle[0] == 0u && a->src[0].swizzle[1] == 1u) {
                tr.insert(&a->instr);
                cur = a->src[0].src.ssa;
            }
        }
        if (nir_phi_instr *p = is_header_phi(cur); p && p->def.num_components == 2u) {
            nir_def *pre = ninpia_phi_src_for_block(p, li.pre_block);
            nir_def *lat = ninpia_phi_src_for_block(p, li.latch_block);
            std::unordered_set<nir_instr *> pt;
            nir_def *lcur = lat;
            if (lcur && nir_def_instr(lcur)->type == nir_instr_type_alu) {
                nir_alu_instr *la = nir_instr_as_alu(nir_def_instr(lcur));
                if (la->op == nir_op_mov && la->src[0].swizzle[0] == 0u && la->src[0].swizzle[1] == 1u) {
                    pt.insert(&la->instr);
                    lcur = la->src[0].src.ssa;
                }
            }
            if (pre && lcur == &final_mma->def) {
                out.kind = NinpiaLoopAccMatch::Vec2Phi;
                out.phi0 = p;
                out.pre0 = pre;
                out.latch0 = lat;
                unpack_instrs = std::move(tr);
                pack_instrs = std::move(pt);
            }
        }
    }

    /* 2. Try PairScalarPhi (c_in = vec2(phi0, phi1)). */
    if (out.kind == NinpiaLoopAccMatch::None && nir_def_instr(c_in)->type == nir_instr_type_alu) {
        nir_alu_instr *va = nir_instr_as_alu(nir_def_instr(c_in));
        if (va->op == nir_op_vec2) {
            uint8_t c0 = va->src[0].swizzle[0], c1 = va->src[1].swizzle[0];
            std::unordered_set<nir_instr *> t0, t1;
            nir_def *b0 = ninpia_strip_mov_scalar(va->src[0].src.ssa, c0, &t0);
            nir_def *b1 = ninpia_strip_mov_scalar(va->src[1].src.ssa, c1, &t1);
            nir_phi_instr *p0 = is_header_phi(b0);
            nir_phi_instr *p1 = is_header_phi(b1);
            if (p0 && p1 && p0 != p1 && p0->def.num_components == 1u && p1->def.num_components == 1u &&
                c0 == 0u && c1 == 0u) {
                nir_def *pre0 = ninpia_phi_src_for_block(p0, li.pre_block);
                nir_def *pre1 = ninpia_phi_src_for_block(p1, li.pre_block);
                nir_def *lat0 = ninpia_phi_src_for_block(p0, li.latch_block);
                nir_def *lat1 = ninpia_phi_src_for_block(p1, li.latch_block);
                uint8_t lc0 = 0u, lc1 = 0u;
                std::unordered_set<nir_instr *> pt0, pt1;
                nir_def *lb0 = ninpia_strip_mov_scalar(lat0, lc0, &pt0);
                nir_def *lb1 = ninpia_strip_mov_scalar(lat1, lc1, &pt1);
                if (pre0 && pre1 && lb0 == &final_mma->def && lc0 == 0u &&
                    lb1 == &final_mma->def && lc1 == 1u) {
                    out.kind = NinpiaLoopAccMatch::PairScalarPhi;
                    out.phi0 = p0;
                    out.phi1 = p1;
                    out.pre0 = pre0;
                    out.pre1 = pre1;
                    out.latch0 = lat0;
                    out.latch1 = lat1;
                    unpack_instrs.insert(&va->instr);
                    unpack_instrs.insert(t0.begin(), t0.end());
                    unpack_instrs.insert(t1.begin(), t1.end());
                    pack_instrs.insert(pt0.begin(), pt0.end());
                    pack_instrs.insert(pt1.begin(), pt1.end());
                }
            }
        }
    }

    /* 3. Try PackedU32Phi (16-bit: c_in = vec2(u2u16(phi), u2u16(ushr/extract_u16(phi, 16/1)))). */
    if (out.kind == NinpiaLoopAccMatch::None && !d_is_f32 &&
        nir_def_instr(c_in)->type == nir_instr_type_alu) {
        nir_alu_instr *va = nir_instr_as_alu(nir_def_instr(c_in));
        if (va->op == nir_op_vec2) {
            std::unordered_set<nir_instr *> tu;
            tu.insert(&va->instr);
            uint8_t c0 = va->src[0].swizzle[0], c1 = va->src[1].swizzle[0];
            nir_def *s0 = ninpia_strip_mov_scalar(va->src[0].src.ssa, c0, &tu);
            nir_def *s1 = ninpia_strip_mov_scalar(va->src[1].src.ssa, c1, &tu);
            nir_phi_instr *p_lo = nullptr, *p_hi = nullptr;
            if (s0 && nir_def_instr(s0)->type == nir_instr_type_alu) {
                nir_alu_instr *a0 = nir_instr_as_alu(nir_def_instr(s0));
                if (a0->op == nir_op_u2u16 || a0->op == nir_op_unpack_32_2x16_split_x) {
                    p_lo = is_header_phi(a0->src[0].src.ssa);
                    if (p_lo) tu.insert(&a0->instr);
                }
            }
            if (s1 && nir_def_instr(s1)->type == nir_instr_type_alu) {
                nir_alu_instr *a1 = nir_instr_as_alu(nir_def_instr(s1));
                if (a1->op == nir_op_unpack_32_2x16_split_y) {
                    p_hi = is_header_phi(a1->src[0].src.ssa);
                    if (p_hi) tu.insert(&a1->instr);
                } else if (a1->op == nir_op_u2u16 &&
                           nir_def_instr(a1->src[0].src.ssa)->type == nir_instr_type_alu) {
                    nir_alu_instr *sh = nir_instr_as_alu(nir_def_instr(a1->src[0].src.ssa));
                    if ((sh->op == nir_op_ushr && match_const_u32(sh->src[1].src.ssa, 16u)) ||
                        (sh->op == nir_op_extract_u16 && match_const_u32(sh->src[1].src.ssa, 1u))) {
                        p_hi = is_header_phi(sh->src[0].src.ssa);
                        if (p_hi) { tu.insert(&a1->instr); tu.insert(&sh->instr); }
                    }
                }
            }
            if (p_lo && p_lo == p_hi && p_lo->def.num_components == 1u && p_lo->def.bit_size == 32u) {
                nir_def *pre = ninpia_phi_src_for_block(p_lo, li.pre_block);
                nir_def *lat = ninpia_phi_src_for_block(p_lo, li.latch_block);
                std::unordered_set<nir_instr *> tp;
                if (pre && lat && ninpia_match_packed_u32_from_vec2(lat, &final_mma->def, tp)) {
                    out.kind = NinpiaLoopAccMatch::PackedU32Phi;
                    out.phi0 = p_lo;
                    out.pre0 = pre;
                    out.latch0 = lat;
                    unpack_instrs = std::move(tu);
                    pack_instrs = std::move(tp);
                }
            }
        }
    }

    if (out.kind == NinpiaLoopAccMatch::None) return false;

    /* Strict soundness verification: ensure zero escaping inside-loop uses. */
    auto check_uses_safe = [&](nir_def *d, const std::unordered_set<nir_instr *> &allowed_in,
                               nir_instr *extra_allowed_in0, nir_instr *extra_allowed_in1,
                               bool allow_outside) -> bool {
        nir_foreach_use_including_if(src, d) {
            if (nir_src_is_if(src)) return false;
            nir_instr *u = nir_src_use_instr(src);
            if (ninpia_block_in_loop(u->block, li.loop)) {
                if (u != extra_allowed_in0 && u != extra_allowed_in1 && !allowed_in.count(u)) {
                    return false;
                }
            } else {
                if (!allow_outside) return false;
            }
        }
        return true;
    };

    const bool phi_may_escape = !li.bottom_tested;
    const bool lat_may_escape = li.bottom_tested;

    if (!check_uses_safe(&out.phi0->def, unpack_instrs, &first_mma->instr, nullptr, phi_may_escape)) {
        out.kind = NinpiaLoopAccMatch::None;
        return false;
    }
    if (out.phi1 &&
        !check_uses_safe(&out.phi1->def, unpack_instrs, &first_mma->instr, nullptr, phi_may_escape)) {
        out.kind = NinpiaLoopAccMatch::None;
        return false;
    }
    for (nir_instr *ui : unpack_instrs) {
        if (ui->type != nir_instr_type_alu) continue;
        nir_def *ud = &nir_instr_as_alu(ui)->def;
        if (!check_uses_safe(ud, unpack_instrs, &first_mma->instr, nullptr, false)) {
            out.kind = NinpiaLoopAccMatch::None;
            return false;
        }
    }
    if (!check_uses_safe(&final_mma->def, pack_instrs, &out.phi0->instr,
                         out.phi1 ? &out.phi1->instr : nullptr,
                         lat_may_escape && out.kind == NinpiaLoopAccMatch::Vec2Phi)) {
        out.kind = NinpiaLoopAccMatch::None;
        return false;
    }
    for (nir_instr *pi : pack_instrs) {
        if (pi->type != nir_instr_type_alu) continue;
        nir_def *pd = &nir_instr_as_alu(pi)->def;
        const bool is_lat = (pd == out.latch0 || pd == out.latch1);
        if (!check_uses_safe(pd, pack_instrs, &out.phi0->instr,
                             out.phi1 ? &out.phi1->instr : nullptr,
                             lat_may_escape && is_lat)) {
            out.kind = NinpiaLoopAccMatch::None;
            return false;
        }
    }
    return true;
}

bool match_low16_from_u32(nir_def *d, nir_def *&out_vec, uint8_t &out_chan) {
    if (!d || nir_def_instr(d)->type != nir_instr_type_alu) return false;
    nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(d));
    if (match_u16_src_with_swizzle(d, out_vec, out_chan)) return true;
    nir_def *inner = nullptr;
    if (a->op == nir_op_extract_u16 && match_const_u32(a->src[1].src.ssa, 0u)) {
        inner = a->src[0].src.ssa;
    } else if (a->op == nir_op_iand) {
        if (match_const_u32(a->src[1].src.ssa, 0xffffu)) inner = a->src[0].src.ssa;
        else if (match_const_u32(a->src[0].src.ssa, 0xffffu)) inner = a->src[1].src.ssa;
    }
    if (!inner) return false;
    if (match_u16_src_with_swizzle(inner, out_vec, out_chan)) return true;
    if (nir_def_instr(inner)->type == nir_instr_type_alu) {
        nir_alu_instr *ia = nir_instr_as_alu(nir_def_instr(inner));
        if (ia->op == nir_op_ior) {
            for (int side = 0; side < 2; ++side) {
                nir_def *other = ia->src[1 - side].src.ssa;
                if (nir_def_instr(other)->type == nir_instr_type_alu) {
                    nir_alu_instr *oa = nir_instr_as_alu(nir_def_instr(other));
                    if (oa->op == nir_op_iand &&
                        (match_const_u32(oa->src[0].src.ssa, 0xffff0000u) ||
                         match_const_u32(oa->src[1].src.ssa, 0xffff0000u))) {
                        if (match_u16_src_with_swizzle(ia->src[side].src.ssa, out_vec, out_chan)) {
                            return true;
                        }
                    }
                }
            }
        }
    }
    return false;
}

bool match_high16_shifted_u32(nir_def *d, nir_def *&out_vec, uint8_t &out_chan) {
    if (!d || nir_def_instr(d)->type != nir_instr_type_alu) return false;
    nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(d));
    if (a->op == nir_op_insert_u16 && match_const_u32(a->src[1].src.ssa, 1u)) {
        return match_u16_src_with_swizzle(a->src[0].src.ssa, out_vec, out_chan);
    }
    if (a->op == nir_op_ishl && match_const_u32(a->src[1].src.ssa, 16u)) {
        return match_u16_src_with_swizzle(a->src[0].src.ssa, out_vec, out_chan);
    }
    return false;
}

bool match_packed_u32_pair(nir_def *p,
                           nir_def *&lo_vec, uint8_t &lo_ch,
                           nir_def *&hi_vec, uint8_t &hi_ch) {
    if (!p || nir_def_instr(p)->type != nir_instr_type_alu) return false;
    nir_alu_instr *a = nir_instr_as_alu(nir_def_instr(p));
    if (a->op == nir_op_ior) {
        if (match_low16_from_u32(a->src[0].src.ssa, lo_vec, lo_ch) &&
            match_high16_shifted_u32(a->src[1].src.ssa, hi_vec, hi_ch)) {
            return true;
        }
        if (match_low16_from_u32(a->src[1].src.ssa, lo_vec, lo_ch) &&
            match_high16_shifted_u32(a->src[0].src.ssa, hi_vec, hi_ch)) {
            return true;
        }
    }
    return false;
}

bool ninpia_nir_fold_packed_vec2_roundtrips(nir_shader *nir) {
    bool any_progress = false;
    nir_foreach_function_impl(impl, nir) {
        bool progress = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                nir_def *lo_v = nullptr, *hi_v = nullptr;
                uint8_t lo_c = 0, hi_c = 0;

                if (alu->op == nir_op_extract_u16 && alu->def.num_components == 1u &&
                    match_const_u32(alu->src[1].src.ssa, 0u)) {
                    /* extract_u16(ior(iand(X, 0xffff0000), Y), 0) -> extract_u16(Y, 0).
                     * Eliminates false dependency on dead upper 16b of overwritten 16-bit local allocas! */
                    nir_def *s0 = alu->src[0].src.ssa;
                    if (nir_def_instr(s0)->type == nir_instr_type_alu) {
                        nir_alu_instr *ia = nir_instr_as_alu(nir_def_instr(s0));
                        if (ia->op == nir_op_ior) {
                            for (int side = 0; side < 2; ++side) {
                                nir_def *other = ia->src[1 - side].src.ssa;
                                if (nir_def_instr(other)->type == nir_instr_type_alu) {
                                    nir_alu_instr *oa = nir_instr_as_alu(nir_def_instr(other));
                                    if (oa->op == nir_op_iand &&
                                        (match_const_u32(oa->src[0].src.ssa, 0xffff0000u) ||
                                         match_const_u32(oa->src[1].src.ssa, 0xffff0000u))) {
                                        nir_src_rewrite(&alu->src[0].src, ia->src[side].src.ssa);
                                        progress = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    continue;
                }
                if (alu->op == nir_op_u2u16 && alu->def.num_components == 1u) {
                    nir_def *s0 = alu->src[0].src.ssa;
                    if (match_packed_u32_pair(s0, lo_v, lo_c, hi_v, hi_c)) {
                        nir_builder b = nir_builder_at(nir_before_instr(instr));
                        nir_def *rep = (lo_v->num_components == 1u) ? lo_v : nir_channel(&b, lo_v, lo_c);
                        nir_def_rewrite_uses(&alu->def, rep);
                        nir_instr_remove(instr);
                        progress = true;
                        continue;
                    }
                    if (nir_def_instr(s0)->type == nir_instr_type_alu) {
                        nir_alu_instr *sa = nir_instr_as_alu(nir_def_instr(s0));
                        nir_def *p = nullptr;
                        if (sa->op == nir_op_extract_u16 && match_const_u32(sa->src[1].src.ssa, 1u)) {
                            p = sa->src[0].src.ssa;
                        } else if (sa->op == nir_op_ushr && match_const_u32(sa->src[1].src.ssa, 16u)) {
                            p = sa->src[0].src.ssa;
                        }
                        if (p && match_packed_u32_pair(p, lo_v, lo_c, hi_v, hi_c)) {
                            nir_builder b = nir_builder_at(nir_before_instr(instr));
                            nir_def *rep = (hi_v->num_components == 1u) ? hi_v : nir_channel(&b, hi_v, hi_c);
                            nir_def_rewrite_uses(&alu->def, rep);
                            nir_instr_remove(instr);
                            progress = true;
                            continue;
                        }
                    }
                } else if (alu->op == nir_op_vec2 && alu->def.num_components == 2u) {
                    auto trace_chan = [](nir_alu_src &asrc, nir_def *&base, uint8_t &ch) {
                        base = asrc.src.ssa;
                        ch = asrc.swizzle[0];
                        while (nir_def_instr(base)->type == nir_instr_type_alu) {
                            nir_alu_instr *ma = nir_instr_as_alu(nir_def_instr(base));
                            if (ma->op != nir_op_mov) break;
                            ch = ma->src[0].swizzle[ch];
                            base = ma->src[0].src.ssa;
                        }
                    };
                    nir_def *b0 = nullptr, *b1 = nullptr;
                    uint8_t c0 = 0, c1 = 0;
                    trace_chan(alu->src[0], b0, c0);
                    trace_chan(alu->src[1], b1, c1);
                    if (b0 == b1 && b0->num_components == 2u && b0->bit_size == alu->def.bit_size &&
                        c0 == 0u && c1 == 1u) {
                        nir_def_rewrite_uses(&alu->def, b0);
                        nir_instr_remove(instr);
                        progress = true;
                        continue;
                    }
                }
            }
        }
        nir_progress(progress, impl, nir_metadata_control_flow);
        any_progress |= progress;
    }
    return any_progress;
}

bool ninpia_nir_lower_sgm_wmma(nir_shader *nir) {
    if (ninpia_nir_fold_packed_vec2_roundtrips(nir)) {
        NIR_PASS(_, nir, nir_opt_copy_prop);
        NIR_PASS(_, nir, nir_opt_dce);
        ninpia_nir_fold_packed_vec2_roundtrips(nir);
    }
    bool any_progress = false;
    nir_foreach_function_impl(impl, nir) {
        nir_metadata_require(impl, nir_metadata_dominance);
        bool impl_progress = false;
        nir_foreach_block(block, impl) {
            std::vector<nir_instr *> blk_instrs;
            nir_foreach_instr(instr, block) blk_instrs.push_back(instr);
            const size_t n = blk_instrs.size();

            for (size_t i = 0; i < n; ) {
                if (!is_sgm8x8_wmma_placeholder(blk_instrs[i])) {
                    ++i;
                    continue;
                }
                nir_intrinsic_instr *first = nir_instr_as_intrinsic(blk_instrs[i]);
                const enum glsl_base_type first_ta = nir_intrinsic_src_base_type(first);
                const unsigned first_bs = first->def.bit_size;
                const bool d_is_f32 = (first_bs == 32u);

                struct PendingMma {
                    size_t idx;
                    nir_intrinsic_instr *intr;
                };
                std::vector<PendingMma> window_mmas;
                std::vector<std::pair<size_t, nir_instr *>> deferred_post_instrs;
                std::unordered_set<nir_def *> window_defs;
                std::unordered_set<nir_def *> deferred_defs;
                std::unordered_set<nir_def *> consumed_chain_c;

                const size_t max_j = std::min(n, i + 512u);
                for (size_t j = i; j < max_j; ++j) {
                    nir_instr *cur = blk_instrs[j];
                    if (is_sgm8x8_wmma_placeholder(cur)) {
                        nir_intrinsic_instr *ci = nir_instr_as_intrinsic(cur);
                        if (nir_intrinsic_src_base_type(ci) != first_ta || ci->def.bit_size != first_bs) {
                            break;
                        }
                        nir_def *a_op = ci->src[0].ssa;
                        nir_def *b_op = ci->src[1].ssa;
                        nir_def *c_op = ci->src[2].ssa;
                        if (window_defs.count(a_op) || deferred_defs.count(a_op) ||
                            window_defs.count(b_op) || deferred_defs.count(b_op) ||
                            deferred_defs.count(c_op)) {
                            break;
                        }
                        if (window_defs.count(c_op)) {
                            if (!nir_def_single_use_as_c(c_op, ci) || !consumed_chain_c.insert(c_op).second) {
                                break;
                            }
                        }
                        window_mmas.push_back(PendingMma{j, ci});
                        window_defs.insert(&ci->def);
                        continue;
                    }
                    if (!is_nir_pure_read_only_for_wmma(cur)) break;
                    if (nir_instr_uses_any_def(cur, window_defs) ||
                        nir_instr_uses_any_def(cur, deferred_defs)) {
                        /* Pure ALU/extract consuming an already-finished MMA result (e.g. loop
                         * backedge mov %d.x / mov %d.y): defer it right after the fused WMMA
                         * group instead of breaking the fusion window! */
                        if (cur->type != nir_instr_type_alu) break;
                        deferred_post_instrs.push_back({j, cur});
                        deferred_defs.insert(&nir_instr_as_alu(cur)->def);
                        continue;
                    }
                }

                const size_t last_mma_idx = window_mmas.back().idx;
                nir_intrinsic_instr *last_mma = window_mmas.back().intr;

                // Decompose into disjoint accumulator chains (works for both K-outer and K-inner orders).
                struct AccChain {
                    nir_def *cur_val = nullptr;
                    std::vector<size_t> steps; // indices into window_mmas
                    size_t pos = 0;
                };
                std::vector<AccChain> chains;
                std::unordered_map<nir_def *, size_t> tail_to_chain;
                for (size_t mi = 0; mi < window_mmas.size(); ++mi) {
                    nir_intrinsic_instr *ci = window_mmas[mi].intr;
                    nir_def *c_op = ci->src[2].ssa;
                    auto tit = tail_to_chain.find(c_op);
                    if (tit != tail_to_chain.end()) {
                        const size_t ch_idx = tit->second;
                        tail_to_chain.erase(tit);
                        chains[ch_idx].steps.push_back(mi);
                        tail_to_chain[&ci->def] = ch_idx;
                    } else {
                        AccChain ch{};
                        ch.cur_val = c_op;
                        ch.steps.push_back(mi);
                        const size_t ch_idx = chains.size();
                        chains.push_back(std::move(ch));
                        tail_to_chain[&ci->def] = ch_idx;
                    }
                }

                // Collect all cmat_load_shared_nv in `block` with ZERO intervening stores/barriers/atomics before last_mma.
                std::unordered_set<nir_instr *> safe_cmat_loads;
                size_t scan_lo = i;
                while (scan_lo > 0u && is_nir_pure_read_only_for_wmma(blk_instrs[scan_lo - 1u])) {
                    --scan_lo;
                }
                for (size_t k = scan_lo; k < last_mma_idx; ++k) {
                    nir_instr *ci_ins = blk_instrs[k];
                    if (ci_ins->type == nir_instr_type_intrinsic &&
                        nir_instr_as_intrinsic(ci_ins)->intrinsic == nir_intrinsic_cmat_load_shared_nv) {
                        safe_cmat_loads.insert(ci_ins);
                    }
                }

                // Insert all fused WMMA ops right after last_mma (all pure loads/ALU before last_mma dominate!).
                nir_builder b = nir_builder_at(nir_after_instr(&last_mma->instr));
                NinpiaWmmaLaneBits lb = wmma_make_lane_bits(&b);

                struct PackedSlice { nir_def *v[8]; };
                std::unordered_map<std::pair<nir_def *, nir_def *>, PackedSlice, NirDefPairHash> packed_A_cache;
                std::unordered_map<std::pair<nir_def *, nir_def *>, PackedSlice, NirDefPairHash> packed_B_cache;

                auto get_packed_A = [&](nir_def *a_top, nir_def *a_bot) -> const PackedSlice * {
                    auto key = std::make_pair(a_top, a_bot);
                    auto it = packed_A_cache.find(key);
                    if (it != packed_A_cache.end()) return &it->second;
                    PackedSlice ps{};
                    if (!wmma_try_direct_load_slice(&b, lb, safe_cmat_loads, a_top, a_bot, /*is_A=*/true, ps.v)) {
                        wmma_pack_A_16x8(&b, lb, a_top, a_bot, ps.v);
                    }
                    return &packed_A_cache.emplace(key, ps).first->second;
                };
                auto get_packed_B = [&](nir_def *b_left, nir_def *b_right) -> const PackedSlice * {
                    auto key = std::make_pair(b_left, b_right);
                    auto it = packed_B_cache.find(key);
                    if (it != packed_B_cache.end()) return &it->second;
                    PackedSlice ps{};
                    if (!wmma_try_direct_load_slice(&b, lb, safe_cmat_loads, b_left, b_right, /*is_A=*/false, ps.v)) {
                        wmma_pack_B_8x16(&b, lb, b_left, b_right, ps.v);
                    }
                    return &packed_B_cache.emplace(key, ps).first->second;
                };

                auto step_a = [&](size_t ci, size_t off) -> nir_def * {
                    return window_mmas[chains[ci].steps[chains[ci].pos + off]].intr->src[0].ssa;
                };
                auto step_b = [&](size_t ci, size_t off) -> nir_def * {
                    return window_mmas[chains[ci].steps[chains[ci].pos + off]].intr->src[1].ssa;
                };
                auto has_step = [&](size_t ci, size_t off) -> bool {
                    return (chains[ci].pos + off) < chains[ci].steps.size();
                };

                for (;;) {
                    int i00 = -1;
                    for (size_t ci = 0; ci < chains.size(); ++ci) {
                        if (chains[ci].pos < chains[ci].steps.size()) {
                            i00 = static_cast<int>(ci);
                            break;
                        }
                    }
                    if (i00 < 0) break;

                    nir_def *a00 = step_a(static_cast<size_t>(i00), 0);
                    nir_def *b00 = step_b(static_cast<size_t>(i00), 0);
                    const bool k1_00 = has_step(static_cast<size_t>(i00), 1);
                    nir_def *a01_pref = k1_00 ? step_a(static_cast<size_t>(i00), 1) : nullptr;
                    nir_def *b10_pref = k1_00 ? step_b(static_cast<size_t>(i00), 1) : nullptr;

                    int i01 = -1;
                    for (size_t ci = 0; ci < chains.size(); ++ci) {
                        if (static_cast<int>(ci) == i00 || !has_step(ci, 0)) continue;
                        if (step_a(ci, 0) != a00) continue;
                        if (i01 < 0) i01 = static_cast<int>(ci);
                        if (k1_00 && has_step(ci, 1) && step_a(ci, 1) == a01_pref) {
                            i01 = static_cast<int>(ci);
                            break;
                        }
                    }

                    int i10 = -1;
                    for (size_t ci = 0; ci < chains.size(); ++ci) {
                        if (static_cast<int>(ci) == i00 || static_cast<int>(ci) == i01 || !has_step(ci, 0)) continue;
                        if (step_b(ci, 0) != b00) continue;
                        if (i10 < 0) i10 = static_cast<int>(ci);
                        if (k1_00 && has_step(ci, 1) && step_b(ci, 1) == b10_pref) {
                            i10 = static_cast<int>(ci);
                            break;
                        }
                    }

                    int i11 = -1;
                    if (i01 >= 0 && i10 >= 0) {
                        nir_def *a10 = step_a(static_cast<size_t>(i10), 0);
                        nir_def *b01 = step_b(static_cast<size_t>(i01), 0);
                        const bool k1_both = has_step(static_cast<size_t>(i10), 1) && has_step(static_cast<size_t>(i01), 1);
                        nir_def *a11_pref = k1_both ? step_a(static_cast<size_t>(i10), 1) : nullptr;
                        nir_def *b11_pref = k1_both ? step_b(static_cast<size_t>(i01), 1) : nullptr;
                        for (size_t ci = 0; ci < chains.size(); ++ci) {
                            const int cii = static_cast<int>(ci);
                            if (cii == i00 || cii == i01 || cii == i10 || !has_step(ci, 0)) continue;
                            if (step_a(ci, 0) != a10 || step_b(ci, 0) != b01) continue;
                            if (i11 < 0) i11 = cii;
                            if (k1_both && has_step(ci, 1) &&
                                step_a(ci, 1) == a11_pref && step_b(ci, 1) == b11_pref) {
                                i11 = cii;
                                break;
                            }
                        }
                    }

                    auto tile_matches_at = [&](size_t off) -> bool {
                        if (!has_step(static_cast<size_t>(i00), off)) return false;
                        if (i01 >= 0 && (!has_step(static_cast<size_t>(i01), off) ||
                                         step_a(static_cast<size_t>(i01), off) != step_a(static_cast<size_t>(i00), off))) {
                            return false;
                        }
                        if (i10 >= 0 && (!has_step(static_cast<size_t>(i10), off) ||
                                         step_b(static_cast<size_t>(i10), off) != step_b(static_cast<size_t>(i00), off))) {
                            return false;
                        }
                        if (i11 >= 0 && (!has_step(static_cast<size_t>(i11), off) ||
                                         step_a(static_cast<size_t>(i11), off) != step_a(static_cast<size_t>(i10), off) ||
                                         step_b(static_cast<size_t>(i11), off) != step_b(static_cast<size_t>(i01), off))) {
                            return false;
                        }
                        return true;
                    };

                    const NinpiaWmmaLoopInfo loop_info =
                        ninpia_analyze_wmma_enclosing_loop(block, &last_mma->instr);
                    const int quad_idx[4] = { i00, i01, i10, i11 };
                    NinpiaLoopAccMatch qm[4]{};
                    bool can_hoist_c = loop_info.valid;
                    if (can_hoist_c) {
                        std::unordered_set<nir_phi_instr *> seen_phis;
                        for (int qi = 0; qi < 4 && can_hoist_c; ++qi) {
                            const int ci = quad_idx[qi];
                            if (ci < 0) continue;
                            if (chains[static_cast<size_t>(ci)].pos != 0u) {
                                can_hoist_c = false;
                                break;
                            }
                            const size_t nsteps = chains[static_cast<size_t>(ci)].steps.size();
                            for (size_t off = 0u; off < nsteps; ++off) {
                                if (!tile_matches_at(off)) { can_hoist_c = false; break; }
                            }
                            if (!can_hoist_c) break;
                            nir_intrinsic_instr *f_mma = window_mmas[chains[static_cast<size_t>(ci)].steps.front()].intr;
                            nir_intrinsic_instr *e_mma = window_mmas[chains[static_cast<size_t>(ci)].steps.back()].intr;
                            if (!ninpia_match_loop_acc(loop_info, chains[static_cast<size_t>(ci)].cur_val,
                                                    f_mma, e_mma, d_is_f32, qm[qi])) {
                                can_hoist_c = false;
                                break;
                            }
                            if (!seen_phis.insert(qm[qi].phi0).second ||
                                (qm[qi].phi1 && !seen_phis.insert(qm[qi].phi1).second)) {
                                can_hoist_c = false;
                                break;
                            }
                        }
                    }

                    nir_phi_instr *hoisted_phi = nullptr;
                    nir_phi_src *hoisted_latch_src = nullptr;
                    nir_def *wmma_acc = nullptr;
                    if (can_hoist_c) {
                        /* M12B: Pack initial C ONCE in loop preheader and hold accumulator in native
                         * GFX11 WMMA vec8 PHI across all K iterations (zero C pack/unpack in loop!). */
                        nir_builder pre_b = nir_builder_at(nir_after_block_before_jump(loop_info.pre_block));
                        auto build_pre_vec2 = [&](const NinpiaLoopAccMatch &m) -> nir_def * {
                            if (m.kind == NinpiaLoopAccMatch::None) return nullptr;
                            if (m.kind == NinpiaLoopAccMatch::Vec2Phi) return m.pre0;
                            if (m.kind == NinpiaLoopAccMatch::PairScalarPhi) return nir_vec2(&pre_b, m.pre0, m.pre1);
                            return nir_vec2(&pre_b,
                                            nir_unpack_32_2x16_split_x(&pre_b, m.pre0),
                                            nir_unpack_32_2x16_split_y(&pre_b, m.pre0));
                        };
                        nir_def *pre_v[4] = {
                            build_pre_vec2(qm[0]), build_pre_vec2(qm[1]),
                            build_pre_vec2(qm[2]), build_pre_vec2(qm[3]),
                        };
                        nir_def *wmma_init_v8 = nullptr;
                        if (ninpia_is_const_zero_def(pre_v[0]) && ninpia_is_const_zero_def(pre_v[1]) &&
                            ninpia_is_const_zero_def(pre_v[2]) && ninpia_is_const_zero_def(pre_v[3])) {
                            wmma_init_v8 = nir_imm_zero(&pre_b, 8, 32);
                        } else {
                            NinpiaWmmaLaneBits pre_lb = wmma_make_lane_bits(&pre_b);
                            nir_def *packed = wmma_pack_C_16x16(&pre_b, pre_lb,
                                                                pre_v[0], pre_v[1], pre_v[2], pre_v[3], d_is_f32);
                            wmma_init_v8 = d_is_f32 ? packed : ninpia_wmma_c16_to_vec8(&pre_b, packed);
                        }

                        hoisted_phi = nir_phi_instr_create(nir);
                        nir_def_init(&hoisted_phi->instr, &hoisted_phi->def, 8u, 32u);
                        nir_phi_instr_add_src(hoisted_phi, loop_info.pre_block, wmma_init_v8);
                        hoisted_latch_src = nir_phi_instr_add_src(
                            hoisted_phi, loop_info.latch_block,
                            nir_undef(&pre_b, 8u, 32u));
                        nir_builder hdr_b = nir_builder_at(nir_before_block(loop_info.header_block));
                        nir_builder_instr_insert(&hdr_b, &hoisted_phi->instr);
                        wmma_acc = d_is_f32 ? &hoisted_phi->def : ninpia_wmma_vec8_to_c16(&b, &hoisted_phi->def);
                    } else {
                        wmma_acc = wmma_pack_C_16x16(
                            &b, lb,
                            chains[static_cast<size_t>(i00)].cur_val,
                            (i01 >= 0) ? chains[static_cast<size_t>(i01)].cur_val : nullptr,
                            (i10 >= 0) ? chains[static_cast<size_t>(i10)].cur_val : nullptr,
                            (i11 >= 0) ? chains[static_cast<size_t>(i11)].cur_val : nullptr,
                            d_is_f32);
                    }

                    while (tile_matches_at(0)) {
                        const bool do_k2 = tile_matches_at(1);
                        nir_def *k0_a_top = step_a(static_cast<size_t>(i00), 0);
                        nir_def *k0_a_bot = (i10 >= 0) ? step_a(static_cast<size_t>(i10), 0) : nullptr;
                        nir_def *k0_b_l   = step_b(static_cast<size_t>(i00), 0);
                        nir_def *k0_b_r   = (i01 >= 0) ? step_b(static_cast<size_t>(i01), 0) : nullptr;
                        const PackedSlice *pa0 = get_packed_A(k0_a_top, k0_a_bot);
                        const PackedSlice *pb0 = get_packed_B(k0_b_l, k0_b_r);
                        const PackedSlice *pa1 = nullptr;
                        const PackedSlice *pb1 = nullptr;
                        if (do_k2) {
                            nir_def *k1_a_top = step_a(static_cast<size_t>(i00), 1);
                            nir_def *k1_a_bot = (i10 >= 0) ? step_a(static_cast<size_t>(i10), 1) : nullptr;
                            nir_def *k1_b_l   = step_b(static_cast<size_t>(i00), 1);
                            nir_def *k1_b_r   = (i01 >= 0) ? step_b(static_cast<size_t>(i01), 1) : nullptr;
                            pa1 = get_packed_A(k1_a_top, k1_a_bot);
                            pb1 = get_packed_B(k1_b_l, k1_b_r);
                        }
                        wmma_acc = wmma_emit_muladd_16x16x16(
                            &b, pa0->v, pa1 ? pa1->v : nullptr,
                            pb0->v, pb1 ? pb1->v : nullptr,
                            wmma_acc, first_ta);
                        const size_t adv = do_k2 ? 2u : 1u;
                        chains[static_cast<size_t>(i00)].pos += adv;
                        if (i01 >= 0) chains[static_cast<size_t>(i01)].pos += adv;
                        if (i10 >= 0) chains[static_cast<size_t>(i10)].pos += adv;
                        if (i11 >= 0) chains[static_cast<size_t>(i11)].pos += adv;
                    }

                    if (can_hoist_c) {
                        nir_def *wmma_latch_v8 = d_is_f32 ? wmma_acc : ninpia_wmma_c16_to_vec8(&b, wmma_acc);
                        nir_src_rewrite(&hoisted_latch_src->src, wmma_latch_v8);

                        /* Unpack final accumulator ONCE in after_loop_block! */
                        nir_builder exit_b = nir_builder_at(nir_before_block_after_phis(loop_info.after_loop_block));
                        NinpiaWmmaLaneBits exit_lb = wmma_make_lane_bits(&exit_b);
                        nir_def *exit_v8 = loop_info.bottom_tested ? wmma_latch_v8 : &hoisted_phi->def;
                        nir_def *exit_wmma = d_is_f32 ? exit_v8 : ninpia_wmma_vec8_to_c16(&exit_b, exit_v8);
                        nir_def *ed[4] = { nullptr, nullptr, nullptr, nullptr };
                        wmma_unpack_D_16x16(&exit_b, exit_lb, exit_wmma, d_is_f32,
                                            true, (i01 >= 0), (i10 >= 0), (i11 >= 0),
                                            ed[0], ed[1], ed[2], ed[3]);

                        auto rewrite_outside_uses = [&](nir_def *old_def, nir_def *new_def) {
                            if (!old_def || !new_def) return;
                            nir_foreach_use_including_if_safe(src, old_def) {
                                if (!ninpia_src_in_loop(src, loop_info.loop)) {
                                    nir_src_rewrite(src, new_def);
                                }
                            }
                        };

                        for (int qi = 0; qi < 4; ++qi) {
                            const int ci = quad_idx[qi];
                            if (ci < 0) continue;
                            const NinpiaLoopAccMatch &m = qm[qi];
                            if (m.kind == NinpiaLoopAccMatch::Vec2Phi) {
                                rewrite_outside_uses(loop_info.bottom_tested ? m.latch0 : &m.phi0->def, ed[qi]);
                                if (loop_info.bottom_tested && m.final_mma != m.latch0) {
                                    rewrite_outside_uses(m.final_mma, ed[qi]);
                                }
                            } else if (m.kind == NinpiaLoopAccMatch::PairScalarPhi) {
                                nir_def *ex0 = nir_channel(&exit_b, ed[qi], 0);
                                nir_def *ex1 = nir_channel(&exit_b, ed[qi], 1);
                                rewrite_outside_uses(loop_info.bottom_tested ? m.latch0 : &m.phi0->def, ex0);
                                rewrite_outside_uses(loop_info.bottom_tested ? m.latch1 : &m.phi1->def, ex1);
                            } else if (m.kind == NinpiaLoopAccMatch::PackedU32Phi) {
                                nir_def *packed_u32 = nir_pack_32_2x16(&exit_b, ed[qi]);
                                rewrite_outside_uses(loop_info.bottom_tested ? m.latch0 : &m.phi0->def, packed_u32);
                            }
                            /* Inside-loop pack chain now only feeds dead old PHI -> rewrite final_mma to undef
                             * so DCE removes all old header PHIs and inside-loop pack/unpack chains cleanly. */
                            chains[static_cast<size_t>(ci)].cur_val = nir_undef(&b, 2, first_bs);
                        }
                    } else {
                        nir_def *d00 = nullptr, *d01 = nullptr, *d10 = nullptr, *d11 = nullptr;
                        wmma_unpack_D_16x16(&b, lb, wmma_acc, d_is_f32,
                                            true, (i01 >= 0), (i10 >= 0), (i11 >= 0),
                                            d00, d01, d10, d11);
                        chains[static_cast<size_t>(i00)].cur_val = d00;
                        if (i01 >= 0) chains[static_cast<size_t>(i01)].cur_val = d01;
                        if (i10 >= 0) chains[static_cast<size_t>(i10)].cur_val = d10;
                        if (i11 >= 0) chains[static_cast<size_t>(i11)].cur_val = d11;
                    }
                }

                for (const auto &ch : chains) {
                    nir_intrinsic_instr *final_intr = window_mmas[ch.steps.back()].intr;
                    nir_def_rewrite_uses(&final_intr->def, ch.cur_val);
                }
                for (const auto &dp : deferred_post_instrs) {
                    if (dp.first < last_mma_idx) {
                        nir_instr_move(b.cursor, dp.second);
                        b.cursor = nir_after_instr(dp.second);
                    }
                }
                for (size_t mi = window_mmas.size(); mi-- > 0; ) {
                    nir_instr_remove(&window_mmas[mi].intr->instr);
                }

                impl_progress = true;
                any_progress = true;
                i = last_mma_idx + 1u;
            }
        }
        nir_progress(impl_progress, impl, nir_metadata_control_flow);
    }
    if (any_progress) {
        NIR_PASS(_, nir, nir_opt_dce);
    }
    if (ninpia_lower_remaining_cmat_loads(nir)) {
        any_progress = true;
        NIR_PASS(_, nir, nir_opt_dce);
    }
    return any_progress;
}

bool ninpia_ls_vec_enabled() {
    const char *e = getenv("NINPIA_NO_LS_VEC");
    return !(e && e[0] == '1' && e[1] == '\0');
}

bool ninpia_packed_opt_enabled() {
    const char *e = getenv("NINPIA_NO_PACKED_OPT");
    return !(e && e[0] == '1' && e[1] == '\0');
}

bool ninpia_serial_compile_enabled() {
    const char *e = getenv("NINPIA_SERIAL_COMPILE");
    return (e && e[0] == '1' && e[1] == '\0');
}

bool ninpia_m15b_opt_enabled() {
    const char *e = getenv("NINPIA_NO_M15B_OPT");
    return !(e && e[0] == '1' && e[1] == '\0');
}

/* M14B: Empirical-winner wavefront sizing policy on GFX11.0.3 (Phoenix RDNA 3):
 *   - Default (auto): Wave64 for low/medium-VGPR & LDS compute kernels (up to 16 Wave64/SIMD =
 *     1024 threads/SIMD, half LDS/barrier wave-issue overhead), automatically promoting to
 *     Wave32 for HW ray tracing (bvh64_intersect_ray_amd, matching NinpiaMTL rt_wave_size=32),
 *     huge non-LDS megakernels (>=16K NIR instrs), and any non-LDS high-VGPR (>64 VGPR) or
 *     scratch-spilling kernel where Wave32 yields strictly higher occupancy or less scratch
 *     (+ VOPD dual-issue + half branch divergence).
 *   - NINPIA_WAVE_POLICY=w64: force Wave64 (when wg_size >= 64 && !uses_subgroup_ops).
 *   - NINPIA_WAVE_POLICY=w32: force Wave32 for all compute shaders. */
enum class NinpiaWavePolicy : uint32_t {
    Auto   = 0u,
    Wave64 = 1u,
    Wave32 = 2u,
};

NinpiaWavePolicy ninpia_wave_policy() {
    const char *e = getenv("NINPIA_WAVE_POLICY");
    if (!e || e[0] == '\0' || strcmp(e, "auto") == 0) return NinpiaWavePolicy::Auto;
    if (strcmp(e, "w64") == 0 || strcmp(e, "64") == 0) return NinpiaWavePolicy::Wave64;
    if (strcmp(e, "w32") == 0 || strcmp(e, "32") == 0) return NinpiaWavePolicy::Wave32;
    return NinpiaWavePolicy::Auto;
}

static bool nir_has_wave_dependent_ops(nir_shader *nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
                if (is_subgroup_or_quad_intrinsic(op)) return true;
            }
        }
    }
    return false;
}

static uint32_t gfx11_vgpr_waves_per_simd(uint32_t num_vgprs, uint32_t wave_size) {
    const uint32_t gran = (wave_size == 32u) ? 8u : 4u;
    const uint32_t alloc = std::max(gran, ((num_vgprs + gran - 1u) / gran) * gran);
    const uint32_t phys = (wave_size == 32u) ? 1024u : 512u;
    return std::min<uint32_t>(16u, phys / alloc);
}

bool ninpia_force_partial_tg_enabled() {
    const char *e = getenv("NINPIA_FORCE_PARTIAL_TG");
    return (e && e[0] == '1' && e[1] == '\0');
}

/* M13A: Canonicalize LLVM/AIR disjoint-bit address patterns & zero-extended 64-bit
 * pointer offsets so Mesa's nir_opt_load_store_vectorize can match base + const_off:
 *   1) ((x << k1) | c) << k2   -->  (x << (k1 + k2)) +_nuw (c << k2)
 *      when k1>0, k2>0, k1+k2<bit_size, and c < (1 << k1). Bit-exact for all x.
 *   2) (x << k) | c            -->  (x << k) +_nuw c
 *      when k>0, k<bit_size, and 0 < c < (1 << k). Bit-exact for all x.
 *   3) pack_64_2x32_split(lo, 0) --> u2u64(lo)
 *      (re-lowered by nir_lower_int64 immediately after vectorization). */
static bool ninpia_nir_prep_addr_for_vectorize_cb(nir_builder *b, nir_alu_instr *alu, void *) {
    const unsigned bs = alu->def.bit_size;
    if (alu->def.num_components != 1u) return false;

    auto extract_shl_const = [](nir_scalar s, nir_scalar &out_x, uint32_t &out_k) -> bool {
        if (!nir_scalar_is_alu(s) || nir_scalar_alu_op(s) != nir_op_ishl) return false;
        nir_scalar sh = nir_scalar_chase_alu_src(s, 1);
        if (!nir_scalar_is_const(sh)) return false;
        const uint32_t k = static_cast<uint32_t>(nir_scalar_as_uint(sh));
        if (k == 0u || k >= s.def->bit_size) return false;
        out_x = nir_scalar_chase_alu_src(s, 0);
        out_k = k;
        return true;
    };

    if (alu->op == nir_op_pack_64_2x32_split && bs == 64u) {
        nir_scalar hi = nir_get_scalar(alu->src[1].src.ssa, alu->src[1].swizzle[0]);
        if (nir_scalar_is_const(hi) && nir_scalar_as_uint(hi) == 0ull) {
            nir_scalar lo = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]);
            b->cursor = nir_before_instr(&alu->instr);
            nir_def *lo_def = nir_mov_scalar(b, lo);
            nir_def *ext = nir_u2u64(b, lo_def);
            nir_def_rewrite_uses(&alu->def, ext);
            nir_instr_remove(&alu->instr);
            return true;
        }
        return false;
    }

    if (alu->op == nir_op_ishl && (bs == 32u || bs == 64u)) {
        nir_scalar k2_s = nir_get_scalar(alu->src[1].src.ssa, alu->src[1].swizzle[0]);
        if (!nir_scalar_is_const(k2_s)) return false;
        const uint32_t k2 = static_cast<uint32_t>(nir_scalar_as_uint(k2_s));
        if (k2 == 0u || k2 >= bs) return false;

        nir_scalar lhs = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]);
        if (!nir_scalar_is_alu(lhs)) return false;
        const nir_op lop = nir_scalar_alu_op(lhs);
        if (lop != nir_op_ior && lop != nir_op_iadd) return false;
        nir_scalar or0 = nir_scalar_chase_alu_src(lhs, 0);
        nir_scalar or1 = nir_scalar_chase_alu_src(lhs, 1);
        nir_scalar shl_s{}, c_s{};
        if (nir_scalar_is_const(or1)) {
            shl_s = or0; c_s = or1;
        } else if (nir_scalar_is_const(or0)) {
            shl_s = or1; c_s = or0;
        } else {
            return false;
        }
        nir_scalar x_s{};
        uint32_t k1 = 0u;
        if (!extract_shl_const(shl_s, x_s, k1)) return false;
        if (k1 + k2 >= bs) return false;
        const uint64_t c = nir_scalar_as_uint(c_s);
        const uint64_t low_mask = (1ull << k1) - 1ull;
        if (c == 0ull || (c & low_mask) != c) return false;

        b->cursor = nir_before_instr(&alu->instr);
        nir_def *x_def = nir_mov_scalar(b, x_s);
        nir_def *shifted = nir_ishl_imm(b, x_def, k1 + k2);
        nir_def *imm = nir_imm_intN_t(b, static_cast<int64_t>(c << k2), bs);
        nir_def *sum = nir_iadd(b, shifted, imm);
        nir_def_as_alu(sum)->no_unsigned_wrap = true;
        nir_def_rewrite_uses(&alu->def, sum);
        nir_instr_remove(&alu->instr);
        return true;
    }

    if (alu->op == nir_op_ior && (bs == 32u || bs == 64u)) {
        nir_scalar or0 = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]);
        nir_scalar or1 = nir_get_scalar(alu->src[1].src.ssa, alu->src[1].swizzle[0]);
        nir_scalar shl_s{}, c_s{};
        if (nir_scalar_is_const(or1)) {
            shl_s = or0; c_s = or1;
        } else if (nir_scalar_is_const(or0)) {
            shl_s = or1; c_s = or0;
        } else {
            return false;
        }
        nir_scalar x_s{};
        uint32_t k = 0u;
        if (!extract_shl_const(shl_s, x_s, k)) return false;
        const uint64_t c = nir_scalar_as_uint(c_s);
        const uint64_t low_mask = (1ull << k) - 1ull;
        if (c == 0ull || (c & low_mask) != c) return false;

        b->cursor = nir_before_instr(&alu->instr);
        nir_def *lhs_def = nir_mov_scalar(b, shl_s);
        nir_def *imm = nir_imm_intN_t(b, static_cast<int64_t>(c), bs);
        nir_def *sum = nir_iadd(b, lhs_def, imm);
        nir_def_as_alu(sum)->no_unsigned_wrap = true;
        nir_def_rewrite_uses(&alu->def, sum);
        nir_instr_remove(&alu->instr);
        return true;
    }

    return false;
}

static bool ninpia_ssbo_mem_vectorize_callback(unsigned align_mul, unsigned align_offset,
                                            unsigned bit_size, unsigned num_components,
                                            int64_t hole_size, nir_intrinsic_instr *low,
                                            nir_intrinsic_instr *high, void *data) {
    if (!ac_nir_mem_vectorize_callback(align_mul, align_offset, bit_size,
                                       num_components, hole_size, low, high, data)) {
        return false;
    }
    /* NinpiaMetal lowers load_ssbo/load_ubo to 64-bit global loads (not hardware
     * bounds-checked buffer_load), so forbid any widening past the exact loaded span
     * (zero overfetch / zero page-crossing risk) and stick to native GFX11 widths. */
    if (low->intrinsic == nir_intrinsic_load_ssbo ||
        low->intrinsic == nir_intrinsic_load_ubo) {
        const unsigned unaligned_bits = num_components * bit_size;
        const unsigned rounded_bits = nir_round_up_components(num_components) * bit_size;
        if (rounded_bits > unaligned_bits) return false;
        if (ninpia_m15b_opt_enabled()) {
            /* M15B: Allow zero-gap progressive sub-dword merging (u8/u16 up to 128b) so
             * quantized byte arrays (e.g. Q4_0/Q4_K/Q8_0) coalesce cleanly instead of
             * fragmenting into overlapping u8+u16 loads; ninpia_split_non_hw_subdword_loads
             * cleanly splits any non-power-of-2 surviving sub-dword loads right after. */
            if (bit_size < 32u && hole_size > 0) return false;
            if (unaligned_bits > 128u) return false;
        } else {
            if (unaligned_bits == 24u) return false;
            if (unaligned_bits > 32u && (unaligned_bits % 32u) != 0u) return false;
        }
    }
    return true;
}

/* M15B: Split any surviving sub-dword (<32-bit) load_ssbo / load_ubo whose exact byte
 * span is non-power-of-two (3, 5, 6, 10 B) into exact contiguous hardware-width chunks
 * ({8,4,2,1} B) with zero overfetch so ac_nir_lower_mem_access_bit_sizes / ACO never
 * receives unsupported 3-byte or 5-byte unaligned global loads. */
static bool ninpia_split_non_hw_subdword_loads_cb(nir_builder *b, nir_intrinsic_instr *intr, void *) {
    if (intr->intrinsic != nir_intrinsic_load_ssbo &&
        intr->intrinsic != nir_intrinsic_load_ubo) {
        return false;
    }
    const unsigned bs = intr->def.bit_size;
    const unsigned nc = intr->def.num_components;
    if (bs >= 32u || (bs != 8u && bs != 16u)) return false;
    const unsigned elem_bytes = bs / 8u;
    const unsigned total_bytes = nc * elem_bytes;
    if (total_bytes == 1u || total_bytes == 2u || total_bytes == 4u ||
        total_bytes == 8u || total_bytes == 16u) {
        return false;
    }

    b->cursor = nir_before_instr(&intr->instr);
    nir_def *base_off = intr->src[1].ssa;
    const unsigned amul = nir_intrinsic_align_mul(intr);
    const unsigned aoff = nir_intrinsic_align_offset(intr);
    nir_def *elems[NIR_MAX_VEC_COMPONENTS]{};
    unsigned out_idx = 0u;
    unsigned rem_bytes = total_bytes;
    unsigned byte_off = 0u;

    while (rem_bytes > 0u) {
        unsigned chunk_bytes = 1u;
        if (rem_bytes >= 8u && (8u % elem_bytes) == 0u) chunk_bytes = 8u;
        else if (rem_bytes >= 4u && (4u % elem_bytes) == 0u) chunk_bytes = 4u;
        else if (rem_bytes >= 2u && (2u % elem_bytes) == 0u) chunk_bytes = 2u;
        else chunk_bytes = elem_bytes;

        const unsigned chunk_elems = chunk_bytes / elem_bytes;
        nir_def *chunk_off = (byte_off == 0u)
            ? base_off
            : nir_iadd_imm(b, base_off, byte_off);
        nir_intrinsic_instr *chunk = nir_intrinsic_instr_create(b->shader, intr->intrinsic);
        chunk->num_components = static_cast<uint8_t>(chunk_elems);
        chunk->src[0] = nir_src_for_ssa(intr->src[0].ssa);
        chunk->src[1] = nir_src_for_ssa(chunk_off);
        nir_intrinsic_copy_const_indices(chunk, intr);
        if (amul > 0u) {
            nir_intrinsic_set_align(chunk, amul, (aoff + byte_off) % amul);
        }
        nir_def_init(&chunk->instr, &chunk->def, chunk_elems, bs);
        nir_builder_instr_insert(b, &chunk->instr);

        for (unsigned c = 0u; c < chunk_elems; ++c) {
            elems[out_idx++] = (chunk_elems == 1u)
                ? &chunk->def
                : nir_channel(b, &chunk->def, c);
        }
        byte_off += chunk_bytes;
        rem_bytes -= chunk_bytes;
    }

    nir_def *merged = nir_vec(b, elems, nc);
    nir_def_rewrite_uses(&intr->def, merged);
    nir_instr_remove(&intr->instr);
    return true;
}

/* M14B: Match Mesa 26.2 radv_pipeline.c:294-320 early SSBO/UBO vectorization BEFORE
 * lowering 32-bit SSBO offsets into 64-bit base + u2u64(off32) global addresses, so
 * non-power-of-two struct strides (e.g. Face=56B, Material=20B, Triangle=160B) merge
 * cleanly into 64/96/128-bit VMEM transactions with zero past-end overfetch. */
void ninpia_nir_run_gfx11_early_ssbo_vec(nir_shader *nir) {
    if (!ninpia_ls_vec_enabled()) return;
    if (nir_shader_alu_pass(nir, ninpia_nir_prep_addr_for_vectorize_cb,
                            nir_metadata_control_flow, nullptr)) {
        NIR_PASS(_, nir, nir_opt_copy_prop);
        NIR_PASS(_, nir, nir_opt_dce);
    }
    struct ac_nir_config ac_cfg = { GFX11, /*uses_aco=*/true };
    nir_load_store_vectorize_options vec_opts{};
    vec_opts.modes = static_cast<nir_variable_mode>(nir_var_mem_ssbo | nir_var_mem_ubo);
    vec_opts.callback = ninpia_ssbo_mem_vectorize_callback;
    vec_opts.cb_data = &ac_cfg;
    vec_opts.robust_modes = static_cast<nir_variable_mode>(0);
    vec_opts.bounds_checked_modes = static_cast<nir_variable_mode>(0);
    vec_opts.has_shared2_amd = false;
    bool progress = false;
    NIR_PASS(progress, nir, nir_opt_load_store_vectorize, &vec_opts);
    if (progress) {
        if (ninpia_m15b_opt_enabled()) {
            nir_shader_intrinsics_pass(nir, ninpia_split_non_hw_subdword_loads_cb,
                                       nir_metadata_control_flow, nullptr);
        }
        NIR_PASS(_, nir, nir_opt_copy_prop);
        NIR_PASS(_, nir, nir_opt_shrink_stores, /*shrink_image_store=*/false);
    }
}

void ninpia_nir_run_gfx11_late_mem_opts(nir_shader *nir) {
    /* M13A: Match Mesa 26.2 radv_pipeline.c:525-568 late GFX11 memory optimization sequence:
     * 1) Pre-vectorize cleanup + shrink_stores/shrink_vectors + LLVM disjoint-bit address
     *    canonicalization so adjacent loads/stores expose canonical base + offset trees.
     * 2) Flag uniform constant loads for SMEM BEFORE ac_nir_lower_mem_access_bit_sizes
     *    so 8/16-bit and misaligned SMEM loads widen to 4B-aligned s_load_dword + shifts.
     * 3) nir_opt_load_store_vectorize with ac_nir_mem_vectorize_callback + has_shared2_amd:
     *    combines adjacent global VMEM (<=128b), SMEM (<=512b), and LDS (<=64b + RDNA 3
     *    ds_load_2addr_b32/b64 & ds_store_2addr_b32/b64) with strict alignment & 4K page
     *    boundary safety checks.
     * 4) Re-lower bit sizes + fold global offsets + lower 64-bit address ops.
     * 5) GFX11+ divergent branch flip for VMEM/LDS->VALU WaW elimination & nir_opt_uub.
     * 6) Late algebraic + bit-size + scalarize + pack lowering + DCE for clean ACO input. */
    const bool do_vec = ninpia_ls_vec_enabled();
    const bool do_packed = ninpia_packed_opt_enabled();
    const uint64_t late_init_instrs = count_nir_instrs(nir);
    const bool late_huge = (late_init_instrs >= 49152ull);
    if (ninpia_profile_compile_enabled()) {
        fprintf(stderr, "  [phx-prof] >>> late_mem_opts start instrs=%llu\n",
                static_cast<unsigned long long>(late_init_instrs));
    }
    bool pre_changed = false;
    if (do_packed) {
        /* M13B: Hoist loop-invariant SMEM descriptor loads & uniform math out of loops
         * and fold tiny divergent if/else into branchless bcsel (matching radv_pipeline.c:389
         * and radv_shader.c:259-275). */
        NINPIA_PROF_PASS("late:licm", NIR_PASS(pre_changed, nir, nir_opt_licm, nullptr));
        nir_opt_peephole_select_options peep_opts{};
        peep_opts.limit = 8u;
        peep_opts.indirect_load_ok = true;
        peep_opts.expensive_alu_ok = true;
        peep_opts.discard_ok = true;
        NINPIA_PROF_PASS("late:peephole_select", NIR_PASS(pre_changed, nir, nir_opt_peephole_select, &peep_opts));
        NINPIA_PROF_PASS("late:fp_math_ctrl", NIR_PASS(pre_changed, nir, nir_opt_fp_math_ctrl));
    }
    if (do_vec) {
        if (!late_huge || pre_changed) {
            NINPIA_PROF_PASS("late:pre_dce", NIR_PASS(_, nir, nir_opt_dce));
            NINPIA_PROF_PASS("late:pre_copy_prop", NIR_PASS(_, nir, nir_opt_copy_prop));
            NINPIA_PROF_PASS("late:pre_const_fold", NIR_PASS(_, nir, nir_opt_constant_folding));
            NINPIA_PROF_PASS("late:pre_cse", NIR_PASS(_, nir, nir_opt_cse));
            NINPIA_PROF_PASS("late:pre_opt_if", NIR_PASS(_, nir, nir_opt_if, nir_opt_if_optimize_phi_true_false));
        }
        NINPIA_PROF_PASS("late:shrink_stores", NIR_PASS(_, nir, nir_opt_shrink_stores, /*shrink_image_store=*/false));
        NINPIA_PROF_PASS("late:shrink_vectors", NIR_PASS(_, nir, nir_opt_shrink_vectors, /*shrink_start=*/true));
        if (nir_shader_alu_pass(nir, ninpia_nir_prep_addr_for_vectorize_cb,
                                nir_metadata_control_flow, nullptr)) {
            NINPIA_PROF_PASS("late:addr_copy_prop", NIR_PASS(_, nir, nir_opt_copy_prop));
            if (!late_huge) {
                NINPIA_PROF_PASS("late:addr_cse", NIR_PASS(_, nir, nir_opt_cse));
            }
            NINPIA_PROF_PASS("late:addr_dce", NIR_PASS(_, nir, nir_opt_dce));
        }
    }

    NINPIA_PROF_PASS("late:div_analysis_1", nir_divergence_analysis(nir));
    NINPIA_PROF_PASS("late:flag_smem", NIR_PASS(_, nir, ac_nir_flag_smem_for_loads, GFX11, /*use_llvm=*/false));
    NINPIA_PROF_PASS("late:lower_mem_bits_1", NIR_PASS(_, nir, ac_nir_lower_mem_access_bit_sizes, GFX11, /*use_llvm=*/false));

    if (do_vec) {
        struct ac_nir_config ac_cfg = { GFX11, /*uses_aco=*/true };
        nir_load_store_vectorize_options late_vec_opts{};
        late_vec_opts.modes = static_cast<nir_variable_mode>(
            nir_var_mem_global | nir_var_mem_shared);
        late_vec_opts.callback = ac_nir_mem_vectorize_callback;
        late_vec_opts.cb_data = &ac_cfg;
        late_vec_opts.robust_modes = static_cast<nir_variable_mode>(0);
        late_vec_opts.bounds_checked_modes = nir_var_mem_shared;
        late_vec_opts.has_shared2_amd = true;
        bool vectorized = false;
        NINPIA_PROF_PASS("late:load_store_vectorize", NIR_PASS(vectorized, nir, nir_opt_load_store_vectorize, &late_vec_opts));
        if (vectorized) {
            NINPIA_PROF_PASS("late:lower_mem_bits_2", NIR_PASS(_, nir, ac_nir_lower_mem_access_bit_sizes, GFX11, /*use_llvm=*/false));
        }
    }

    NINPIA_PROF_PASS("late:lower_global_access", NIR_PASS(_, nir, ac_nir_lower_global_access));
    NINPIA_PROF_PASS("late:lower_int64", NIR_PASS(_, nir, nir_lower_int64));

    if (do_vec) {
        NINPIA_PROF_PASS("late:div_analysis_2", nir_divergence_analysis(nir));
        bool opt_intrinsics = false;
        NINPIA_PROF_PASS("late:flip_if_mem_loads", NIR_PASS(opt_intrinsics, nir, ac_nir_opt_flip_if_for_mem_loads));
        if (opt_intrinsics) {
            NINPIA_PROF_PASS("late:opt_intrinsics", NIR_PASS(_, nir, nir_opt_intrinsics));
        }
        nir_opt_uub_options uub_opts{};
        NINPIA_PROF_PASS("late:opt_uub", NIR_PASS(_, nir, nir_opt_uub, &uub_opts));
    }

    if (do_packed) {
        enum amd_gfx_level gfx_level = GFX11;
        nir_opt_offsets_options offset_opts{};
        offset_opts.uniform_max = 0u;
        offset_opts.buffer_max = ~0u;
        offset_opts.shared_max = UINT16_MAX;
        offset_opts.shared_atomic_max = UINT16_MAX;
        offset_opts.allow_offset_wrap_cb = ac_nir_allow_offset_wrap_cb;
        offset_opts.cb_data = &gfx_level;
        NINPIA_PROF_PASS("late:opt_offsets", NIR_PASS(_, nir, nir_opt_offsets, &offset_opts));
        if (nir->info.stage != MESA_SHADER_VERTEX && nir->info.stage != MESA_SHADER_GEOMETRY) {
            NINPIA_PROF_PASS("late:reassociate_for_fma", NIR_PASS(_, nir, nir_opt_reassociate_for_fma));
        }
    }

    for (int late_iter = 0; late_iter < 4; ++late_iter) {
        bool late_prog = false;
        NINPIA_PROF_PASS("late:opt_algebraic_late", NIR_PASS(late_prog, nir, nir_opt_algebraic_late));
        if (!late_prog) break;
        NINPIA_PROF_PASS("late:const_fold_iter", NIR_PASS(_, nir, nir_opt_constant_folding));
        NINPIA_PROF_PASS("late:copy_prop_iter", NIR_PASS(_, nir, nir_opt_copy_prop));
        NINPIA_PROF_PASS("late:dce_iter", NIR_PASS(_, nir, nir_opt_dce));
    }
    if (ac_nir_might_lower_bit_size(nir)) {
        nir_divergence_analysis(nir);
        enum amd_gfx_level gfx_level = GFX11;
        NINPIA_PROF_PASS("late:lower_bit_size", NIR_PASS(_, nir, nir_lower_bit_size, ac_nir_lower_bit_size_callback, &gfx_level));
    }
    NINPIA_PROF_PASS("late:alu_to_scalar", NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr));
    NINPIA_PROF_PASS("late:phis_to_scalar", NIR_PASS(_, nir, nir_lower_phis_to_scalar, ac_nir_lower_phis_to_scalar_cb, nullptr));
    NINPIA_PROF_PASS("late:lower_pack", NIR_PASS(_, nir, nir_lower_pack));
    NINPIA_PROF_PASS("late:const_fold", NIR_PASS(_, nir, nir_opt_constant_folding));
    NINPIA_PROF_PASS("late:load_const_scalar", NIR_PASS(_, nir, nir_lower_load_const_to_scalar));
    NINPIA_PROF_PASS("late:copy_prop", NIR_PASS(_, nir, nir_opt_copy_prop));
    NINPIA_PROF_PASS("late:dce", NIR_PASS(_, nir, nir_opt_dce));
}

void ninpia_nir_run_gfx11_post_args_opts(nir_shader *nir) {
    /* M13B: Match Mesa 26.2 radv_pipeline.c:568-640 final GFX11 pre-ACO passes:
     * 1) Split fp64<->fp16 casts + re-lower any newly exposed 8/16-bit ALU bit sizes.
     * 2) nir_opt_16bit_tex_image: shrink 16-bit tex/image dests, image stores, and
     *    a16/g16 coords/derivs directly into GFX11 D16/A16 hardware formats.
     * 3) nir_opt_vectorize(ac_nir_opt_vectorize_cb) + nir_lower_alu_width: pack pairs of
     *    16-bit FP16/I16/U16 ALU ops into RDNA 3 dual-rate VOP3P packed instructions
     *    (v_pk_fma_f16, v_pk_add_f16, v_pk_mul_f16, v_pk_add_u16, etc.).
     * 4) nir_opt_sink + nir_opt_move (+ final nir_move_comparisons): shorten VGPR/SGPR
     *    live ranges and keep comparisons adjacent to consumers to prevent SCC spills. */
    if (!ninpia_packed_opt_enabled()) {
        return;
    }
    if (ninpia_profile_compile_enabled()) {
        fprintf(stderr, "  [phx-prof] >>> post_args_opts start instrs=%llu\n",
                static_cast<unsigned long long>(count_nir_instrs(nir)));
    }

    enum amd_gfx_level gfx_level = GFX11;
    NINPIA_PROF_PASS("post:lower_fp16_casts", NIR_PASS(_, nir, nir_lower_fp16_casts, nir_lower_fp16_split_fp64));
    if (ac_nir_might_lower_bit_size(nir)) {
        nir_divergence_analysis(nir);
        NINPIA_PROF_PASS("post:lower_bit_size", NIR_PASS(_, nir, nir_lower_bit_size, ac_nir_lower_bit_size_callback, &gfx_level));
    }

    struct nir_opt_tex_srcs_options opt_srcs_options[2] = {
        {
            .sampler_dims = ~static_cast<unsigned>(
                BITFIELD_BIT(GLSL_SAMPLER_DIM_CUBE) | BITFIELD_BIT(GLSL_SAMPLER_DIM_BUF)),
            .src_types = (1u << nir_tex_src_coord) | (1u << nir_tex_src_lod) |
                         (1u << nir_tex_src_bias) | (1u << nir_tex_src_min_lod) |
                         (1u << nir_tex_src_ms_index),
        },
        {
            .sampler_dims = ~static_cast<unsigned>(BITFIELD_BIT(GLSL_SAMPLER_DIM_CUBE)),
            .src_types = (1u << nir_tex_src_ddx) | (1u << nir_tex_src_ddy),
        },
    };
    struct nir_opt_16bit_tex_image_options opt_16bit_options = {
        .rounding_mode = nir_rounding_mode_undef,
        .opt_tex_dest_types = static_cast<nir_alu_type>(
            nir_type_float | nir_type_int | nir_type_uint),
        .opt_image_dest_types = static_cast<nir_alu_type>(
            nir_type_float | nir_type_int | nir_type_uint),
        .integer_dest_saturates = true,
        .opt_image_store_data = true,
        .opt_image_srcs = true,
        .opt_srcs_options_count = 2u,
        .opt_srcs_options = opt_srcs_options,
    };
    bool run_copy_prop = false;
    NINPIA_PROF_PASS("post:opt_16bit_tex_image", NIR_PASS(run_copy_prop, nir, nir_opt_16bit_tex_image, &opt_16bit_options));
    if (run_copy_prop) {
        NINPIA_PROF_PASS("post:16b_copy_prop", NIR_PASS(_, nir, nir_opt_copy_prop));
        NINPIA_PROF_PASS("post:16b_dce", NIR_PASS(_, nir, nir_opt_dce));
    }

    NINPIA_PROF_PASS("post:opt_vectorize", NIR_PASS(_, nir, nir_opt_vectorize, ac_nir_opt_vectorize_cb, &gfx_level));
    NINPIA_PROF_PASS("post:lower_alu_width", NIR_PASS(_, nir, nir_lower_alu_width, ac_nir_opt_vectorize_cb, &gfx_level));

    NINPIA_PROF_PASS("post:load_const_scalar", NIR_PASS(_, nir, nir_lower_load_const_to_scalar));
    NINPIA_PROF_PASS("post:copy_prop", NIR_PASS(_, nir, nir_opt_copy_prop));
    NINPIA_PROF_PASS("post:dce", NIR_PASS(_, nir, nir_opt_dce));

    const nir_move_options sink_opts = static_cast<nir_move_options>(
        nir_move_const_undef | nir_move_copies | nir_dont_move_byte_word_vecs |
        nir_move_comparisons | nir_move_load_ubo | nir_move_load_ssbo | nir_move_alu);
    NINPIA_PROF_PASS("post:opt_sink", NIR_PASS(_, nir, nir_opt_sink, sink_opts));

    const nir_move_options move_opts = static_cast<nir_move_options>(
        nir_move_const_undef | nir_move_load_ubo | nir_move_load_input |
        nir_move_load_frag_coord | nir_move_comparisons | nir_move_copies |
        nir_dont_move_byte_word_vecs | nir_move_alu);
    NINPIA_PROF_PASS("post:opt_move", NIR_PASS(_, nir, nir_opt_move, move_opts));
    NINPIA_PROF_PASS("post:opt_move_cmp", NIR_PASS(_, nir, nir_opt_move, nir_move_comparisons));
}

pthread_mutex_t gPhxMesaCompilerMutex = PTHREAD_MUTEX_INITIALIZER;

namespace {

/* RAM- and core-aware concurrency limiter for parallel NIR/ACO compilation:
 *  - Normal shaders (<512 KiB AIR bitcode): up to physical CPU cores (e.g. 8 on 7840HS),
 *    preventing 16-thread SMT L3 cache thrashing.
 *  - Megakernels (>=512 KiB AIR bitcode, e.g. Blender Cycles shade_surface_* peaking at
 *    ~700 MiB RAM each): capped to 5 concurrent on <=16 GiB RAM (up to physical cores on
 *    >=24 GiB RAM) so 16-thread callers never exhaust 16 GiB unified memory or trigger swap.
 *  - Honors NINPIA_COMPILE_THREADS=N override and dynamic NINPIA_SERIAL_COMPILE=1 A/B toggle. */
struct NinpiaCompileGate {
    std::mutex mu;
    std::condition_variable cv;
    int active_all = 0;
    int active_huge = 0;
    int max_all = 8;
    int max_huge = 5;

    NinpiaCompileGate() {
        int phys_cpu = 4;
        size_t sz = sizeof(phys_cpu);
        if (sysctlbyname("hw.physicalcpu", &phys_cpu, &sz, nullptr, 0) != 0 || phys_cpu < 1) {
            phys_cpu = 4;
        }
        uint64_t mem_bytes = 16ull * 1024ull * 1024ull * 1024ull;
        sz = sizeof(mem_bytes);
        (void)sysctlbyname("hw.memsize", &mem_bytes, &sz, nullptr, 0);
        const uint64_t mem_gib = mem_bytes / (1024ull * 1024ull * 1024ull);

        max_all = std::max(1, std::min(phys_cpu, 16));
        if (const char *env = getenv("NINPIA_COMPILE_THREADS")) {
            const int v = atoi(env);
            if (v >= 1 && v <= 32) {
                max_all = v;
            }
        }
        const int ram_huge_cap = (mem_gib >= 24ull) ? max_all : std::min(max_all, 5);
        max_huge = std::max(1, ram_huge_cap);
    }

    void acquire(bool huge_bc) {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&]() {
            return active_all < max_all && (!huge_bc || active_huge < max_huge);
        });
        ++active_all;
        if (huge_bc) ++active_huge;
    }

    void release(bool huge_bc) {
        {
            std::lock_guard<std::mutex> lk(mu);
            --active_all;
            if (huge_bc) --active_huge;
        }
        cv.notify_all();
    }
};

NinpiaCompileGate &ninpia_compile_gate() {
    static NinpiaCompileGate *g = new NinpiaCompileGate(); /* intentional immortal singleton */
    return *g;
}

} // namespace

void ninpia_compile_slot_acquire(bool huge_bc) {
    ninpia_compile_gate().acquire(huge_bc);
}

void ninpia_compile_slot_release(bool huge_bc) {
    ninpia_compile_gate().release(huge_bc);
}

namespace {
/* M14A: Multi-core parallel shader compilation by default.
 * Mesa 26.2 glsl_type_singleton_{init_or_ref,decref} and type-cache lookups are internally
 * locked by glsl_type_cache_mutex; nir_debug_once() and aco::init() use call_once; ACO uses
 * thread_local instruction_buffer; ralloc heaps are per-nir_shader.
 * Set NINPIA_SERIAL_COMPILE=1 to restore legacy global mutex serialization for A/B testing. */
struct MesaCompilerLockGuard {
    bool locked = false;
    bool gated = false;
    bool huge_bc = false;
    explicit MesaCompilerLockGuard(bool is_huge_bc = false) : huge_bc(is_huge_bc) {
        if (ninpia_serial_compile_enabled()) {
            pthread_mutex_lock(&gPhxMesaCompilerMutex);
            locked = true;
        } else {
            ninpia_compile_slot_acquire(huge_bc);
            gated = true;
        }
    }
    ~MesaCompilerLockGuard() {
        if (gated) {
            ninpia_compile_slot_release(huge_bc);
        }
        if (locked) {
            pthread_mutex_unlock(&gPhxMesaCompilerMutex);
        }
    }
    MesaCompilerLockGuard(const MesaCompilerLockGuard &) = delete;
    MesaCompilerLockGuard &operator=(const MesaCompilerLockGuard &) = delete;
};
} // namespace

extern "C" ninpia_compiler_t *ninpia_compiler_create(const char *cache_dir) {
    NinpiaCompilerImpl *impl = nullptr;
    try {
        impl = new (std::nothrow) NinpiaCompilerImpl();
        if (!impl) return nullptr;
        impl->comp_info = make_gfx1103_compiler_info();
        if (cache_dir && cache_dir[0] != '\0') {
            impl->cache_dir = cache_dir;
            impl->has_cache = true;
        }
        glsl_type_singleton_init_or_ref();
        return reinterpret_cast<ninpia_compiler_t *>(impl);
    } catch (...) {
        delete impl;
        return nullptr;
    }
}

extern "C" void ninpia_compiler_destroy(ninpia_compiler_t *c) {
    if (!c) return;
    auto *impl = reinterpret_cast<NinpiaCompilerImpl *>(c);
    delete impl;
    glsl_type_singleton_decref();
}

extern "C" void ninpia_compiled_shader_free(ninpia_compiled_shader_t *s) {
    if (!s) return;
    free(s->code);
    free(s->disasm);
    free(s->nir_text);
    memset(s, 0, sizeof(*s));
}

static int compile_metallib_compute_impl(ninpia_compiler_t *c,
                                         const uint8_t *mtlb,
                                         size_t mtlb_size,
                                         const char *func_name,
                                         const ninpia_compile_opts_t *opts,
                                         const uint8_t *const *extra_mtlbs,
                                         const size_t *extra_mtlb_lens,
                                         uint32_t num_extra_mtlbs,
                                         ninpia_compiled_shader_t *out,
                                         nm::air::AirStage want_stage = nm::air::AirStage::Compute) {
    if (!c || !mtlb || mtlb_size == 0u || !func_name || func_name[0] == '\0') {
        set_err(out, "invalid argument to ninpia_compile_metallib_compute");
        return EINVAL;
    }
    if (num_extra_mtlbs > 0u && (!extra_mtlbs || !extra_mtlb_lens)) {
        set_err(out, "invalid extra_mtlbs arguments");
        return EINVAL;
    }
    if (num_extra_mtlbs > 64u) {
        set_err(out, "too many extra metallibs (%u > 64)", num_extra_mtlbs);
        return EINVAL;
    }

    auto *impl = reinterpret_cast<NinpiaCompilerImpl *>(c);
    ninpia_compile_opts_t eff_opts{};
    if (opts) {
        eff_opts = *opts;
    } else {
        eff_opts.allow_fp16 = true;
    }

    /* 1. Parse MTLB archive. */
    nm::air::MtlbArchive archive;
    std::string parse_err;
    if (!nm::air::parse_mtlb(mtlb, mtlb_size, /*verify_sha256=*/false, archive, parse_err)) {
        set_err(out, "parse_mtlb failed: %s", parse_err.c_str());
        return EINVAL;
    }

    const nm::air::MtlbFunctionEntry *mfn = find_mtlb_function(archive, func_name);
    if (!mfn || !mfn->has_bitcode || !mfn->bitcode_ptr || mfn->bitcode_size == 0u) {
        set_err(out, "compute function not found in metallib: %s", func_name);
        return ENOENT;
    }

    /* 2. Compute canonical SHA-256 disk cache key & probe .phxaco cache. */
    uint8_t func_sha[32];
    sha256_bytes(mfn->bitcode_ptr, mfn->bitcode_size, func_sha);

    if (num_extra_mtlbs > 0u) {
        CC_SHA256_CTX ectx;
        CC_SHA256_Init(&ectx);
        CC_SHA256_Update(&ectx, func_sha, 32u);
        uint32_t valid_extra = 0u;
        for (uint32_t i = 0u; i < num_extra_mtlbs; ++i) {
            if (!extra_mtlbs[i] || extra_mtlb_lens[i] == 0u) continue;
            uint8_t msha[32];
            sha256_bytes(extra_mtlbs[i], extra_mtlb_lens[i], msha);
            CC_SHA256_Update(&ectx, msha, 32u);
            ++valid_extra;
        }
        if (valid_extra > 0u) {
            CC_SHA256_Update(&ectx, &valid_extra, sizeof(valid_extra));
            CC_SHA256_Final(func_sha, &ectx);
        }
    }

    if (eff_opts.linked_funcs != nullptr && eff_opts.num_linked_funcs > 0u) {
        if (eff_opts.num_linked_funcs > 256u) {
            set_err(out, "too many linked functions (%zu > 256)", eff_opts.num_linked_funcs);
            return EINVAL;
        }
        std::vector<size_t> order;
        order.reserve(eff_opts.num_linked_funcs);
        for (size_t i = 0u; i < eff_opts.num_linked_funcs; ++i) {
            const auto &lf = eff_opts.linked_funcs[i];
            if (!lf.link_name || lf.link_name[0] == '\0' ||
                !lf.entry_name || lf.entry_name[0] == '\0' ||
                !lf.mtlb || lf.mtlb_size == 0u) {
                continue;
            }
            order.push_back(i);
        }
        if (!order.empty()) {
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                const auto &la = eff_opts.linked_funcs[a];
                const auto &lb = eff_opts.linked_funcs[b];
                const int cmp = strcmp(la.link_name, lb.link_name);
                if (cmp != 0) return cmp < 0;
                return strcmp(la.entry_name, lb.entry_name) < 0;
            });
            CC_SHA256_CTX hctx;
            CC_SHA256_Init(&hctx);
            CC_SHA256_Update(&hctx, func_sha, 32u);
            const uint32_t n_linked = static_cast<uint32_t>(order.size());
            CC_SHA256_Update(&hctx, &n_linked, sizeof(n_linked));
            for (size_t idx : order) {
                const auto &lf = eff_opts.linked_funcs[idx];
                const uint32_t l_len = static_cast<uint32_t>(strlen(lf.link_name));
                const uint32_t e_len = static_cast<uint32_t>(strlen(lf.entry_name));
                CC_SHA256_Update(&hctx, &l_len, sizeof(l_len));
                CC_SHA256_Update(&hctx, lf.link_name, l_len);
                CC_SHA256_Update(&hctx, &e_len, sizeof(e_len));
                CC_SHA256_Update(&hctx, lf.entry_name, e_len);
                uint8_t msha[32];
                if (lf.mtlb_sha256 != nullptr) {
                    memcpy(msha, lf.mtlb_sha256, 32u);
                } else {
                    size_t slice_off = 0u, slice_size = 0u;
                    std::string slice_err;
                    if (nm::air::locate_mtlb_slice(lf.mtlb, lf.mtlb_size, slice_off, slice_size, slice_err)) {
                        sha256_bytes(lf.mtlb + slice_off, slice_size, msha);
                    } else {
                        sha256_bytes(lf.mtlb, lf.mtlb_size, msha);
                    }
                }
                CC_SHA256_Update(&hctx, msha, 32u);
                const uint32_t n_fc = static_cast<uint32_t>(lf.num_func_consts);
                CC_SHA256_Update(&hctx, &n_fc, sizeof(n_fc));
                if (lf.func_consts && lf.num_func_consts > 0u) {
                    std::vector<size_t> fc_order(lf.num_func_consts);
                    for (size_t fi = 0u; fi < lf.num_func_consts; ++fi) fc_order[fi] = fi;
                    std::sort(fc_order.begin(), fc_order.end(), [&](size_t fa, size_t fb) {
                        return lf.func_consts[fa].index < lf.func_consts[fb].index;
                    });
                    for (size_t fi : fc_order) {
                        const auto &fc = lf.func_consts[fi];
                        CC_SHA256_Update(&hctx, &fc.index, sizeof(fc.index));
                        CC_SHA256_Update(&hctx, &fc.size, sizeof(fc.size));
                        if (fc.size > 0u && fc.data) {
                            CC_SHA256_Update(&hctx, fc.data, static_cast<CC_LONG>(fc.size));
                        }
                    }
                }
            }
            CC_SHA256_Final(func_sha, &hctx);
        }
    }
    /* v73: Fold compute MTLStageInputOutputDescriptor into cache hash when present. */
    if (eff_opts.stage_in_desc && eff_opts.stage_in_desc->num_attrs > 0u) {
        const auto &sid = *eff_opts.stage_in_desc;
        const uint32_t na = std::min<uint32_t>(sid.num_attrs, NINPIA_MAX_STAGE_IN_ATTRS);
        std::vector<uint32_t> order(na);
        for (uint32_t i = 0u; i < na; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return sid.attrs[a].location < sid.attrs[b].location;
        });
        CC_SHA256_CTX hctx;
        CC_SHA256_Init(&hctx);
        CC_SHA256_Update(&hctx, func_sha, 32u);
        const uint32_t tag = 0x5354494Eu; /* 'STIN' */
        CC_SHA256_Update(&hctx, &tag, sizeof(tag));
        CC_SHA256_Update(&hctx, &na, sizeof(na));
        CC_SHA256_Update(&hctx, &sid.index_type, sizeof(sid.index_type));
        CC_SHA256_Update(&hctx, &sid.index_buffer_index, sizeof(sid.index_buffer_index));
        for (uint32_t idx : order) {
            CC_SHA256_Update(&hctx, &sid.attrs[idx], sizeof(ninpia_stage_in_attr_t));
        }
        CC_SHA256_Final(func_sha, &hctx);
    }

    const bool eff_partial_tg =
        eff_opts.partial_tg ||
        (want_stage == nm::air::AirStage::Object) ||
        ninpia_force_partial_tg_enabled();
    const NinpiaWavePolicy wave_pol = ninpia_wave_policy();

    uint32_t cache_flags = 0u;
    if (eff_opts.allow_fp16)     cache_flags |= kCacheFlagAllowFp16;
    if (eff_opts.capture_disasm) cache_flags |= kCacheFlagCaptureDisasm;
    if (eff_opts.capture_nir)    cache_flags |= kCacheFlagCaptureNir;
    if (want_stage == nm::air::AirStage::Object) cache_flags |= kCacheFlagIsObject;
    {
        const char *no_wmma_env = getenv("NINPIA_NO_WMMA");
        if (no_wmma_env && no_wmma_env[0] == '1') cache_flags |= kCacheFlagNoWmma;
        if (!ninpia_ls_vec_enabled()) cache_flags |= kCacheFlagNoLsVec;
        if (!ninpia_packed_opt_enabled()) cache_flags |= kCacheFlagNoPackedOpt;
        if (eff_partial_tg) cache_flags |= kCacheFlagPartialTg;
        if (wave_pol == NinpiaWavePolicy::Wave64) cache_flags |= kCacheFlagWave64Pol;
        if (wave_pol == NinpiaWavePolicy::Wave32) cache_flags |= kCacheFlagWave32Pol;
        if (!ninpia_m15b_opt_enabled()) cache_flags |= kCacheFlagNoM15BOpt;
    }

    ninpia_cache_key_desc_t key_desc{};
    key_desc.compiler_rev     = kCompilerRev;
    key_desc.chip_id          = NINPIA_COMPILER_CHIP_GFX1103;
    key_desc.compile_flags    = cache_flags;
    key_desc.workgroup_size[0] = eff_opts.workgroup_size[0];
    key_desc.workgroup_size[1] = eff_opts.workgroup_size[1];
    key_desc.workgroup_size[2] = eff_opts.workgroup_size[2];
    key_desc.func_consts      = eff_opts.func_consts;
    key_desc.num_func_consts  = eff_opts.num_func_consts;
    key_desc.func_sha256      = func_sha;
    key_desc.func_name        = mfn->name.c_str();

    uint8_t key_digest[32];
    char key_hex[NINPIA_SHADER_CACHE_HEX_LEN + 1];
    int rc = ninpia_shader_cache_compute_key(&key_desc, key_digest, key_hex);
    if (rc != 0) {
        set_err(out, "cache key computation failed: %d", rc);
        return rc;
    }

    const bool stage_cacheable = (want_stage == nm::air::AirStage::Compute ||
                                  want_stage == nm::air::AirStage::Object);
    auto record_into_archive = [&](const ninpia_compiled_shader_t *sh) {
        if (!eff_opts.archive_store || !stage_cacheable) return;
        uint8_t *blob = nullptr;
        size_t blob_len = 0u;
        if (ninpia_shader_cache_serialize_compute(NINPIA_COMPILER_CHIP_GFX1103,
                                               cache_flags, sh,
                                               &blob, &blob_len) == 0 &&
            blob && blob_len > 0u) {
            eff_opts.archive_store(eff_opts.archive_store_ctx, key_hex, blob, blob_len);
        }
        free(blob);
    };

    /* 2a. Lock-free parallel MTLBinaryArchive lookup (before Mesa compiler mutex). */
    if (stage_cacheable && eff_opts.archive_lookup) {
        uint8_t *blob = nullptr;
        size_t blob_len = 0u;
        if (eff_opts.archive_lookup(eff_opts.archive_lookup_ctx, key_hex, &blob, &blob_len) &&
            blob && blob_len > 0u) {
            const int drc = ninpia_shader_cache_deserialize_compute(blob, blob_len,
                                                                 NINPIA_COMPILER_CHIP_GFX1103, out);
            free(blob);
            if (drc == 0) {
                ninpia_shader_populate_tex_masks(out);
                record_into_archive(out);
                return 0; /* BinaryArchive hit! */
            }
            ninpia_compiled_shader_free(out);
        } else {
            free(blob);
        }
    }
    if (eff_opts.fail_on_archive_miss) {
        set_err(out, "shader '%s' not found in binary archives", func_name);
        return ENOENT;
    }

    /* 2b. Lock-free parallel .phxaco disk cache lookup (Compute + Object). */
    const bool use_disk_cache = (impl->has_cache && !eff_opts.bypass_cache && stage_cacheable);
    if (use_disk_cache) {
        rc = ninpia_shader_cache_load(impl->cache_dir.c_str(), key_hex,
                                   NINPIA_COMPILER_CHIP_GFX1103, out);
        if (rc == 0) {
            ninpia_shader_populate_tex_masks(out);
            record_into_archive(out);
            return 0; /* Cache hit! */
        }
        ninpia_compiled_shader_free(out);
        /* ENOENT or corrupt entry falls through to fresh compile + overwrite. */
    }

    /* 3. Acquire parallel compile slot (or legacy serial mutex if NINPIA_SERIAL_COMPILE=1) ONLY on cache miss. */
    MesaCompilerLockGuard lock(mfn->bitcode_size >= 524288u);

    /* 3b. Decode AIR bitcode & extract metadata. */
    const uint64_t prof_t0 = ninpia_profile_compile_enabled() ? ninpia_prof_now_ns() : 0ull;
    if (ninpia_profile_compile_enabled()) {
        fprintf(stderr, "[phx-prof] === COMPILE %s (bc=%zu B) ===\n", func_name, mfn->bitcode_size);
    }
    nm::air::AirModule mod;
    std::string bc_err;
    bool bc_ok = false;
    NINPIA_PROF_PASS("stage:parse_bitcode", bc_ok = nm::air::parse_air_bitcode(mfn->bitcode_ptr, mfn->bitcode_size, mod, bc_err));
    if (!bc_ok) {
        set_err(out, "parse_air_bitcode failed for %s: %s", func_name, bc_err.c_str());
        return EINVAL;
    }

    std::string md_err;
    if (!nm::air::parse_air_metadata(mod, md_err)) {
        set_err(out, "parse_air_metadata failed for %s: %s", func_name, md_err.c_str());
        return EINVAL;
    }

    const char *lookup_entry_name = (mfn->name == "*") ? func_name : mfn->name.c_str();
    const nm::air::AirEntryPointMeta *entry = find_air_entry(mod, lookup_entry_name, want_stage);
    if (!entry) {
        set_err(out, "no matching compute/object entry point metadata for %s", func_name);
        return ENOENT;
    }

    /* 4. Configure Mesa NIR compiler options for GFX11.0.3 (RDNA3). */
    nir_shader_compiler_options nir_opts{};
    ac_nir_set_options(&impl->comp_info, /*use_llvm=*/false, &nir_opts);
    nir_opts.support_16bit_alu = eff_opts.allow_fp16;
    nir_opts.vectorize_vec2_16bit = eff_opts.allow_fp16;
    nir_opts.max_unroll_iterations = 32;
    nir_opts.max_unroll_iterations_aggressive = 128;

    /* 5. Lower AIR -> NIR (direct non-bindless mode: buf index == Metal [[buffer(slot)]]). */
    nm::air::LoweringOptions lopts{};
    lopts.allow_fp16 = eff_opts.allow_fp16;
    lopts.bindless = false;
    lopts.tier2_argbuf = true;
    lopts.capture_nir = eff_opts.capture_nir;
    lopts.capture_disasm = eff_opts.capture_disasm;
    lopts.partial_tg = eff_partial_tg;
    lopts.mtlb_function_count = static_cast<uint32_t>(archive.functions.size());

    /* Resolve caller-supplied MTLLinkedFunctions and same-archive helper functions. */
    {
        constexpr size_t kMaxLinkedMods = 128u;
        std::unordered_map<const uint8_t *, std::pair<size_t, std::shared_ptr<nm::air::MtlbArchive>>> linked_archives;
        std::vector<std::shared_ptr<nm::air::MtlbArchive>> extra_archives;
        std::unordered_map<const uint8_t *, std::shared_ptr<nm::air::AirModule>> parsed_cache;
        std::vector<std::pair<const nm::air::AirModule *, const nm::air::MtlbArchive *>> worklist;
        worklist.push_back({&mod, &archive});

        if (num_extra_mtlbs > 0u) {
            extra_archives.reserve(num_extra_mtlbs);
            for (uint32_t ei = 0u; ei < num_extra_mtlbs; ++ei) {
                if (!extra_mtlbs[ei] || extra_mtlb_lens[ei] == 0u) continue;
                auto ea = std::make_shared<nm::air::MtlbArchive>();
                std::string eerr;
                if (!nm::air::parse_mtlb(extra_mtlbs[ei], extra_mtlb_lens[ei],
                                         /*verify_sha256=*/false, *ea, eerr)) {
                    set_err(out, "parse_mtlb failed for extra metallib[%u]: %s",
                            ei, eerr.c_str());
                    return EINVAL;
                }
                extra_archives.push_back(std::move(ea));
            }
        }

        if (eff_opts.linked_funcs && eff_opts.num_linked_funcs > 0u) {
            for (size_t i = 0u; i < eff_opts.num_linked_funcs; ++i) {
                const auto &lf = eff_opts.linked_funcs[i];
                if (!lf.link_name || lf.link_name[0] == '\0' ||
                    !lf.entry_name || lf.entry_name[0] == '\0' ||
                    !lf.mtlb || lf.mtlb_size == 0u) {
                    continue;
                }
                if (lopts.linked_functions.find(lf.link_name) != lopts.linked_functions.end()) {
                    continue;
                }
                std::shared_ptr<nm::air::MtlbArchive> la;
                auto ait = linked_archives.find(lf.mtlb);
                if (ait != linked_archives.end() && ait->second.first == lf.mtlb_size) {
                    la = ait->second.second;
                } else {
                    la = std::make_shared<nm::air::MtlbArchive>();
                    std::string lerr;
                    if (!nm::air::parse_mtlb(lf.mtlb, lf.mtlb_size, /*verify_sha256=*/false, *la, lerr)) {
                        set_err(out, "parse_mtlb failed for linked function %s: %s",
                                lf.link_name, lerr.c_str());
                        return EINVAL;
                    }
                    linked_archives[lf.mtlb] = {lf.mtlb_size, la};
                }
                const nm::air::MtlbFunctionEntry *lfn =
                    find_mtlb_function(*la, lf.entry_name, /*allow_base_fallback=*/true);
                if (!lfn || !lfn->has_bitcode || !lfn->bitcode_ptr || lfn->bitcode_size == 0u) {
                    continue;
                }
                std::shared_ptr<nm::air::AirModule> lmod;
                auto cit = parsed_cache.find(lfn->bitcode_ptr);
                if (cit != parsed_cache.end()) {
                    lmod = cit->second;
                } else {
                    if (parsed_cache.size() >= kMaxLinkedMods) continue;
                    auto nm_mod = std::make_shared<nm::air::AirModule>();
                    std::string herr;
                    if (!nm::air::parse_air_bitcode(lfn->bitcode_ptr, lfn->bitcode_size, *nm_mod, herr) ||
                        !nm::air::parse_air_metadata(*nm_mod, herr)) {
                        continue;
                    }
                    parsed_cache[lfn->bitcode_ptr] = nm_mod;
                    lmod = nm_mod;
                    if (worklist.size() < kMaxLinkedMods) {
                        worklist.push_back({lmod.get(), la.get()});
                    }
                }
                nm::air::LinkedFunctionTarget tgt{};
                tgt.module = lmod;
                tgt.entry_name = lfn->name;
                for (size_t fi = 0u; fi < lf.num_func_consts; ++fi) {
                    const auto &fc = lf.func_consts[fi];
                    if (fc.size > sizeof(nm::air::FuncConstBinding::data) ||
                        (fc.size > 0u && !fc.data)) {
                        set_err(out, "invalid function constant for linked function %s",
                                lf.link_name);
                        return EINVAL;
                    }
                    nm::air::FuncConstBinding b{};
                    b.index = fc.index;
                    b.size = fc.size;
                    if (fc.size > 0u) {
                        memcpy(b.data, fc.data, fc.size);
                    }
                    tgt.func_constants[fc.index] = b;
                }
                lopts.linked_functions[lf.link_name] = std::move(tgt);
            }
        }

        size_t wi = 0u;
        while (wi < worklist.size() && parsed_cache.size() < kMaxLinkedMods) {
            const nm::air::AirModule *cur = worklist[wi].first;
            const nm::air::MtlbArchive *cur_archive = worklist[wi].second;
            ++wi;
            for (const auto &fn : cur->functions) {
                if (parsed_cache.size() >= kMaxLinkedMods) break;
                if (!fn.is_declaration || fn.name.empty()) continue;
                if (fn.name.rfind("air.", 0) == 0 || fn.name.rfind("llvm.", 0) == 0) continue;
                if (lopts.linked_functions.find(fn.name) != lopts.linked_functions.end()) continue;
                const nm::air::MtlbFunctionEntry *hf =
                    find_mtlb_function(*cur_archive, fn.name.c_str(), /*allow_base_fallback=*/false);
                const nm::air::MtlbArchive *src_archive = cur_archive;
                if ((!hf || !hf->has_bitcode || !hf->bitcode_ptr || hf->bitcode_size == 0u) &&
                    cur_archive != &archive) {
                    hf = find_mtlb_function(archive, fn.name.c_str(), /*allow_base_fallback=*/false);
                    src_archive = &archive;
                }
                if (!hf || !hf->has_bitcode || !hf->bitcode_ptr || hf->bitcode_size == 0u) {
                    for (const auto &ea : extra_archives) {
                        if (cur_archive == ea.get()) continue;
                        const nm::air::MtlbFunctionEntry *cand =
                            find_mtlb_function(*ea, fn.name.c_str(), /*allow_base_fallback=*/false);
                        if (cand && cand->has_bitcode && cand->bitcode_ptr && cand->bitcode_size > 0u) {
                            hf = cand;
                            src_archive = ea.get();
                            break;
                        }
                    }
                }
                if (!hf || !hf->has_bitcode || !hf->bitcode_ptr || hf->bitcode_size == 0u) continue;
                if (hf->bitcode_ptr == mfn->bitcode_ptr && src_archive == &archive) continue;
                auto cit = parsed_cache.find(hf->bitcode_ptr);
                std::shared_ptr<nm::air::AirModule> hmod;
                if (cit != parsed_cache.end()) {
                    hmod = cit->second;
                } else {
                    auto nm_mod = std::make_shared<nm::air::AirModule>();
                    std::string herr;
                    if (!nm::air::parse_air_bitcode(hf->bitcode_ptr, hf->bitcode_size, *nm_mod, herr) ||
                        !nm::air::parse_air_metadata(*nm_mod, herr)) {
                        continue;
                    }
                    parsed_cache[hf->bitcode_ptr] = nm_mod;
                    hmod = nm_mod;
                    if (worklist.size() < kMaxLinkedMods) {
                        worklist.push_back({hmod.get(), src_archive});
                    }
                }
                nm::air::LinkedFunctionTarget tgt{};
                tgt.module = hmod;
                tgt.entry_name = hf->name;
                lopts.linked_functions[fn.name] = std::move(tgt);
            }
        }
    }

    /* Resolve workgroup size (override > entry reqd_workgroup_size > default 32x1x1). */
    for (int i = 0; i < 3; ++i) {
        if (eff_opts.workgroup_size[i] > 0u) {
            lopts.local_size_override[i] = eff_opts.workgroup_size[i];
        } else if (entry->reqd_workgroup_size[i] > 0u) {
            lopts.local_size_override[i] = entry->reqd_workgroup_size[i];
        }
    }
    if (lopts.local_size_override[0] == 0u &&
        lopts.local_size_override[1] == 0u &&
        lopts.local_size_override[2] == 0u) {
        lopts.local_size_override[0] = 32u;
        lopts.local_size_override[1] = 1u;
        lopts.local_size_override[2] = 1u;
    } else {
        for (int i = 0; i < 3; ++i) {
            if (lopts.local_size_override[i] == 0u) lopts.local_size_override[i] = 1u;
        }
    }

    /* Validate resolved workgroup dimensions BEFORE uint16_t narrowing & lowering. */
    for (int i = 0; i < 3; ++i) {
        if (lopts.local_size_override[i] == 0u || lopts.local_size_override[i] > 1024u) {
            set_err(out, "invalid workgroup dim[%d]=%u (must be 1..1024)",
                    i, lopts.local_size_override[i]);
            return EINVAL;
        }
    }
    const uint64_t wg_override_prod = static_cast<uint64_t>(lopts.local_size_override[0]) *
                                      static_cast<uint64_t>(lopts.local_size_override[1]) *
                                      static_cast<uint64_t>(lopts.local_size_override[2]);
    if (wg_override_prod == 0u || wg_override_prod > 1024u) {
        set_err(out, "invalid workgroup size %ux%ux%u (>1024)",
                lopts.local_size_override[0], lopts.local_size_override[1],
                lopts.local_size_override[2]);
        return EINVAL;
    }

    for (size_t i = 0; i < eff_opts.num_func_consts; ++i) {
        const auto &fc = eff_opts.func_consts[i];
        if (fc.size > sizeof(nm::air::FuncConstBinding::data) || (fc.size > 0u && !fc.data)) {
            set_err(out, "invalid function constant index=%u size=%u", fc.index, fc.size);
            return EINVAL;
        }
        nm::air::FuncConstBinding b{};
        b.index = fc.index;
        b.size = fc.size;
        if (fc.size > 0u) memcpy(b.data, fc.data, fc.size);
        lopts.func_constants[fc.index] = b;
    }

    nm::air::NirBuildOutput built{};
    NINPIA_PROF_PASS("stage:lower_air_to_nir", built = nm::air::lower_air_to_nir(&nir_opts, mod, *entry, lopts));
    if (built.status != NM_AIR_OK || !built.nir) {
        set_err(out, "air_to_nir failed (%d): %s",
                static_cast<int>(built.status), built.error_detail.c_str());
        if (built.nir) ralloc_free(built.nir);
        return ENOTSUP;
    }

    NirGuard nir_guard(built.nir);
    nir_shader *nir = nir_guard.get();
    if (nir->info.workgroup_size[0] == 0u) {
        nir->info.workgroup_size[0] = static_cast<uint16_t>(lopts.local_size_override[0]);
        nir->info.workgroup_size[1] = static_cast<uint16_t>(lopts.local_size_override[1]);
        nir->info.workgroup_size[2] = static_cast<uint16_t>(lopts.local_size_override[2]);
    }
    nir->info.workgroup_size_variable = false;

    const uint64_t wg_size64 = static_cast<uint64_t>(nir->info.workgroup_size[0]) *
                               static_cast<uint64_t>(nir->info.workgroup_size[1]) *
                               static_cast<uint64_t>(nir->info.workgroup_size[2]);
    if (wg_size64 == 0u || wg_size64 > 1024u) {
        set_err(out, "invalid workgroup size %ux%ux%u",
                nir->info.workgroup_size[0], nir->info.workgroup_size[1], nir->info.workgroup_size[2]);
        return EINVAL;
    }
    const unsigned wg_size = static_cast<unsigned>(wg_size64);

    /* 6. Early NIR cleanup & check for unsupported texture/image ops.
     * Run vars-to-SSA + opt loop BEFORE indirect-deref lowering so constant
     * indices and unrollable loops fold away cleanly without exploding trees. */
    if (ninpia_profile_compile_enabled()) {
        fprintf(stderr, "  [phx-prof] initial NIR instrs=%llu\n",
                static_cast<unsigned long long>(count_nir_instrs(nir)));
    }
    NINPIA_PROF_PASS("stage:early_vars_to_ssa", {
        NIR_PASS(_, nir, nir_split_var_copies);
        NIR_PASS(_, nir, nir_lower_vars_to_ssa);
        NIR_PASS(_, nir, nir_lower_continue_constructs);
    });
    NINPIA_PROF_PASS("stage:opt_loop_1_unroll", run_nir_opt_loop(nir, /*unroll_ind_temps=*/true));
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_remove_dead_variables,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), nullptr);
    std::string big_temp_diag;
    bool has_big_temp_pre_scratch = false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_function_temp_variable(v, impl) {
            unsigned sz = 0u, al = 0u;
            glsl_get_natural_size_align_bytes(v->type, &sz, &al);
            if (sz >= 4096u) {
                has_big_temp_pre_scratch = true;
                break;
            }
        }
        if (has_big_temp_pre_scratch) break;
    }
    if (has_big_temp_pre_scratch) {
        big_temp_diag = summarize_big_temp_loops(nir);
    }
    bool ind_deref_changed = false;
    NINPIA_PROF_PASS("stage:lower_indirect_derefs", {
        NIR_PASS(ind_deref_changed, nir, ac_nir_lower_indirect_derefs);
        NIR_PASS(ind_deref_changed, nir, nir_lower_indirect_derefs_to_if_else_trees,
                 nir_var_shader_temp, UINT32_MAX);
        NIR_PASS(ind_deref_changed, nir, nir_lower_vars_to_ssa);
    });
    if (ind_deref_changed) {
        NINPIA_PROF_PASS("stage:opt_loop_2", run_nir_opt_loop(nir));
    }
    NIR_PASS(_, nir, nir_remove_dead_variables,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), nullptr);

    /* M11B: Lower/fuse post-unroll, post-SROA vec2 sgm8x8 MMA placeholders into
     * RDNA 3 GFX11 hardware v_wmma_*_16x16x16_* instructions (up to 2x2x2 + K-chaining). */
    NIR_PASS(_, nir, ninpia_nir_lower_sgm_wmma);

    /* v73: Lower live compute [[stage_in]] load_input intrinsics (post-DCE so
     * disabled function-constant attributes are already dead) before sysval scan. */
    {
        std::string si_err;
        if (!lower_compute_stage_in(nir, eff_opts.stage_in_desc, si_err)) {
            set_err(out, "compute stage_in lowering failed: %s", si_err.c_str());
            return ENOTSUP;
        }
    }

    SysValUsage usage{};
    scan_nir_usage(nir, usage);
    if (usage.has_unsupported_image_or_tex) {
        set_err(out, "unsupported resource op: %s", usage.unsupported_op.c_str());
        return ENOTSUP;
    }

    /* 7. Lower compute system values, scalarize, and refine workgroup_id usage. */
    nir_lower_compute_system_values_options csv_opts{};
    csv_opts.global_id_is_32bit = true;
    csv_opts.lower_local_invocation_index = false;
    csv_opts.has_global_size = true;
    NIR_PASS(_, nir, nir_lower_compute_system_values, &csv_opts);
    NIR_PASS(_, nir, nir_lower_system_values);
    NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
    NIR_PASS(_, nir, nir_lower_phis_to_scalar, ac_nir_lower_phis_to_scalar_cb, nullptr);
    if (count_nir_instrs(nir) >= 49152ull) {
        /* M14A: On huge megakernels, defer full CSE/algebraic to opt_loop_4_post_mem;
         * lightweight copy_prop + dce is sufficient for accurate post_usage sysval scanning. */
        NINPIA_PROF_PASS("stage:opt_loop_3_huge_lite", {
            NIR_PASS(_, nir, nir_opt_copy_prop);
            NIR_PASS(_, nir, nir_opt_dce);
        });
    } else {
        NINPIA_PROF_PASS("stage:opt_loop_3_post_sysval", run_nir_opt_loop(nir));
    }

    /* Re-scan after system-value lowering in case load_global_invocation_id
     * expanded into load_local_invocation_id / load_workgroup_id. */
    SysValUsage post_usage{};
    scan_nir_usage(nir, post_usage);
    usage.uses_thread_id[0] |= post_usage.uses_thread_id[0];
    usage.uses_thread_id[1] |= post_usage.uses_thread_id[1];
    usage.uses_thread_id[2] |= post_usage.uses_thread_id[2];
    usage.uses_local_invocation_idx |= post_usage.uses_local_invocation_idx;
    usage.uses_grid_size |= post_usage.uses_grid_size;
    usage.has_barrier |= post_usage.has_barrier;
    usage.has_device_barrier |= post_usage.has_device_barrier;
    usage.uses_fp16 |= post_usage.uses_fp16;
    usage.uses_shared_mem |= post_usage.uses_shared_mem;
    usage.uses_subgroup_ops |= post_usage.uses_subgroup_ops;
    usage.uses_ray_tracing |= post_usage.uses_ray_tracing;
    usage.has_global_writes |= post_usage.has_global_writes;
    refine_workgroup_id_usage(nir, usage);

    const bool uses_lds_early = (nir->info.shared_size > 0u) ||
                                usage.uses_shared_mem ||
                                built.meta.uses_shared_mem;
    uint32_t wave_size = 32u;
    if (!usage.uses_subgroup_ops && wg_size >= 64u) {
        if (wave_pol == NinpiaWavePolicy::Wave64) {
            wave_size = 64u;
        } else if (wave_pol == NinpiaWavePolicy::Auto) {
            const bool force_w32_auto =
                usage.uses_ray_tracing ||
                (!uses_lds_early && count_nir_instrs(nir) >= 16384ull);
            wave_size = force_w32_auto ? 32u : 64u;
        }
    }

    /* 8. Lower threadgroup/shared variables (if any deref vars remain). */
    NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
             [](const struct glsl_type *t, unsigned *sz, unsigned *al) {
                 (void)shared_type_size_align(t, sz, al);
             });
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
             nir_address_format_32bit_offset);

    /* 9. Build GFX11 compute ac_shader_args (matching radv_shader_args.c:622-672). */
    ac_shader_args args{};
    ac_arg buf_table_arg{};
    ac_add_arg(&args, AC_ARG_SGPR, 2, AC_ARG_CONST_ADDR, &buf_table_arg);
    if (usage.uses_grid_size) {
        ac_add_arg(&args, AC_ARG_SGPR, 3, AC_ARG_VALUE, &args.num_work_groups);
    }
    const uint32_t user_sgpr_count = args.num_sgprs_used;
    for (int i = 0; i < 3; ++i) {
        if (usage.uses_block_id[i]) {
            ac_add_arg(&args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args.workgroup_ids[i]);
        }
    }
    if (usage.uses_local_invocation_idx) {
        ac_add_arg(&args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args.tg_size);
    }
    ac_add_arg(&args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &args.local_invocation_ids_packed);

    /* 10. Early SSBO/UBO vectorization (before 32->64-bit VA expansion), then
     * lower Metal buffer IO, textures, and 2D images to res_table_va ops. */
    NINPIA_PROF_PASS("stage:early_ssbo_vec", ninpia_nir_run_gfx11_early_ssbo_vec(nir));
    BufIoLowerState buf_st{};
    buf_st.args = &args;
    buf_st.buf_table_arg = buf_table_arg;
    nir_shader_intrinsics_pass(nir, lower_metal_buf_io_cb, nir_metadata_none, &buf_st);
    if (!buf_st.had_error) {
        nir_shader_instructions_pass(nir, lower_compute_tex_and_images_cb,
                                     nir_metadata_control_flow, &buf_st);
    }
    if (buf_st.had_error) {
        set_err(out, "resource IO lowering failed: %s", buf_st.error.c_str());
        return ENOTSUP;
    }
    if (buf_st.uses_textures || buf_st.uses_images) {
        NIR_PASS(_, nir, ac_nir_lower_resinfo, GFX11);
        nir_shader_instructions_pass(nir, lower_descriptor_amd_identity_cb,
                                     nir_metadata_control_flow, nullptr);
        ac_nir_lower_tex_coords_options tc_opts{};
        tc_opts.gfx_level = GFX11;
        tc_opts.lower_array_layer_round_even = true;
        NIR_PASS(_, nir, ac_nir_lower_tex_coords, &tc_opts);
    }

    /* 11. Standard AMD GFX11 NIR lowering & optimization pipeline. */
    NIR_PASS(_, nir, nir_lower_continue_constructs);
    NIR_PASS(_, nir, nir_lower_flrp, 16u | 32u | 64u, false);
    NIR_PASS(_, nir, nir_normalize_sin_cos);
    NIR_PASS(_, nir, nir_opt_idiv_const, 32u);
    NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
    NIR_PASS(_, nir, nir_lower_phis_to_scalar, ac_nir_lower_phis_to_scalar_cb, nullptr);
    if (ninpia_packed_opt_enabled()) {
        /* M13B: Collapse wave-uniform global/shared atomics into 1 hardware atomic per
         * wavefront + mbcnt/ballot prefix scan BEFORE int64/subgroup lowering. */
        nir_divergence_analysis(nir);
        NIR_PASS(_, nir, ac_nir_optimize_uniform_atomics);
    }
    NIR_PASS(_, nir, nir_lower_int64);
    NIR_PASS(_, nir, nir_lower_pack);
    if (ac_nir_might_lower_bit_size(nir)) {
        nir_divergence_analysis(nir);
        enum amd_gfx_level gfx_level = GFX11;
        NIR_PASS(_, nir, nir_lower_bit_size, ac_nir_lower_bit_size_callback, &gfx_level);
    }
    NIR_PASS(_, nir, ac_nir_lower_mem_access_bit_sizes, GFX11, /*use_llvm=*/false);
    NINPIA_PROF_PASS("stage:opt_loop_4_post_mem", run_nir_opt_loop(nir));
    const nir_lower_subgroups_options sg_opts = {
        .subgroup_size = static_cast<uint8_t>(wave_size),
        .ballot_bit_size = static_cast<uint8_t>(wave_size),
        .ballot_components = 1u,
        .lower_to_scalar = true,
        .lower_vote_feq = true,
        .lower_vote_ieq = true,
        .lower_vote_bool_eq = true,
        .lower_subgroup_masks = true,
        .lower_relative_shuffle = true,
        .lower_shuffle_to_32bit = true,
        .lower_shuffle_to_swizzle_amd = true,
        .lower_quad_broadcast_dynamic = true,
        .lower_quad_broadcast_dynamic_to_const = false,
        .lower_rotate_to_shuffle = false,
        .lower_ballot_bit_count_to_mbcnt_amd = true,
        .lower_boolean_reduce = true,
        .lower_boolean_shuffle = true,
    };
    bool sg_or_idiv_changed = false;
    if (ninpia_packed_opt_enabled()) {
        NIR_PASS(sg_or_idiv_changed, nir, nir_opt_uniform_subgroup, &sg_opts);
    }
    NIR_PASS(sg_or_idiv_changed, nir, nir_lower_subgroups, &sg_opts);
    NIR_PASS(sg_or_idiv_changed, nir, nir_opt_idiv_const, 8u);
    const nir_lower_idiv_options idiv_opts = {
        .allow_fp16 = eff_opts.allow_fp16,
    };
    NIR_PASS(sg_or_idiv_changed, nir, nir_lower_idiv, &idiv_opts);
    if (sg_or_idiv_changed) {
        if (count_nir_instrs(nir) >= 49152ull) {
            NINPIA_PROF_PASS("stage:opt_loop_5_huge_lite", {
                NIR_PASS(_, nir, nir_opt_copy_prop);
                NIR_PASS(_, nir, nir_opt_dce);
            });
        } else {
            NINPIA_PROF_PASS("stage:opt_loop_5_post_idiv", run_nir_opt_loop(nir));
        }
    }
    NIR_PASS(_, nir, nir_lower_continue_constructs);

    /* Lower global memory accesses, flag uniform constant loads for SMEM, and run
     * GFX11 late load/store vectorization (global/SMEM/LDS+shared2), branch flip,
     * and late algebraic/scalarize/pack/DCE cleanup (single canonical pass). */
    NINPIA_PROF_PASS("stage:late_mem_opts_TOTAL", ninpia_nir_run_gfx11_late_mem_opts(nir));

    const bool uses_lds = (nir->info.shared_size > 0u) ||
                          usage.uses_shared_mem ||
                          built.meta.uses_shared_mem;

    /* M14B auto Wave64->Wave32 rescue: snapshot wave-independent NIR right before
     * ac_nir_lower_intrinsics_to_args (which bakes wave_size into mbcnt/subgroup_id)
     * so high-VGPR (>64 VGPR non-LDS) or scratch-spilling kernels can cleanly recompile
     * in Wave32 without re-running front-end/mid-end NIR optimization passes. */
    NirGuard nir_w32_clone(
        (wave_pol == NinpiaWavePolicy::Auto && wave_size == 64u &&
         count_nir_instrs(nir) < 16384ull && !nir_has_wave_dependent_ops(nir))
            ? nir_shader_clone(nullptr, nir)
            : nullptr);

    auto run_final_args_barrier_post = [&](nir_shader *sh, uint32_t ws) -> bool {
        ac_nir_lower_intrinsics_to_args_options lita_opts = {
            .gfx_level = GFX11,
            .has_ls_vgpr_init_bug = false,
            .hw_stage = AC_HW_COMPUTE_SHADER,
            .wave_size = ws,
            .workgroup_size = wg_size,
            .use_llvm = false,
            .load_grid_size_from_user_sgpr = true,
        };
        NIR_PASS(_, sh, ac_nir_lower_intrinsics_to_args, &args, &lita_opts);

        struct BarrierFixState {
            bool promote_zero_lds_global = false;
        } bfix_st{ !uses_lds && usage.has_global_writes };
        nir_shader_intrinsics_pass(
            sh,
            [](nir_builder *, nir_intrinsic_instr *intr, void *data) -> bool {
                if (intr->intrinsic != nir_intrinsic_barrier) return false;
                const auto *bf = static_cast<const BarrierFixState *>(data);
                bool changed = false;
                const unsigned sem = nir_intrinsic_memory_semantics(intr);
                unsigned cleaned = sem & ~(NIR_MEMORY_MAKE_AVAILABLE | NIR_MEMORY_MAKE_VISIBLE);
                if (cleaned != sem) {
                    changed = true;
                }
                if (bf->promote_zero_lds_global) {
                    const mesa_scope exec_scope = nir_intrinsic_execution_scope(intr);
                    const nir_variable_mode modes = nir_intrinsic_memory_modes(intr);
                    if (exec_scope == SCOPE_WORKGROUP || (modes & nir_var_mem_shared)) {
                        const nir_variable_mode new_modes = static_cast<nir_variable_mode>(
                            modes | nir_var_mem_ssbo | nir_var_mem_global);
                        if (new_modes != modes) {
                            nir_intrinsic_set_memory_modes(intr, new_modes);
                            changed = true;
                        }
                        const unsigned new_sem = cleaned | NIR_MEMORY_ACQ_REL;
                        if (new_sem != cleaned) {
                            cleaned = new_sem;
                            changed = true;
                        }
                        const mesa_scope mem_scope = nir_intrinsic_memory_scope(intr);
                        if (mem_scope < SCOPE_DEVICE) {
                            nir_intrinsic_set_memory_scope(intr, SCOPE_DEVICE);
                            changed = true;
                        }
                    }
                }
                if (changed) {
                    nir_intrinsic_set_memory_semantics(intr, static_cast<nir_memory_semantics>(cleaned));
                }
                return changed;
            },
            nir_metadata_all, &bfix_st);

        NINPIA_PROF_PASS("stage:post_args_opts_TOTAL", ninpia_nir_run_gfx11_post_args_opts(sh));

        if (!ninpia_packed_opt_enabled()) {
            NIR_PASS(_, sh, nir_lower_load_const_to_scalar);
            NIR_PASS(_, sh, nir_opt_copy_prop);
            NIR_PASS(_, sh, nir_opt_dce);
        }
        nir_divergence_analysis(sh);
        return true;
    };

    run_final_args_barrier_post(nir, wave_size);

    /* Reject surviving deref / unhandled system-value intrinsics before ACO
     * so ACO never aborts the host process (e.g. >64-elem indirect local arrays). */
    std::string post_err;
    if (!check_nir_supported_compute_post_lower(nir, post_err)) {
        set_err(out, "compute shader %s: %s", func_name, post_err.c_str());
        return ENOTSUP;
    }

    /* Capture NIR text before ACO if requested (RAII guarded against leaks). */
    MallocGuard nir_text_guard(eff_opts.capture_nir ? nir_to_string(nir) : nullptr);

    /* 12. Compile NIR -> GFX11.0.3 ISA via ACO. */
    const char *dump_disasm_env = getenv("NINPIA_DUMP_DISASM");
    const bool want_dump_disasm = (dump_disasm_env && dump_disasm_env[0] != '\0' &&
                                   (strcmp(dump_disasm_env, "all") == 0 ||
                                    strcmp(dump_disasm_env, "1") == 0 ||
                                    strstr(func_name, dump_disasm_env) != nullptr));
    aco_compiler_options aco_opts{};
    aco_opts.compiler_info = &impl->comp_info;
    aco_opts.record_asm = eff_opts.capture_disasm || want_dump_disasm;
    aco_opts.record_ir = false;
    aco_opts.record_stats = false;
    /* GFX11 hardware coherence rule (confirmed empirically on Geekbench 7 ORB
     * sort_keypoints & aco_insert_waitcnt.cpp:499-504): WGP mode splits workgroup waves
     * across 2 CUs sharing ONE unified 128 KiB LDS (pure-LDS barriers are 100% coherent
     * in WGP mode with 2x SIMD/VALU throughput), whereas each CU has a private 32 KiB
     * GL0 vector cache. Restrict to CU mode ONLY when a barrier synchronizes device/global
     * memory across workgroup waves (or zero-LDS global-write barrier). */
    const bool needs_cu_mode_coherence =
        usage.has_device_barrier ||
        (usage.has_barrier && !uses_lds && usage.has_global_writes);
    aco_opts.wgp_mode = ninpia_m15b_opt_enabled()
        ? !needs_cu_mode_coherence
        : (!uses_lds && !usage.has_barrier);
    aco_opts.is_opengl = false;
    aco_opts.family = CHIP_PHOENIX;
    aco_opts.gfx_level = GFX11;
    aco_opts.address32_hi = 0u;

    if (user_sgpr_count > 16u) {
        set_err(out, "user_sgpr_count %u exceeds GFX11 limit 16", user_sgpr_count);
        return ENOTSUP;
    }
    if (nir->info.shared_size > 65536u) {
        set_err(out, "shared_size %u exceeds Phoenix LDS limit 65536", nir->info.shared_size);
        return ENOTSUP;
    }

    aco_shader_info aco_info{};
    aco_info.hw_stage = AC_HW_COMPUTE_SHADER;
    aco_info.wave_size = static_cast<uint8_t>(wave_size);
    aco_info.workgroup_size = wg_size;
    aco_info.lds_size = nir->info.shared_size;
    /* Exact full-threadgroup dispatches whose wg_size is a multiple of wave_size guarantee
     * every hardware wave has 100% active lanes (no partial-TG tail lanes). */
    aco_info.cs.uses_full_subgroups = (!eff_partial_tg && (wg_size % wave_size == 0u));

    AcoCapture cap{};
    void *priv = &cap;
    NINPIA_PROF_PASS("stage:aco_compile_shader",
                  aco_compile_shader(&aco_opts, &aco_info, 1u, &nir, &args, aco_binary_cb, &priv));

    /* M14B: If Wave64 spills or uses >64 VGPRs on a non-LDS shader (e.g. BVH traversal,
     * descriptor extraction), recompile the snapshotted NIR in Wave32 and adopt Wave32
     * whenever it reduces scratch spilling or strictly increases active waves/SIMD. */
    if (nir_w32_clone.get() && !cap.oom && cap.called && !cap.code.empty() &&
        ((!uses_lds && cap.config.num_vgprs > 64u) || cap.config.scratch_bytes_per_wave > 0u)) {
        nir_shader *nir32 = nir_w32_clone.get();
        run_final_args_barrier_post(nir32, 32u);
        std::string post_err32;
        if (check_nir_supported_compute_post_lower(nir32, post_err32)) {
            MallocGuard nir32_text(eff_opts.capture_nir ? nir_to_string(nir32) : nullptr);
            aco_shader_info aco_info32 = aco_info;
            aco_info32.wave_size = 32u;
            aco_info32.cs.uses_full_subgroups = (!eff_partial_tg && (wg_size % 32u == 0u));
            AcoCapture cap32{};
            void *priv32 = &cap32;
            NINPIA_PROF_PASS("stage:aco_compile_shader_w32_rescue",
                          aco_compile_shader(&aco_opts, &aco_info32, 1u, &nir32, &args,
                                             aco_binary_cb, &priv32));
            if (!cap32.oom && cap32.called && !cap32.code.empty()) {
                const uint32_t occ64 = gfx11_vgpr_waves_per_simd(cap.config.num_vgprs, 64u);
                const uint32_t occ32 = gfx11_vgpr_waves_per_simd(cap32.config.num_vgprs, 32u);
                const bool less_scratch =
                    (cap32.config.scratch_bytes_per_wave < cap.config.scratch_bytes_per_wave);
                const bool same_scratch_more_waves =
                    (cap32.config.scratch_bytes_per_wave == cap.config.scratch_bytes_per_wave &&
                     occ32 > occ64);
                if (less_scratch || same_scratch_more_waves) {
                    cap = std::move(cap32);
                    wave_size = 32u;
                    if (eff_opts.capture_nir) {
                        nir_text_guard.reset(nir32_text.release());
                    }
                }
            }
        }
    }
    nir_w32_clone.reset();
    if (ninpia_profile_compile_enabled()) {
        fprintf(stderr, "[phx-prof] === DONE %s total=%.1f ms wave=%u code_dw=%zu vgpr=%u sgpr=%u scratch=%u ===\n",
                func_name,
                static_cast<double>(ninpia_prof_now_ns() - prof_t0) / 1e6,
                wave_size, cap.code.size(), cap.config.num_vgprs, cap.config.num_sgprs,
                cap.config.scratch_bytes_per_wave);
    }

    if (want_dump_disasm && !cap.disasm.empty()) {
        fprintf(stderr, "=== NINPIA_DUMP_DISASM %s (wave=%u dw=%zu vgpr=%u sgpr=%u wgp=%d lds=%u) ===\n%s\n=== END %s ===\n",
                func_name, wave_size, cap.code.size(), cap.config.num_vgprs, cap.config.num_sgprs,
                aco_opts.wgp_mode ? 1 : 0, nir->info.shared_size, cap.disasm.c_str(), func_name);
    }
    nir_guard.reset();
    nir = nullptr;

    if (cap.oom) {
        set_err(out, "OOM inside ACO binary callback for %s", func_name);
        return ENOMEM;
    }
    if (!cap.called || cap.code.empty()) {
        set_err(out, "aco_compile_shader produced empty binary for %s", func_name);
        return EIO;
    }

    uint32_t scratch_bytes_per_wave = cap.config.scratch_bytes_per_wave;
    if (scratch_bytes_per_wave > 0u) {
        if (scratch_bytes_per_wave > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE) {
            std::string fc_diag;
            const size_t fc_lim = std::min<size_t>(eff_opts.num_func_consts, 4u);
            for (size_t fi = 0u; fi < fc_lim; ++fi) {
                const auto &fc = eff_opts.func_consts[fi];
                uint32_t fv = 0u;
                if (fc.data && fc.size > 0u) {
                    memcpy(&fv, fc.data, std::min<size_t>(fc.size, sizeof(fv)));
                }
                char fbuf[32];
                snprintf(fbuf, sizeof(fbuf), "%s%u=0x%x", fi ? "," : "", fc.index, fv);
                fc_diag += fbuf;
            }
            set_err(out, "scratch %u > %u B/wave fc=[%s] %s",
                    scratch_bytes_per_wave, NINPIA_MAX_SCRATCH_BYTES_PER_WAVE,
                    fc_diag.c_str(), big_temp_diag.c_str());
            return ENOTSUP;
        }
        /* GFX11 COMPUTE_TMPRING_SIZE.WAVESIZE granularity is 256 bytes (shift=8);
         * ACO reports multiples of 4 * wave_size (128 B for wave32, 256 B for wave64). */
        scratch_bytes_per_wave = (scratch_bytes_per_wave + 255u) & ~255u;
        if ((scratch_bytes_per_wave >> 8u) > 0x3FFFFu) {
            set_err(out, "shader %s scratch wavesize overflow (%u B/wave)",
                    func_name, scratch_bytes_per_wave);
            return ENOTSUP;
        }
    }

    /* 13. Populate GFX11 COMPUTE_PGM_RSRC1/2/3 (matching radv_shader.c:2305,2445-2459). */
    const uint32_t num_vgprs = cap.config.num_vgprs ? cap.config.num_vgprs : 8u;
    const uint32_t num_sgprs = cap.config.num_sgprs;
    const uint32_t lds_bytes = cap.config.lds_size;
    if (num_vgprs < 1u || num_vgprs > 256u || num_sgprs > 108u || lds_bytes > 65536u || user_sgpr_count > 16u) {
        set_err(out, "ACO resource overflow for %s (vgpr=%u sgpr=%u lds=%u usgpr=%u)",
                func_name, num_vgprs, num_sgprs, lds_bytes, user_sgpr_count);
        return ENOTSUP;
    }
    const uint32_t lds_alloc = ac_shader_encode_lds_size(lds_bytes, GFX11, MESA_SHADER_COMPUTE);
    const uint32_t tidig_cnt = usage.uses_thread_id[2] ? 2u : (usage.uses_thread_id[1] ? 1u : 0u);
    const uint32_t vgpr_gran = (wave_size == 32u) ? 8u : 4u;

    uint32_t rsrc1 = GFX11_RSRC1_VGPRS((num_vgprs - 1u) / vgpr_gran) |
                     GFX11_RSRC1_FLOAT_MODE(cap.config.float_mode) |
                     GFX11_RSRC1_DX10_CLAMP |
                     GFX11_RSRC1_MEM_ORDERED |
                     GFX11_RSRC1_FWD_PROGRESS;
    if (cap.config.wgp_mode) {
        rsrc1 |= GFX11_RSRC1_WGP_MODE;
    }

    const uint32_t rsrc2 = (scratch_bytes_per_wave > 0u ? GFX11_RSRC2_SCRATCH_EN : 0u) |
                           GFX11_RSRC2_USER_SGPR(user_sgpr_count) |
                           (usage.uses_block_id[0] ? GFX11_RSRC2_TGID_X_EN : 0u) |
                           (usage.uses_block_id[1] ? GFX11_RSRC2_TGID_Y_EN : 0u) |
                           (usage.uses_block_id[2] ? GFX11_RSRC2_TGID_Z_EN : 0u) |
                           (usage.uses_local_invocation_idx ? GFX11_RSRC2_TG_SIZE_EN : 0u) |
                           GFX11_RSRC2_TIDIG_COMP_CNT(tidig_cnt) |
                           GFX11_RSRC2_LDS_SIZE(lds_alloc);

    /* Match Mesa radv_shader.c:1623-1628, 2454-2459 & ac_gpu_info.c:1635
     * (instr_prefetch_distance=3 on GFX11). Do NOT set GFX11_RSRC3_IMAGE_OP
     * (bit 31): Mesa ac_cmdbuf_cp.c:133-140 confirms it is PWS SYNC_ENABLE,
     * not a texture/image-usage flag, and NinpiaMetal uses non-PWS flushes. */
    const unsigned pref_exec_bytes =
        cap.exec_size ? cap.exec_size : static_cast<unsigned>(cap.code.size() * 4u);
    const unsigned inst_pref_size =
        ac_get_instr_prefetch_size(GFX11, kGfx11PrefetchDist, pref_exec_bytes);
    const uint32_t rsrc3 =
        GFX11_RSRC3_SHARED_VGPR_CNT(cap.config.num_shared_vgprs / 8u) |
        GFX11_RSRC3_INST_PREF_SIZE(inst_pref_size);

    /* Validate binding limits before allocating output buffers. */
    uint32_t nb = 0u;
    ninpia_binding_desc_t bindings_tmp[NINPIA_MAX_SHADER_BINDINGS]{};
    for (const auto &b : built.meta.bindings) {
        const uint32_t mapped = map_air_bind_kind(b.kind);
        if (mapped == 0u) continue;
        uint32_t kind_limit = NINPIA_MAX_BUF_SLOTS;
        if (mapped == NINPIA_BIND_TEXTURE) kind_limit = kMaxTexSlots;
        else if (mapped == NINPIA_BIND_SAMPLER || mapped == NINPIA_BIND_INLINE_SAMPLER) kind_limit = 32u;
        if (nb >= NINPIA_MAX_SHADER_BINDINGS || b.metal_index >= kind_limit) {
            set_err(out, "binding index/count exceeds limit (%u, kind=%u, metal_index=%u, max=%u)",
                    nb, mapped, b.metal_index, kind_limit);
            return ENOTSUP;
        }
        bindings_tmp[nb].metal_index  = b.metal_index;
        bindings_tmp[nb].kind         = mapped;
        bindings_tmp[nb].access_flags = b.access;
        bindings_tmp[nb].type_size    = b.type_size;
        ++nb;
    }

    if (built.meta.inline_samplers.size() > NINPIA_MAX_INLINE_SAMPLERS) {
        set_err(out, "inline sampler count %zu exceeds limit %u",
                built.meta.inline_samplers.size(), NINPIA_MAX_INLINE_SAMPLERS);
        return ENOTSUP;
    }
    uint32_t num_inline_samplers_tmp = static_cast<uint32_t>(built.meta.inline_samplers.size());
    uint32_t inline_sampler_srds_tmp[NINPIA_MAX_INLINE_SAMPLERS][4]{};
    for (uint32_t i = 0u; i < num_inline_samplers_tmp; ++i) {
        encode_air_inline_sampler_srd(built.meta.inline_samplers[i], inline_sampler_srds_tmp[i]);
    }

    /* 14. Allocate output buffers cleanly. */
    const size_t code_bytes = cap.code.size() * sizeof(uint32_t);
    uint32_t *code_copy = static_cast<uint32_t *>(malloc(code_bytes));
    if (!code_copy) {
        set_err(out, "OOM allocating %zu code bytes", code_bytes);
        return ENOMEM;
    }
    memcpy(code_copy, cap.code.data(), code_bytes);

    char *disasm_copy = nullptr;
    if (eff_opts.capture_disasm && !cap.disasm.empty()) {
        disasm_copy = static_cast<char *>(malloc(cap.disasm.size() + 1u));
        if (!disasm_copy) {
            free(code_copy);
            set_err(out, "OOM allocating disasm string");
            return ENOMEM;
        }
        memcpy(disasm_copy, cap.disasm.data(), cap.disasm.size());
        disasm_copy[cap.disasm.size()] = '\0';
    }

    out->code            = code_copy;
    out->code_dw         = static_cast<uint32_t>(cap.code.size());
    out->rsrc1           = rsrc1;
    out->rsrc2           = rsrc2;
    out->rsrc3           = rsrc3;
    out->num_sgprs       = num_sgprs;
    out->num_vgprs       = num_vgprs;
    out->lds_bytes       = lds_bytes;
    out->scratch_bytes_per_wave = scratch_bytes_per_wave;
    out->wave_size       = wave_size;
    out->user_sgpr_count = user_sgpr_count;
    out->has_tgid_x      = usage.uses_block_id[0];
    out->has_tgid_y      = usage.uses_block_id[1];
    out->has_tgid_z      = usage.uses_block_id[2];
    out->uses_fp16       = usage.uses_fp16;
    out->uses_shared_mem = usage.uses_shared_mem || built.meta.uses_shared_mem;
    out->has_barrier     = usage.has_barrier;
    out->uses_textures   = buf_st.uses_textures;
    out->uses_images     = buf_st.uses_images;
    out->from_cache      = false;
    out->disasm          = disasm_copy;
    out->nir_text        = nir_text_guard.release();
    memcpy(out->bindings, bindings_tmp, sizeof(bindings_tmp));
    out->num_bindings        = nb;
    ninpia_shader_populate_tex_masks(out);
    memcpy(out->inline_sampler_srds, inline_sampler_srds_tmp, sizeof(inline_sampler_srds_tmp));
    out->num_inline_samplers = num_inline_samplers_tmp;
    out->is_object           = (want_stage == nm::air::AirStage::Object);
    out->payload_size        = built.meta.payload_size ? built.meta.payload_size : entry->payload_size;
    out->imageblock_stride   = built.meta.imageblock_stride;
    out->res_table_bytes     = finalize_res_table_bytes(buf_st.res_table_bytes);
    out->res_table_tex_slots = static_cast<uint16_t>(buf_st.res_table_tex_slots);
    out->uses_global_size    = buf_st.uses_global_size;

    /* 15. Store into atomic SHA-256 .phxaco disk cache (Compute + Object) & optional BinaryArchive. */
    if (use_disk_cache) {
        (void)ninpia_shader_cache_store(impl->cache_dir.c_str(), key_hex,
                                     NINPIA_COMPILER_CHIP_GFX1103, cache_flags, out);
    }
    record_into_archive(out);

    return 0;
}

extern "C" int ninpia_compile_metallib_object(ninpia_compiler_t *c,
                                           const uint8_t *mtlb,
                                           size_t mtlb_size,
                                           const char *func_name,
                                           const ninpia_compile_opts_t *opts,
                                           const uint8_t *const *extra_mtlbs,
                                           const size_t *extra_mtlb_lens,
                                           uint32_t num_extra_mtlbs,
                                           ninpia_compiled_shader_t *out) {
    if (!out) return EINVAL;
    memset(out, 0, sizeof(*out));
    try {
        return compile_metallib_compute_impl(c, mtlb, mtlb_size, func_name, opts,
                                             extra_mtlbs, extra_mtlb_lens, num_extra_mtlbs, out,
                                             nm::air::AirStage::Object);
    } catch (const std::bad_alloc &) {
        ninpia_compiled_shader_free(out);
        set_err(out, "out of memory");
        return ENOMEM;
    } catch (...) {
        ninpia_compiled_shader_free(out);
        set_err(out, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int ninpia_compile_metallib_compute_v2(ninpia_compiler_t *c,
                                               const uint8_t *mtlb,
                                               size_t mtlb_size,
                                               const char *func_name,
                                               const ninpia_compile_opts_t *opts,
                                               const uint8_t *const *extra_mtlbs,
                                               const size_t *extra_mtlb_lens,
                                               uint32_t num_extra_mtlbs,
                                               ninpia_compiled_shader_t *out) {
    if (!out) return EINVAL;
    memset(out, 0, sizeof(*out));
    try {
        return compile_metallib_compute_impl(c, mtlb, mtlb_size, func_name, opts,
                                             extra_mtlbs, extra_mtlb_lens, num_extra_mtlbs, out);
    } catch (const std::bad_alloc &) {
        ninpia_compiled_shader_free(out);
        set_err(out, "out of memory");
        return ENOMEM;
    } catch (...) {
        ninpia_compiled_shader_free(out);
        set_err(out, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int ninpia_compile_metallib_compute(ninpia_compiler_t *c,
                                            const uint8_t *mtlb,
                                            size_t mtlb_size,
                                            const char *func_name,
                                            const ninpia_compile_opts_t *opts,
                                            ninpia_compiled_shader_t *out) {
    return ninpia_compile_metallib_compute_v2(c, mtlb, mtlb_size, func_name, opts,
                                           nullptr, nullptr, 0u, out);
}

void ninpia_resolve_entry_arg_fc_locations(
    const nm::air::AirModule &mod,
    nm::air::AirEntryPointMeta &entry,
    const std::unordered_map<uint32_t, nm::air::FuncConstBinding> &func_constants) {
    MesaCompilerLockGuard lock;
    glsl_type_singleton_init_or_ref();
    try {
        nir_shader_compiler_options nir_opts{};
        nm::air::resolve_entry_arg_fc_locations_locked(&nir_opts, mod, entry, func_constants);
    } catch (...) {
    }
    glsl_type_singleton_decref();
}
