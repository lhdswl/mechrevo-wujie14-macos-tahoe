/*
 * phx_aco_pipeline.cpp — Full Apple AIR -> Mesa NIR -> AMD ACO -> GFX11.0.3
 *                        compute shader compiler implementing phx_compiler.h.
 *
 * ZERO Vulkan. ZERO RADV. ZERO LLVM. ZERO libdrm. ZERO libelf.
 *
 * Compute Resource Table ABI (unified with phx_gfx_compiler.h):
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

#include "phx_metal/gfx11_gfx_regs.h"
#include "phx_metal/gfx11_regs.h"
#include "phx_metal/phx_compiler.h"
#include "phx_shader_cache.h"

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

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

static_assert(sizeof(nir_instr_type) == 1, "ENUM_PACKED mismatch with Mesa libnir.a!");

namespace {

constexpr const char *kCompilerRev = "phx-aco-mesa-85fda3b3-gfx1103-v29";
constexpr uint32_t kGfx11PrefetchDist    = 3u;    /* Mesa ac_gpu_info.c:1635 (GFX11) */
constexpr uint32_t kBufSizeTableOff      = 256u;  /*  32 * 8 bytes */
constexpr uint32_t kTexSrdTableOff       = 512u;  /* 128 * 32 bytes */
constexpr uint32_t kSampSrdTableOff      = 4608u; /*  16 * 16 bytes */
constexpr uint32_t kInlineSampTableOff   = 4928u; /*  16 * 16 bytes */
constexpr uint32_t kVtxStrideTableOff    = 5440u; /* +128 -> 5568 stage aux info */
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

struct PhxCompilerImpl {
    std::string cache_dir;
    bool has_cache = false;
    ac_compiler_info comp_info{};
};

void set_err(phx_compiled_shader_t *out, const char *fmt, ...) {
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
    case NM_AIR_BIND_BUFFER_DEVICE:      return PHX_BIND_BUFFER_DEVICE;
    case NM_AIR_BIND_BUFFER_CONSTANT:    return PHX_BIND_CONSTANT;
    case NM_AIR_BIND_BUFFER_THREADGROUP: return PHX_BIND_THREADGROUP;
    case NM_AIR_BIND_TEXTURE:            return PHX_BIND_TEXTURE;
    case NM_AIR_BIND_SAMPLER:            return PHX_BIND_SAMPLER;
    case NM_AIR_BIND_INLINE_SAMPLER:     return PHX_BIND_INLINE_SAMPLER;
    case NM_AIR_BIND_ARGUMENT_BUFFER:    return PHX_BIND_ARGUMENT_BUFFER;
    default:                             return 0u;
    }
}

struct BufIoLowerState {
    const ac_shader_args *args = nullptr;
    ac_arg buf_table_arg{};
    bool uses_textures = false;
    bool uses_images = false;
    bool had_error = false;
    std::string error;
};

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

/* Clamp/validate Metal buffer slot index against PHX_MAX_BUF_SLOTS (32). */
nir_def *sanitize_buf_slot(nir_builder *b, BufIoLowerState *st, nir_def *slot_def) {
    return sanitize_res_slot(b, st, slot_def, PHX_MAX_BUF_SLOTS, "buffer");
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
    nir_def *slot = nir_imm_int(b, tex_slot);
    if (dyn_off) slot = nir_iadd(b, slot, dyn_off);
    nir_def *slot_u32 = sanitize_res_slot(b, st, slot, kMaxTexSlots, "texture");
    nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
    nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 5), kTexSrdTableOff);
    return load_global_const_desc(b, nir_iadd(b, table_va, off), 8u, 32u);
}

nir_def *load_samp_srd(nir_builder *b, BufIoLowerState *st, uint32_t samp_slot, nir_def *dyn_off) {
    if (dyn_off == nullptr && samp_slot >= 16u && samp_slot < 32u) {
        nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
        nir_def *off = nir_imm_int64(b, static_cast<uint64_t>(kInlineSampTableOff) +
                                            static_cast<uint64_t>(samp_slot - 16u) * 16ull);
        return load_global_const_desc(b, nir_iadd(b, table_va, off), 4u, 16u);
    }
    nir_def *slot = nir_imm_int(b, samp_slot);
    if (dyn_off) slot = nir_iadd(b, slot, dyn_off);
    nir_def *slot_u32 = sanitize_res_slot(b, st, slot, kMaxSampSlots, "sampler");
    nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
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

bool resolve_simple_image_deref(nir_def *deref_ssa, uint32_t &out_slot,
                                enum glsl_sampler_dim &out_dim, bool &out_array,
                                std::string &out_err) {
    nir_deref_instr *deref = nir_src_as_deref(nir_src_for_ssa(deref_ssa));
    if (!deref || deref->deref_type != nir_deref_type_var) {
        out_err = "image_deref_* with non-trivial deref not supported in compute";
        return false;
    }
    nir_variable *var = nir_deref_instr_get_variable(deref);
    if (!var || !var->type || !glsl_type_is_image(var->type)) {
        out_err = "image_deref_* missing valid image variable";
        return false;
    }
    out_dim = glsl_get_sampler_dim(var->type);
    out_array = glsl_sampler_type_is_array(var->type);
    if (var->data.binding >= kMaxTexSlots) {
        out_err = "image binding " + std::to_string(var->data.binding) +
                  " exceeds table limit (" + std::to_string(kMaxTexSlots) + ")";
        return false;
    }
    out_slot = static_cast<uint32_t>(var->data.binding);
    return true;
}

bool validate_compute_image_intrinsic(const nir_intrinsic_instr *intr, std::string &err) {
    switch (intr->intrinsic) {
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_size:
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
        if (!nir_src_is_const(intr->src[0])) {
            err = std::string(nir_intrinsic_infos[intr->intrinsic].name) +
                  " requires constant image slot index";
            return false;
        }
        const uint32_t slot = nir_src_as_uint(intr->src[0]);
        if (slot >= kMaxTexSlots) {
            err = std::string(nir_intrinsic_infos[intr->intrinsic].name) +
                  " slot index " + std::to_string(slot) +
                  " exceeds table limit (" + std::to_string(kMaxTexSlots) + ")";
            return false;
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
    case nir_intrinsic_image_deref_atomic:
    case nir_intrinsic_image_deref_atomic_swap: {
        uint32_t slot = 0u;
        enum glsl_sampler_dim dim = GLSL_SAMPLER_DIM_2D;
        bool is_array = false;
        if (!resolve_simple_image_deref(intr->src[0].ssa, slot, dim, is_array, err)) {
            return false;
        }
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
    case nir_intrinsic_image_samples:
    case nir_intrinsic_image_deref_samples:
    case nir_intrinsic_bindless_image_samples:
        err = std::string("unsupported image op in compute: ") +
              nir_intrinsic_infos[intr->intrinsic].name;
        return false;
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
            if (intr->intrinsic == nir_intrinsic_bindless_image_size) {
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

    uint32_t slot = 0u;
    enum glsl_sampler_dim dim = GLSL_SAMPLER_DIM_2D;
    bool is_array = false;
    switch (intr->intrinsic) {
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_size:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap:
        slot = nir_src_as_uint(intr->src[0]);
        dim = nir_intrinsic_image_dim(intr);
        is_array = nir_intrinsic_image_array(intr);
        break;
    case nir_intrinsic_image_deref_load:
    case nir_intrinsic_image_deref_store:
    case nir_intrinsic_image_deref_size:
    case nir_intrinsic_image_deref_atomic:
    case nir_intrinsic_image_deref_atomic_swap:
        if (!resolve_simple_image_deref(intr->src[0].ssa, slot, dim, is_array, st->error)) {
            st->had_error = true;
            return false;
        }
        break;
    default:
        return false;
    }

    b->cursor = nir_before_instr(instr);
    st->uses_images = true;
    if (dim == GLSL_SAMPLER_DIM_BUF) {
        dim = GLSL_SAMPLER_DIM_1D;
        is_array = false;
    }
    nir_def *srd = load_tex_srd(b, st, slot, nullptr);
    const enum pipe_format fmt = nir_intrinsic_format(intr);
    const enum gl_access_qualifier acc = nir_intrinsic_access(intr);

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

/* Load 64-bit canonical buffer VA from buf_table_va + slot * 8. */
nir_def *load_buf_base_va(nir_builder *b, BufIoLowerState *st, nir_def *slot_def) {
    nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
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
    nir_def *table_va = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->buf_table_arg));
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

struct SysValUsage {
    bool uses_block_id[3] = {false, false, false};
    bool uses_thread_id[3] = {false, false, false};
    bool uses_local_invocation_idx = false;
    bool uses_grid_size = false;
    bool has_barrier = false;
    bool has_global_writes = false;
    bool uses_fp16 = false;
    bool uses_shared_mem = false;
    bool uses_subgroup_ops = false;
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
                    case nir_intrinsic_barrier:
                        u.has_barrier = true;
                        break;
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
        if (total_instrs > 131072ull) continue;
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
            const uint64_t budget = (max_temp_bytes >= 4096u) ? 131072ull : 32768ull;
            if (static_cast<uint64_t>(lp->info->instr_cost) * static_cast<uint64_t>(tc) > budget) {
                continue;
            }
            lp->control = nir_loop_control_unroll;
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
        std::vector<nir_phi_instr *> phis;
        std::unordered_map<nir_def *, size_t> phi_map;
        nir_foreach_block(blk, impl) {
            if (nir_block_is_unreachable(blk)) continue;
            nir_foreach_phi(phi, blk) {
                phi_map[&phi->def] = phis.size();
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
                auto it = phi_map.find(src->src.ssa);
                if (it != phi_map.end() && it->second != i) {
                    phi_users[it->second].push_back(i);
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
                auto it = phi_map.find(s);
                if (it != phi_map.end()) {
                    in_lat = st[it->second];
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

void run_nir_opt_loop(nir_shader *nir, bool unroll_ind_temps = false) {
    bool progress = false;
    const int max_iters = unroll_ind_temps ? 128 : 16;
    for (int iter = 0; iter < max_iters; ++iter) {
        progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_dce);
        NIR_PASS(progress, nir, nir_opt_dead_cf);
        if (unroll_ind_temps) {
            NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
        }
        NIR_PASS(progress, nir, nir_opt_loop);
        if (unroll_ind_temps && mark_indirect_temp_loops_unroll(nir)) {
            progress = true;
        }
        NIR_PASS(progress, nir, nir_opt_loop_unroll);
        NIR_PASS(progress, nir, nir_opt_if, nir_opt_if_optimize_phi_true_false);
        NIR_PASS(progress, nir, nir_opt_cse);
        NIR_PASS(progress, nir, nir_opt_algebraic);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_undef);
        NIR_PASS(progress, nir, nir_opt_remove_phis);
        if (opt_redundant_phi_cycles(nir)) {
            progress = true;
        }
        if (!progress) break;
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

} // namespace

pthread_mutex_t gPhxMesaCompilerMutex = PTHREAD_MUTEX_INITIALIZER;

namespace {
struct MesaCompilerLockGuard {
    MesaCompilerLockGuard() { pthread_mutex_lock(&gPhxMesaCompilerMutex); }
    ~MesaCompilerLockGuard() { pthread_mutex_unlock(&gPhxMesaCompilerMutex); }
    MesaCompilerLockGuard(const MesaCompilerLockGuard &) = delete;
    MesaCompilerLockGuard &operator=(const MesaCompilerLockGuard &) = delete;
};
} // namespace

extern "C" phx_compiler_t *phx_compiler_create(const char *cache_dir) {
    PhxCompilerImpl *impl = nullptr;
    try {
        impl = new (std::nothrow) PhxCompilerImpl();
        if (!impl) return nullptr;
        impl->comp_info = make_gfx1103_compiler_info();
        if (cache_dir && cache_dir[0] != '\0') {
            impl->cache_dir = cache_dir;
            impl->has_cache = true;
        }
        {
            MesaCompilerLockGuard lock;
            glsl_type_singleton_init_or_ref();
        }
        return reinterpret_cast<phx_compiler_t *>(impl);
    } catch (...) {
        delete impl;
        return nullptr;
    }
}

extern "C" void phx_compiler_destroy(phx_compiler_t *c) {
    if (!c) return;
    auto *impl = reinterpret_cast<PhxCompilerImpl *>(c);
    delete impl;
    MesaCompilerLockGuard lock;
    glsl_type_singleton_decref();
}

extern "C" void phx_compiled_shader_free(phx_compiled_shader_t *s) {
    if (!s) return;
    free(s->code);
    free(s->disasm);
    free(s->nir_text);
    memset(s, 0, sizeof(*s));
}

static int compile_metallib_compute_impl(phx_compiler_t *c,
                                         const uint8_t *mtlb,
                                         size_t mtlb_size,
                                         const char *func_name,
                                         const phx_compile_opts_t *opts,
                                         const uint8_t *const *extra_mtlbs,
                                         const size_t *extra_mtlb_lens,
                                         uint32_t num_extra_mtlbs,
                                         phx_compiled_shader_t *out,
                                         nm::air::AirStage want_stage = nm::air::AirStage::Compute) {
    if (!c || !mtlb || mtlb_size == 0u || !func_name || func_name[0] == '\0') {
        set_err(out, "invalid argument to phx_compile_metallib_compute");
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

    auto *impl = reinterpret_cast<PhxCompilerImpl *>(c);
    phx_compile_opts_t eff_opts{};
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
                sha256_bytes(lf.mtlb, lf.mtlb_size, msha);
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

    uint32_t cache_flags = 0u;
    if (eff_opts.allow_fp16)     cache_flags |= kCacheFlagAllowFp16;
    if (eff_opts.capture_disasm) cache_flags |= kCacheFlagCaptureDisasm;
    if (eff_opts.capture_nir)    cache_flags |= kCacheFlagCaptureNir;

    phx_cache_key_desc_t key_desc{};
    key_desc.compiler_rev     = kCompilerRev;
    key_desc.chip_id          = PHX_COMPILER_CHIP_GFX1103;
    key_desc.compile_flags    = cache_flags;
    key_desc.workgroup_size[0] = eff_opts.workgroup_size[0];
    key_desc.workgroup_size[1] = eff_opts.workgroup_size[1];
    key_desc.workgroup_size[2] = eff_opts.workgroup_size[2];
    key_desc.func_consts      = eff_opts.func_consts;
    key_desc.num_func_consts  = eff_opts.num_func_consts;
    key_desc.func_sha256      = func_sha;
    key_desc.func_name        = mfn->name.c_str();

    uint8_t key_digest[32];
    char key_hex[PHX_SHADER_CACHE_HEX_LEN + 1];
    int rc = phx_shader_cache_compute_key(&key_desc, key_digest, key_hex);
    if (rc != 0) {
        set_err(out, "cache key computation failed: %d", rc);
        return rc;
    }

    const bool use_disk_cache = (impl->has_cache && !eff_opts.bypass_cache &&
                                 want_stage == nm::air::AirStage::Compute);
    if (use_disk_cache) {
        rc = phx_shader_cache_load(impl->cache_dir.c_str(), key_hex,
                                   PHX_COMPILER_CHIP_GFX1103, out);
        if (rc == 0) {
            return 0; /* Cache hit! */
        }
        /* ENOENT or corrupt entry falls through to fresh compile + overwrite. */
    }

    /* 3. Decode AIR bitcode & extract metadata. */
    nm::air::AirModule mod;
    std::string bc_err;
    if (!nm::air::parse_air_bitcode(mfn->bitcode_ptr, mfn->bitcode_size, mod, bc_err)) {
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

    nm::air::NirBuildOutput built = nm::air::lower_air_to_nir(&nir_opts, mod, *entry, lopts);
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
    NIR_PASS(_, nir, nir_split_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_continue_constructs);
    run_nir_opt_loop(nir, /*unroll_ind_temps=*/true);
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
    NIR_PASS(_, nir, ac_nir_lower_indirect_derefs);
    NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
             nir_var_shader_temp, UINT32_MAX);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_remove_dead_variables,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), nullptr);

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
    NIR_PASS(_, nir, nir_lower_compute_system_values, &csv_opts);
    NIR_PASS(_, nir, nir_lower_system_values);
    NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
    NIR_PASS(_, nir, nir_lower_phis_to_scalar, ac_nir_lower_phis_to_scalar_cb, nullptr);
    run_nir_opt_loop(nir);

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
    usage.uses_fp16 |= post_usage.uses_fp16;
    usage.uses_shared_mem |= post_usage.uses_shared_mem;
    usage.uses_subgroup_ops |= post_usage.uses_subgroup_ops;
    usage.has_global_writes |= post_usage.has_global_writes;
    refine_workgroup_id_usage(nir, usage);

    const uint32_t wave_size = (!usage.uses_subgroup_ops && wg_size >= 64u) ? 64u : 32u;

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

    /* 10. Lower Metal buffer IO, textures, and 2D images to res_table_va ops. */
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
    NIR_PASS(_, nir, nir_lower_int64);
    NIR_PASS(_, nir, nir_lower_pack);
    if (ac_nir_might_lower_bit_size(nir)) {
        nir_divergence_analysis(nir);
        enum amd_gfx_level gfx_level = GFX11;
        NIR_PASS(_, nir, nir_lower_bit_size, ac_nir_lower_bit_size_callback, &gfx_level);
    }
    NIR_PASS(_, nir, ac_nir_lower_mem_access_bit_sizes, GFX11, /*use_llvm=*/false);
    run_nir_opt_loop(nir);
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
    NIR_PASS(_, nir, nir_lower_subgroups, &sg_opts);
    NIR_PASS(_, nir, nir_opt_idiv_const, 8u);
    const nir_lower_idiv_options idiv_opts = {
        .allow_fp16 = eff_opts.allow_fp16,
    };
    NIR_PASS(_, nir, nir_lower_idiv, &idiv_opts);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_lower_continue_constructs);
    NIR_PASS(_, nir, nir_opt_algebraic_late);
    if (ac_nir_might_lower_bit_size(nir)) {
        nir_divergence_analysis(nir);
        enum amd_gfx_level gfx_level = GFX11;
        NIR_PASS(_, nir, nir_lower_bit_size, ac_nir_lower_bit_size_callback, &gfx_level);
    }
    NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
    NIR_PASS(_, nir, nir_lower_phis_to_scalar, ac_nir_lower_phis_to_scalar_cb, nullptr);
    NIR_PASS(_, nir, nir_lower_pack);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);

    /* Lower global memory accesses & flag uniform constant loads for SMEM (s_load_b*).
     * Match Mesa radv_pipeline.c:530-550: flag SMEM BEFORE ac_nir_lower_mem_access_bit_sizes
     * so 8/16-bit and misaligned SMEM loads widen to 4B-aligned s_load_dword + shifts. */
    nir_divergence_analysis(nir);
    NIR_PASS(_, nir, ac_nir_flag_smem_for_loads, GFX11, /*use_llvm=*/false);
    NIR_PASS(_, nir, ac_nir_lower_mem_access_bit_sizes, GFX11, /*use_llvm=*/false);
    NIR_PASS(_, nir, ac_nir_lower_global_access);
    NIR_PASS(_, nir, nir_lower_int64);
    NIR_PASS(_, nir, nir_opt_algebraic_late);
    NIR_PASS(_, nir, nir_lower_alu_to_scalar, nullptr, nullptr);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);

    ac_nir_lower_intrinsics_to_args_options lita_opts = {
        .gfx_level = GFX11,
        .has_ls_vgpr_init_bug = false,
        .hw_stage = AC_HW_COMPUTE_SHADER,
        .wave_size = wave_size,
        .workgroup_size = wg_size,
        .use_llvm = false,
        .load_grid_size_from_user_sgpr = true,
    };
    NIR_PASS(_, nir, ac_nir_lower_intrinsics_to_args, &args, &lita_opts);

    /* Ensure no unsupported Vulkan-only barrier bits remain for ACO, and promote
     * zero-LDS workgroup barriers that synchronize device memory (e.g. sort_keypoints,
     * find_min_and_max) to full device-scope acq_rel SSBO/global memory barriers.
     * Include usage.uses_shared_mem and built.meta.uses_shared_mem so dynamic
     * threadgroup kernels (e.g. MPS AMDConvolution with buffer_size == 0) are
     * never misclassified as zero-LDS! */
    const bool uses_lds = (nir->info.shared_size > 0u) ||
                          usage.uses_shared_mem ||
                          built.meta.uses_shared_mem;
    struct BarrierFixState {
        bool promote_zero_lds_global = false;
    } bfix_st{ !uses_lds && usage.has_global_writes };
    nir_shader_intrinsics_pass(
        nir,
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

    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);
    nir_divergence_analysis(nir);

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
    aco_compiler_options aco_opts{};
    aco_opts.compiler_info = &impl->comp_info;
    aco_opts.record_asm = eff_opts.capture_disasm;
    aco_opts.record_ir = false;
    aco_opts.record_stats = false;
    aco_opts.wgp_mode = (!uses_lds && !usage.has_barrier);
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
    /* Metal dispatchThreads: supports non-uniform edge threadgroups with <32 active lanes. */
    aco_info.cs.uses_full_subgroups = false;

    AcoCapture cap{};
    void *priv = &cap;
    aco_compile_shader(&aco_opts, &aco_info, 1u, &nir, &args, aco_binary_cb, &priv);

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
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE) {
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
                    scratch_bytes_per_wave, PHX_MAX_SCRATCH_BYTES_PER_WAVE,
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
     * not a texture/image-usage flag, and PhxNativeMetal uses non-PWS flushes. */
    const unsigned pref_exec_bytes =
        cap.exec_size ? cap.exec_size : static_cast<unsigned>(cap.code.size() * 4u);
    const unsigned inst_pref_size =
        ac_get_instr_prefetch_size(GFX11, kGfx11PrefetchDist, pref_exec_bytes);
    const uint32_t rsrc3 =
        GFX11_RSRC3_SHARED_VGPR_CNT(cap.config.num_shared_vgprs / 8u) |
        GFX11_RSRC3_INST_PREF_SIZE(inst_pref_size);

    /* Validate binding limits before allocating output buffers. */
    uint32_t nb = 0u;
    phx_binding_desc_t bindings_tmp[PHX_MAX_SHADER_BINDINGS]{};
    for (const auto &b : built.meta.bindings) {
        const uint32_t mapped = map_air_bind_kind(b.kind);
        if (mapped == 0u) continue;
        uint32_t kind_limit = PHX_MAX_BUF_SLOTS;
        if (mapped == PHX_BIND_TEXTURE) kind_limit = kMaxTexSlots;
        else if (mapped == PHX_BIND_SAMPLER || mapped == PHX_BIND_INLINE_SAMPLER) kind_limit = 32u;
        if (nb >= PHX_MAX_SHADER_BINDINGS || b.metal_index >= kind_limit) {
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

    if (built.meta.inline_samplers.size() > PHX_MAX_INLINE_SAMPLERS) {
        set_err(out, "inline sampler count %zu exceeds limit %u",
                built.meta.inline_samplers.size(), PHX_MAX_INLINE_SAMPLERS);
        return ENOTSUP;
    }
    uint32_t num_inline_samplers_tmp = static_cast<uint32_t>(built.meta.inline_samplers.size());
    uint32_t inline_sampler_srds_tmp[PHX_MAX_INLINE_SAMPLERS][4]{};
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
    memcpy(out->inline_sampler_srds, inline_sampler_srds_tmp, sizeof(inline_sampler_srds_tmp));
    out->num_inline_samplers = num_inline_samplers_tmp;
    out->is_object           = (want_stage == nm::air::AirStage::Object);
    out->payload_size        = built.meta.payload_size ? built.meta.payload_size : entry->payload_size;

    /* 15. Store into atomic SHA-256 .phxaco disk cache (best-effort; v4 persists
     * inline_sampler_srds alongside scratch_bytes_per_wave, uses_textures, uses_images). */
    if (impl->has_cache && want_stage == nm::air::AirStage::Compute) {
        (void)phx_shader_cache_store(impl->cache_dir.c_str(), key_hex,
                                     PHX_COMPILER_CHIP_GFX1103, cache_flags, out);
    }

    return 0;
}

extern "C" int phx_compile_metallib_object(phx_compiler_t *c,
                                           const uint8_t *mtlb,
                                           size_t mtlb_size,
                                           const char *func_name,
                                           const phx_compile_opts_t *opts,
                                           const uint8_t *const *extra_mtlbs,
                                           const size_t *extra_mtlb_lens,
                                           uint32_t num_extra_mtlbs,
                                           phx_compiled_shader_t *out) {
    if (!out) return EINVAL;
    memset(out, 0, sizeof(*out));
    MesaCompilerLockGuard lock;
    try {
        return compile_metallib_compute_impl(c, mtlb, mtlb_size, func_name, opts,
                                             extra_mtlbs, extra_mtlb_lens, num_extra_mtlbs, out,
                                             nm::air::AirStage::Object);
    } catch (const std::bad_alloc &) {
        phx_compiled_shader_free(out);
        set_err(out, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_shader_free(out);
        set_err(out, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_metallib_compute_v2(phx_compiler_t *c,
                                               const uint8_t *mtlb,
                                               size_t mtlb_size,
                                               const char *func_name,
                                               const phx_compile_opts_t *opts,
                                               const uint8_t *const *extra_mtlbs,
                                               const size_t *extra_mtlb_lens,
                                               uint32_t num_extra_mtlbs,
                                               phx_compiled_shader_t *out) {
    if (!out) return EINVAL;
    memset(out, 0, sizeof(*out));
    MesaCompilerLockGuard lock;
    try {
        return compile_metallib_compute_impl(c, mtlb, mtlb_size, func_name, opts,
                                             extra_mtlbs, extra_mtlb_lens, num_extra_mtlbs, out);
    } catch (const std::bad_alloc &) {
        phx_compiled_shader_free(out);
        set_err(out, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_shader_free(out);
        set_err(out, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_metallib_compute(phx_compiler_t *c,
                                            const uint8_t *mtlb,
                                            size_t mtlb_size,
                                            const char *func_name,
                                            const phx_compile_opts_t *opts,
                                            phx_compiled_shader_t *out) {
    return phx_compile_metallib_compute_v2(c, mtlb, mtlb_size, func_name, opts,
                                           nullptr, nullptr, 0u, out);
}

void phx_resolve_entry_arg_fc_locations(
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
