/*
 * phx_aco_gfx.cpp — Graphics (GFX11 NGG VS + PS) shader compiler using
 *                   Apple AIR -> Mesa 26.2 NIR -> AMD ACO -> GFX11.0.3 ISA.
 *
 * ZERO Vulkan. ZERO RADV. ZERO LLVM. ZERO libdrm. ZERO libelf.
 *
 * Unified GFX11 Resource Table ABI:
 *   VS (NGG merged ES/GS):
 *     s[0:1] = SPI_SHADER_USER_DATA_ADDR_LO/HI_GS (0xB208/0xB20C) [hw system slot]
 *     s2     = gs_tg_info
 *     s3     = merged_wave_info
 *     s4     = tess_offchip_offset
 *     s5     = gs_attr_offset
 *     s6..s7 = null
 *     s[8:9] = SPI_SHADER_USER_DATA_GS_0..1 (0xB230/0xB234) = res_table_va
 *   PS:
 *     s[0:1] = SPI_SHADER_USER_DATA_PS_0..1 (0xB030/0xB034) = res_table_va
 *
 *   Layout at res_table_va:
 *     +0    + slot * 8      (slot 0..31): uint64_t canonical buffer GPU VA
 *     +256  + slot * 8      (slot 0..31): uint64_t buffer byte size
 *     +512  + tex_slot * 32 (slot 0..15): uint32_t[8] 256-bit GFX11 Image SRD
 *     +1024 + samp_slot * 16(slot 0..15): uint32_t[4] 128-bit GFX11 Sampler SRD
 *     +1280                 (16 bytes):   uint32_t[4] 128-bit GFX11 Attr Ring SRD
 */

#include "phx_metal/gfx11_gfx_regs.h"
#include "phx_metal/phx_gfx_compiler.h"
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
#include "amd/common/amdgfxregs.h"
#include "amd/common/nir/ac_nir.h"
#include "amd/compiler/aco_interface.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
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
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

static_assert(sizeof(nir_instr_type) == 1, "ENUM_PACKED mismatch with Mesa libnir.a!");

extern pthread_mutex_t gPhxMesaCompilerMutex;

namespace {

constexpr const char *kGfxCompilerRev = "phx-aco-gfx-mesa-85fda3b3-gfx1103-v33";

/* Authoritative Phoenix (GFX11.0.3 / CHIP_GFX1103_R1) limits. */
constexpr uint32_t kMaxVgprs          = 256u;
constexpr uint32_t kMaxSgprs          = 108u;
constexpr uint32_t kMaxLdsBytes       = 65536u;
constexpr uint32_t kMaxUserSgprs      = 16u;
constexpr uint32_t kNggWaveSize       = 32u;
constexpr uint32_t kNggMaxWgSize      = 128u;
constexpr uint32_t kNggHwMaxWgSize    = 256u;
constexpr uint32_t kGfx11PrefetchDist = 3u; /* Mesa ac_gpu_info.c:1635 (GFX11) */

/* RAII refcount + mutex guard for Mesa's glsl_type singleton and NIR/ACO passes. */
struct GlslTypeGuard {
    GlslTypeGuard() {
        pthread_mutex_lock(&gPhxMesaCompilerMutex);
        glsl_type_singleton_init_or_ref();
    }
    ~GlslTypeGuard() {
        glsl_type_singleton_decref();
        pthread_mutex_unlock(&gPhxMesaCompilerMutex);
    }
    GlslTypeGuard(const GlslTypeGuard &) = delete;
    GlslTypeGuard &operator=(const GlslTypeGuard &) = delete;
};

template <typename T>
void set_err(T *out, const char *fmt, ...) {
    if (!out) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out->error_msg, sizeof(out->error_msg), fmt, ap);
    va_end(ap);
}

/* Populate ac_compiler_info matching Mesa 26.2 ac_gpu_info.c for GFX11.0.3 (Phoenix). */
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

void init_gfx1103_nir_options(const ac_compiler_info *comp_info,
                              bool allow_fp16,
                              nir_shader_compiler_options *opts) {
    memset(opts, 0, sizeof(*opts));
    ac_nir_set_options(comp_info, /*use_llvm=*/false, opts);
    opts->frag_coord_form = static_cast<nir_frag_coord_form>(
        nir_frag_coord_xy_z_w_separate | nir_frag_coord_use_w_rcp);
    opts->support_16bit_alu = allow_fp16;
    opts->vectorize_vec2_16bit = allow_fp16;
    opts->max_unroll_iterations = 32;
    opts->max_unroll_iterations_aggressive = 128;
}

void run_nir_opt_loop(nir_shader *nir) {
    for (int iter = 0; iter < 16; ++iter) {
        bool progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_dce);
        NIR_PASS(progress, nir, nir_opt_dead_cf);
        NIR_PASS(progress, nir, nir_opt_loop);
        NIR_PASS(progress, nir, nir_opt_loop_unroll);
        NIR_PASS(progress, nir, nir_opt_if, nir_opt_if_optimize_phi_true_false);
        NIR_PASS(progress, nir, nir_opt_cse);
        NIR_PASS(progress, nir, nir_opt_algebraic);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_undef);
        NIR_PASS(progress, nir, nir_opt_remove_phis);
        if (!progress) break;
    }
}

struct NirGuard {
    nir_shader *nir = nullptr;
    explicit NirGuard(nir_shader *n) : nir(n) {}
    ~NirGuard() {
        if (nir) ralloc_free(nir);
    }
    nir_shader *get() const { return nir; }
    NirGuard(const NirGuard &) = delete;
    NirGuard &operator=(const NirGuard &) = delete;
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
    cap->called = true;
    if (config) cap->config = *config;
    cap->exec_size = exec_size;
    try {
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
    }
}

/* --------------------------------------------------------------------------
 * Unified GFX11 Resource Table Descriptor & Buffer IO Lowering
 * -------------------------------------------------------------------------- */
struct ResLowerState {
    const ac_shader_args *args = nullptr;
    ac_arg res_table_arg{};
    uint32_t attr_ring_num_params = 1u;
    uint32_t num_verts_per_prim = 3u;
    uint32_t sample_count = 1u;
    bool is_ps = false;
    bool uses_textures = false;
    bool uses_images = false;
    bool uses_fb_fetch = false;
    uint32_t image_write_mask[PHX_GFX_IMAGE_MASK_WORDS] = { 0u, 0u, 0u, 0u };
    uint8_t fb_fetch_mask = 0u;
    bool had_error = false;
    std::string error;
};

static inline void set_image_write_bit(uint32_t mask[PHX_GFX_IMAGE_MASK_WORDS], uint32_t slot) {
    if (slot < PHX_GFX_MAX_TEX_SLOTS) {
        mask[slot >> 5] |= (1u << (slot & 31u));
    }
}

static inline bool any_image_write_bits(const uint32_t mask[PHX_GFX_IMAGE_MASK_WORDS]) {
    return (mask[0] | mask[1] | mask[2] | mask[3]) != 0u;
}

static_assert(V_028714_SPI_SHADER_ZERO == 0u, "SPI_SHADER_ZERO mismatch");
static_assert(V_028714_SPI_SHADER_32_ABGR == 9u, "SPI_SHADER_32_ABGR mismatch");
static_assert(V_028A6C_POINTLIST == 0u && V_028A6C_LINESTRIP == 1u &&
              V_028A6C_TRISTRIP == 2u, "V_028A6C outprim mismatch");

bool is_valid_spi_col_fmt(uint32_t fmt) {
    return fmt <= V_028714_SPI_SHADER_32_ABGR;
}

bool is_valid_sample_count(uint32_t sc) {
    return sc == 1u || sc == 2u || sc == 4u || sc == 8u;
}

nir_def *load_res_table_va(nir_builder *b, ResLowerState *st) {
    return nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->res_table_arg));
}

nir_def *sanitize_slot(nir_builder *b, ResLowerState *st,
                       nir_def *slot_def, uint32_t limit, const char *kind) {
    nir_def *slot_u32 = slot_def;
    if (slot_u32->bit_size != 32u) {
        slot_u32 = nir_u2u32(b, slot_u32);
    }
    if (nir_src_is_const(nir_src_for_ssa(slot_u32))) {
        const uint32_t cslot = nir_src_as_uint(nir_src_for_ssa(slot_u32));
        if (cslot >= limit) {
            st->had_error = true;
            st->error = std::string(kind) + " slot " + std::to_string(cslot) +
                        " exceeds resource table limit (" + std::to_string(limit) + ")";
        }
    }
    return nir_umin(b, slot_u32, nir_imm_int(b, limit - 1u));
}

nir_def *load_global_const_desc(nir_builder *b, nir_def *addr,
                                unsigned num_components, unsigned align_mul) {
    struct _nir_load_global_constant_indices idx{};
    idx.access = static_cast<gl_access_qualifier>(
        ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    idx.align_mul = align_mul;
    idx.align_offset = 0;
    return _nir_build_load_global_constant(b, num_components, 32u, addr, idx);
}

nir_def *load_buf_base_va(nir_builder *b, ResLowerState *st, nir_def *slot_def) {
    nir_def *table_va = load_res_table_va(b, st);
    nir_def *slot_u32 = sanitize_slot(b, st, slot_def, PHX_GFX_MAX_BUF_SLOTS, "buffer");
    nir_def *addr = nir_iadd(b, table_va, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 3));
    struct _nir_load_global_constant_indices idx{};
    idx.access = static_cast<gl_access_qualifier>(
        ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    idx.align_mul = 8u;
    idx.align_offset = 0u;
    return _nir_build_load_global_constant(b, 1u, 64u, addr, idx);
}

nir_def *load_buf_size_u32(nir_builder *b, ResLowerState *st, nir_def *slot_def) {
    nir_def *table_va = load_res_table_va(b, st);
    nir_def *slot_u32 = sanitize_slot(b, st, slot_def, PHX_GFX_MAX_BUF_SLOTS, "buffer");
    nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 3),
                                PHX_RES_TABLE_BUF_SIZE_OFF);
    nir_def *addr = nir_iadd(b, table_va, off);
    return load_global_const_desc(b, addr, 1u, 8u);
}

nir_def *load_tex_srd(nir_builder *b, ResLowerState *st, uint32_t tex_slot, nir_def *dyn_off) {
    nir_def *slot = nir_imm_int(b, tex_slot);
    if (dyn_off) slot = nir_iadd(b, slot, dyn_off);
    nir_def *slot_u32 = sanitize_slot(b, st, slot, PHX_GFX_MAX_TEX_SLOTS, "texture");
    nir_def *table_va = load_res_table_va(b, st);
    nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 5),
                                PHX_RES_TABLE_TEX_SRD_OFF);
    nir_def *addr = nir_iadd(b, table_va, off);
    return load_global_const_desc(b, addr, 8u, 32u);
}

uint32_t map_air_wrap_to_gfx11(uint32_t air_addr) {
    switch (air_addr) {
    case 0u: return GFX11_TEX_CLAMP_BORDER;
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
    case 1u: return V_008F38_SQ_TEX_MIP_FILTER_POINT;
    case 2u: return V_008F38_SQ_TEX_MIP_FILTER_LINEAR;
    default: return V_008F38_SQ_TEX_MIP_FILTER_NONE;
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
    const bool has_mip = (mip_f != V_008F38_SQ_TEX_MIP_FILTER_NONE);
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

nir_def *load_samp_srd(nir_builder *b, ResLowerState *st, uint32_t samp_slot, nir_def *dyn_off) {
    if (dyn_off == nullptr && samp_slot >= 16u && samp_slot < 32u) {
        nir_def *table_va = load_res_table_va(b, st);
        nir_def *off = nir_imm_int64(b, static_cast<uint64_t>(PHX_RES_TABLE_INLINE_SAMP_SRD_OFF) +
                                            static_cast<uint64_t>(samp_slot - 16u) * 16ull);
        nir_def *addr = nir_iadd(b, table_va, off);
        return load_global_const_desc(b, addr, 4u, 16u);
    }
    nir_def *slot = nir_imm_int(b, samp_slot);
    if (dyn_off) slot = nir_iadd(b, slot, dyn_off);
    nir_def *slot_u32 = sanitize_slot(b, st, slot, PHX_GFX_MAX_SAMP_SLOTS, "sampler");
    nir_def *table_va = load_res_table_va(b, st);
    nir_def *off = nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, slot_u32), 4),
                                PHX_RES_TABLE_SAMP_SRD_OFF);
    nir_def *addr = nir_iadd(b, table_va, off);
    return load_global_const_desc(b, addr, 4u, 16u);
}

/* GFX11 NGG attribute ring SRD at res_table_va + 1280, matching radv_nir_lower_abi.c:109-118. */
nir_def *load_attr_ring_srd(nir_builder *b, ResLowerState *st) {
    nir_def *table_va = load_res_table_va(b, st);
    nir_def *srd = ac_nir_load_smem(b, 4u, table_va,
                                    nir_imm_int(b, PHX_RES_TABLE_ATTR_SRD_OFF),
                                    16u, ACCESS_CAN_SPECULATE);
    const unsigned total_params = std::max(1u, st->attr_ring_num_params);
    nir_def *dw1 = nir_channel(b, srd, 1u);
    dw1 = nir_ior_imm(b, dw1, S_008F04_STRIDE(16u * total_params));
    return nir_vector_insert_imm(b, srd, dw1, 1u);
}

nir_def *make_buf_elem_addr(nir_builder *b, ResLowerState *st,
                            nir_def *slot_def, nir_def *byte_off_def) {
    nir_def *base = load_buf_base_va(b, st, slot_def);
    nir_def *off64 = byte_off_def;
    if (off64->bit_size < 64u) {
        off64 = nir_u2u64(b, off64);
    }
    return nir_iadd(b, base, off64);
}

bool lower_metal_buf_io_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data) {
    auto *st = static_cast<ResLowerState *>(data);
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
        struct _nir_global_atomic_indices idx{};
        idx.atomic_op = nir_intrinsic_atomic_op(intr);
        nir_def *res = _nir_build_global_atomic(b, intr->def.bit_size, addr, intr->src[2].ssa, idx);
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_ssbo_atomic_swap: {
        nir_def *addr = make_buf_elem_addr(b, st, intr->src[0].ssa, intr->src[1].ssa);
        struct _nir_global_atomic_swap_indices idx{};
        idx.atomic_op = nir_intrinsic_atomic_op(intr);
        nir_def *res = _nir_build_global_atomic_swap(
            b, intr->def.bit_size, addr, intr->src[2].ssa, intr->src[3].ssa, idx);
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
        /* Dynamic vertex buffer stride (PHX_VTX_STRIDE_DYNAMIC): base = buffer_index * 4. */
        const uint32_t base_off = nir_intrinsic_base(intr);
        nir_def *table_va = load_res_table_va(b, st);
        nir_def *off = nir_iadd_imm(b, nir_u2u64(b, intr->src[0].ssa),
                                    static_cast<uint64_t>(PHX_RES_TABLE_VTX_STRIDE_OFF) +
                                        static_cast<uint64_t>(base_off));
        nir_def *addr = nir_iadd(b, table_va, off);
        nir_def *val = load_global_const_desc(b, addr, intr->def.num_components, 4u);
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_ring_attr_amd: {
        nir_def *srd = load_attr_ring_srd(b, st);
        nir_def_rewrite_uses(&intr->def, srd);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_initial_edgeflags_amd:
    case nir_intrinsic_load_provoking_vtx_in_prim_amd:
    case nir_intrinsic_load_force_vrs_rates_amd:
        nir_def_rewrite_uses(&intr->def, nir_imm_int(b, 0));
        nir_instr_remove(&intr->instr);
        return true;
    case nir_intrinsic_load_base_workgroup_id:
        nir_def_rewrite_uses(&intr->def, nir_imm_zero(b, intr->def.num_components, 32u));
        nir_instr_remove(&intr->instr);
        return true;
    case nir_intrinsic_load_num_vertices_per_primitive_amd:
        nir_def_rewrite_uses(&intr->def,
                             nir_imm_int(b, static_cast<int>(st->num_verts_per_prim)));
        nir_instr_remove(&intr->instr);
        return true;
    case nir_intrinsic_load_rasterization_samples_amd:
        nir_def_rewrite_uses(&intr->def,
                             nir_imm_int(b, static_cast<int>(st->sample_count)));
        nir_instr_remove(&intr->instr);
        return true;
    case nir_intrinsic_load_poly_line_smooth_enabled:
    case nir_intrinsic_load_use_float_frag_coord_xy_amd:
    case nir_intrinsic_load_use_quad_pos_amd:
    case nir_intrinsic_load_use_sample_mask_in_amd:
    case nir_intrinsic_load_cull_any_enabled_amd:
    case nir_intrinsic_load_prim_gen_query_enabled_amd:
    case nir_intrinsic_load_prim_xfb_query_enabled_amd:
    case nir_intrinsic_load_pipeline_stat_query_enabled_amd:
    case nir_intrinsic_load_fully_covered:
        nir_def_rewrite_uses(&intr->def, nir_imm_false(b));
        nir_instr_remove(&intr->instr);
        return true;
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

bool is_supported_gfx_image_dim(enum glsl_sampler_dim dim) {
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

bool resolve_gfx_image_deref(nir_def *deref_def,
                             uint32_t &out_slot,
                             enum glsl_sampler_dim &out_dim,
                             bool &out_is_array,
                             std::string &out_err) {
    if (!deref_def) {
        out_err = "null image deref";
        return false;
    }
    nir_deref_instr *deref = nir_src_as_deref(nir_src_for_ssa(deref_def));
    if (!deref) {
        out_err = "image deref src is not a nir_deref_instr";
        return false;
    }
    if (deref->deref_type != nir_deref_type_var) {
        out_err = "indexed/non-var image deref not supported in GFX";
        return false;
    }
    nir_variable *var = deref->var;
    if (!var || !var->type || !glsl_type_is_image(var->type)) {
        out_err = "image deref variable is not an image type";
        return false;
    }
    out_slot = static_cast<uint32_t>(var->data.binding);
    out_dim = static_cast<enum glsl_sampler_dim>(glsl_get_sampler_dim(var->type));
    out_is_array = glsl_sampler_type_is_array(var->type);
    return true;
}

nir_def *gfx_as_u32_vec(nir_builder *b, nir_def *v) {
    if (v->bit_size == 32u) return v;
    return nir_u2u32(b, v);
}

bool lower_gfx_tex_descriptors_cb(nir_builder *b, nir_instr *instr, void *data) {
    auto *st = static_cast<ResLowerState *>(data);
    if (st->had_error) return false;

    if (instr->type == nir_instr_type_intrinsic) {
        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
        uint32_t slot = 0u;
        enum glsl_sampler_dim dim = GLSL_SAMPLER_DIM_2D;
        bool is_array = false;
        switch (intr->intrinsic) {
        case nir_intrinsic_image_load:
        case nir_intrinsic_image_store:
        case nir_intrinsic_image_size:
        case nir_intrinsic_image_atomic:
        case nir_intrinsic_image_atomic_swap:
            if (!nir_src_is_const(intr->src[0])) {
                st->had_error = true;
                st->error = "dynamic image slot index not supported in GFX";
                return false;
            }
            slot = nir_src_as_uint(intr->src[0]);
            dim = nir_intrinsic_image_dim(intr);
            is_array = nir_intrinsic_image_array(intr);
            break;
        case nir_intrinsic_image_deref_load:
        case nir_intrinsic_image_deref_store:
        case nir_intrinsic_image_deref_size:
        case nir_intrinsic_image_deref_atomic:
        case nir_intrinsic_image_deref_atomic_swap:
            if (!resolve_gfx_image_deref(intr->src[0].ssa, slot, dim, is_array, st->error)) {
                st->had_error = true;
                return false;
            }
            break;
        case nir_intrinsic_bindless_image_load:
        case nir_intrinsic_bindless_image_store:
        case nir_intrinsic_bindless_image_size:
        case nir_intrinsic_bindless_image_atomic:
        case nir_intrinsic_bindless_image_atomic_swap:
            if (intr->src[0].ssa->num_components == 1u && intr->src[0].ssa->bit_size == 64u) {
                dim = nir_intrinsic_image_dim(intr);
                if (!is_supported_gfx_image_dim(dim)) {
                    st->had_error = true;
                    st->error = "unsupported GFX bindless image dim";
                    return false;
                }
                b->cursor = nir_before_instr(instr);
                st->uses_images = true;
                if (dim == GLSL_SAMPLER_DIM_BUF) {
                    nir_intrinsic_set_image_dim(intr, GLSL_SAMPLER_DIM_1D);
                    nir_intrinsic_set_image_array(intr, false);
                }
                nir_def *srd = load_global_const_desc(b, intr->src[0].ssa, 8u, 32u);
                nir_src_rewrite(&intr->src[0], srd);
                nir_intrinsic_set_access(
                    intr, static_cast<gl_access_qualifier>(nir_intrinsic_access(intr) | ACCESS_NON_UNIFORM));
                if (intr->intrinsic == nir_intrinsic_bindless_image_size) {
                    nir_src_rewrite(&intr->src[1], gfx_as_u32_vec(b, intr->src[1].ssa));
                } else {
                    nir_src_rewrite(&intr->src[1], gfx_as_u32_vec(b, intr->src[1].ssa));
                    nir_src_rewrite(&intr->src[2], gfx_as_u32_vec(b, intr->src[2].ssa));
                    if (intr->intrinsic == nir_intrinsic_bindless_image_load) {
                        nir_src_rewrite(&intr->src[3], gfx_as_u32_vec(b, intr->src[3].ssa));
                    } else if (intr->intrinsic == nir_intrinsic_bindless_image_store) {
                        nir_src_rewrite(&intr->src[4], gfx_as_u32_vec(b, intr->src[4].ssa));
                    }
                }
                return true;
            }
            return false;
        default:
            return false;
        }
        if (!is_supported_gfx_image_dim(dim)) {
            st->had_error = true;
            st->error = "unsupported GFX image dim";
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
            nir_def *coord = gfx_as_u32_vec(b, intr->src[1].ssa);
            nir_def *sample_idx = gfx_as_u32_vec(b, intr->src[2].ssa);
            nir_def *lod = gfx_as_u32_vec(b, intr->src[3].ssa);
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
            set_image_write_bit(st->image_write_mask, slot);
            nir_def *coord = gfx_as_u32_vec(b, intr->src[1].ssa);
            nir_def *sample_idx = gfx_as_u32_vec(b, intr->src[2].ssa);
            nir_def *data_val = intr->src[3].ssa;
            nir_def *lod = gfx_as_u32_vec(b, intr->src[4].ssa);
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
            set_image_write_bit(st->image_write_mask, slot);
            nir_def *coord = gfx_as_u32_vec(b, intr->src[1].ssa);
            nir_def *sample_idx = gfx_as_u32_vec(b, intr->src[2].ssa);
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
            set_image_write_bit(st->image_write_mask, slot);
            nir_def *coord = gfx_as_u32_vec(b, intr->src[1].ssa);
            nir_def *sample_idx = gfx_as_u32_vec(b, intr->src[2].ssa);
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
        nir_def *lod = gfx_as_u32_vec(b, intr->src[1].ssa);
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

    if (instr->type != nir_instr_type_tex) return false;
    nir_tex_instr *tex = nir_instr_as_tex(instr);
    st->uses_textures = true;

    b->cursor = nir_before_instr(instr);

    if (tex->op == nir_texop_samples_identical) {
        st->had_error = true;
        st->error = "unsupported nir_texop_samples_identical";
        return false;
    }
    if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF) {
        /* PhxNativeMetal backs MTLTextureTypeTextureBuffer as a 1D Image SRD. */
        tex->sampler_dim = GLSL_SAMPLER_DIM_1D;
        tex->is_array = false;
        if (tex->op == nir_texop_txf &&
            nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0) {
            nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_int(b, 0));
        }
    }

    bool changed = false;

    const int tex_off_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_offset);
    const int tex_hdl_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
    if (tex_hdl_idx < 0) {
        nir_def *dyn_off = (tex_off_idx >= 0) ? tex->src[tex_off_idx].src.ssa : nullptr;
        nir_def *srd = nullptr;
        if (tex->texture_index >= 192u && tex->texture_index < 200u) {
            if (!st->is_ps || dyn_off != nullptr) {
                st->had_error = true;
                st->error = "framebuffer fetch only supports static [[color(0..7)]] in PS";
                return false;
            }
            const uint32_t mrt = tex->texture_index - 192u;
            nir_def *table_va = load_res_table_va(b, st);
            nir_def *addr = nir_iadd_imm(
                b, table_va,
                static_cast<uint64_t>(PHX_RES_TABLE_FBFETCH_SRD_OFF) +
                    static_cast<uint64_t>(mrt) * 32ull);
            srd = load_global_const_desc(b, addr, 8u, 32u);
            st->uses_fb_fetch = true;
            st->fb_fetch_mask |= static_cast<uint8_t>(1u << mrt);
        } else {
            srd = load_tex_srd(b, st, tex->texture_index, dyn_off);
        }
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

bool lower_gfx_tex_descriptors(nir_shader *nir, ResLowerState *st) {
    return nir_shader_instructions_pass(nir, lower_gfx_tex_descriptors_cb,
                                        nir_metadata_control_flow, st);
}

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

/* --------------------------------------------------------------------------
 * Vertex Input Descriptor Validation & Lowering ([[stage_in]] / [[attribute(n)]])
 * -------------------------------------------------------------------------- */
enum class VtxDecodeKind {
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

struct VertexFmtInfo {
    uint32_t elem_bytes = 0u;
    uint32_t elem_align = 1u;
    uint32_t load_nc = 0u;
    uint32_t load_bs = 32u;
    uint32_t comps = 0u;
    bool is_float = false;
    bool is_signed = false;
    VtxDecodeKind kind = VtxDecodeKind::Float32;
};

bool get_vertex_fmt_info(phx_vertex_format_t fmt, VertexFmtInfo &out) {
    out = VertexFmtInfo{};
    switch (fmt) {
    case PHX_VTX_FMT_FLOAT:           out = { 4u, 4u, 1u, 32u, 1u, true,  false, VtxDecodeKind::Float32 }; return true;
    case PHX_VTX_FMT_FLOAT2:          out = { 8u, 4u, 2u, 32u, 2u, true,  false, VtxDecodeKind::Float32 }; return true;
    case PHX_VTX_FMT_FLOAT3:          out = {12u, 4u, 3u, 32u, 3u, true,  false, VtxDecodeKind::Float32 }; return true;
    case PHX_VTX_FMT_FLOAT4:          out = {16u, 4u, 4u, 32u, 4u, true,  false, VtxDecodeKind::Float32 }; return true;
    case PHX_VTX_FMT_HALF:            out = { 2u, 2u, 1u, 16u, 1u, true,  false, VtxDecodeKind::Half16 }; return true;
    case PHX_VTX_FMT_HALF2:           out = { 4u, 2u, 2u, 16u, 2u, true,  false, VtxDecodeKind::Half16 }; return true;
    case PHX_VTX_FMT_HALF3:           out = { 6u, 2u, 3u, 16u, 3u, true,  false, VtxDecodeKind::Half16 }; return true;
    case PHX_VTX_FMT_HALF4:           out = { 8u, 2u, 4u, 16u, 4u, true,  false, VtxDecodeKind::Half16 }; return true;
    case PHX_VTX_FMT_UINT:            out = { 4u, 4u, 1u, 32u, 1u, false, false, VtxDecodeKind::UInt32 }; return true;
    case PHX_VTX_FMT_UINT2:           out = { 8u, 4u, 2u, 32u, 2u, false, false, VtxDecodeKind::UInt32 }; return true;
    case PHX_VTX_FMT_UINT3:           out = {12u, 4u, 3u, 32u, 3u, false, false, VtxDecodeKind::UInt32 }; return true;
    case PHX_VTX_FMT_UINT4:           out = {16u, 4u, 4u, 32u, 4u, false, false, VtxDecodeKind::UInt32 }; return true;
    case PHX_VTX_FMT_INT:             out = { 4u, 4u, 1u, 32u, 1u, false, true,  VtxDecodeKind::Int32 }; return true;
    case PHX_VTX_FMT_INT2:            out = { 8u, 4u, 2u, 32u, 2u, false, true,  VtxDecodeKind::Int32 }; return true;
    case PHX_VTX_FMT_INT3:            out = {12u, 4u, 3u, 32u, 3u, false, true,  VtxDecodeKind::Int32 }; return true;
    case PHX_VTX_FMT_INT4:            out = {16u, 4u, 4u, 32u, 4u, false, true,  VtxDecodeKind::Int32 }; return true;
    case PHX_VTX_FMT_UCHAR:           out = { 1u, 1u, 1u,  8u, 1u, false, false, VtxDecodeKind::UChar }; return true;
    case PHX_VTX_FMT_UCHAR2:          out = { 2u, 1u, 2u,  8u, 2u, false, false, VtxDecodeKind::UChar }; return true;
    case PHX_VTX_FMT_UCHAR3:          out = { 3u, 1u, 3u,  8u, 3u, false, false, VtxDecodeKind::UChar }; return true;
    case PHX_VTX_FMT_UCHAR4:          out = { 4u, 1u, 4u,  8u, 4u, false, false, VtxDecodeKind::UChar }; return true;
    case PHX_VTX_FMT_CHAR:            out = { 1u, 1u, 1u,  8u, 1u, false, true,  VtxDecodeKind::Char }; return true;
    case PHX_VTX_FMT_CHAR2:           out = { 2u, 1u, 2u,  8u, 2u, false, true,  VtxDecodeKind::Char }; return true;
    case PHX_VTX_FMT_CHAR3:           out = { 3u, 1u, 3u,  8u, 3u, false, true,  VtxDecodeKind::Char }; return true;
    case PHX_VTX_FMT_CHAR4:           out = { 4u, 1u, 4u,  8u, 4u, false, true,  VtxDecodeKind::Char }; return true;
    case PHX_VTX_FMT_UCHAR_NORM:      out = { 1u, 1u, 1u,  8u, 1u, true,  false, VtxDecodeKind::UCharNorm }; return true;
    case PHX_VTX_FMT_UCHAR2_NORM:     out = { 2u, 1u, 2u,  8u, 2u, true,  false, VtxDecodeKind::UCharNorm }; return true;
    case PHX_VTX_FMT_UCHAR3_NORM:     out = { 3u, 1u, 3u,  8u, 3u, true,  false, VtxDecodeKind::UCharNorm }; return true;
    case PHX_VTX_FMT_UCHAR4_NORM:     out = { 4u, 1u, 4u,  8u, 4u, true,  false, VtxDecodeKind::UCharNorm }; return true;
    case PHX_VTX_FMT_CHAR_NORM:       out = { 1u, 1u, 1u,  8u, 1u, true,  true,  VtxDecodeKind::CharNorm }; return true;
    case PHX_VTX_FMT_CHAR2_NORM:      out = { 2u, 1u, 2u,  8u, 2u, true,  true,  VtxDecodeKind::CharNorm }; return true;
    case PHX_VTX_FMT_CHAR3_NORM:      out = { 3u, 1u, 3u,  8u, 3u, true,  true,  VtxDecodeKind::CharNorm }; return true;
    case PHX_VTX_FMT_CHAR4_NORM:      out = { 4u, 1u, 4u,  8u, 4u, true,  true,  VtxDecodeKind::CharNorm }; return true;
    case PHX_VTX_FMT_UCHAR4_NORM_BGRA:out = { 4u, 1u, 4u,  8u, 4u, true,  false, VtxDecodeKind::UChar4NormBGRA }; return true;
    case PHX_VTX_FMT_USHORT:          out = { 2u, 2u, 1u, 16u, 1u, false, false, VtxDecodeKind::UShort }; return true;
    case PHX_VTX_FMT_USHORT2:         out = { 4u, 2u, 2u, 16u, 2u, false, false, VtxDecodeKind::UShort }; return true;
    case PHX_VTX_FMT_USHORT3:         out = { 6u, 2u, 3u, 16u, 3u, false, false, VtxDecodeKind::UShort }; return true;
    case PHX_VTX_FMT_USHORT4:         out = { 8u, 2u, 4u, 16u, 4u, false, false, VtxDecodeKind::UShort }; return true;
    case PHX_VTX_FMT_SHORT:           out = { 2u, 2u, 1u, 16u, 1u, false, true,  VtxDecodeKind::Short }; return true;
    case PHX_VTX_FMT_SHORT2:          out = { 4u, 2u, 2u, 16u, 2u, false, true,  VtxDecodeKind::Short }; return true;
    case PHX_VTX_FMT_SHORT3:          out = { 6u, 2u, 3u, 16u, 3u, false, true,  VtxDecodeKind::Short }; return true;
    case PHX_VTX_FMT_SHORT4:          out = { 8u, 2u, 4u, 16u, 4u, false, true,  VtxDecodeKind::Short }; return true;
    case PHX_VTX_FMT_USHORT_NORM:     out = { 2u, 2u, 1u, 16u, 1u, true,  false, VtxDecodeKind::UShortNorm }; return true;
    case PHX_VTX_FMT_USHORT2_NORM:    out = { 4u, 2u, 2u, 16u, 2u, true,  false, VtxDecodeKind::UShortNorm }; return true;
    case PHX_VTX_FMT_USHORT3_NORM:    out = { 6u, 2u, 3u, 16u, 3u, true,  false, VtxDecodeKind::UShortNorm }; return true;
    case PHX_VTX_FMT_USHORT4_NORM:    out = { 8u, 2u, 4u, 16u, 4u, true,  false, VtxDecodeKind::UShortNorm }; return true;
    case PHX_VTX_FMT_SHORT_NORM:      out = { 2u, 2u, 1u, 16u, 1u, true,  true,  VtxDecodeKind::ShortNorm }; return true;
    case PHX_VTX_FMT_SHORT2_NORM:     out = { 4u, 2u, 2u, 16u, 2u, true,  true,  VtxDecodeKind::ShortNorm }; return true;
    case PHX_VTX_FMT_SHORT3_NORM:     out = { 6u, 2u, 3u, 16u, 3u, true,  true,  VtxDecodeKind::ShortNorm }; return true;
    case PHX_VTX_FMT_SHORT4_NORM:     out = { 8u, 2u, 4u, 16u, 4u, true,  true,  VtxDecodeKind::ShortNorm }; return true;
    case PHX_VTX_FMT_UINT1010102_NORM:out = { 4u, 4u, 1u, 32u, 4u, true,  false, VtxDecodeKind::UInt1010102Norm }; return true;
    case PHX_VTX_FMT_INT1010102_NORM: out = { 4u, 4u, 1u, 32u, 4u, true,  true,  VtxDecodeKind::Int1010102Norm }; return true;
    default:
        return false;
    }
}

bool validate_vertex_input_desc(const phx_vertex_input_desc_t *desc, std::string &err) {
    if (!desc) return true;
    if (desc->num_attrs > PHX_GFX_MAX_VERTEX_ATTRS) {
        err = "vertex input num_attrs " + std::to_string(desc->num_attrs) +
              " exceeds max " + std::to_string(PHX_GFX_MAX_VERTEX_ATTRS);
        return false;
    }
    uint32_t seen_mask = 0u;
    for (uint32_t i = 0u; i < desc->num_attrs; ++i) {
        const phx_vertex_attr_t &a = desc->attrs[i];
        if (a.location >= PHX_GFX_MAX_VERTEX_ATTRS) {
            err = "vertex attr location " + std::to_string(a.location) +
                  " exceeds max " + std::to_string(PHX_GFX_MAX_VERTEX_ATTRS - 1u);
            return false;
        }
        if (seen_mask & (1u << a.location)) {
            err = "duplicate vertex attr location " + std::to_string(a.location);
            return false;
        }
        seen_mask |= (1u << a.location);
        if (a.buffer_index >= PHX_GFX_MAX_BUF_SLOTS) {
            err = "vertex attr buffer_index " + std::to_string(a.buffer_index) +
                  " exceeds max " + std::to_string(PHX_GFX_MAX_BUF_SLOTS - 1u);
            return false;
        }
        VertexFmtInfo fi{};
        if (!get_vertex_fmt_info(a.format, fi)) {
            err = "vertex attr location " + std::to_string(a.location) +
                  " has invalid format (" + std::to_string(static_cast<int>(a.format)) + ")";
            return false;
        }
        if (a.step_func != PHX_VTX_STEP_CONSTANT &&
            a.step_func != PHX_VTX_STEP_PER_VERTEX &&
            a.step_func != PHX_VTX_STEP_PER_INSTANCE &&
            a.step_func != PHX_VTX_STEP_PER_PATCH &&
            a.step_func != PHX_VTX_STEP_PER_PATCH_CONTROL_POINT) {
            err = "vertex attr location " + std::to_string(a.location) +
                  " has invalid step_func (" + std::to_string(static_cast<int>(a.step_func)) + ")";
            return false;
        }
    }
    return true;
}

const phx_vertex_attr_t *find_vertex_attr(const phx_vertex_input_desc_t *desc, uint32_t loc) {
    if (!desc) return nullptr;
    for (uint32_t i = 0u; i < desc->num_attrs; ++i) {
        if (desc->attrs[i].location == loc) return &desc->attrs[i];
    }
    return nullptr;
}

/* Helper: load 1x u32 from PhxTessInfo at PHX_RES_TABLE_TESS_INFO_OFF + off. */
nir_def *load_tess_info_u32(nir_builder *b, uint32_t off) {
    struct _nir_load_push_constant_indices pc{};
    pc.base = 128u + off; /* PHX_RES_TABLE_VTX_STRIDE_OFF + 128 == PHX_RES_TABLE_TESS_INFO_OFF */
    pc.range = 4u;
    return _nir_build_load_push_constant(b, 1u, 32u, nir_imm_int(b, 0), pc);
}

/* Helper: load 1x u64 from PhxTessInfo at PHX_RES_TABLE_TESS_INFO_OFF + off. */
nir_def *load_tess_info_u64(nir_builder *b, uint32_t off) {
    struct _nir_load_push_constant_indices pc{};
    pc.base = 128u + off;
    pc.range = 8u;
    nir_def *v = _nir_build_load_push_constant(b, 2u, 32u, nir_imm_int(b, 0), pc);
    nir_def *lo = nir_u2u64(b, nir_channel(b, v, 0u));
    nir_def *hi = nir_ishl_imm(b, nir_u2u64(b, nir_channel(b, v, 1u)), 32);
    return nir_ior(b, lo, hi);
}

/* Helper: load a field from PhxTessVertex[vid0] (32-byte stride, guarded by max_tess_verts). */
nir_def *load_tess_vertex_field(nir_builder *b, uint32_t byte_off, unsigned nc) {
    nir_def *vid0 = _nir_build_load_vertex_id_zero_base(b);
    nir_def *max_verts = load_tess_info_u32(b, 32u);
    nir_def *tess_vb_va = load_tess_info_u64(b, 0u);
    nir_def *ok = nir_iand(b, nir_ine_imm(b, tess_vb_va, 0), nir_ult(b, vid0, max_verts));
    nir_if *nif = nir_push_if(b, ok);
    nir_def *addr = nir_iadd(b, tess_vb_va,
                             nir_iadd_imm(b, nir_ishl_imm(b, nir_u2u64(b, vid0), 5),
                                          static_cast<uint64_t>(byte_off)));
    struct _nir_load_global_indices gidx{};
    gidx.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
    gidx.align_mul = 4u;
    gidx.align_offset = 0u;
    nir_def *val = _nir_build_load_global(b, nc, 32u, addr, gidx);
    nir_push_else(b, nif);
    nir_def *zero = nir_imm_zero(b, nc, 32u);
    nir_pop_if(b, nif);
    return nir_if_phi(b, val, zero);
}

/* Lower VS nir_intrinsic_load_input, load_per_vertex_input, and M9C tessellation
 * sysvals (load_tess_coord, load_primitive_id, and patch load_instance_id).
 * MUST run BEFORE lower_vertex_id_cb and lower_metal_instance_id so that
 * base_vertex and base_instance are each added EXACTLY ONCE. */
bool lower_vertex_inputs(nir_shader *nir,
                         const phx_vertex_input_desc_t *vtx_desc,
                         uint32_t patch_type,
                         bool &out_uses_base_vertex,
                         bool &out_uses_instance_id,
                         bool &out_uses_base_instance,
                         std::string &out_err) {
    const bool is_tess = (patch_type != 0u);
    std::vector<nir_intrinsic_instr *> attr_loads;
    std::vector<nir_intrinsic_instr *> tess_sysvals;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_input ||
                    intr->intrinsic == nir_intrinsic_load_per_vertex_input) {
                    attr_loads.push_back(intr);
                } else if (intr->intrinsic == nir_intrinsic_load_tess_coord ||
                           intr->intrinsic == nir_intrinsic_load_primitive_id ||
                           (is_tess && intr->intrinsic == nir_intrinsic_load_instance_id)) {
                    tess_sysvals.push_back(intr);
                }
            }
        }
    }
    if (attr_loads.empty() && tess_sysvals.empty()) return true;
    if (!attr_loads.empty() && !vtx_desc) {
        out_err = "VS vertex buffer attributes (load_input/load_per_vertex_input) require phx_vertex_input_desc_t";
        return false;
    }

    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_builder b = nir_builder_create(impl);

    for (nir_intrinsic_instr *intr : tess_sysvals) {
        b.cursor = nir_before_instr(&intr->instr);
        nir_def *res = nullptr;
        if (intr->intrinsic == nir_intrinsic_load_tess_coord) {
            res = load_tess_vertex_field(&b, 0u, intr->def.num_components);
        } else if (intr->intrinsic == nir_intrinsic_load_primitive_id) {
            res = load_tess_vertex_field(&b, 12u, 1u);
        } else {
            /* Post-tessellation [[instance_id]] from PhxTessVertex.inst_id (+16). */
            res = load_tess_vertex_field(&b, 16u, 1u);
        }
        nir_def_rewrite_uses(&intr->def, res);
        nir_instr_remove(&intr->instr);
    }
    if (is_tess) {
        out_uses_instance_id = false;
        out_uses_base_instance = false;
    }

    for (nir_intrinsic_instr *intr : attr_loads) {
        const bool is_per_cp = (intr->intrinsic == nir_intrinsic_load_per_vertex_input);
        const nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
        if (sem.location < VERT_ATTRIB_GENERIC0) {
            out_err = "unsupported non-generic VS input location " + std::to_string(sem.location);
            return false;
        }
        const uint32_t attr_loc = static_cast<uint32_t>(sem.location - VERT_ATTRIB_GENERIC0);
        const phx_vertex_attr_t *attr = find_vertex_attr(vtx_desc, attr_loc);
        if (!attr) {
            out_err = "missing vertex attr descriptor for location " + std::to_string(attr_loc);
            return false;
        }
        const nir_src &off_src = is_per_cp ? intr->src[1] : intr->src[0];
        if (!nir_src_is_const(off_src) || nir_src_as_uint(off_src) != 0u) {
            out_err = "dynamic VS input offset not supported at location " + std::to_string(attr_loc);
            return false;
        }
        const unsigned comp_off = nir_intrinsic_component(intr);
        const unsigned out_nc = intr->def.num_components;
        const unsigned out_bs = intr->def.bit_size;
        if (comp_off + out_nc > 4u || (out_bs != 8u && out_bs != 16u && out_bs != 32u)) {
            out_err = "unsupported VS input shape at location " + std::to_string(attr_loc);
            return false;
        }

        VertexFmtInfo fi{};
        if (!get_vertex_fmt_info(attr->format, fi)) {
            out_err = "invalid vertex format at location " + std::to_string(attr_loc);
            return false;
        }

        b.cursor = nir_before_instr(&intr->instr);

        nir_def *elem_idx = nullptr;
        switch (attr->step_func) {
        case PHX_VTX_STEP_CONSTANT:
            elem_idx = nir_imm_int(&b, 0);
            break;
        case PHX_VTX_STEP_PER_VERTEX:
            out_uses_base_vertex = true;
            elem_idx = _nir_build_load_vertex_id(&b);
            break;
        case PHX_VTX_STEP_PER_INSTANCE: {
            nir_def *iid = nullptr;
            if (is_tess) {
                iid = load_tess_vertex_field(&b, 16u, 1u);
            } else {
                out_uses_instance_id = true;
                out_uses_base_instance = true;
                iid = _nir_build_load_instance_id(&b);
            }
            const uint32_t rate = (attr->step_rate == 0u) ? 1u : attr->step_rate;
            elem_idx = (rate > 1u) ? nir_udiv_imm(&b, iid, rate) : iid;
            break;
        }
        case PHX_VTX_STEP_PER_PATCH: {
            nir_def *pid = load_tess_vertex_field(&b, 12u, 1u);
            const uint32_t rate = (attr->step_rate == 0u) ? 1u : attr->step_rate;
            elem_idx = (rate > 1u) ? nir_udiv_imm(&b, pid, rate) : pid;
            break;
        }
        case PHX_VTX_STEP_PER_PATCH_CONTROL_POINT: {
            nir_def *pid = load_tess_vertex_field(&b, 12u, 1u);
            nir_def *cp_idx = is_per_cp ? intr->src[0].ssa : nir_imm_int(&b, 0);
            nir_def *num_cp = load_tess_info_u32(&b, 20u);
            nir_def *raw_slot = nir_iadd(&b, nir_imul(&b, pid, num_cp), cp_idx);
            nir_def *idx_type = load_tess_info_u32(&b, 16u);
            nir_def *cp_idx_va = load_tess_info_u64(&b, 8u);
            nir_def *cp_idx_cnt = load_tess_info_u32(&b, 24u);

            nir_def *is_indexed = nir_iand(&b, nir_ine_imm(&b, idx_type, 0),
                                           nir_ine_imm(&b, cp_idx_va, 0));
            nir_if *idx_if = nir_push_if(&b, is_indexed);
            nir_def *in_cnt = nir_ult(&b, raw_slot, cp_idx_cnt);
            nir_if *cnt_if = nir_push_if(&b, in_cnt);
            nir_def *is_u16 = nir_ieq_imm(&b, idx_type, 1);
            nir_if *w_if = nir_push_if(&b, is_u16);
            nir_def *addr16 = nir_iadd(&b, cp_idx_va,
                                       nir_ishl_imm(&b, nir_u2u64(&b, raw_slot), 1));
            struct _nir_load_global_indices g16{};
            g16.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            g16.align_mul = 2u;
            nir_def *v16 = nir_u2u32(&b, _nir_build_load_global(&b, 1u, 16u, addr16, g16));
            nir_push_else(&b, w_if);
            nir_def *addr32 = nir_iadd(&b, cp_idx_va,
                                       nir_ishl_imm(&b, nir_u2u64(&b, raw_slot), 2));
            struct _nir_load_global_indices g32{};
            g32.access = static_cast<gl_access_qualifier>(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            g32.align_mul = 4u;
            nir_def *v32 = _nir_build_load_global(&b, 1u, 32u, addr32, g32);
            nir_pop_if(&b, w_if);
            nir_def *loaded_cp = nir_if_phi(&b, v16, v32);
            nir_push_else(&b, cnt_if);
            nir_def *oob_cp = nir_imm_int(&b, 0);
            nir_pop_if(&b, cnt_if);
            nir_def *indexed_cp = nir_if_phi(&b, loaded_cp, oob_cp);
            nir_push_else(&b, idx_if);
            nir_pop_if(&b, idx_if);
            nir_def *cp_elem = nir_if_phi(&b, indexed_cp, raw_slot);
            const uint32_t rate = (attr->step_rate == 0u) ? 1u : attr->step_rate;
            elem_idx = (rate > 1u) ? nir_udiv_imm(&b, cp_elem, rate) : cp_elem;
            break;
        }
        default:
            out_err = "invalid vertex step_func at location " + std::to_string(attr_loc);
            return false;
        }

        /* 64-bit overflow-safe byte offset and bounds check against res_table buffer size. */
        nir_def *idx64 = nir_u2u64(&b, elem_idx);
        nir_def *stride64 = nullptr;
        uint32_t align_mul = 1u;
        if (attr->stride == PHX_VTX_STRIDE_DYNAMIC) {
            struct _nir_load_push_constant_indices pc_idx{};
            pc_idx.base = attr->buffer_index * 4u;
            pc_idx.range = 4u;
            nir_def *dyn_stride32 = _nir_build_load_push_constant(&b, 1u, 32u, nir_imm_int(&b, 0), pc_idx);
            stride64 = nir_u2u64(&b, dyn_stride32);
            align_mul = 1u;
        } else {
            stride64 = nir_imm_int64(&b, static_cast<uint64_t>(attr->stride));
            const uint32_t combined_align = attr->offset | attr->stride;
            if (fi.elem_align >= 4u && (combined_align & 3u) == 0u) align_mul = 4u;
            else if (fi.elem_align >= 2u && (combined_align & 1u) == 0u) align_mul = 2u;
        }
        nir_def *byte_off64 = nir_iadd_imm(&b, nir_imul(&b, idx64, stride64),
                                           static_cast<uint64_t>(attr->offset));
        nir_def *end_off64 = nir_iadd_imm(&b, byte_off64, static_cast<uint64_t>(fi.elem_bytes));

        struct _nir_get_ssbo_size_indices sz_idx{};
        nir_def *buf_size_u32 = _nir_build_get_ssbo_size(
            &b, 32u, nir_imm_int(&b, static_cast<int>(attr->buffer_index)), sz_idx);
        nir_def *buf_size64 = nir_u2u64(&b, buf_size_u32);
        nir_def *in_bounds = nir_iand(&b,
            nir_uge(&b, end_off64, byte_off64),
            nir_uge(&b, buf_size64, end_off64));

        nir_if *nif = nir_push_if(&b, in_bounds);
        /* Safe truncation: in_bounds proves end_off64 <= buf_size64 <= UINT32_MAX. */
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

        /* Metal Shading Language Spec Table 5.4: integer MTLVertexFormats (Char/UChar/
         * Short/UShort/Int/UInt) bound to float/half [[attribute(n)]] shader inputs MUST
         * undergo automatic integer-to-float conversion (i2f32/u2f32), and missing .w
         * defaults to 1.0f for float/half attributes vs 1 for integer attributes. */
        const nir_alu_type dst_type = nir_intrinsic_dest_type(intr);
        const nir_alu_type dst_base = nir_alu_type_get_base_type(dst_type);
        const bool dst_is_float =
            (dst_base == nir_type_float) ||
            (dst_base == nir_type_invalid && fi.is_float);
        const bool dst_is_sint =
            (dst_base == nir_type_int) ||
            (dst_base == nir_type_invalid && !fi.is_float && fi.is_signed);
        const bool dst_is_uint =
            (dst_base == nir_type_uint) ||
            (dst_base == nir_type_invalid && !fi.is_float && !fi.is_signed);

        nir_def *one32 = dst_is_float ? nir_imm_float(&b, 1.0f) : nir_imm_int(&b, 1);
        nir_def *zero32 = nir_imm_int(&b, 0);
        nir_def *comps[4] = {zero32, zero32, zero32, one32};

        switch (fi.kind) {
        case VtxDecodeKind::Float32:
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = nir_channel(&b, raw, c);
            }
            break;
        case VtxDecodeKind::UInt32:
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, raw, c);
                comps[c] = dst_is_float ? nir_u2f32(&b, v) : v;
            }
            break;
        case VtxDecodeKind::Int32:
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, raw, c);
                comps[c] = dst_is_float ? nir_i2f32(&b, v) : v;
            }
            break;
        case VtxDecodeKind::Half16: {
            nir_def *f32 = nir_f2f32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = nir_channel(&b, f32, c);
            }
            break;
        }
        case VtxDecodeKind::UChar:
        case VtxDecodeKind::UShort: {
            nir_def *u32 = nir_u2u32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, u32, c);
                comps[c] = dst_is_float ? nir_u2f32(&b, v) : v;
            }
            break;
        }
        case VtxDecodeKind::Char:
        case VtxDecodeKind::Short: {
            nir_def *i32 = nir_i2i32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                nir_def *v = nir_channel(&b, i32, c);
                comps[c] = dst_is_float ? nir_i2f32(&b, v) : v;
            }
            break;
        }
        case VtxDecodeKind::UCharNorm: {
            constexpr float kInv255 = 1.0f / 255.0f;
            nir_def *u32 = nir_u2u32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, c)), kInv255);
            }
            break;
        }
        case VtxDecodeKind::UChar4NormBGRA: {
            constexpr float kInv255 = 1.0f / 255.0f;
            nir_def *u32 = nir_u2u32(&b, raw);
            nir_def *b_c = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 0u)), kInv255);
            nir_def *g_c = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 1u)), kInv255);
            nir_def *r_c = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 2u)), kInv255);
            nir_def *a_c = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, 3u)), kInv255);
            comps[0] = r_c; comps[1] = g_c; comps[2] = b_c; comps[3] = a_c;
            break;
        }
        case VtxDecodeKind::CharNorm: {
            constexpr float kInv127 = 1.0f / 127.0f;
            nir_def *i32 = nir_i2i32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = nir_fmax(&b,
                    nir_fmul_imm(&b, nir_i2f32(&b, nir_channel(&b, i32, c)), kInv127),
                    nir_imm_float(&b, -1.0f));
            }
            break;
        }
        case VtxDecodeKind::UShortNorm: {
            constexpr float kInv65535 = 1.0f / 65535.0f;
            nir_def *u32 = nir_u2u32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = nir_fmul_imm(&b, nir_u2f32(&b, nir_channel(&b, u32, c)), kInv65535);
            }
            break;
        }
        case VtxDecodeKind::ShortNorm: {
            constexpr float kInv32767 = 1.0f / 32767.0f;
            nir_def *i32 = nir_i2i32(&b, raw);
            for (unsigned c = 0u; c < fi.comps; ++c) {
                comps[c] = nir_fmax(&b,
                    nir_fmul_imm(&b, nir_i2f32(&b, nir_channel(&b, i32, c)), kInv32767),
                    nir_imm_float(&b, -1.0f));
            }
            break;
        }
        case VtxDecodeKind::UInt1010102Norm: {
            constexpr float kInv1023 = 1.0f / 1023.0f;
            constexpr float kInv3 = 1.0f / 3.0f;
            comps[0] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw,  0u, 10u)), kInv1023);
            comps[1] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw, 10u, 10u)), kInv1023);
            comps[2] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw, 20u, 10u)), kInv1023);
            comps[3] = nir_fmul_imm(&b, nir_u2f32(&b, nir_ubfe_imm(&b, raw, 30u,  2u)), kInv3);
            break;
        }
        case VtxDecodeKind::Int1010102Norm: {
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
        (void)dst_is_uint;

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

/* Reject unsupported image atomics/samples and VS vertex-attribute inputs cleanly. */
bool scan_unsupported_gfx_ops(nir_shader *nir, bool is_vs, bool allow_vs_load_input,
                              bool &out_uses_tex,
                              bool &out_uses_images,
                              bool &out_uses_instance_id,
                              bool &out_uses_base_vertex,
                              bool &out_uses_base_instance,
                              std::string &out_err) {
    out_uses_tex = false;
    out_uses_images = false;
    out_uses_instance_id = false;
    out_uses_base_vertex = false;
    out_uses_base_instance = false;

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    out_uses_tex = true;
                    continue;
                }
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                case nir_intrinsic_image_load:
                case nir_intrinsic_image_store:
                case nir_intrinsic_image_size:
                case nir_intrinsic_image_atomic:
                case nir_intrinsic_image_atomic_swap:
                case nir_intrinsic_image_deref_load:
                case nir_intrinsic_image_deref_store:
                case nir_intrinsic_image_deref_size:
                case nir_intrinsic_image_deref_atomic:
                case nir_intrinsic_image_deref_atomic_swap:
                    out_uses_images = true;
                    break;
                case nir_intrinsic_bindless_image_load:
                case nir_intrinsic_bindless_image_store:
                case nir_intrinsic_bindless_image_size:
                case nir_intrinsic_bindless_image_atomic:
                case nir_intrinsic_bindless_image_atomic_swap:
                    if (intr->src[0].ssa &&
                        ((intr->src[0].ssa->num_components == 1u && intr->src[0].ssa->bit_size == 64u) ||
                         (intr->src[0].ssa->num_components == 8u && intr->src[0].ssa->bit_size == 32u))) {
                        out_uses_images = true;
                        break;
                    }
                    out_err = std::string("unsupported bindless image handle in GFX: ") +
                              nir_intrinsic_infos[intr->intrinsic].name;
                    return false;
                case nir_intrinsic_image_samples:
                case nir_intrinsic_image_deref_samples:
                case nir_intrinsic_bindless_image_samples:
                    out_err = std::string("unsupported image intrinsic in GFX: ") +
                              nir_intrinsic_infos[intr->intrinsic].name;
                    return false;
                case nir_intrinsic_load_input:
                case nir_intrinsic_load_per_vertex_input:
                    if (is_vs && !allow_vs_load_input) {
                        out_err = "VS vertex buffer attributes (load_input/load_per_vertex_input) require phx_vertex_input_desc_t";
                        return false;
                    }
                    break;
                case nir_intrinsic_load_instance_id:
                    out_uses_instance_id = true;
                    out_uses_base_instance = true;
                    break;
                case nir_intrinsic_load_first_vertex:
                case nir_intrinsic_load_vertex_id:
                case nir_intrinsic_load_base_vertex:
                    out_uses_base_vertex = true;
                    break;
                case nir_intrinsic_load_base_instance:
                    out_uses_base_instance = true;
                    break;
                case nir_intrinsic_load_barycentric_at_sample:
                case nir_intrinsic_load_barycentric_at_offset:
                    break;
                case nir_intrinsic_load_ring_attr_amd:
                    break;
                default:
                    break;
                }
            }
        }
    }
    return true;
}

/* Convert nir_intrinsic_load_vertex_id -> load_vertex_id_zero_base + load_first_vertex,
 * and nir_intrinsic_load_base_vertex -> load_first_vertex (which maps to args.base_vertex). */
bool lower_vertex_id_cb(nir_builder *b, nir_intrinsic_instr *intr, void *) {
    if (intr->intrinsic == nir_intrinsic_load_base_vertex) {
        b->cursor = nir_before_instr(&intr->instr);
        nir_intrinsic_instr *first_vtx =
            nir_intrinsic_instr_create(b->shader, nir_intrinsic_load_first_vertex);
        nir_def_init(&first_vtx->instr, &first_vtx->def, 1u, 32u);
        nir_builder_instr_insert(b, &first_vtx->instr);
        nir_def_rewrite_uses(&intr->def, &first_vtx->def);
        nir_instr_remove(&intr->instr);
        return true;
    }
    if (intr->intrinsic != nir_intrinsic_load_vertex_id) return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *vid0 = _nir_build_load_vertex_id_zero_base(b);
    nir_intrinsic_instr *first_vtx =
        nir_intrinsic_instr_create(b->shader, nir_intrinsic_load_first_vertex);
    nir_def_init(&first_vtx->instr, &first_vtx->def, 1u, 32u);
    nir_builder_instr_insert(b, &first_vtx->instr);
    nir_def *res = nir_iadd(b, vid0, &first_vtx->def);
    nir_def_rewrite_uses(&intr->def, res);
    nir_instr_remove(&intr->instr);
    return true;
}

/* Metal [[instance_id]] includes baseInstance; hardware VGPR instance_id is 0-based
 * since VGT_INSTANCE_BASE_ID is 0. Collect matching intrinsics first to avoid recursing. */
void lower_metal_instance_id(nir_shader *nir) {
    nir_foreach_function_impl(impl, nir) {
        std::vector<nir_intrinsic_instr *> to_lower;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_instance_id) {
                    to_lower.push_back(intr);
                }
            }
        }
        if (to_lower.empty()) continue;
        nir_builder b = nir_builder_create(impl);
        for (nir_intrinsic_instr *intr : to_lower) {
            b.cursor = nir_before_instr(&intr->instr);
            nir_intrinsic_instr *iid0 =
                nir_intrinsic_instr_create(nir, nir_intrinsic_load_instance_id);
            nir_def_init(&iid0->instr, &iid0->def, 1u, 32u);
            nir_builder_instr_insert(&b, &iid0->instr);

            nir_intrinsic_instr *base_inst =
                nir_intrinsic_instr_create(nir, nir_intrinsic_load_base_instance);
            nir_def_init(&base_inst->instr, &base_inst->def, 1u, 32u);
            nir_builder_instr_insert(&b, &base_inst->instr);

            nir_def *sum = nir_iadd(&b, &iid0->def, &base_inst->def);
            nir_def_rewrite_uses(&intr->def, sum);
            nir_instr_remove(&intr->instr);
        }
        nir_progress(true, impl, nir_metadata_control_flow);
    }
}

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
    case nir_intrinsic_load_helper_invocation:
        return true;
    default:
        return false;
    }
}

bool scan_nir_uses_subgroup_ops(nir_shader *nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (is_subgroup_or_quad_intrinsic(intr->intrinsic)) {
                    return true;
                }
            }
        }
    }
    return false;
}

void run_gfx11_backend_nir_passes(nir_shader *nir, uint32_t wave_size = kNggWaveSize) {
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
        .allow_fp16 = true,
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
}

void clean_unsupported_barriers(nir_shader *nir) {
    nir_shader_intrinsics_pass(
        nir,
        [](nir_builder *, nir_intrinsic_instr *intr, void *) -> bool {
            if (intr->intrinsic != nir_intrinsic_barrier) return false;
            const unsigned sem = nir_intrinsic_memory_semantics(intr);
            const unsigned cleaned = sem & ~(NIR_MEMORY_MAKE_AVAILABLE | NIR_MEMORY_MAKE_VISIBLE);
            if (cleaned != sem) {
                nir_intrinsic_set_memory_semantics(intr, static_cast<nir_memory_semantics>(cleaned));
                return true;
            }
            return false;
        },
        nir_metadata_all, nullptr);
}

bool check_nir_supported_gfx_post_lower(nir_shader *nir, bool is_vs, std::string &err) {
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
                        err = "unlowered nir_texop_descriptor_amd";
                        return false;
                    }
                    continue;
                }
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                case nir_intrinsic_load_input:
                case nir_intrinsic_load_per_vertex_input:
                case nir_intrinsic_load_tess_coord:
                    if (is_vs) {
                        err = std::string("unlowered VS input/tess intrinsic before ACO: ") +
                              nir_intrinsic_infos[intr->intrinsic].name;
                        return false;
                    }
                    break;
                case nir_intrinsic_load_deref:
                case nir_intrinsic_store_deref:
                case nir_intrinsic_copy_deref:
                case nir_intrinsic_load_base_vertex:
                case nir_intrinsic_load_base_workgroup_id:
                case nir_intrinsic_load_sample_pos:
                case nir_intrinsic_load_color0_amd:
                case nir_intrinsic_load_color1_amd:
                case nir_intrinsic_load_ring_esgs_amd:
                case nir_intrinsic_load_ring_gsvs_amd:
                case nir_intrinsic_load_ring_tess_factors_amd:
                case nir_intrinsic_load_ring_tess_offchip_amd:
                case nir_intrinsic_load_ring_es2gs_offset_amd:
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
                    err = std::string("unlowered ABI intrinsic: ") +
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

bool alloc_code_and_disasm(const AcoCapture &cap, bool capture_disasm,
                           uint32_t **out_code, char **out_disasm) {
    const size_t code_bytes = cap.code.size() * sizeof(uint32_t);
    uint32_t *code_copy = static_cast<uint32_t *>(malloc(code_bytes));
    if (!code_copy) return false;
    memcpy(code_copy, cap.code.data(), code_bytes);

    char *disasm_copy = nullptr;
    if (capture_disasm && !cap.disasm.empty()) {
        disasm_copy = static_cast<char *>(malloc(cap.disasm.size() + 1u));
        if (!disasm_copy) {
            free(code_copy);
            return false;
        }
        memcpy(disasm_copy, cap.disasm.data(), cap.disasm.size());
        disasm_copy[cap.disasm.size()] = '\0';
    }
    *out_code = code_copy;
    *out_disasm = disasm_copy;
    return true;
}

/* --------------------------------------------------------------------------
 * Compile NIR Vertex Shader -> GFX11 NGG (merged ES/GS) ISA via ACO
 * -------------------------------------------------------------------------- */
int compile_nir_ngg_vs(const ac_compiler_info *comp_info,
                       nir_shader *nir_in,
                       const phx_vertex_input_desc_t *vtx_desc,
                       bool capture_disasm,
                       const char *label,
                       phx_compiled_vs_t *out_vs,
                       uint32_t num_verts_per_prim = 3u,
                       const std::unordered_map<uint32_t, std::string> *vs_output_names = nullptr,
                       uint32_t patch_type = 0u,
                       uint32_t patch_control_points = 0u) {
    /* Ownership of nir_in is ALWAYS consumed by this function. */
    NirGuard nir_guard(nir_in);
    nir_shader *nir = nir_guard.get();
    if (!nir || !out_vs) {
        return EINVAL;
    }
    if (num_verts_per_prim < 1u || num_verts_per_prim > 3u) {
        set_err(out_vs, "VS %s: invalid num_verts_per_prim %u (expected 1, 2, or 3)",
                label, num_verts_per_prim);
        return EINVAL;
    }
    const enum mesa_prim input_prim =
        (num_verts_per_prim == 1u) ? MESA_PRIM_POINTS :
        (num_verts_per_prim == 2u) ? MESA_PRIM_LINES :
                                     MESA_PRIM_TRIANGLES;
    const uint32_t vgt_gs_out_prim_type =
        (num_verts_per_prim == 1u) ? V_028A6C_POINTLIST :
        (num_verts_per_prim == 2u) ? V_028A6C_LINESTRIP :
                                     V_028A6C_TRISTRIP;

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    NIR_PASS(_, nir, nir_split_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_continue_constructs);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), 64u);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_remove_dead_variables,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), nullptr);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    if ((nir->info.outputs_written & VARYING_BIT_POS) == 0u) {
        set_err(out_vs, "VS %s does not write VARYING_SLOT_POS", label);
        return ENOTSUP;
    }

    /* Check for unsupported ops & detect system value usage. */
    bool uses_tex = false;
    bool uses_images = false;
    bool uses_instance_id = false;
    bool uses_base_vertex = false;
    bool uses_base_instance = false;
    std::string scan_err;
    if (!validate_vertex_input_desc(vtx_desc, scan_err)) {
        set_err(out_vs, "VS %s: %s", label, scan_err.c_str());
        return EINVAL;
    }
    if (!scan_unsupported_gfx_ops(nir, /*is_vs=*/true, /*allow_vs_load_input=*/(vtx_desc != nullptr),
                                  uses_tex, uses_images, uses_instance_id,
                                  uses_base_vertex, uses_base_instance, scan_err)) {
        set_err(out_vs, "VS %s: %s", label, scan_err.c_str());
        return ENOTSUP;
    }

    /* Lower VS [[stage_in]] load_input/load_per_vertex_input and M9C tess sysvals
     * BEFORE lower_vertex_id_cb and lower_metal_instance_id so base_vertex and
     * base_instance are added once. */
    if (!lower_vertex_inputs(nir, vtx_desc, patch_type, uses_base_vertex, uses_instance_id,
                             uses_base_instance, scan_err)) {
        set_err(out_vs, "VS %s: %s", label, scan_err.c_str());
        return ENOTSUP;
    }

    if (uses_base_vertex) {
        NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vertex_id_cb,
                 nir_metadata_control_flow, nullptr);
    }
    if (uses_instance_id) {
        lower_metal_instance_id(nir);
    }

    /* Build param export mapping (VARYING_SLOT_* -> contiguous param index 0..31). */
    uint8_t vs_output_param_offset[NUM_TOTAL_VARYING_SLOTS];
    memset(vs_output_param_offset, AC_EXP_PARAM_UNDEFINED, sizeof(vs_output_param_offset));

    uint64_t builtin_pos_mask = VARYING_BIT_POS | VARYING_BIT_PSIZ |
                                VARYING_BIT_LAYER | VARYING_BIT_VIEWPORT |
                                VARYING_BIT_CLIP_DIST0 | VARYING_BIT_CLIP_DIST1 |
                                VARYING_BIT_CULL_DIST0 | VARYING_BIT_CULL_DIST1 |
                                VARYING_BIT_EDGE;
    uint64_t param_mask = nir->info.outputs_written & ~builtin_pos_mask;
    uint32_t num_param_exports = 0u;
    for (unsigned slot = 0u; slot < 64u; ++slot) {
        if ((param_mask & (1ULL << slot)) == 0ULL) continue;
        if (num_param_exports >= PHX_GFX_MAX_VARYINGS) {
            set_err(out_vs, "VS %s exports >32 params", label);
            return ENOTSUP;
        }
        vs_output_param_offset[slot] = static_cast<uint8_t>(num_param_exports);
        out_vs->param_slots[num_param_exports] = slot;
        if (vs_output_names) {
            auto nit = vs_output_names->find(slot);
            if (nit != vs_output_names->end() && !nit->second.empty()) {
                snprintf(out_vs->param_names[num_param_exports],
                         sizeof(out_vs->param_names[num_param_exports]),
                         "%s", nit->second.c_str());
            }
        }
        ++num_param_exports;
    }

    const bool writes_psiz = (nir->info.outputs_written & VARYING_BIT_PSIZ) != 0ULL;
    const bool writes_layer = (nir->info.outputs_written & VARYING_BIT_LAYER) != 0ULL;
    const bool writes_viewport = (nir->info.outputs_written & VARYING_BIT_VIEWPORT) != 0ULL;
    const bool writes_misc_vec = writes_psiz || writes_layer || writes_viewport;
    uint32_t num_pos_exports = 1u + (writes_misc_vec ? 1u : 0u);

    /* Separate clip/cull masks matching radv_get_num_pos_exports (radv_shader.c:1641-1653). */
    const unsigned num_clip = nir->info.clip_distance_array_size;
    const unsigned num_cull = nir->info.cull_distance_array_size;
    if (num_clip > 8u || num_cull > 8u || (num_clip + num_cull) > 8u) {
        set_err(out_vs, "VS %s clip+cull distance count %u+%u exceeds 8",
                label, num_clip, num_cull);
        return ENOTSUP;
    }
    const uint8_t clip_dist_mask = static_cast<uint8_t>((1u << num_clip) - 1u);
    const uint8_t cull_dist_mask = static_cast<uint8_t>(((1u << num_cull) - 1u) << num_clip);
    const uint8_t clip_cull_mask = static_cast<uint8_t>(clip_dist_mask | cull_dist_mask);
    if (clip_cull_mask != 0u) {
        num_pos_exports += (clip_cull_mask & 0xf0u) ? 2u : 1u;
    }

    /* Setup GFX11 NGG (merged ES/GS) ac_shader_args matching radv_shader_args.c:600-611,785-861. */
    ac_shader_args args{};
    /* s[0:1]: hardware system slot (SPI_SHADER_USER_DATA_ADDR_LO/HI_GS). */
    ac_add_arg(&args, AC_ARG_SGPR, 2u, AC_ARG_CONST_ADDR, &args.ring_offsets);
    /* s2..s7: merged ES/GS system SGPRs. */
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.gs_tg_info);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.merged_wave_info);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.tess_offchip_offset);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.gs_attr_offset);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, nullptr); /* s6 */
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, nullptr); /* s7 */
    /* s[8:9]: USER_SGPR 0..1 (SPI_SHADER_USER_DATA_GS_0..1) = res_table_va. */
    ac_arg res_table_arg{};
    ac_add_arg(&args, AC_ARG_SGPR, 2u, AC_ARG_CONST_ADDR, &res_table_arg);
    if (uses_base_vertex) {
        ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.base_vertex);
    }
    if (uses_base_instance) {
        ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.start_instance);
    }
    const uint32_t user_sgpr_count = args.num_sgprs_used - 8u;
    if (user_sgpr_count > kMaxUserSgprs) {
        set_err(out_vs, "VS %s user_sgpr_count %u exceeds 16", label, user_sgpr_count);
        return ENOTSUP;
    }

    /* VGPRs matching radv_shader_args.c:846-856 and declare_vs_input_vgprs:219-256. */
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.gs_vtx_offset[0]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.gs_vtx_offset[1]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.gs_prim_id);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.gs_invocation_id);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.gs_vtx_offset[2]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.vertex_id);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, nullptr); /* user vgpr 0 */
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, nullptr); /* user vgpr 1 */
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.instance_id);

    /* Lower vertex shader to GFX11 NGG (no-GS). */
    ac_nir_lower_ngg_options ngg_opts{};
    ngg_opts.compiler_info = comp_info;
    ngg_opts.max_workgroup_size = kNggMaxWgSize;
    ngg_opts.wave_size = kNggWaveSize;
    ngg_opts.export_clipdist_mask = clip_cull_mask;
    ngg_opts.vs_output_param_offset = vs_output_param_offset;
    ngg_opts.has_param_exports = (num_param_exports > 0u);
    ngg_opts.disable_streamout = true;
    ngg_opts.num_vertices_per_primitive = num_verts_per_prim;
    ngg_opts.early_prim_export = true;
    ngg_opts.passthrough = false;
    ngg_opts.can_cull = (num_verts_per_prim < 3u) ? false : false;

    uint32_t lds_vertex_size = 0u;
    uint8_t lds_scratch_size = 0u;
    NIR_PASS(_, nir, ac_nir_lower_ngg_nogs, &ngg_opts, &lds_vertex_size, &lds_scratch_size);

    ac_ngg_subgroup_info ngg_info{};
    if (!ac_ngg_compute_subgroup_info(GFX11, MESA_SHADER_VERTEX, /*is_gs=*/false,
                                      input_prim, /*gs_vertices_out=*/0u,
                                      /*gs_invocations=*/1u, kNggMaxWgSize,
                                      kNggHwMaxWgSize, kNggWaveSize,
                                      /*esgs_vertex_stride=*/0u, lds_vertex_size,
                                      lds_scratch_size, /*tess_turns_off_ngg=*/false,
                                      /*max_esgs_lds_padding=*/0u, &ngg_info)) {
        set_err(out_vs, "VS %s: ac_ngg_compute_subgroup_info failed", label);
        return EIO;
    }

    const uint32_t ngg_lds_bytes = static_cast<uint32_t>(lds_scratch_size) +
                                   lds_vertex_size * ngg_info.hw_max_esverts;
    const unsigned wg_size = ac_compute_ngg_workgroup_size(
        ngg_info.hw_max_esverts, ngg_info.max_gsprims, ngg_info.max_out_verts, 1u);

    if (ngg_lds_bytes > kMaxLdsBytes) {
        set_err(out_vs, "VS %s NGG LDS %u exceeds Phoenix limit %u",
                label, ngg_lds_bytes, kMaxLdsBytes);
        return ENOTSUP;
    }

    /* Lower Metal buffer IO, attr ring SRD, and texture descriptors. */
    ResLowerState res_st{};
    res_st.args = &args;
    res_st.res_table_arg = res_table_arg;
    res_st.attr_ring_num_params = std::max(1u, num_param_exports);
    res_st.num_verts_per_prim = num_verts_per_prim;
    nir_shader_intrinsics_pass(nir, lower_metal_buf_io_cb, nir_metadata_none, &res_st);
    if (!res_st.had_error && (uses_tex || uses_images)) {
        lower_gfx_tex_descriptors(nir, &res_st);
        NIR_PASS(_, nir, ac_nir_lower_resinfo, GFX11);
        nir_shader_instructions_pass(nir, lower_descriptor_amd_identity_cb,
                                     nir_metadata_control_flow, nullptr);
        ac_nir_lower_tex_coords_options tc_opts{};
        tc_opts.gfx_level = GFX11;
        tc_opts.lower_array_layer_round_even = true;
        NIR_PASS(_, nir, ac_nir_lower_tex_coords, &tc_opts);
    }
    if (res_st.had_error) {
        set_err(out_vs, "VS %s descriptor lowering failed: %s", label, res_st.error.c_str());
        return ENOTSUP;
    }

    /* Backend lowering & SMEM flagging.
     * Match Mesa radv_pipeline.c:530-550: flag SMEM BEFORE ac_nir_lower_mem_access_bit_sizes
     * so 8/16-bit and misaligned SMEM loads widen to 4B-aligned s_load_dword + shifts. */
    run_gfx11_backend_nir_passes(nir);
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
        .hw_stage = AC_HW_NEXT_GEN_GEOMETRY_SHADER,
        .wave_size = kNggWaveSize,
        .workgroup_size = wg_size,
        .use_llvm = false,
        .load_grid_size_from_user_sgpr = false,
    };
    NIR_PASS(_, nir, ac_nir_lower_intrinsics_to_args, &args, &lita_opts);
    clean_unsupported_barriers(nir);
    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);
    nir_divergence_analysis(nir);

    std::string post_err;
    if (!check_nir_supported_gfx_post_lower(nir, /*is_vs=*/true, post_err)) {
        set_err(out_vs, "VS %s: %s", label, post_err.c_str());
        return ENOTSUP;
    }

    /* Invoke ACO. */
    aco_compiler_options aco_opts{};
    aco_opts.compiler_info = comp_info;
    aco_opts.record_asm = capture_disasm;
    aco_opts.record_ir = false;
    aco_opts.record_stats = false;
    aco_opts.wgp_mode = false;
    aco_opts.is_opengl = false;
    aco_opts.family = CHIP_PHOENIX;
    aco_opts.gfx_level = GFX11;
    aco_opts.address32_hi = 0u;

    aco_shader_info aco_info{};
    aco_info.hw_stage = AC_HW_NEXT_GEN_GEOMETRY_SHADER;
    aco_info.wave_size = kNggWaveSize;
    aco_info.workgroup_size = wg_size;
    aco_info.lds_size = ngg_lds_bytes;
    aco_info.schedule_ngg_pos_exports = true;

    AcoCapture cap{};
    void *priv = &cap;
    aco_compile_shader(&aco_opts, &aco_info, 1u, &nir, &args, aco_binary_cb, &priv);

    if (cap.oom) {
        set_err(out_vs, "VS %s: OOM in ACO binary callback", label);
        return ENOMEM;
    }
    if (!cap.called || cap.code.empty()) {
        set_err(out_vs, "VS %s: aco_compile_shader produced empty binary", label);
        return EIO;
    }
    uint32_t scratch_bytes_per_wave = cap.config.scratch_bytes_per_wave;
    if (scratch_bytes_per_wave > 0u) {
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE) {
            set_err(out_vs, "VS %s requires %u B/wave scratch (exceeds %u B limit)", label,
                    scratch_bytes_per_wave, PHX_MAX_SCRATCH_BYTES_PER_WAVE);
            return ENOTSUP;
        }
        /* GFX11 SPI_TMPRING_SIZE.WAVESIZE granularity is 256 bytes (shift=8). */
        scratch_bytes_per_wave = (scratch_bytes_per_wave + 255u) & ~255u;
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE ||
            (scratch_bytes_per_wave >> 8u) > 0x3FFFFu) {
            set_err(out_vs, "VS %s scratch wavesize overflow (%u B/wave)",
                    label, scratch_bytes_per_wave);
            return ENOTSUP;
        }
    }

    const uint32_t num_vgprs = cap.config.num_vgprs ? cap.config.num_vgprs : 8u;
    const uint32_t num_sgprs = cap.config.num_sgprs;
    const uint32_t lds_bytes = std::max(cap.config.lds_size, ngg_lds_bytes);
    if (num_vgprs > kMaxVgprs || num_sgprs > kMaxSgprs ||
        lds_bytes > kMaxLdsBytes || user_sgpr_count > kMaxUserSgprs) {
        set_err(out_vs, "VS %s ACO resource overflow (vgpr=%u sgpr=%u lds=%u usgpr=%u)",
                label, num_vgprs, num_sgprs, lds_bytes, user_sgpr_count);
        return ENOTSUP;
    }

    /* Encode GFX11 NGG SPI_SHADER_PGM_RSRC1/2/3/4_GS using Mesa amdgfxregs.h.
     * Verified against radv_shader.c:1818-1917 and 2305-2535. */
    const unsigned lds_alloc = ac_shader_encode_lds_size(lds_bytes, GFX11, MESA_SHADER_VERTEX);
    const unsigned shared_vgpr_blocks = cap.config.num_shared_vgprs / 8u;
    const unsigned es_vgpr_comp_cnt = uses_instance_id ? 3u : 0u;
    const unsigned gs_vgpr_comp_cnt = (num_verts_per_prim >= 3u) ? 1u : 0u; /* non-passthrough triangles need offset 2 in VGPR1 */
    const unsigned pref_exec_bytes =
        cap.exec_size ? cap.exec_size : static_cast<unsigned>(cap.code.size() * 4u);
    const unsigned inst_pref_size =
        ac_get_instr_prefetch_size(GFX11, kGfx11PrefetchDist, pref_exec_bytes);

    const uint32_t rsrc1 =
        S_00B228_VGPRS((num_vgprs - 1u) / 8u) |
        S_00B228_FLOAT_MODE(cap.config.float_mode) |
        S_00B228_DX10_CLAMP(1u) |
        S_00B228_MEM_ORDERED(1u) |
        S_00B228_WGP_MODE(cap.config.wgp_mode ? 1u : 0u) |
        S_00B228_GS_VGPR_COMP_CNT(gs_vgpr_comp_cnt);

    const uint32_t rsrc2 =
        S_00B22C_SCRATCH_EN(cap.config.scratch_bytes_per_wave > 0u ? 1u : 0u) |
        S_00B22C_USER_SGPR(user_sgpr_count) |
        S_00B22C_USER_SGPR_MSB_GFX10(user_sgpr_count >> 5) |
        S_00B22C_ES_VGPR_COMP_CNT(es_vgpr_comp_cnt) |
        S_00B22C_LDS_SIZE(lds_alloc) |
        S_00B22C_SHARED_VGPR_CNT(shared_vgpr_blocks);

    /* Safe default: late_alloc_wave64=0, all CUs enabled (avoids CU1 deadlock rule). */
    const uint32_t rsrc3 = S_00B21C_CU_EN(0xFFFFu) | S_00B21C_WAVE_LIMIT(0x3Fu);
    const uint32_t rsrc4 =
        S_00B204_CU_EN_GFX11(1u) |
        S_00B204_SPI_SHADER_LATE_ALLOC_GS_GFX10(0u) |
        S_00B204_INST_PREF_SIZE(inst_pref_size);

    const uint32_t spi_vs_out_config =
        S_0286C4_VS_EXPORT_COUNT(std::max(1u, num_param_exports) - 1u) |
        S_0286C4_PRIM_EXPORT_COUNT(0u) |
        S_0286C4_NO_PC_EXPORT(num_param_exports == 0u ? 1u : 0u);

    const uint32_t spi_shader_pos_format =
        S_02870C_POS0_EXPORT_FORMAT(V_02870C_SPI_SHADER_4COMP) |
        S_02870C_POS1_EXPORT_FORMAT(num_pos_exports > 1u ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE) |
        S_02870C_POS2_EXPORT_FORMAT(num_pos_exports > 2u ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE) |
        S_02870C_POS3_EXPORT_FORMAT(num_pos_exports > 3u ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE);

    const uint32_t pa_cl_vs_out_cntl =
        S_02881C_USE_VTX_POINT_SIZE(writes_psiz ? 1u : 0u) |
        S_02881C_USE_VTX_RENDER_TARGET_INDX(writes_layer ? 1u : 0u) |
        S_02881C_USE_VTX_VIEWPORT_INDX(writes_viewport ? 1u : 0u) |
        S_02881C_VS_OUT_MISC_VEC_ENA(writes_misc_vec ? 1u : 0u) |
        S_02881C_VS_OUT_MISC_SIDE_BUS_ENA((writes_misc_vec || num_pos_exports > 1u) ? 1u : 0u) |
        S_02881C_VS_OUT_CCDIST0_VEC_ENA((clip_cull_mask & 0x0Fu) != 0u ? 1u : 0u) |
        S_02881C_VS_OUT_CCDIST1_VEC_ENA((clip_cull_mask & 0xF0u) != 0u ? 1u : 0u) |
        (static_cast<uint32_t>(cull_dist_mask) << 8) |
        static_cast<uint32_t>(clip_dist_mask);

    uint32_t *code_copy = nullptr;
    char *disasm_copy = nullptr;
    if (!alloc_code_and_disasm(cap, capture_disasm, &code_copy, &disasm_copy)) {
        set_err(out_vs, "VS %s: OOM allocating output buffers", label);
        return ENOMEM;
    }

    out_vs->code                      = code_copy;
    out_vs->code_dw                   = static_cast<uint32_t>(cap.code.size());
    out_vs->rsrc1                     = rsrc1;
    out_vs->rsrc2                     = rsrc2;
    out_vs->rsrc3                     = rsrc3;
    out_vs->rsrc4                     = rsrc4;
    out_vs->num_sgprs                 = num_sgprs;
    out_vs->num_vgprs                 = num_vgprs;
    out_vs->lds_bytes                 = lds_bytes;
    out_vs->user_sgpr_count           = user_sgpr_count;
    out_vs->num_pos_exports           = num_pos_exports;
    out_vs->num_param_exports         = num_param_exports;
    out_vs->spi_vs_out_config         = spi_vs_out_config;
    out_vs->pa_cl_vs_out_cntl         = pa_cl_vs_out_cntl;
    out_vs->spi_shader_pos_format     = spi_shader_pos_format;
    out_vs->vgt_gs_max_vert_out       = 0u;
    out_vs->ge_max_output_per_subgroup = S_0287FC_MAX_VERTS_PER_SUBGROUP(ngg_info.max_out_verts);
    out_vs->ge_ngg_subgrp_cntl        = S_028B4C_PRIM_AMP_FACTOR(1u) | S_028B4C_THDS_PER_SUBGRP(0u);
    out_vs->ge_cntl                   = S_03096C_PRIMS_PER_SUBGRP(ngg_info.max_gsprims) |
                                        S_03096C_VERTS_PER_SUBGRP(ngg_info.hw_max_esverts) |
                                        S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    out_vs->uses_base_vertex          = uses_base_vertex;
    out_vs->uses_base_instance        = uses_base_instance;
    out_vs->disasm                    = disasm_copy;
    out_vs->vgt_gs_out_prim_type      = vgt_gs_out_prim_type;
    out_vs->num_verts_per_prim        = num_verts_per_prim;
    out_vs->uses_point_size           = writes_psiz;
    out_vs->scratch_bytes_per_wave    = scratch_bytes_per_wave;
    memcpy(out_vs->image_write_mask, res_st.image_write_mask, sizeof(out_vs->image_write_mask));
    out_vs->uses_images               = res_st.uses_images;
    out_vs->patch_type                = patch_type;
    out_vs->patch_control_points      = patch_control_points;
    return 0;
}

/* --------------------------------------------------------------------------
 * M9D: Compile NIR Mesh Shader -> GFX11 NGG Fast-Launch-2 ISA via ACO
 * -------------------------------------------------------------------------- */
int compile_nir_ngg_mesh(const ac_compiler_info *comp_info,
                         nir_shader *nir_in,
                         uint32_t mesh_prim_count_lds_off,
                         uint32_t payload_size,
                         bool capture_disasm,
                         const char *label,
                         phx_compiled_vs_t *out_ms,
                         const std::unordered_map<uint32_t, std::string> *ms_output_names = nullptr) {
    NirGuard nir_guard(nir_in);
    nir_shader *nir = nir_guard.get();
    if (!nir || !out_ms) return EINVAL;

    const uint32_t wgx = nir->info.workgroup_size[0] ? nir->info.workgroup_size[0] : 32u;
    const uint32_t wgy = nir->info.workgroup_size[1] ? nir->info.workgroup_size[1] : 1u;
    const uint32_t wgz = nir->info.workgroup_size[2] ? nir->info.workgroup_size[2] : 1u;
    if (wgx > 256u || wgy > 256u || wgz > 256u) {
        set_err(out_ms, "MS %s: workgroup dim %ux%ux%u exceeds GFX11 meshlet max 256", label, wgx, wgy, wgz);
        return ENOTSUP;
    }
    const uint64_t api_wg_prod = static_cast<uint64_t>(wgx) * wgy * wgz;
    if (api_wg_prod == 0u || api_wg_prod > 256u) {
        set_err(out_ms, "MS %s: workgroup size %llu exceeds GFX11 meshlet max 256",
                label, static_cast<unsigned long long>(api_wg_prod));
        return ENOTSUP;
    }
    const uint32_t api_wg_size = static_cast<uint32_t>(api_wg_prod);
    const uint32_t max_verts = nir->info.mesh.max_vertices_out ? nir->info.mesh.max_vertices_out : 64u;
    const uint32_t max_prims = nir->info.mesh.max_primitives_out ? nir->info.mesh.max_primitives_out : 64u;
    if (max_verts > 256u || max_prims > 256u) {
        set_err(out_ms, "MS %s: maxV=%u/maxP=%u exceeds GFX11 max 256", label, max_verts, max_prims);
        return ENOTSUP;
    }
    const uint32_t num_verts_per_prim =
        (nir->info.mesh.primitive_type == MESA_PRIM_POINTS) ? 1u
        : ((nir->info.mesh.primitive_type == MESA_PRIM_LINES) ? 2u : 3u);
    const uint32_t vgt_gs_out_prim_type =
        (num_verts_per_prim == 1u) ? V_028A6C_POINTLIST :
        (num_verts_per_prim == 2u) ? V_028A6C_LINESTRIP :
                                     V_028A6C_TRISTRIP;

    NIR_PASS(_, nir, nir_split_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_lower_continue_constructs);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), 64u);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_remove_dead_variables,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), nullptr);

    /* Append uniform mesh output count epilogue reading LDS[mesh_prim_count_lds_off]. */
    {
        nir_function_impl *impl = nir_shader_get_entrypoint(nir);
        nir_builder eb = nir_builder_at(nir_after_block(nir_impl_last_block(impl)));
        struct _nir_barrier_indices bi{};
        bi.execution_scope = SCOPE_WORKGROUP;
        bi.memory_scope = SCOPE_WORKGROUP;
        bi.memory_semantics = NIR_MEMORY_ACQ_REL;
        bi.memory_modes = nir_var_mem_shared;
        _nir_build_barrier(&eb, bi);

        struct _nir_load_shared_indices lsi{};
        lsi.base = static_cast<int>(mesh_prim_count_lds_off);
        lsi.align_mul = 4u;
        nir_def *prim_cnt = _nir_build_load_shared(&eb, 1u, 32u, nir_imm_int(&eb, 0), lsi);
        nir_def *vtx_cnt = nir_bcsel(&eb, nir_ine_imm(&eb, prim_cnt, 0),
                                     nir_imm_int(&eb, static_cast<int>(max_verts)),
                                     nir_imm_int(&eb, 0));
        struct _nir_set_vertex_and_primitive_count_indices svpi{};
        _nir_build_set_vertex_and_primitive_count(&eb, vtx_cnt, prim_cnt, nir_imm_int(&eb, 0), svpi);
        nir_progress(true, impl, nir_metadata_none);
    }

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir->info.mesh.ms_cross_invocation_output_access = ~0ULL;

    bool uses_tex = false, uses_images = false, uses_grid_size = false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) { uses_tex = true; continue; }
                if (instr->type != nir_instr_type_intrinsic) continue;
                const auto op = nir_instr_as_intrinsic(instr)->intrinsic;
                if (op == nir_intrinsic_load_num_workgroups) uses_grid_size = true;
                if (op == nir_intrinsic_image_load || op == nir_intrinsic_image_store ||
                    op == nir_intrinsic_image_size || op == nir_intrinsic_image_atomic ||
                    op == nir_intrinsic_image_atomic_swap ||
                    op == nir_intrinsic_image_deref_load || op == nir_intrinsic_image_deref_store ||
                    op == nir_intrinsic_image_deref_size || op == nir_intrinsic_image_deref_atomic ||
                    op == nir_intrinsic_image_deref_atomic_swap ||
                    op == nir_intrinsic_bindless_image_load || op == nir_intrinsic_bindless_image_store ||
                    op == nir_intrinsic_bindless_image_size || op == nir_intrinsic_bindless_image_atomic ||
                    op == nir_intrinsic_bindless_image_atomic_swap) {
                    uses_images = true;
                }
            }
        }
    }

    /* Map per-vertex and per-primitive outputs (per-primitive MUST be last; on GFX11
     * if num_vtx_params == 0 && num_prim_params > 0, reserve dummy slot 0). */
    uint8_t vs_output_param_offset[NUM_TOTAL_VARYING_SLOTS];
    memset(vs_output_param_offset, AC_EXP_PARAM_UNDEFINED, sizeof(vs_output_param_offset));

    const uint64_t special_mask =
        VARYING_BIT_PRIMITIVE_COUNT | VARYING_BIT_PRIMITIVE_INDICES | VARYING_BIT_CULL_PRIMITIVE;
    const uint64_t builtin_pos_mask =
        VARYING_BIT_POS | VARYING_BIT_PSIZ | VARYING_BIT_LAYER | VARYING_BIT_VIEWPORT |
        VARYING_BIT_CLIP_DIST0 | VARYING_BIT_CLIP_DIST1 |
        VARYING_BIT_CULL_DIST0 | VARYING_BIT_CULL_DIST1 | VARYING_BIT_EDGE;
    const uint64_t per_vtx_params =
        nir->info.outputs_written & ~nir->info.per_primitive_outputs & ~special_mask & ~builtin_pos_mask;
    const uint64_t per_prim_params =
        nir->info.outputs_written & nir->info.per_primitive_outputs & ~special_mask & ~builtin_pos_mask;

    uint32_t num_vtx_params = 0u;
    uint32_t next_param = 0u;
    for (unsigned slot = 0u; slot < 64u; ++slot) {
        if ((per_vtx_params & (1ULL << slot)) == 0ULL) continue;
        if (next_param >= PHX_GFX_MAX_VARYINGS) {
            set_err(out_ms, "MS %s exports >32 params", label);
            return ENOTSUP;
        }
        vs_output_param_offset[slot] = static_cast<uint8_t>(next_param);
        out_ms->param_slots[next_param] = slot;
        if (ms_output_names) {
            auto nit = ms_output_names->find(slot);
            if (nit != ms_output_names->end() && !nit->second.empty()) {
                snprintf(out_ms->param_names[next_param], sizeof(out_ms->param_names[next_param]),
                         "%s", nit->second.c_str());
            }
        }
        ++num_vtx_params;
        ++next_param;
    }

    uint32_t num_prim_params = 0u;
    uint32_t param_prim_mask = 0u;
    if (per_prim_params != 0ULL) {
        if (num_vtx_params == 0u) {
            out_ms->param_slots[0] = UINT32_MAX;
            next_param = 1u;
        }
        for (unsigned slot = 0u; slot < 64u; ++slot) {
            if ((per_prim_params & (1ULL << slot)) == 0ULL) continue;
            if (next_param >= PHX_GFX_MAX_VARYINGS) {
                set_err(out_ms, "MS %s exports >32 params", label);
                return ENOTSUP;
            }
            vs_output_param_offset[slot] = static_cast<uint8_t>(next_param);
            out_ms->param_slots[next_param] = slot;
            param_prim_mask |= (1u << next_param);
            if (ms_output_names) {
                auto nit = ms_output_names->find(slot);
                if (nit != ms_output_names->end() && !nit->second.empty()) {
                    snprintf(out_ms->param_names[next_param], sizeof(out_ms->param_names[next_param]),
                             "%s", nit->second.c_str());
                }
            }
            ++num_prim_params;
            ++next_param;
        }
    }

    const bool writes_psiz = (nir->info.outputs_written & VARYING_BIT_PSIZ) != 0ULL;
    const bool writes_layer_prim = ((nir->info.outputs_written & nir->info.per_primitive_outputs) & VARYING_BIT_LAYER) != 0ULL;
    const bool writes_vp_prim = ((nir->info.outputs_written & nir->info.per_primitive_outputs) & VARYING_BIT_VIEWPORT) != 0ULL;
    const bool writes_layer_vtx = ((nir->info.outputs_written & ~nir->info.per_primitive_outputs) & VARYING_BIT_LAYER) != 0ULL;
    const bool writes_vp_vtx = ((nir->info.outputs_written & ~nir->info.per_primitive_outputs) & VARYING_BIT_VIEWPORT) != 0ULL;
    const bool writes_misc_vec = writes_psiz || writes_layer_vtx || writes_vp_vtx;
    uint32_t num_pos_exports = 1u + (writes_misc_vec ? 1u : 0u);
    const unsigned num_clip = nir->info.clip_distance_array_size;
    const unsigned num_cull = nir->info.cull_distance_array_size;
    if (num_clip + num_cull > 8u) {
        set_err(out_ms, "MS %s: clip+cull distances (%u+%u) exceed GFX11 limit 8",
                label, num_clip, num_cull);
        return ENOTSUP;
    }
    const uint8_t clip_dist_mask = static_cast<uint8_t>((1u << num_clip) - 1u);
    const uint8_t cull_dist_mask = static_cast<uint8_t>(((1u << num_cull) - 1u) << num_clip);
    const uint8_t clip_cull_mask = static_cast<uint8_t>(clip_dist_mask | cull_dist_mask);
    if (clip_cull_mask != 0u) num_pos_exports += (clip_cull_mask & 0xf0u) ? 2u : 1u;

    /* Setup GFX11 Fast-Launch-2 Mesh ac_shader_args (radv_shader_args.c:790-861). */
    ac_shader_args args{};
    ac_add_arg(&args, AC_ARG_SGPR, 2u, AC_ARG_CONST_ADDR, &args.ring_offsets);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.gs_tg_info);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.merged_wave_info);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.tess_offchip_offset);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.gs_attr_offset);
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, nullptr); /* s6 */
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, nullptr); /* s7 */
    ac_arg res_table_arg{};
    ac_add_arg(&args, AC_ARG_SGPR, 2u, AC_ARG_CONST_ADDR, &res_table_arg);
    if (uses_grid_size) {
        ac_add_arg(&args, AC_ARG_SGPR, 3u, AC_ARG_VALUE, &args.num_work_groups);
    }
    const uint32_t user_sgpr_count = args.num_sgprs_used - 8u;
    /* GFX11 Fast-Launch-2 mesh VGPRs: ONLY packed local_invocation_ids in v0! */
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.local_invocation_ids_packed);

    /* radv_shader.c:1023: ACO aligns max_workgroup_size to wave_size (32) so
     * multirow export num_waves = hw_wg_size / wave_size >= 1 and API body is
     * guarded by invocation_index < api_wg_size. */
    const uint32_t hw_wg_size = (api_wg_size + (kNggWaveSize - 1u)) & ~(kNggWaveSize - 1u);
    ac_nir_lower_ngg_options ngg_opts{};
    ngg_opts.compiler_info = comp_info;
    ngg_opts.max_workgroup_size = hw_wg_size;
    ngg_opts.wave_size = kNggWaveSize;
    ngg_opts.export_clipdist_mask = clip_cull_mask;
    ngg_opts.vs_output_param_offset = vs_output_param_offset;
    ngg_opts.has_param_exports = (num_vtx_params > 0u || num_prim_params > 0u);
    ngg_opts.disable_streamout = true;
    ngg_opts.num_vertices_per_primitive = num_verts_per_prim;

    /* Pre-check NGG 32 KiB LDS ceiling before ac_nir_lower_ngg_mesh (which aborts on overflow). */
    constexpr uint32_t kNggMaxLdsBytes = 32768u;
    if (nir->info.shared_size > 28u * 1024u) {
        set_err(out_ms, "MS %s: shared memory %u exceeds NGG mesh pre-lowering budget",
                label, nir->info.shared_size);
        return ENOTSUP;
    }

    bool needs_scratch_ring = false;
    NIR_PASS(_, nir, ac_nir_lower_ngg_mesh, &ngg_opts, &needs_scratch_ring);
    if (needs_scratch_ring) {
        set_err(out_ms, "MS %s: exceeds on-chip LDS mesh output budget (scratch ring not enabled)", label);
        return ENOTSUP;
    }
    const uint32_t ngg_lds_bytes = nir->info.shared_size;
    if (ngg_lds_bytes > kNggMaxLdsBytes) {
        set_err(out_ms, "MS %s LDS %u exceeds GFX11 NGG limit %u", label, ngg_lds_bytes, kNggMaxLdsBytes);
        return ENOTSUP;
    }

    ResLowerState res_st{};
    res_st.args = &args;
    res_st.res_table_arg = res_table_arg;
    res_st.attr_ring_num_params = std::max(1u, next_param);
    res_st.num_verts_per_prim = num_verts_per_prim;
    nir_shader_intrinsics_pass(nir, lower_metal_buf_io_cb, nir_metadata_none, &res_st);
    if (!res_st.had_error && (uses_tex || uses_images)) {
        lower_gfx_tex_descriptors(nir, &res_st);
        NIR_PASS(_, nir, ac_nir_lower_resinfo, GFX11);
        nir_shader_instructions_pass(nir, lower_descriptor_amd_identity_cb,
                                     nir_metadata_control_flow, nullptr);
        ac_nir_lower_tex_coords_options tc_opts{};
        tc_opts.gfx_level = GFX11;
        tc_opts.lower_array_layer_round_even = true;
        NIR_PASS(_, nir, ac_nir_lower_tex_coords, &tc_opts);
    }
    if (res_st.had_error) {
        set_err(out_ms, "MS %s descriptor lowering failed: %s", label, res_st.error.c_str());
        return ENOTSUP;
    }

    run_gfx11_backend_nir_passes(nir);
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
        .hw_stage = AC_HW_NEXT_GEN_GEOMETRY_SHADER,
        .wave_size = kNggWaveSize,
        .workgroup_size = hw_wg_size,
        .use_llvm = false,
        .load_grid_size_from_user_sgpr = uses_grid_size,
    };
    NIR_PASS(_, nir, ac_nir_lower_intrinsics_to_args, &args, &lita_opts);
    clean_unsupported_barriers(nir);
    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);
    nir_divergence_analysis(nir);

    std::string post_err;
    if (!check_nir_supported_gfx_post_lower(nir, /*is_vs=*/true, post_err)) {
        set_err(out_ms, "MS %s: %s", label, post_err.c_str());
        return ENOTSUP;
    }

    aco_compiler_options aco_opts{};
    aco_opts.compiler_info = comp_info;
    aco_opts.record_asm = capture_disasm;
    aco_opts.family = CHIP_PHOENIX;
    aco_opts.gfx_level = GFX11;

    aco_shader_info aco_info{};
    aco_info.hw_stage = AC_HW_NEXT_GEN_GEOMETRY_SHADER;
    aco_info.wave_size = kNggWaveSize;
    aco_info.workgroup_size = api_wg_size;
    aco_info.lds_size = ngg_lds_bytes;
    aco_info.schedule_ngg_pos_exports = false;

    AcoCapture cap{};
    void *priv = &cap;
    aco_compile_shader(&aco_opts, &aco_info, 1u, &nir, &args, aco_binary_cb, &priv);
    if (cap.oom || !cap.called || cap.code.empty()) {
        set_err(out_ms, "MS %s: aco_compile_shader failed", label);
        return cap.oom ? ENOMEM : EIO;
    }

    uint32_t scratch_bytes_per_wave = cap.config.scratch_bytes_per_wave;
    if (scratch_bytes_per_wave > 0u) {
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE) {
            set_err(out_ms, "MS %s scratch %u exceeds limit", label, scratch_bytes_per_wave);
            return ENOTSUP;
        }
        scratch_bytes_per_wave = (scratch_bytes_per_wave + 255u) & ~255u;
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE ||
            (scratch_bytes_per_wave >> 8) > 0x3FFFFu) {
            set_err(out_ms, "MS %s scratch overflow", label);
            return ENOTSUP;
        }
    }
    const uint32_t num_vgprs = cap.config.num_vgprs ? cap.config.num_vgprs : 8u;
    const uint32_t num_sgprs = cap.config.num_sgprs;
    const uint32_t lds_bytes = std::max(cap.config.lds_size, ngg_lds_bytes);
    if (num_vgprs > kMaxVgprs || num_sgprs > kMaxSgprs ||
        lds_bytes > kNggMaxLdsBytes || user_sgpr_count > kMaxUserSgprs) {
        set_err(out_ms, "MS %s resource overflow (vgpr=%u sgpr=%u lds=%u usgpr=%u)",
                label, num_vgprs, num_sgprs, lds_bytes, user_sgpr_count);
        return ENOTSUP;
    }
    const unsigned lds_alloc = ac_shader_encode_lds_size(lds_bytes, GFX11, MESA_SHADER_MESH);
    const unsigned shared_vgpr_blocks = cap.config.num_shared_vgprs / 8u;
    const unsigned pref_exec_bytes =
        cap.exec_size ? cap.exec_size : static_cast<unsigned>(cap.code.size() * 4u);
    const unsigned inst_pref_size =
        ac_get_instr_prefetch_size(GFX11, kGfx11PrefetchDist, pref_exec_bytes);

    const uint32_t rsrc1 =
        S_00B228_VGPRS((num_vgprs - 1u) / 8u) |
        S_00B228_FLOAT_MODE(cap.config.float_mode) |
        S_00B228_DX10_CLAMP(1u) |
        S_00B228_MEM_ORDERED(1u) |
        S_00B228_WGP_MODE(cap.config.wgp_mode ? 1u : 0u) |
        S_00B228_GS_VGPR_COMP_CNT(0u);
    const uint32_t rsrc2 =
        S_00B22C_SCRATCH_EN(cap.config.scratch_bytes_per_wave > 0u ? 1u : 0u) |
        S_00B22C_USER_SGPR(user_sgpr_count) |
        S_00B22C_USER_SGPR_MSB_GFX10(user_sgpr_count >> 5) |
        S_00B22C_ES_VGPR_COMP_CNT(0u) |
        S_00B22C_LDS_SIZE(lds_alloc) |
        S_00B22C_SHARED_VGPR_CNT(shared_vgpr_blocks);
    const uint32_t rsrc3 = S_00B21C_CU_EN(0xFFFFu) | S_00B21C_WAVE_LIMIT(0x3Fu);
    const uint32_t rsrc4 =
        S_00B204_CU_EN_GFX11(1u) |
        S_00B204_SPI_SHADER_LATE_ALLOC_GS_GFX10(0u) |
        S_00B204_INST_PREF_SIZE(inst_pref_size);

    const bool no_pc = (num_vtx_params == 0u && num_prim_params == 0u);
    const uint32_t spi_vs_out_config =
        S_0286C4_VS_EXPORT_COUNT(std::max(1u, num_vtx_params) - 1u) |
        S_0286C4_PRIM_EXPORT_COUNT(num_prim_params) |
        S_0286C4_NO_PC_EXPORT(no_pc ? 1u : 0u);
    const uint32_t spi_shader_idx_format =
        S_028708_IDX0_EXPORT_FORMAT((writes_layer_prim || writes_vp_prim)
                                        ? V_028708_SPI_SHADER_2COMP
                                        : V_028708_SPI_SHADER_1COMP);
    const uint32_t spi_shader_pos_format =
        S_02870C_POS0_EXPORT_FORMAT(V_02870C_SPI_SHADER_4COMP) |
        S_02870C_POS1_EXPORT_FORMAT(num_pos_exports > 1u ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE) |
        S_02870C_POS2_EXPORT_FORMAT(num_pos_exports > 2u ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE) |
        S_02870C_POS3_EXPORT_FORMAT(num_pos_exports > 3u ? V_02870C_SPI_SHADER_4COMP : V_02870C_SPI_SHADER_NONE);
    const uint32_t pa_cl_vs_out_cntl =
        S_02881C_USE_VTX_POINT_SIZE(writes_psiz ? 1u : 0u) |
        S_02881C_USE_VTX_RENDER_TARGET_INDX(writes_layer_vtx ? 1u : 0u) |
        S_02881C_USE_VTX_VIEWPORT_INDX(writes_vp_vtx ? 1u : 0u) |
        S_02881C_VS_OUT_MISC_VEC_ENA(writes_misc_vec ? 1u : 0u) |
        S_02881C_VS_OUT_MISC_SIDE_BUS_ENA((writes_misc_vec || num_pos_exports > 1u) ? 1u : 0u) |
        S_02881C_VS_OUT_CCDIST0_VEC_ENA((clip_cull_mask & 0x0Fu) != 0u ? 1u : 0u) |
        S_02881C_VS_OUT_CCDIST1_VEC_ENA((clip_cull_mask & 0xF0u) != 0u ? 1u : 0u) |
        (static_cast<uint32_t>(cull_dist_mask) << 8) |
        static_cast<uint32_t>(clip_dist_mask);

    uint32_t *code_copy = nullptr;
    char *disasm_copy = nullptr;
    if (!alloc_code_and_disasm(cap, capture_disasm, &code_copy, &disasm_copy)) {
        set_err(out_ms, "MS %s: OOM allocating output buffers", label);
        return ENOMEM;
    }

    out_ms->code                      = code_copy;
    out_ms->code_dw                   = static_cast<uint32_t>(cap.code.size());
    out_ms->rsrc1                     = rsrc1;
    out_ms->rsrc2                     = rsrc2;
    out_ms->rsrc3                     = rsrc3;
    out_ms->rsrc4                     = rsrc4;
    out_ms->num_sgprs                 = num_sgprs;
    out_ms->num_vgprs                 = num_vgprs;
    out_ms->lds_bytes                 = lds_bytes;
    out_ms->user_sgpr_count           = user_sgpr_count;
    out_ms->num_pos_exports           = num_pos_exports;
    out_ms->num_param_exports         = next_param;
    out_ms->num_prim_param_exports    = num_prim_params;
    out_ms->param_prim_mask           = param_prim_mask;
    out_ms->spi_vs_out_config         = spi_vs_out_config;
    out_ms->pa_cl_vs_out_cntl         = pa_cl_vs_out_cntl;
    out_ms->spi_shader_pos_format     = spi_shader_pos_format;
    out_ms->spi_shader_idx_format     = spi_shader_idx_format;
    out_ms->vgt_gs_max_vert_out       = max_verts;
    out_ms->ge_max_output_per_subgroup = S_0287FC_MAX_VERTS_PER_SUBGROUP(max_verts);
    out_ms->ge_ngg_subgrp_cntl        = S_028B4C_PRIM_AMP_FACTOR(max_prims) | S_028B4C_THDS_PER_SUBGRP(0u);
    out_ms->ge_cntl                   = S_03096C_PRIMS_PER_SUBGRP(1u) |
                                        S_03096C_VERTS_PER_SUBGRP(1u) |
                                        S_03096C_PRIM_GRP_SIZE_GFX11(252u);
    out_ms->spi_shader_gs_meshlet_dim = S_00B2B0_MESHLET_NUM_THREAD_X(wgx - 1u) |
                                        S_00B2B0_MESHLET_NUM_THREAD_Y(wgy - 1u) |
                                        S_00B2B0_MESHLET_NUM_THREAD_Z(wgz - 1u) |
                                        S_00B2B0_MESHLET_THREADGROUP_SIZE(api_wg_size - 1u);
    out_ms->spi_shader_gs_meshlet_exp_alloc =
        S_00B2B4_MAX_EXP_VERTS(max_verts) | S_00B2B4_MAX_EXP_PRIMS(max_prims);
    out_ms->vgt_gs_out_prim_type      = vgt_gs_out_prim_type;
    out_ms->num_verts_per_prim        = num_verts_per_prim;
    out_ms->uses_point_size           = writes_psiz;
    out_ms->scratch_bytes_per_wave    = scratch_bytes_per_wave;
    memcpy(out_ms->image_write_mask, res_st.image_write_mask, sizeof(out_ms->image_write_mask));
    out_ms->uses_images               = res_st.uses_images;
    out_ms->is_mesh                   = true;
    out_ms->mesh_wg_size[0]           = wgx;
    out_ms->mesh_wg_size[1]           = wgy;
    out_ms->mesh_wg_size[2]           = wgz;
    out_ms->mesh_max_vertices         = max_verts;
    out_ms->mesh_max_primitives       = max_prims;
    out_ms->payload_size              = payload_size;
    out_ms->uses_grid_size            = uses_grid_size;
    out_ms->disasm                    = disasm_copy;
    return 0;
}

/* --------------------------------------------------------------------------
 * Compile NIR Fragment Shader -> GFX11 PS ISA via ACO
 * -------------------------------------------------------------------------- */
struct PsInputScan {
    uint32_t spi_ps_input_ena = 0u;
    uint32_t flat_mask = 0u;
    uint32_t fp16_mask = 0u;
    uint32_t interp_mode_by_slot[64];
    bool is_16bit_by_slot[64];
};

/* air_to_nir widens every <32-bit VS varying output to 32-bit before store_output,
 * so the GFX11 attribute ring always stores FP32/I32 values. If a PS reads an
 * interpolated varying as 16-bit (e.g. RenderBox path_exterior_fragment `half`),
 * GFX11 FP16_INTERP_MODE would reinterpret the low 16 bits of FP32 (+1.0f = 0x3F800000
 * -> lo16 0x0000 = 0.0h!) as FP16. Always interpolate as 32-bit and narrow in NIR. */
bool widen_16bit_ps_inputs_cb(nir_builder *b, nir_intrinsic_instr *intr, void *) {
    if ((intr->intrinsic != nir_intrinsic_load_interpolated_input &&
         intr->intrinsic != nir_intrinsic_load_input &&
         intr->intrinsic != nir_intrinsic_load_per_primitive_input) ||
        intr->def.bit_size >= 32u) {
        return false;
    }
    const unsigned old_bs = intr->def.bit_size;
    const nir_alu_type old_type = nir_intrinsic_dest_type(intr);
    const nir_alu_type base_type = nir_alu_type_get_base_type(old_type);
    const nir_alu_type eff_base = (base_type == nir_type_invalid) ? nir_type_float : base_type;

    b->cursor = nir_before_instr(&intr->instr);
    nir_intrinsic_instr *wide = nir_intrinsic_instr_create(b->shader, intr->intrinsic);
    wide->num_components = intr->num_components;
    nir_def_init(&wide->instr, &wide->def, intr->num_components, 32u);
    const unsigned nsrc = nir_intrinsic_infos[intr->intrinsic].num_srcs;
    for (unsigned i = 0u; i < nsrc; ++i) {
        wide->src[i] = nir_src_for_ssa(intr->src[i].ssa);
    }
    nir_intrinsic_copy_const_indices(wide, intr);
    nir_io_semantics sem = nir_intrinsic_io_semantics(wide);
    sem.high_16bits = 0u;
    nir_intrinsic_set_io_semantics(wide, sem);
    nir_intrinsic_set_dest_type(wide, static_cast<nir_alu_type>(eff_base | 32u));
    nir_builder_instr_insert(b, &wide->instr);

    nir_def *narrow = nullptr;
    if (eff_base == nir_type_float && old_bs == 16u) {
        narrow = nir_f2f16(b, &wide->def);
    } else if (old_bs == 1u) {
        narrow = nir_ine_imm(b, &wide->def, 0);
    } else if (eff_base == nir_type_int) {
        narrow = nir_i2iN(b, &wide->def, old_bs);
    } else {
        narrow = nir_u2uN(b, &wide->def, old_bs);
    }
    nir_def_rewrite_uses(&intr->def, narrow);
    nir_instr_remove(&intr->instr);
    return true;
}

/* Lower nir_intrinsic_load_frag_coord (emitted by air_to_nir) into GFX11
 * separate frag_coord_xy / frag_coord_z / frcp(frag_coord_w_rcp), matching
 * Mesa 26.2 radv_shader.c:71 and nir_builder.c:785-813. Only emit z/w loads
 * for components actually read so unneeded POS_*_FLOAT_ENA bits stay off. */
bool lower_load_frag_coord_cb(nir_builder *b, nir_intrinsic_instr *intr, void *) {
    if (intr->intrinsic != nir_intrinsic_load_frag_coord) return false;
    b->cursor = nir_before_instr(&intr->instr);
    const unsigned mask = nir_def_components_read(&intr->def);
    nir_def *undef = nir_undef(b, 1u, 32u);
    nir_def *c[4] = { undef, undef, undef, undef };
    if (mask & 0x3u) {
        nir_def *xy = _nir_build_load_frag_coord_xy(b);
        c[0] = nir_channel(b, xy, 0u);
        c[1] = nir_channel(b, xy, 1u);
    }
    if (mask & 0x4u) {
        c[2] = _nir_build_load_frag_coord_z(b);
    }
    if (mask & 0x8u) {
        c[3] = nir_frcp(b, _nir_build_load_frag_coord_w_rcp(b));
    }
    nir_def *vec = nir_vec(b, c, intr->def.num_components);
    nir_def_rewrite_uses(&intr->def, vec);
    nir_instr_remove(&intr->instr);
    return true;
}

void scan_ps_inputs_and_ena(nir_shader *nir, PsInputScan &scan) {
    memset(scan.interp_mode_by_slot, 0, sizeof(scan.interp_mode_by_slot));
    memset(scan.is_16bit_by_slot, 0, sizeof(scan.is_16bit_by_slot));

    uint32_t ena = 0u;
    uint8_t frag_coord_mask = 0u;

    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                case nir_intrinsic_load_barycentric_pixel:
                    if (nir_intrinsic_interp_mode(intr) == INTERP_MODE_NOPERSPECTIVE)
                        ena |= S_0286CC_LINEAR_CENTER_ENA(1u);
                    else
                        ena |= S_0286CC_PERSP_CENTER_ENA(1u);
                    break;
                case nir_intrinsic_load_barycentric_centroid:
                    if (nir_intrinsic_interp_mode(intr) == INTERP_MODE_NOPERSPECTIVE)
                        ena |= S_0286CC_LINEAR_CENTROID_ENA(1u);
                    else
                        ena |= S_0286CC_PERSP_CENTROID_ENA(1u);
                    break;
                case nir_intrinsic_load_barycentric_sample:
                    if (nir_intrinsic_interp_mode(intr) == INTERP_MODE_NOPERSPECTIVE)
                        ena |= S_0286CC_LINEAR_SAMPLE_ENA(1u);
                    else
                        ena |= S_0286CC_PERSP_SAMPLE_ENA(1u);
                    break;
                case nir_intrinsic_load_barycentric_model:
                    ena |= S_0286CC_PERSP_PULL_MODEL_ENA(1u);
                    break;
                case nir_intrinsic_load_frag_coord:
                    frag_coord_mask |= static_cast<uint8_t>(nir_def_components_read(&intr->def) & 0xFu);
                    break;
                case nir_intrinsic_load_frag_coord_xy:
                    frag_coord_mask |= 0x3u;
                    break;
                case nir_intrinsic_load_frag_coord_z:
                    frag_coord_mask |= 0x4u;
                    break;
                case nir_intrinsic_load_frag_coord_w_rcp:
                    frag_coord_mask |= 0x8u;
                    break;
                case nir_intrinsic_load_front_face:
                case nir_intrinsic_load_front_face_fsign:
                    ena |= S_0286CC_FRONT_FACE_ENA(1u);
                    break;
                case nir_intrinsic_load_sample_id:
                case nir_intrinsic_load_layer_id:
                    ena |= S_0286CC_ANCILLARY_ENA(1u);
                    break;
                case nir_intrinsic_load_sample_mask_in:
                    ena |= S_0286CC_SAMPLE_COVERAGE_ENA(1u);
                    break;
                case nir_intrinsic_load_pixel_coord:
                    ena |= S_0286CC_POS_FIXED_PT_ENA(1u);
                    break;
                case nir_intrinsic_load_interpolated_input:
                case nir_intrinsic_load_input: {
                    const unsigned loc = nir_intrinsic_io_semantics(intr).location;
                    if (loc < 64u) {
                        if (intr->intrinsic == nir_intrinsic_load_input) {
                            scan.interp_mode_by_slot[loc] = INTERP_MODE_FLAT;
                        } else if (nir_def_instr(intr->src[0].ssa)->type == nir_instr_type_intrinsic) {
                            const auto *bary = nir_instr_as_intrinsic(nir_def_instr(intr->src[0].ssa));
                            if (bary->intrinsic == nir_intrinsic_load_barycentric_pixel ||
                                bary->intrinsic == nir_intrinsic_load_barycentric_centroid ||
                                bary->intrinsic == nir_intrinsic_load_barycentric_sample) {
                                scan.interp_mode_by_slot[loc] = nir_intrinsic_interp_mode(bary);
                            }
                        }
                        if (intr->def.bit_size == 16u) {
                            scan.is_16bit_by_slot[loc] = true;
                        }
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }
    }

    for (unsigned i = 0u; i < 4u; ++i) {
        if (frag_coord_mask & (1u << i)) {
            ena |= S_0286CC_POS_X_FLOAT_ENA(1u) << i;
        }
    }
    if (G_0286CC_POS_W_FLOAT_ENA(ena)) {
        /* radv_shader.c:3893-3896: POS_W_FLOAT requires at least one PERSP_*. */
        ena |= S_0286CC_PERSP_CENTER_ENA(1u);
    }
    if (!(ena & 0x7Fu) && !G_0286CC_LINE_STIPPLE_TEX_ENA(ena)) {
        /* radv_shader.c:3898-3911: GFX11 minimum input is LINE_STIPPLE_TEX_ENA. */
        ena |= S_0286CC_LINE_STIPPLE_TEX_ENA(1u);
    }

    scan.spi_ps_input_ena = ena;
}

bool lower_load_point_coord_cb(nir_builder *b, nir_intrinsic_instr *intr, void *) {
    if (intr->intrinsic != nir_intrinsic_load_point_coord) return false;
    b->cursor = nir_before_instr(&intr->instr);
    struct _nir_load_barycentric_pixel_indices bidx{};
    bidx.interp_mode = INTERP_MODE_SMOOTH;
    nir_def *bary = _nir_build_load_barycentric_pixel(b, 32u, bidx);
    struct _nir_load_interpolated_input_indices iidx{};
    iidx.base = 0;
    iidx.component = 0;
    iidx.dest_type = nir_type_float32;
    iidx.io_semantics.location = VARYING_SLOT_PNTC;
    iidx.io_semantics.num_slots = 1;
    nir_def *pc = _nir_build_load_interpolated_input(
        b, intr->def.num_components, 32u, bary, nir_imm_int(b, 0), iidx);
    if (intr->def.bit_size == 16u) {
        pc = nir_f2f16(b, pc);
    }
    nir_def_rewrite_uses(&intr->def, pc);
    nir_instr_remove(&intr->instr);
    return true;
}

struct PsOutputFixState {
    uint8_t a8_mrt_mask = 0u;
    bool has_dual_src_output = false;
};

/* Rewrite dual-source outputs (dual_source_blend_index == 1 -> FRAG_RESULT_DUAL_SRC_BLEND)
 * and swizzle A8Unorm MRT outputs (alpha -> red channel for R8_UNORM hardware backing). */
bool fixup_ps_outputs_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data) {
    if (intr->intrinsic != nir_intrinsic_store_output) return false;
    auto *st = static_cast<PsOutputFixState *>(data);
    bool changed = false;

    nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
    if (sem.dual_source_blend_index == 1u) {
        sem.location = FRAG_RESULT_DUAL_SRC_BLEND;
        sem.dual_source_blend_index = 0u;
        nir_intrinsic_set_io_semantics(intr, sem);
        st->has_dual_src_output = true;
        changed = true;
    }

    /* Note: GFX11_FMT_A8_UNORM renders natively via CB_SWAP_ALT_REV (___X), so
     * a8_mrt_mask is intentionally a deprecated no-op (PS keeps normal .a export). */
    (void)st->a8_mrt_mask;
    return changed;
}

/* Lower nir_intrinsic_load_sample_positions_amd & load_rasterization_samples_amd
 * emitted by ac_nir_lower_ps_early for pull-model load_barycentric_at_sample. */
bool lower_ps_sample_positions_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data) {
    const uint32_t samples = *static_cast<const uint32_t *>(data);
    if (intr->intrinsic == nir_intrinsic_load_rasterization_samples_amd) {
        b->cursor = nir_before_instr(&intr->instr);
        nir_def_rewrite_uses(&intr->def, nir_imm_int(b, static_cast<int>(samples)));
        nir_instr_remove(&intr->instr);
        return true;
    }
    if (intr->intrinsic != nir_intrinsic_load_sample_positions_amd) return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *sid = intr->src[0].ssa;
    static constexpr float kPos2x[2][2] = {
        { 0.5f + 4.0f / 16.0f, 0.5f + 4.0f / 16.0f },
        { 0.5f - 4.0f / 16.0f, 0.5f - 4.0f / 16.0f },
    };
    static constexpr float kPos4x[4][2] = {
        { 0.5f - 2.0f / 16.0f, 0.5f - 6.0f / 16.0f },
        { 0.5f + 6.0f / 16.0f, 0.5f - 2.0f / 16.0f },
        { 0.5f - 6.0f / 16.0f, 0.5f + 2.0f / 16.0f },
        { 0.5f + 2.0f / 16.0f, 0.5f + 6.0f / 16.0f },
    };
    static constexpr float kPos8x[8][2] = {
        { 0.5f + 1.0f / 16.0f, 0.5f - 3.0f / 16.0f },
        { 0.5f - 1.0f / 16.0f, 0.5f + 3.0f / 16.0f },
        { 0.5f + 5.0f / 16.0f, 0.5f + 1.0f / 16.0f },
        { 0.5f - 3.0f / 16.0f, 0.5f - 5.0f / 16.0f },
        { 0.5f - 5.0f / 16.0f, 0.5f + 5.0f / 16.0f },
        { 0.5f - 7.0f / 16.0f, 0.5f - 1.0f / 16.0f },
        { 0.5f + 3.0f / 16.0f, 0.5f + 7.0f / 16.0f },
        { 0.5f + 7.0f / 16.0f, 0.5f - 7.0f / 16.0f },
    };
    const float (*tbl)[2] = nullptr;
    uint32_t cnt = 1u;
    if (samples == 2u) { tbl = kPos2x; cnt = 2u; }
    else if (samples == 4u) { tbl = kPos4x; cnt = 4u; }
    else if (samples == 8u) { tbl = kPos8x; cnt = 8u; }
    nir_def *res = nir_imm_vec2(b, 0.5f, 0.5f);
    if (tbl) {
        res = nir_imm_vec2(b, tbl[0][0], tbl[0][1]);
        for (uint32_t i = 1u; i < cnt; ++i) {
            nir_def *cand = nir_imm_vec2(b, tbl[i][0], tbl[i][1]);
            res = nir_bcsel(b, nir_ieq_imm(b, sid, static_cast<int>(i)), cand, res);
        }
    }
    nir_def_rewrite_uses(&intr->def, res);
    nir_instr_remove(&intr->instr);
    return true;
}

int compile_nir_ps(const ac_compiler_info *comp_info,
                   nir_shader *nir_in,
                   const uint32_t *vs_param_slots,
                   uint32_t num_vs_params,
                   bool capture_disasm,
                   const char *label,
                   phx_compiled_ps_t *out_ps,
                   const uint32_t mrt_col_fmts[8] = nullptr,
                   uint32_t sample_count = 1u,
                   const char (*vs_param_names)[64] = nullptr,
                   const std::unordered_map<uint32_t, std::string> *ps_input_names = nullptr,
                   bool req_dual_src_blend = false,
                   uint8_t a8_mrt_mask = 0u,
                   uint32_t vs_param_prim_mask = 0u) {
    /* Ownership of nir_in is ALWAYS consumed by this function. */
    NirGuard nir_guard(nir_in);
    nir_shader *nir = nir_guard.get();
    if (!nir || !out_ps) {
        return EINVAL;
    }

    const uint32_t eff_samples = (sample_count == 0u) ? 1u : sample_count;
    if (!is_valid_sample_count(eff_samples)) {
        set_err(out_ps, "PS %s: invalid sample_count %u (expected 0, 1, 2, or 4)",
                label, sample_count);
        return EINVAL;
    }
    if (mrt_col_fmts) {
        for (unsigned mrt = 0u; mrt < 8u; ++mrt) {
            if (!is_valid_spi_col_fmt(mrt_col_fmts[mrt])) {
                set_err(out_ps, "PS %s: invalid mrt_col_fmts[%u]=%u (expected 0..%u)",
                        label, mrt, mrt_col_fmts[mrt],
                        static_cast<unsigned>(V_028714_SPI_SHADER_32_ABGR));
                return EINVAL;
            }
        }
    }
    auto resolve_mrt_fmt = [&](unsigned mrt) -> uint32_t {
        if (!mrt_col_fmts) return V_028714_SPI_SHADER_32_ABGR;
        const uint32_t f = mrt_col_fmts[mrt];
        return (f != 0u) ? f : V_028714_SPI_SHADER_32_ABGR;
    };

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    NIR_PASS(_, nir, nir_split_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_continue_constructs);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), 64u);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    run_nir_opt_loop(nir);
    NIR_PASS(_, nir, nir_remove_dead_variables,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp), nullptr);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    bool uses_tex = false;
    bool uses_images = false;
    bool dummy_inst = false, dummy_bv = false, dummy_bi = false;
    std::string scan_err;
    if (!scan_unsupported_gfx_ops(nir, /*is_vs=*/false, /*allow_vs_load_input=*/false,
                                  uses_tex, uses_images,
                                  dummy_inst, dummy_bv, dummy_bi, scan_err)) {
        set_err(out_ps, "PS %s: %s", label, scan_err.c_str());
        return ENOTSUP;
    }

    /* Lower standalone load_point_coord to interpolated VARYING_SLOT_PNTC input. */
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_load_point_coord_cb,
             nir_metadata_control_flow, nullptr);

    /* Rewrite dual-source outputs & A8Unorm alpha->red outputs before early/late PS lowering. */
    PsOutputFixState out_fix{};
    out_fix.a8_mrt_mask = a8_mrt_mask;
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, fixup_ps_outputs_cb,
             nir_metadata_control_flow, &out_fix);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    const bool eff_dual_src = req_dual_src_blend || out_fix.has_dual_src_output ||
                              ((nir->info.outputs_written & (1ULL << FRAG_RESULT_DUAL_SRC_BLEND)) != 0ULL);

    /* Determine color export formats from outputs_written. */
    uint32_t spi_shader_col_format = 0u;
    const uint64_t ow = nir->info.outputs_written;
    if (ow & (1ULL << FRAG_RESULT_COLOR)) {
        spi_shader_col_format |= resolve_mrt_fmt(0u);
    }
    for (unsigned mrt = 0u; mrt < 8u; ++mrt) {
        if (ow & (1ULL << (FRAG_RESULT_DATA0 + mrt))) {
            spi_shader_col_format |= resolve_mrt_fmt(mrt) << (mrt * 4u);
        }
    }
    if (eff_dual_src) {
        const uint32_t c0_fmt = resolve_mrt_fmt(0u);
        spi_shader_col_format = (spi_shader_col_format & ~0xFFu) | c0_fmt | (c0_fmt << 4);
    }
    const uint32_t cb_shader_mask = ac_get_cb_shader_mask(spi_shader_col_format);
    const bool writes_color0 = (cb_shader_mask & 0xFu) != 0u;

    /* Early PS lowering. */
    ac_nir_lower_ps_early_options early_opts{};
    early_opts.msaa_disabled = (eff_samples <= 1u);
    early_opts.alpha_func = COMPARE_FUNC_ALWAYS;
    early_opts.spi_shader_col_format_hint = spi_shader_col_format;
    NIR_PASS(_, nir, ac_nir_lower_ps_early, &early_opts);
    uint32_t eff_samples_mut = eff_samples;
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_ps_sample_positions_cb,
             nir_metadata_control_flow, &eff_samples_mut);
    run_nir_opt_loop(nir);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    uint32_t writes_mrt_mask = 0u;
    const uint64_t ow_post = nir->info.outputs_written;
    const bool writes_z = (ow_post & (1ULL << FRAG_RESULT_DEPTH)) != 0ULL;
    const bool writes_stencil = (ow_post & (1ULL << FRAG_RESULT_STENCIL)) != 0ULL;
    const bool writes_sample_mask = (ow_post & (1ULL << FRAG_RESULT_SAMPLE_MASK)) != 0ULL;
    const uint32_t spi_shader_z_format =
        ac_get_spi_shader_z_format(writes_z, writes_stencil, writes_sample_mask, false);
    if ((ow_post & (1ULL << FRAG_RESULT_COLOR)) && (cb_shader_mask & 0xFu) != 0u) {
        writes_mrt_mask |= 0x1u;
    }
    for (unsigned mrt = 0u; mrt < 8u; ++mrt) {
        if ((ow_post & (1ULL << (FRAG_RESULT_DATA0 + mrt))) &&
            ((cb_shader_mask >> (mrt * 4u)) & 0xFu) != 0u) {
            writes_mrt_mask |= (1u << mrt);
        }
    }

    /* M9D: Rewrite PS inputs that link to per-primitive mesh outputs into
     * nir_intrinsic_load_per_primitive_input and mark per_primitive_inputs BEFORE
     * ac_nir_assign_fs_input_locations so GFX11 orders PRIM_ATTR inputs LAST! */
    if (vs_param_prim_mask != 0u && vs_param_slots != nullptr) {
        const uint32_t eff_vs_params = std::min<uint32_t>(num_vs_params, PHX_GFX_MAX_VARYINGS);
        uint64_t ps_prim_slots = 0ULL;
        const uint64_t ir0 = nir->info.inputs_read;
        for (unsigned slot = 0u; slot < 64u; ++slot) {
            if ((ir0 & (1ULL << slot)) == 0ULL) continue;
            if (slot == VARYING_SLOT_LAYER || slot == VARYING_SLOT_POS ||
                slot == VARYING_SLOT_FACE || slot == VARYING_SLOT_PNTC) continue;
            int matched_p = -1;
            if (vs_param_names && ps_input_names) {
                auto pit = ps_input_names->find(slot);
                if (pit != ps_input_names->end() && !pit->second.empty()) {
                    const size_t tlen = pit->second.size();
                    for (uint32_t p = 0u; p < eff_vs_params; ++p) {
                        const size_t plen = strnlen(vs_param_names[p], 64u);
                        if (plen > 0u && plen == tlen &&
                            memcmp(vs_param_names[p], pit->second.data(), plen) == 0) {
                            matched_p = static_cast<int>(p);
                            break;
                        }
                    }
                }
            }
            if (matched_p < 0) {
                for (uint32_t p = 0u; p < eff_vs_params; ++p) {
                    if (vs_param_slots[p] == slot) { matched_p = static_cast<int>(p); break; }
                }
            }
            if (matched_p >= 0 && (vs_param_prim_mask & (1u << matched_p)) != 0u) {
                ps_prim_slots |= (1ULL << slot);
            }
        }
        if (ps_prim_slots != 0ULL) {
            nir->info.per_primitive_inputs |= ps_prim_slots;
            nir_shader_intrinsics_pass(
                nir,
                [](nir_builder *b, nir_intrinsic_instr *intr, void *d) -> bool {
                    const uint64_t mask = *static_cast<const uint64_t *>(d);
                    if (intr->intrinsic != nir_intrinsic_load_interpolated_input &&
                        intr->intrinsic != nir_intrinsic_load_input) {
                        return false;
                    }
                    const nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
                    if (sem.location >= 64u || (mask & (1ULL << sem.location)) == 0ULL) return false;
                    b->cursor = nir_before_instr(&intr->instr);
                    nir_intrinsic_instr *pp =
                        nir_intrinsic_instr_create(b->shader, nir_intrinsic_load_per_primitive_input);
                    pp->num_components = intr->num_components;
                    nir_def_init(&pp->instr, &pp->def, intr->num_components, intr->def.bit_size);
                    pp->src[0] = nir_src_for_ssa(nir_imm_int(b, 0));
                    nir_intrinsic_set_base(pp, nir_intrinsic_base(intr));
                    nir_intrinsic_set_component(pp, nir_intrinsic_component(intr));
                    nir_intrinsic_set_dest_type(pp, nir_intrinsic_dest_type(intr));
                    nir_intrinsic_set_io_semantics(pp, sem);
                    nir_builder_instr_insert(b, &pp->instr);
                    nir_def_rewrite_uses(&intr->def, &pp->def);
                    nir_instr_remove(&intr->instr);
                    return true;
                },
                nir_metadata_control_flow, &ps_prim_slots);
            NIR_PASS(_, nir, nir_opt_dce);
        }
    }

    /* Assign exact driver locations for FS inputs (sets intrinsic base == SPI_PS_INPUT_CNTL idx). */
    NIR_PASS(_, nir, ac_nir_assign_fs_input_locations);

    /* Widen <32-bit PS inputs to 32-bit (matching VS attribute ring width) before scanning. */
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, widen_16bit_ps_inputs_cb,
             nir_metadata_control_flow, nullptr);

    /* Lower monolithic load_frag_coord into GFX11 separate xy/z/w_rcp before scanning ena bits. */
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_load_frag_coord_cb,
             nir_metadata_control_flow, nullptr);
    NIR_PASS(_, nir, nir_opt_dce);

    /* Scan PS input VGPR enables & build spi_ps_input_cntl[]. */
    PsInputScan in_scan{};
    scan_ps_inputs_and_ena(nir, in_scan);

    const uint64_t inputs_read = nir->info.inputs_read;
    uint32_t num_ps_inputs = 0u;
    for (unsigned slot = 0u; slot < 64u; ++slot) {
        if ((inputs_read & (1ULL << slot)) == 0ULL) continue;
        if (slot == VARYING_SLOT_LAYER || slot == VARYING_SLOT_POS ||
            slot == VARYING_SLOT_FACE) {
            continue;
        }
        const unsigned idx = ac_nir_get_io_driver_location(nir, slot, /*is_input=*/true);
        if (idx >= PHX_GFX_MAX_VARYINGS) {
            set_err(out_ps, "PS %s input index %u exceeds 32", label, idx);
            return ENOTSUP;
        }
        uint32_t cntl = 0u;
        bool matched_is_prim = false;
        if (slot == VARYING_SLOT_PNTC) {
            cntl = S_028644_PT_SPRITE_TEX(1u) | S_028644_OFFSET(0x20u);
            out_ps->spi_ps_input_cntl[idx] = cntl;
            num_ps_inputs = std::max(num_ps_inputs, static_cast<uint32_t>(idx + 1u));
            continue;
        }
        if (vs_param_slots) {
            bool found = false;
            const uint32_t eff_vs_params = std::min<uint32_t>(num_vs_params, PHX_GFX_MAX_VARYINGS);
            /* Semantic-name varying linking first (AIR VS/PS field names may use different
             * numeric slots when struct members differ in count/order). */
            if (vs_param_names && ps_input_names) {
                auto pit = ps_input_names->find(slot);
                if (pit != ps_input_names->end() && !pit->second.empty()) {
                    const size_t target_len = pit->second.size();
                    for (uint32_t p = 0u; p < eff_vs_params; ++p) {
                        const size_t plen = strnlen(vs_param_names[p], 64u);
                        if (plen > 0u && plen == target_len &&
                            memcmp(vs_param_names[p], pit->second.data(), plen) == 0) {
                            cntl = S_028644_OFFSET(p);
                            matched_is_prim = ((vs_param_prim_mask & (1u << p)) != 0u);
                            found = true;
                            break;
                        }
                    }
                }
            }
            if (!found) {
                for (uint32_t p = 0u; p < eff_vs_params; ++p) {
                    if (vs_param_slots[p] == slot) {
                        cntl = S_028644_OFFSET(p);
                        matched_is_prim = ((vs_param_prim_mask & (1u << p)) != 0u);
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                cntl = S_028644_OFFSET(0x20u) | S_028644_DEFAULT_VAL(0u);
            }
        } else {
            /* Standalone PS compile without linked VS: assign sequential offset. */
            cntl = S_028644_OFFSET(idx);
        }
        /* Mesa radv_cmd_buffer.c:3536-3555: PRIM_ATTR vs FLAT_SHADE vs FP16_INTERP_MODE. */
        if (matched_is_prim) {
            cntl |= S_028644_PRIM_ATTR(1u);
        } else if (in_scan.interp_mode_by_slot[slot] == INTERP_MODE_FLAT) {
            cntl |= S_028644_FLAT_SHADE(1u);
        } else if (in_scan.is_16bit_by_slot[slot] && (cntl & 0x20u) == 0u) {
            cntl |= S_028644_FP16_INTERP_MODE(1u) | S_028644_ATTR0_VALID(1u);
        }
        out_ps->spi_ps_input_cntl[idx] = cntl;
        num_ps_inputs = std::max(num_ps_inputs, static_cast<uint32_t>(idx + 1u));
    }

    const uint32_t spi_ps_input_ena = in_scan.spi_ps_input_ena;
    const uint32_t spi_ps_input_addr = spi_ps_input_ena;

    /* Setup GFX11 PS ac_shader_args matching radv_shader_args.c:888-913. */
    ac_shader_args args{};
    ac_arg res_table_arg{};
    ac_add_arg(&args, AC_ARG_SGPR, 2u, AC_ARG_CONST_ADDR, &res_table_arg); /* s[0:1] = res_table_va */
    const uint32_t user_sgpr_count = args.num_sgprs_used;
    ac_add_arg(&args, AC_ARG_SGPR, 1u, AC_ARG_VALUE, &args.prim_mask);

    ac_add_arg(&args, AC_ARG_VGPR, 2u, AC_ARG_VALUE, &args.persp_sample);
    ac_add_arg(&args, AC_ARG_VGPR, 2u, AC_ARG_VALUE, &args.persp_center);
    ac_add_arg(&args, AC_ARG_VGPR, 2u, AC_ARG_VALUE, &args.persp_centroid);
    ac_add_arg(&args, AC_ARG_VGPR, 3u, AC_ARG_VALUE, &args.pull_model);
    ac_add_arg(&args, AC_ARG_VGPR, 2u, AC_ARG_VALUE, &args.linear_sample);
    ac_add_arg(&args, AC_ARG_VGPR, 2u, AC_ARG_VALUE, &args.linear_center);
    ac_add_arg(&args, AC_ARG_VGPR, 2u, AC_ARG_VALUE, &args.linear_centroid);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.line_stipple_tex_ena);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.frag_pos[0]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.frag_pos[1]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.frag_pos[2]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.frag_pos[3]);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.front_face);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.ancillary);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.sample_coverage);
    ac_add_arg(&args, AC_ARG_VGPR, 1u, AC_ARG_VALUE, &args.pos_fixed_pt);
    ac_compact_ps_vgpr_args(&args, spi_ps_input_ena);

    /* Lower buffer IO and texture descriptors using Unified GFX11 Resource Table ABI. */
    ResLowerState res_st{};
    res_st.args = &args;
    res_st.res_table_arg = res_table_arg;
    res_st.sample_count = eff_samples;
    res_st.is_ps = true;
    nir_shader_intrinsics_pass(nir, lower_metal_buf_io_cb, nir_metadata_none, &res_st);
    if (!res_st.had_error) {
        lower_gfx_tex_descriptors(nir, &res_st);
        if (res_st.uses_textures || res_st.uses_images) {
            NIR_PASS(_, nir, ac_nir_lower_resinfo, GFX11);
            nir_shader_instructions_pass(nir, lower_descriptor_amd_identity_cb,
                                         nir_metadata_control_flow, nullptr);
            ac_nir_lower_tex_coords_options tc_opts{};
            tc_opts.gfx_level = GFX11;
            tc_opts.lower_array_layer_round_even = true;
            NIR_PASS(_, nir, ac_nir_lower_tex_coords, &tc_opts);
        }
    }
    if (res_st.had_error) {
        set_err(out_ps, "PS %s descriptor lowering failed: %s", label, res_st.error.c_str());
        return ENOTSUP;
    }

    /* Late PS lowering (emits GFX11 color/depth exports & dual-source blend swizzle). */
    ac_nir_lower_ps_late_options late_opts{};
    late_opts.gfx_level = GFX11;
    late_opts.use_aco = true;
    late_opts.uses_discard = nir->info.fs.uses_discard;
    late_opts.dual_src_blend = eff_dual_src;
    late_opts.spi_shader_col_format = spi_shader_col_format;
    late_opts.no_color_export = false;
    NIR_PASS(_, nir, ac_nir_lower_ps_late, &late_opts);

    /* Backend lowering & SMEM flagging (uniform SRD loads -> s_load_dwordx8 / s_load_dwordx4).
     * Match Mesa radv_pipeline.c:530-550: flag SMEM BEFORE ac_nir_lower_mem_access_bit_sizes
     * so 8/16-bit and misaligned SMEM loads widen to 4B-aligned s_load_dword + shifts. */
    const bool ps_uses_subgroup_ops = scan_nir_uses_subgroup_ops(nir);
    const uint32_t ps_wave_size = ps_uses_subgroup_ops ? 32u : 64u;
    run_gfx11_backend_nir_passes(nir, ps_wave_size);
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
        .hw_stage = AC_HW_PIXEL_SHADER,
        .wave_size = ps_wave_size,
        .workgroup_size = ps_wave_size,
        .use_llvm = false,
        .load_grid_size_from_user_sgpr = false,
    };
    NIR_PASS(_, nir, ac_nir_lower_intrinsics_to_args, &args, &lita_opts);
    clean_unsupported_barriers(nir);
    NIR_PASS(_, nir, nir_lower_load_const_to_scalar);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);
    nir_divergence_analysis(nir);

    std::string post_err;
    if (!check_nir_supported_gfx_post_lower(nir, /*is_vs=*/false, post_err)) {
        set_err(out_ps, "PS %s: %s", label, post_err.c_str());
        return ENOTSUP;
    }

    const bool writes_memory = nir->info.writes_memory || any_image_write_bits(res_st.image_write_mask);
    const bool early_frag_test = nir->info.fs.early_fragment_tests;
    const bool can_discard = nir->info.fs.uses_discard;

    /* Invoke ACO. */
    aco_compiler_options aco_opts{};
    aco_opts.compiler_info = comp_info;
    aco_opts.record_asm = capture_disasm;
    aco_opts.record_ir = false;
    aco_opts.record_stats = false;
    aco_opts.wgp_mode = false;
    aco_opts.is_opengl = false;
    aco_opts.family = CHIP_PHOENIX;
    aco_opts.gfx_level = GFX11;
    aco_opts.address32_hi = 0u;

    aco_shader_info aco_info{};
    aco_info.hw_stage = AC_HW_PIXEL_SHADER;
    aco_info.wave_size = static_cast<uint8_t>(ps_wave_size);
    aco_info.workgroup_size = ps_wave_size;
    aco_info.ps.num_inputs = num_ps_inputs;
    aco_info.ps.spi_ps_input_ena = spi_ps_input_ena;
    aco_info.ps.spi_ps_input_addr = spi_ps_input_addr;

    AcoCapture cap{};
    void *priv = &cap;
    aco_compile_shader(&aco_opts, &aco_info, 1u, &nir, &args, aco_binary_cb, &priv);

    if (cap.oom) {
        set_err(out_ps, "PS %s: OOM in ACO binary callback", label);
        return ENOMEM;
    }
    if (!cap.called || cap.code.empty()) {
        set_err(out_ps, "PS %s: aco_compile_shader produced empty binary", label);
        return EIO;
    }
    uint32_t scratch_bytes_per_wave = cap.config.scratch_bytes_per_wave;
    if (scratch_bytes_per_wave > 0u) {
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE) {
            set_err(out_ps, "PS %s requires %u B/wave scratch (exceeds %u B limit)", label,
                    scratch_bytes_per_wave, PHX_MAX_SCRATCH_BYTES_PER_WAVE);
            return ENOTSUP;
        }
        /* GFX11 SPI_TMPRING_SIZE.WAVESIZE granularity is 256 bytes (shift=8). */
        scratch_bytes_per_wave = (scratch_bytes_per_wave + 255u) & ~255u;
        if (scratch_bytes_per_wave > PHX_MAX_SCRATCH_BYTES_PER_WAVE ||
            (scratch_bytes_per_wave >> 8u) > 0x3FFFFu) {
            set_err(out_ps, "PS %s scratch wavesize overflow (%u B/wave)",
                    label, scratch_bytes_per_wave);
            return ENOTSUP;
        }
    }

    const uint32_t num_vgprs = cap.config.num_vgprs ? cap.config.num_vgprs : 8u;
    const uint32_t num_sgprs = cap.config.num_sgprs;
    const uint32_t lds_bytes = cap.config.lds_size;
    if (num_vgprs < 1u || num_vgprs > kMaxVgprs || num_sgprs > kMaxSgprs ||
        lds_bytes > kMaxLdsBytes || user_sgpr_count > kMaxUserSgprs) {
        set_err(out_ps, "PS %s ACO resource overflow (vgpr=%u sgpr=%u lds=%u usgpr=%u)",
                label, num_vgprs, num_sgprs, lds_bytes, user_sgpr_count);
        return ENOTSUP;
    }

    /* Encode GFX11 PS SPI_SHADER_PGM_RSRC1/2/3/4_PS using Mesa amdgfxregs.h.
     * Verified against radv_shader.c:1954-2020 and 2305-2430. */
    const unsigned shared_vgpr_blocks = cap.config.num_shared_vgprs / 8u;
    const uint32_t vgpr_gran = (ps_wave_size == 32u) ? 8u : 4u;
    const uint32_t rsrc1 =
        S_00B028_VGPRS((num_vgprs - 1u) / vgpr_gran) |
        S_00B028_FLOAT_MODE(cap.config.float_mode) |
        S_00B028_DX10_CLAMP(1u) |
        S_00B028_MEM_ORDERED(1u);

    const uint32_t rsrc2 =
        S_00B02C_SCRATCH_EN(cap.config.scratch_bytes_per_wave > 0u ? 1u : 0u) |
        S_00B02C_USER_SGPR(user_sgpr_count) |
        S_00B02C_USER_SGPR_MSB_GFX10(user_sgpr_count >> 5) |
        S_00B02C_SHARED_VGPR_CNT(shared_vgpr_blocks);

    const uint32_t rsrc3 = S_00B01C_CU_EN(0xFFFFu) | S_00B01C_WAVE_LIMIT_GFX7(0x3Fu);

    const unsigned pref_exec_bytes =
        cap.exec_size ? cap.exec_size : static_cast<unsigned>(cap.code.size() * 4u);
    const unsigned inst_pref_size =
        ac_get_instr_prefetch_size(GFX11, kGfx11PrefetchDist, pref_exec_bytes);
    const uint32_t rsrc4 = S_00B004_INST_PREF_SIZE(inst_pref_size);

    const bool param_gen = (num_ps_inputs == 0u && lds_bytes > 0u);
    const uint32_t spi_ps_in_control =
        S_0286D8_PS_W32_EN(ps_wave_size == 32u ? 1u : 0u) |
        S_0286D8_NUM_INTERP(num_ps_inputs) |
        S_0286D8_PARAM_GEN(param_gen ? 1u : 0u);

    const unsigned z_order = (early_frag_test || !writes_memory)
                                 ? V_02880C_EARLY_Z_THEN_LATE_Z
                                 : V_02880C_LATE_Z;
    const uint32_t db_shader_control =
        S_02880C_Z_EXPORT_ENABLE(writes_z ? 1u : 0u) |
        S_02880C_STENCIL_TEST_VAL_EXPORT_ENABLE(writes_stencil ? 1u : 0u) |
        S_02880C_KILL_ENABLE(can_discard ? 1u : 0u) |
        S_02880C_MASK_EXPORT_ENABLE(writes_sample_mask ? 1u : 0u) |
        S_02880C_CONSERVATIVE_Z_EXPORT(V_02880C_EXPORT_ANY_Z) |
        S_02880C_Z_ORDER(z_order) |
        S_02880C_DEPTH_BEFORE_SHADER(early_frag_test ? 1u : 0u) |
        S_02880C_EXEC_ON_HIER_FAIL(writes_memory ? 1u : 0u) |
        S_02880C_EXEC_ON_NOOP(writes_memory ? 1u : 0u);

    uint32_t *code_copy = nullptr;
    char *disasm_copy = nullptr;
    if (!alloc_code_and_disasm(cap, capture_disasm, &code_copy, &disasm_copy)) {
        set_err(out_ps, "PS %s: OOM allocating output buffers", label);
        return ENOMEM;
    }

    out_ps->code                  = code_copy;
    out_ps->code_dw               = static_cast<uint32_t>(cap.code.size());
    out_ps->rsrc1                 = rsrc1;
    out_ps->rsrc2                 = rsrc2;
    out_ps->rsrc3                 = rsrc3;
    out_ps->rsrc4                 = rsrc4;
    out_ps->num_sgprs             = num_sgprs;
    out_ps->num_vgprs             = num_vgprs;
    out_ps->user_sgpr_count       = user_sgpr_count;
    out_ps->wave_size             = ps_wave_size;
    out_ps->spi_ps_input_ena      = spi_ps_input_ena;
    out_ps->spi_ps_input_addr     = spi_ps_input_addr;
    out_ps->spi_ps_in_control     = spi_ps_in_control;
    out_ps->num_ps_inputs         = num_ps_inputs;
    out_ps->spi_shader_z_format   = spi_shader_z_format;
    out_ps->spi_shader_col_format = spi_shader_col_format;
    out_ps->cb_shader_mask        = cb_shader_mask;
    out_ps->db_shader_control     = db_shader_control;
    out_ps->writes_color0         = writes_color0;
    out_ps->uses_textures         = res_st.uses_textures || uses_tex;
    out_ps->uses_fb_fetch         = res_st.uses_fb_fetch;
    out_ps->disasm                = disasm_copy;
    out_ps->writes_mrt_mask       = writes_mrt_mask;
    out_ps->sample_count          = eff_samples;
    out_ps->scratch_bytes_per_wave = scratch_bytes_per_wave;
    memcpy(out_ps->image_write_mask, res_st.image_write_mask, sizeof(out_ps->image_write_mask));
    out_ps->fb_fetch_mask         = res_st.fb_fetch_mask;
    out_ps->uses_images           = res_st.uses_images || uses_images;
    out_ps->dual_src_blend        = eff_dual_src;
    return 0;
}

/* --------------------------------------------------------------------------
 * Built-in NIR Graphics Shaders
 * -------------------------------------------------------------------------- */
void emit_store_output(nir_builder *b, nir_def *val, unsigned location, unsigned write_mask) {
    struct _nir_store_output_indices idx{};
    idx.base = 0;
    idx.write_mask = write_mask;
    idx.component = 0;
    idx.src_type = nir_type_float32;
    idx.io_semantics.location = location;
    idx.io_semantics.num_slots = 1;
    _nir_build_store_output(b, val, nir_imm_int(b, 0), idx);
}

nir_shader *build_triangle_vs_nir(const nir_shader_compiler_options *opts) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, opts, "phx_builtin_tri_vs");
    nir_def *vid = _nir_build_load_vertex_id_zero_base(&b);
    nir_def *is_v1 = nir_ieq_imm(&b, vid, 1);
    nir_def *is_v2 = nir_ieq_imm(&b, vid, 2);

    /* (0, -0.6), (-0.6, 0.6), (0.6, 0.6) */
    nir_def *px = nir_bcsel(&b, is_v2, nir_imm_float(&b, 0.6f),
                            nir_bcsel(&b, is_v1, nir_imm_float(&b, -0.6f),
                                      nir_imm_float(&b, 0.0f)));
    nir_def *py = nir_bcsel(&b, nir_ior(&b, is_v1, is_v2),
                            nir_imm_float(&b, 0.6f), nir_imm_float(&b, -0.6f));
    nir_def *pos = nir_vec4(&b, px, py, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
    emit_store_output(&b, pos, VARYING_SLOT_POS, 0xFu);

    /* RGB colors: (1,0,0), (0,1,0), (0,0,1) at VARYING_SLOT_VAR0. */
    nir_def *is_v0 = nir_ieq_imm(&b, vid, 0);
    nir_def *cr = nir_bcsel(&b, is_v0, nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.0f));
    nir_def *cg = nir_bcsel(&b, is_v1, nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.0f));
    nir_def *cb = nir_bcsel(&b, is_v2, nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.0f));
    nir_def *col = nir_vec4(&b, cr, cg, cb, nir_imm_float(&b, 1.0f));
    emit_store_output(&b, col, VARYING_SLOT_VAR0, 0xFu);

    return b.shader;
}

nir_shader *build_triangle_ps_nir(const nir_shader_compiler_options *opts) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, opts, "phx_builtin_tri_ps");
    struct _nir_load_barycentric_pixel_indices bidx{};
    bidx.interp_mode = INTERP_MODE_SMOOTH;
    nir_def *bary = _nir_build_load_barycentric_pixel(&b, 32u, bidx);

    struct _nir_load_interpolated_input_indices iidx{};
    iidx.base = 0;
    iidx.component = 0;
    iidx.dest_type = nir_type_float32;
    iidx.io_semantics.location = VARYING_SLOT_VAR0;
    iidx.io_semantics.num_slots = 1;
    nir_def *rgb = _nir_build_load_interpolated_input(&b, 3u, 32u, bary, nir_imm_int(&b, 0), iidx);
    nir_def *out = nir_vec4(&b, nir_channel(&b, rgb, 0u), nir_channel(&b, rgb, 1u),
                            nir_channel(&b, rgb, 2u), nir_imm_float(&b, 1.0f));
    emit_store_output(&b, out, FRAG_RESULT_DATA0, 0xFu);
    return b.shader;
}

nir_shader *build_textured_quad_vs_nir(const nir_shader_compiler_options *opts) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, opts, "phx_builtin_quad_vs");
    nir_def *vid = _nir_build_load_vertex_id_zero_base(&b);

    /* 2 triangles (6 vertices) covering [-0.8, 0.8] x [-0.8, 0.8]:
     *   0: (0,0) -> (-0.8, -0.8)
     *   1: (1,0) -> ( 0.8, -0.8)
     *   2: (0,1) -> (-0.8,  0.8)
     *   3: (1,0) -> ( 0.8, -0.8)
     *   4: (1,1) -> ( 0.8,  0.8)
     *   5: (0,1) -> (-0.8,  0.8) */
    nir_def *x_mask = nir_ior(&b, nir_ior(&b, nir_ieq_imm(&b, vid, 1), nir_ieq_imm(&b, vid, 3)),
                              nir_ieq_imm(&b, vid, 4));
    nir_def *y_mask = nir_ior(&b, nir_ior(&b, nir_ieq_imm(&b, vid, 2), nir_ieq_imm(&b, vid, 4)),
                              nir_ieq_imm(&b, vid, 5));

    nir_def *u = nir_bcsel(&b, x_mask, nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.0f));
    nir_def *v = nir_bcsel(&b, y_mask, nir_imm_float(&b, 1.0f), nir_imm_float(&b, 0.0f));
    nir_def *px = nir_bcsel(&b, x_mask, nir_imm_float(&b, 0.8f), nir_imm_float(&b, -0.8f));
    nir_def *py = nir_bcsel(&b, y_mask, nir_imm_float(&b, 0.8f), nir_imm_float(&b, -0.8f));

    nir_def *pos = nir_vec4(&b, px, py, nir_imm_float(&b, 0.0f), nir_imm_float(&b, 1.0f));
    emit_store_output(&b, pos, VARYING_SLOT_POS, 0xFu);

    nir_def *uv = nir_vec2(&b, u, v);
    emit_store_output(&b, uv, VARYING_SLOT_VAR0, 0x3u);

    return b.shader;
}

nir_shader *build_textured_quad_ps_nir(const nir_shader_compiler_options *opts) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, opts, "phx_builtin_quad_ps");
    struct _nir_load_barycentric_pixel_indices bidx{};
    bidx.interp_mode = INTERP_MODE_SMOOTH;
    nir_def *bary = _nir_build_load_barycentric_pixel(&b, 32u, bidx);

    struct _nir_load_interpolated_input_indices iidx{};
    iidx.base = 0;
    iidx.component = 0;
    iidx.dest_type = nir_type_float32;
    iidx.io_semantics.location = VARYING_SLOT_VAR0;
    iidx.io_semantics.num_slots = 1;
    nir_def *uv = _nir_build_load_interpolated_input(&b, 2u, 32u, bary, nir_imm_int(&b, 0), iidx);

    /* Sample texture slot 0 with sampler slot 0; lower_gfx_tex_descriptors loads
     * the 256-bit Image SRD from res_table_va+512 and 128-bit Sampler SRD from +1024. */
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1u);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->is_array = false;
    tex->is_shadow = false;
    tex->coord_components = 2u;
    tex->dest_type = nir_type_float32;
    tex->texture_index = 0u;
    tex->sampler_index = 0u;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4u, 32u);
    nir_builder_instr_insert(&b, &tex->instr);

    emit_store_output(&b, &tex->def, FRAG_RESULT_DATA0, 0xFu);
    return b.shader;
}

/* --------------------------------------------------------------------------
 * Metallib Lookup & AIR -> NIR Helpers
 * -------------------------------------------------------------------------- */
const nm::air::MtlbFunctionEntry *find_mtlb_function(const nm::air::MtlbArchive &archive,
                                                     const char *func_name,
                                                     bool allow_base_fallback = true) {
    if (!func_name || func_name[0] == '\0') return nullptr;
    for (const auto &fn : archive.functions) {
        if (fn.name == func_name) return &fn;
    }
    if (!allow_base_fallback) return nullptr;
    for (const auto &fn : archive.functions) {
        if (nm::air::extract_itanium_base_name(fn.name) == func_name) return &fn;
    }
    if (archive.functions.size() == 1u && archive.functions[0].name == "*") {
        return &archive.functions[0];
    }
    return nullptr;
}

const nm::air::AirEntryPointMeta *find_air_entry_for_stage(const nm::air::AirModule &mod,
                                                           nm::air::AirStage stage,
                                                           const char *func_name) {
    for (const auto &ep : mod.entries) {
        if (ep.stage != stage) continue;
        if (ep.func_name == func_name) return &ep;
    }
    for (const auto &ep : mod.entries) {
        if (ep.stage != stage) continue;
        if (nm::air::extract_itanium_base_name(ep.func_name) == func_name) return &ep;
    }
    const nm::air::AirEntryPointMeta *only = nullptr;
    size_t count = 0u;
    for (const auto &ep : mod.entries) {
        if (ep.stage == stage) {
            only = &ep;
            ++count;
        }
    }
    return (count == 1u) ? only : nullptr;
}

template <typename OutT>
nir_shader *lower_mtlb_stage_to_nir(const nir_shader_compiler_options *nir_opts,
                                    const uint8_t *mtlb,
                                    size_t mtlb_size,
                                    const char *func_name,
                                    nm::air::AirStage stage,
                                    const phx_func_const_t *func_consts,
                                    uint32_t num_func_consts,
                                    OutT *out,
                                    std::vector<NmAirInlineSamplerInfo> *out_inline_samplers,
                                    int *out_rc,
                                    uint32_t sample_count = 1u,
                                    const uint8_t *const *extra_mtlbs = nullptr,
                                    const size_t *extra_mtlb_lens = nullptr,
                                    uint32_t num_extra_mtlbs = 0u,
                                    const phx_linked_func_t *linked_funcs = nullptr,
                                    uint32_t num_linked_funcs = 0u,
                                    std::unordered_map<uint32_t, std::string> *out_io_names = nullptr,
                                    uint32_t *out_patch_type = nullptr,
                                    uint32_t *out_patch_cp = nullptr,
                                    const uint32_t local_size_override[3] = nullptr,
                                    uint32_t *out_mesh_lds_off = nullptr,
                                    uint32_t *out_payload_size = nullptr) {
    if (num_func_consts > 4096u) {
        set_err(out, "too many function constants (%u > 4096)", num_func_consts);
        *out_rc = E2BIG;
        return nullptr;
    }
    if (num_func_consts > 0u && !func_consts) {
        set_err(out, "func_consts is NULL with num_func_consts=%u", num_func_consts);
        *out_rc = EINVAL;
        return nullptr;
    }
    if (num_extra_mtlbs > 0u && (!extra_mtlbs || !extra_mtlb_lens)) {
        set_err(out, "invalid extra_mtlbs arguments");
        *out_rc = EINVAL;
        return nullptr;
    }
    if (num_extra_mtlbs > 64u) {
        set_err(out, "too many extra metallibs (%u > 64)", num_extra_mtlbs);
        *out_rc = EINVAL;
        return nullptr;
    }

    nm::air::MtlbArchive archive;
    std::string parse_err;
    if (!nm::air::parse_mtlb(mtlb, mtlb_size, /*verify_sha256=*/false, archive, parse_err)) {
        set_err(out, "parse_mtlb failed: %s", parse_err.c_str());
        *out_rc = EINVAL;
        return nullptr;
    }

    const nm::air::MtlbFunctionEntry *mfn = find_mtlb_function(archive, func_name);
    if (!mfn || !mfn->has_bitcode || !mfn->bitcode_ptr || mfn->bitcode_size == 0u) {
        set_err(out, "function not found in metallib: %s", func_name);
        *out_rc = ENOENT;
        return nullptr;
    }

    nm::air::AirModule mod;
    std::string bc_err;
    if (!nm::air::parse_air_bitcode(mfn->bitcode_ptr, mfn->bitcode_size, mod, bc_err)) {
        set_err(out, "parse_air_bitcode failed for %s: %s", func_name, bc_err.c_str());
        *out_rc = EINVAL;
        return nullptr;
    }

    std::string md_err;
    if (!nm::air::parse_air_metadata(mod, md_err)) {
        set_err(out, "parse_air_metadata failed for %s: %s", func_name, md_err.c_str());
        *out_rc = EINVAL;
        return nullptr;
    }

    const char *lookup_entry_name = (mfn->name == "*") ? func_name : mfn->name.c_str();
    const nm::air::AirEntryPointMeta *entry = find_air_entry_for_stage(mod, stage, lookup_entry_name);
    if (!entry) {
        set_err(out, "no matching stage entry point metadata for %s", func_name);
        *out_rc = ENOENT;
        return nullptr;
    }

    const uint32_t eff_samples = (sample_count == 0u) ? 1u : sample_count;
    nm::air::LoweringOptions lopts{};
    lopts.allow_fp16 = true;
    lopts.bindless = false;
    lopts.tier2_argbuf = true;
    lopts.single_sample = (stage == nm::air::AirStage::Fragment) ? (eff_samples <= 1u) : false;
    lopts.raster_sample_count = (stage == nm::air::AirStage::Fragment) ? eff_samples : 1u;
    lopts.mtlb_function_count = static_cast<uint32_t>(archive.functions.size());
    if (local_size_override) {
        lopts.local_size_override[0] = local_size_override[0];
        lopts.local_size_override[1] = local_size_override[1];
        lopts.local_size_override[2] = local_size_override[2];
    }

    /* Resolve same-archive and companion *_dy.metallib helper functions. */
    {
        constexpr size_t kMaxLinkedMods = 64u;
        std::vector<std::shared_ptr<nm::air::MtlbArchive>> extra_archives;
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
                    *out_rc = EINVAL;
                    return nullptr;
                }
                extra_archives.push_back(std::move(ea));
            }
        }

        std::unordered_map<const uint8_t *, std::shared_ptr<nm::air::AirModule>> parsed_cache;
        std::vector<std::pair<const nm::air::AirModule *, const nm::air::MtlbArchive *>> worklist;
        worklist.push_back({&mod, &archive});

        /* Explicitly linked functions (vertexLinkedFunctions / fragmentLinkedFunctions). */
        std::vector<std::shared_ptr<nm::air::MtlbArchive>> linked_archives;
        if (linked_funcs && num_linked_funcs > 0u) {
            for (uint32_t li = 0u; li < num_linked_funcs && li < 64u; ++li) {
                const phx_linked_func_t &lf = linked_funcs[li];
                const char *ename = (lf.entry_name && lf.entry_name[0] != '\0') ? lf.entry_name : lf.link_name;
                if (!lf.mtlb || lf.mtlb_size == 0u || !ename || ename[0] == '\0') continue;
                auto la = std::make_shared<nm::air::MtlbArchive>();
                std::string lerr;
                if (!nm::air::parse_mtlb(lf.mtlb, lf.mtlb_size, /*verify_sha256=*/false, *la, lerr)) {
                    continue;
                }
                const nm::air::MtlbFunctionEntry *lfn = find_mtlb_function(*la, ename);
                if (!lfn || !lfn->has_bitcode || !lfn->bitcode_ptr || lfn->bitcode_size == 0u) continue;
                auto lmod = std::make_shared<nm::air::AirModule>();
                if (!nm::air::parse_air_bitcode(lfn->bitcode_ptr, lfn->bitcode_size, *lmod, lerr) ||
                    !nm::air::parse_air_metadata(*lmod, lerr)) {
                    continue;
                }
                linked_archives.push_back(la);
                nm::air::LinkedFunctionTarget tgt{};
                tgt.module = lmod;
                tgt.entry_name = lfn->name;
                if (lf.func_consts && lf.num_func_consts > 0u) {
                    for (size_t fi = 0u; fi < lf.num_func_consts && fi < 4096u; ++fi) {
                        const phx_func_const_t &fc = lf.func_consts[fi];
                        if (fc.size > sizeof(nm::air::FuncConstBinding::data) || (fc.size > 0u && !fc.data)) continue;
                        nm::air::FuncConstBinding b{};
                        b.index = fc.index;
                        b.size = fc.size;
                        if (fc.size > 0u) memcpy(b.data, fc.data, fc.size);
                        tgt.func_constants[fc.index] = b;
                    }
                }
                lopts.linked_functions[lfn->name] = tgt;
                if (lf.link_name && lf.link_name[0] != '\0' && lfn->name != lf.link_name) {
                    lopts.linked_functions[lf.link_name] = tgt;
                }
                if (worklist.size() < kMaxLinkedMods) {
                    worklist.push_back({lmod.get(), la.get()});
                }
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

    for (uint32_t i = 0u; i < num_func_consts; ++i) {
        const auto &fc = func_consts[i];
        if (fc.size > sizeof(nm::air::FuncConstBinding::data) || (fc.size > 0u && !fc.data)) {
            set_err(out, "invalid function constant index=%u size=%u", fc.index, fc.size);
            *out_rc = EINVAL;
            return nullptr;
        }
        if (lopts.func_constants.find(fc.index) != lopts.func_constants.end()) {
            set_err(out, "duplicate function constant index=%u", fc.index);
            *out_rc = EINVAL;
            return nullptr;
        }
        nm::air::FuncConstBinding b{};
        b.index = fc.index;
        b.size = fc.size;
        if (fc.size > 0u) memcpy(b.data, fc.data, fc.size);
        lopts.func_constants[fc.index] = b;
    }

    nm::air::NirBuildOutput built = nm::air::lower_air_to_nir(nir_opts, mod, *entry, lopts);
    if (built.status != NM_AIR_OK || !built.nir) {
        set_err(out, "air_to_nir failed (%d): %s",
                static_cast<int>(built.status), built.error_detail.c_str());
        if (built.nir) ralloc_free(built.nir);
        *out_rc = ENOTSUP;
        return nullptr;
    }

    if (built.meta.inline_samplers.size() > PHX_GFX_MAX_INLINE_SAMP_SLOTS) {
        set_err(out, "inline sampler count %zu exceeds limit %u",
                built.meta.inline_samplers.size(), PHX_GFX_MAX_INLINE_SAMP_SLOTS);
        if (built.nir) ralloc_free(built.nir);
        *out_rc = ENOTSUP;
        return nullptr;
    }
    if (out_inline_samplers) {
        *out_inline_samplers = built.meta.inline_samplers;
    }
    if (out_io_names) {
        *out_io_names = (stage == nm::air::AirStage::Vertex || stage == nm::air::AirStage::Mesh)
                            ? built.meta.output_name_by_slot
                            : built.meta.input_name_by_slot;
    }
    if (out_patch_type) {
        *out_patch_type = built.meta.patch_type ? built.meta.patch_type : entry->patch_type;
    }
    if (out_patch_cp) {
        *out_patch_cp = built.meta.patch_control_points
                            ? built.meta.patch_control_points
                            : entry->patch_control_points;
    }
    if (out_mesh_lds_off) {
        *out_mesh_lds_off = built.meta.mesh_prim_count_lds_off;
    }
    if (out_payload_size) {
        *out_payload_size = built.meta.payload_size ? built.meta.payload_size : entry->payload_size;
    }
    *out_rc = 0;
    return built.nir;
}

/* --------------------------------------------------------------------------
 * Canonical SHA-256 Disk Cache Key Helpers (VS & PS)
 * -------------------------------------------------------------------------- */
void gfx_sha256_update_u32(CC_SHA256_CTX *ctx, uint32_t v) {
    uint8_t b[4] = {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu),
        static_cast<uint8_t>((v >> 16) & 0xFFu),
        static_cast<uint8_t>((v >> 24) & 0xFFu),
    };
    CC_SHA256_Update(ctx, b, 4u);
}

void gfx_sha256_update_u64(CC_SHA256_CTX *ctx, uint64_t v) {
    gfx_sha256_update_u32(ctx, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    gfx_sha256_update_u32(ctx, static_cast<uint32_t>(v >> 32));
}

void gfx_sha256_update_blob(CC_SHA256_CTX *ctx, const uint8_t *data, size_t len) {
    gfx_sha256_update_u64(ctx, static_cast<uint64_t>(len));
    size_t off = 0u;
    while (off < len) {
        const size_t chunk = std::min<size_t>(len - off, 1u << 30);
        CC_SHA256_Update(ctx, data + off, static_cast<CC_LONG>(chunk));
        off += chunk;
    }
}

void gfx_sha256_update_str(CC_SHA256_CTX *ctx, const char *s) {
    if (!s) {
        gfx_sha256_update_u32(ctx, 0u);
        return;
    }
    const size_t n = strlen(s);
    gfx_sha256_update_u32(ctx, static_cast<uint32_t>(n));
    if (n > 0u) CC_SHA256_Update(ctx, s, static_cast<CC_LONG>(n));
}

bool gfx_sha256_update_fcs(CC_SHA256_CTX *ctx,
                           const phx_func_const_t *fcs,
                           uint32_t num_fcs,
                           bool allow_overwrite) {
    if (num_fcs == 0u) {
        gfx_sha256_update_u32(ctx, 0u);
        return true;
    }
    if (!fcs || (!allow_overwrite && num_fcs > 4096u)) {
        return false;
    }
    std::map<uint32_t, std::pair<uint32_t, const uint8_t *>> sorted;
    const uint32_t lim = allow_overwrite ? std::min<uint32_t>(num_fcs, 4096u) : num_fcs;
    for (uint32_t i = 0u; i < lim; ++i) {
        const phx_func_const_t &fc = fcs[i];
        if (fc.size > sizeof(nm::air::FuncConstBinding::data) || (fc.size > 0u && !fc.data)) {
            if (allow_overwrite) continue;
            return false;
        }
        if (!allow_overwrite && sorted.find(fc.index) != sorted.end()) {
            return false;
        }
        sorted[fc.index] = { fc.size, fc.data };
    }
    gfx_sha256_update_u32(ctx, static_cast<uint32_t>(sorted.size()));
    for (const auto &kv : sorted) {
        gfx_sha256_update_u32(ctx, kv.first);
        gfx_sha256_update_u32(ctx, kv.second.first);
        if (kv.second.first > 0u) {
            CC_SHA256_Update(ctx, kv.second.second, static_cast<CC_LONG>(kv.second.first));
        }
    }
    return true;
}

bool gfx_sha256_update_extras_and_linked(CC_SHA256_CTX *ctx,
                                         const uint8_t *const *extra_mtlbs,
                                         const size_t *extra_mtlb_lens,
                                         uint32_t num_extra_mtlbs,
                                         const phx_linked_func_t *linked_funcs,
                                         uint32_t num_linked_funcs) {
    if (num_extra_mtlbs > 0u) {
        if (!extra_mtlbs || !extra_mtlb_lens || num_extra_mtlbs > 64u) {
            return false;
        }
        gfx_sha256_update_u32(ctx, num_extra_mtlbs);
        for (uint32_t i = 0u; i < num_extra_mtlbs; ++i) {
            if (extra_mtlbs[i] && extra_mtlb_lens[i] > 0u) {
                gfx_sha256_update_blob(ctx, extra_mtlbs[i], extra_mtlb_lens[i]);
            } else {
                gfx_sha256_update_u64(ctx, 0u);
            }
        }
    } else {
        gfx_sha256_update_u32(ctx, 0u);
    }

    if (num_linked_funcs > 0u) {
        if (!linked_funcs || num_linked_funcs > 64u) {
            return false;
        }
        gfx_sha256_update_u32(ctx, num_linked_funcs);
        for (uint32_t li = 0u; li < num_linked_funcs; ++li) {
            const phx_linked_func_t &lf = linked_funcs[li];
            gfx_sha256_update_str(ctx, lf.link_name);
            gfx_sha256_update_str(ctx, lf.entry_name);
            if (lf.mtlb && lf.mtlb_size > 0u) {
                gfx_sha256_update_blob(ctx, lf.mtlb, lf.mtlb_size);
            } else {
                gfx_sha256_update_u64(ctx, 0u);
            }
            if (lf.num_func_consts > 0u && !lf.func_consts) {
                return false;
            }
            const uint32_t lf_fc_lim =
                static_cast<uint32_t>(std::min<size_t>(lf.num_func_consts, 4096u));
            if (!gfx_sha256_update_fcs(ctx, lf.func_consts, lf_fc_lim,
                                       /*allow_overwrite=*/true)) {
                return false;
            }
        }
    } else {
        gfx_sha256_update_u32(ctx, 0u);
    }
    return true;
}

void gfx_sha256_finish_hex(CC_SHA256_CTX *ctx, char out_hex[PHX_SHADER_CACHE_HEX_LEN + 1]) {
    static constexpr char kHex[] = "0123456789abcdef";
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, ctx);
    for (size_t i = 0u; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        out_hex[i * 2u]      = kHex[(digest[i] >> 4) & 0xFu];
        out_hex[i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    out_hex[PHX_SHADER_CACHE_HEX_LEN] = '\0';
}

bool compute_vs_cache_key(const uint8_t *mtlb,
                          size_t mtlb_size,
                          const char *func_name,
                          const phx_vs_compile_opts_t *opts,
                          uint32_t num_verts_per_prim,
                          char out_hex[PHX_SHADER_CACHE_HEX_LEN + 1]) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    gfx_sha256_update_str(&ctx, "PHX-GFX-VS-KEY-v1");
    gfx_sha256_update_str(&ctx, kGfxCompilerRev);
    gfx_sha256_update_u32(&ctx, PHX_COMPILER_CHIP_GFX1103);
    gfx_sha256_update_blob(&ctx, mtlb, mtlb_size);
    gfx_sha256_update_str(&ctx, func_name);
    gfx_sha256_update_u32(&ctx, num_verts_per_prim);
    gfx_sha256_update_u32(&ctx, (opts && opts->capture_disasm) ? 1u : 0u);

    const phx_vertex_input_desc_t *vd = opts ? opts->vtx_desc : nullptr;
    if (vd && vd->num_attrs > 0u) {
        if (vd->num_attrs > PHX_GFX_MAX_VERTEX_ATTRS) return false;
        gfx_sha256_update_u32(&ctx, 1u);
        gfx_sha256_update_u32(&ctx, vd->num_attrs);
        for (uint32_t i = 0u; i < vd->num_attrs; ++i) {
            const phx_vertex_attr_t &a = vd->attrs[i];
            gfx_sha256_update_u32(&ctx, a.location);
            gfx_sha256_update_u32(&ctx, a.buffer_index);
            gfx_sha256_update_u32(&ctx, a.offset);
            gfx_sha256_update_u32(&ctx, a.stride);
            gfx_sha256_update_u32(&ctx, a.step_rate);
            gfx_sha256_update_u32(&ctx, static_cast<uint32_t>(a.format));
            gfx_sha256_update_u32(&ctx, static_cast<uint32_t>(a.step_func));
        }
    } else {
        gfx_sha256_update_u32(&ctx, 0u);
    }

    if (!gfx_sha256_update_fcs(&ctx,
                               opts ? opts->func_consts : nullptr,
                               opts ? opts->num_func_consts : 0u,
                               /*allow_overwrite=*/false)) {
        return false;
    }
    if (!gfx_sha256_update_extras_and_linked(&ctx,
                                             opts ? opts->extra_mtlbs : nullptr,
                                             opts ? opts->extra_mtlb_lens : nullptr,
                                             opts ? opts->num_extra_mtlbs : 0u,
                                             opts ? opts->linked_funcs : nullptr,
                                             opts ? opts->num_linked_funcs : 0u)) {
        return false;
    }
    gfx_sha256_finish_hex(&ctx, out_hex);
    return true;
}

bool compute_ps_cache_key(const uint8_t *mtlb,
                          size_t mtlb_size,
                          const char *func_name,
                          const phx_ps_compile_opts_t *opts,
                          uint32_t eff_samples,
                          char out_hex[PHX_SHADER_CACHE_HEX_LEN + 1]) {
    if (opts && opts->num_vs_params > PHX_GFX_MAX_VARYINGS) return false;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    gfx_sha256_update_str(&ctx, "PHX-GFX-PS-KEY-v1");
    gfx_sha256_update_str(&ctx, kGfxCompilerRev);
    gfx_sha256_update_u32(&ctx, PHX_COMPILER_CHIP_GFX1103);
    gfx_sha256_update_blob(&ctx, mtlb, mtlb_size);
    gfx_sha256_update_str(&ctx, func_name);
    gfx_sha256_update_u32(&ctx, eff_samples);
    gfx_sha256_update_u32(&ctx, (opts && opts->dual_src_blend) ? 1u : 0u);
    gfx_sha256_update_u32(&ctx, 0u); /* a8_mrt_mask deprecated no-op */
    gfx_sha256_update_u32(&ctx, (opts && opts->capture_disasm) ? 1u : 0u);

    for (unsigned mrt = 0u; mrt < 8u; ++mrt) {
        const uint32_t fmt = (opts && opts->mrt_col_fmts) ? opts->mrt_col_fmts[mrt] : 0u;
        gfx_sha256_update_u32(&ctx, fmt);
    }

    const bool has_slots = (opts && opts->vs_param_slots != nullptr);
    const bool has_names = (opts && opts->vs_param_names != nullptr);
    const uint32_t n_params = (opts && (has_slots || has_names)) ? opts->num_vs_params : 0u;
    gfx_sha256_update_u32(&ctx, has_slots ? 1u : 0u);
    gfx_sha256_update_u32(&ctx, has_names ? 1u : 0u);
    gfx_sha256_update_u32(&ctx, n_params);
    gfx_sha256_update_u32(&ctx, opts ? opts->vs_param_prim_mask : 0u);
    if (has_slots) {
        for (uint32_t p = 0u; p < n_params; ++p) {
            gfx_sha256_update_u32(&ctx, opts->vs_param_slots[p]);
        }
    }
    if (has_names) {
        for (uint32_t p = 0u; p < n_params; ++p) {
            const size_t slen = strnlen(opts->vs_param_names[p], 64u);
            gfx_sha256_update_u32(&ctx, static_cast<uint32_t>(slen));
            if (slen > 0u) {
                CC_SHA256_Update(&ctx, opts->vs_param_names[p], static_cast<CC_LONG>(slen));
            }
        }
    }

    if (!gfx_sha256_update_fcs(&ctx,
                               opts ? opts->func_consts : nullptr,
                               opts ? opts->num_func_consts : 0u,
                               /*allow_overwrite=*/false)) {
        return false;
    }
    if (!gfx_sha256_update_extras_and_linked(&ctx,
                                             opts ? opts->extra_mtlbs : nullptr,
                                             opts ? opts->extra_mtlb_lens : nullptr,
                                             opts ? opts->num_extra_mtlbs : 0u,
                                             opts ? opts->linked_funcs : nullptr,
                                             opts ? opts->num_linked_funcs : 0u)) {
        return false;
    }
    gfx_sha256_finish_hex(&ctx, out_hex);
    return true;
}

} // namespace

/* --------------------------------------------------------------------------
 * Public C API
 * -------------------------------------------------------------------------- */
extern "C" void phx_compiled_vs_free(phx_compiled_vs_t *vs) {
    if (!vs) return;
    free(vs->code);
    free(vs->disasm);
    memset(vs, 0, sizeof(*vs));
}

extern "C" void phx_compiled_ps_free(phx_compiled_ps_t *ps) {
    if (!ps) return;
    free(ps->code);
    free(ps->disasm);
    memset(ps, 0, sizeof(*ps));
}

extern "C" int phx_compile_builtin_triangle_vs_ps(bool capture_disasm,
                                                  phx_compiled_vs_t *out_vs,
                                                  phx_compiled_ps_t *out_ps) {
    if (!out_vs || !out_ps) return EINVAL;
    memset(out_vs, 0, sizeof(*out_vs));
    memset(out_ps, 0, sizeof(*out_ps));
    try {
        GlslTypeGuard guard;
        const ac_compiler_info comp_info = make_gfx1103_compiler_info();
        nir_shader_compiler_options nir_opts{};
        init_gfx1103_nir_options(&comp_info, /*allow_fp16=*/true, &nir_opts);

        nir_shader *vs_nir = build_triangle_vs_nir(&nir_opts);
        int rc = compile_nir_ngg_vs(&comp_info, vs_nir, nullptr, capture_disasm,
                                    "builtin_triangle_vs", out_vs);
        if (rc != 0) {
            char saved_err[sizeof(out_vs->error_msg)];
            memcpy(saved_err, out_vs->error_msg, sizeof(saved_err));
            phx_compiled_vs_free(out_vs);
            memcpy(out_vs->error_msg, saved_err, sizeof(saved_err));
            return rc;
        }

        nir_shader *ps_nir = build_triangle_ps_nir(&nir_opts);
        rc = compile_nir_ps(&comp_info, ps_nir,
                            out_vs->param_slots, out_vs->num_param_exports,
                            capture_disasm, "builtin_triangle_ps", out_ps);
        if (rc != 0) {
            char saved_err[sizeof(out_ps->error_msg)];
            memcpy(saved_err, out_ps->error_msg, sizeof(saved_err));
            phx_compiled_vs_free(out_vs);
            phx_compiled_ps_free(out_ps);
            memcpy(out_ps->error_msg, saved_err, sizeof(saved_err));
            return rc;
        }
        return 0;
    } catch (const std::bad_alloc &) {
        phx_compiled_vs_free(out_vs);
        phx_compiled_ps_free(out_ps);
        set_err(out_vs, "out of memory");
        set_err(out_ps, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_vs_free(out_vs);
        phx_compiled_ps_free(out_ps);
        set_err(out_vs, "unexpected internal C++ exception");
        set_err(out_ps, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_builtin_textured_quad_vs_ps(bool capture_disasm,
                                                       phx_compiled_vs_t *out_vs,
                                                       phx_compiled_ps_t *out_ps) {
    if (!out_vs || !out_ps) return EINVAL;
    memset(out_vs, 0, sizeof(*out_vs));
    memset(out_ps, 0, sizeof(*out_ps));
    try {
        GlslTypeGuard guard;
        const ac_compiler_info comp_info = make_gfx1103_compiler_info();
        nir_shader_compiler_options nir_opts{};
        init_gfx1103_nir_options(&comp_info, /*allow_fp16=*/true, &nir_opts);

        nir_shader *vs_nir = build_textured_quad_vs_nir(&nir_opts);
        int rc = compile_nir_ngg_vs(&comp_info, vs_nir, nullptr, capture_disasm,
                                    "builtin_textured_quad_vs", out_vs);
        if (rc != 0) {
            char saved_err[sizeof(out_vs->error_msg)];
            memcpy(saved_err, out_vs->error_msg, sizeof(saved_err));
            phx_compiled_vs_free(out_vs);
            memcpy(out_vs->error_msg, saved_err, sizeof(saved_err));
            return rc;
        }

        nir_shader *ps_nir = build_textured_quad_ps_nir(&nir_opts);
        rc = compile_nir_ps(&comp_info, ps_nir,
                            out_vs->param_slots, out_vs->num_param_exports,
                            capture_disasm, "builtin_textured_quad_ps", out_ps);
        if (rc != 0) {
            char saved_err[sizeof(out_ps->error_msg)];
            memcpy(saved_err, out_ps->error_msg, sizeof(saved_err));
            phx_compiled_vs_free(out_vs);
            phx_compiled_ps_free(out_ps);
            memcpy(out_ps->error_msg, saved_err, sizeof(saved_err));
            return rc;
        }
        return 0;
    } catch (const std::bad_alloc &) {
        phx_compiled_vs_free(out_vs);
        phx_compiled_ps_free(out_ps);
        set_err(out_vs, "out of memory");
        set_err(out_ps, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_vs_free(out_vs);
        phx_compiled_ps_free(out_ps);
        set_err(out_vs, "unexpected internal C++ exception");
        set_err(out_ps, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_builtin_null_ps(bool capture_disasm,
                                           phx_compiled_ps_t *out_ps) {
    if (!out_ps) return EINVAL;
    memset(out_ps, 0, sizeof(*out_ps));
    try {
        GlslTypeGuard guard;
        const ac_compiler_info comp_info = make_gfx1103_compiler_info();
        nir_shader_compiler_options nir_opts{};
        init_gfx1103_nir_options(&comp_info, /*allow_fp16=*/true, &nir_opts);

        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &nir_opts,
                                                       "phx_builtin_null_ps");
        int rc = compile_nir_ps(&comp_info, b.shader, nullptr, 0u,
                                capture_disasm, "builtin_null_ps", out_ps);
        if (rc != 0) {
            char saved_err[sizeof(out_ps->error_msg)];
            memcpy(saved_err, out_ps->error_msg, sizeof(saved_err));
            phx_compiled_ps_free(out_ps);
            memcpy(out_ps->error_msg, saved_err, sizeof(saved_err));
        }
        return rc;
    } catch (const std::bad_alloc &) {
        phx_compiled_ps_free(out_ps);
        set_err(out_ps, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_ps_free(out_ps);
        set_err(out_ps, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_metallib_mesh(const uint8_t *mtlb,
                                         size_t mtlb_size,
                                         const char *func_name,
                                         const phx_mesh_compile_opts_t *opts,
                                         phx_compiled_vs_t *out_ms) {
    if (!out_ms) return EINVAL;
    memset(out_ms, 0, sizeof(*out_ms));
    if (!mtlb || mtlb_size == 0u || !func_name || func_name[0] == '\0') {
        set_err(out_ms, "invalid argument to phx_compile_metallib_mesh");
        return EINVAL;
    }
    try {
        GlslTypeGuard guard;
        const ac_compiler_info comp_info = make_gfx1103_compiler_info();
        nir_shader_compiler_options nir_opts{};
        init_gfx1103_nir_options(&comp_info, /*allow_fp16=*/true, &nir_opts);
        int rc = 0;
        std::vector<NmAirInlineSamplerInfo> inline_samplers;
        std::unordered_map<uint32_t, std::string> ms_output_names;
        uint32_t mesh_lds_off = 0u;
        uint32_t payload_size = 0u;
        const bool has_wg_ov = opts &&
            (opts->workgroup_size[0] != 0u || opts->workgroup_size[1] != 0u || opts->workgroup_size[2] != 0u);
        uint32_t wg_ov[3] = { 0u, 0u, 0u };
        if (has_wg_ov) {
            wg_ov[0] = opts->workgroup_size[0] ? opts->workgroup_size[0] : 1u;
            wg_ov[1] = opts->workgroup_size[1] ? opts->workgroup_size[1] : 1u;
            wg_ov[2] = opts->workgroup_size[2] ? opts->workgroup_size[2] : 1u;
            if (wg_ov[0] > 256u || wg_ov[1] > 256u || wg_ov[2] > 256u ||
                static_cast<uint64_t>(wg_ov[0]) * wg_ov[1] * wg_ov[2] > 256u) {
                set_err(out_ms, "MS %s: workgroup override %ux%ux%u exceeds GFX11 max 256",
                        func_name, wg_ov[0], wg_ov[1], wg_ov[2]);
                return ENOTSUP;
            }
        }
        nir_shader *ms_nir = lower_mtlb_stage_to_nir(
            &nir_opts, mtlb, mtlb_size, func_name, nm::air::AirStage::Mesh,
            opts ? opts->func_consts : nullptr,
            opts ? opts->num_func_consts : 0u,
            out_ms, &inline_samplers, &rc,
            /*sample_count=*/1u,
            opts ? opts->extra_mtlbs : nullptr,
            opts ? opts->extra_mtlb_lens : nullptr,
            opts ? opts->num_extra_mtlbs : 0u,
            opts ? opts->linked_funcs : nullptr,
            opts ? opts->num_linked_funcs : 0u,
            &ms_output_names,
            nullptr, nullptr,
            has_wg_ov ? wg_ov : nullptr,
            &mesh_lds_off,
            &payload_size);
        if (!ms_nir) return rc;
        rc = compile_nir_ngg_mesh(&comp_info, ms_nir, mesh_lds_off, payload_size,
                                  opts ? opts->capture_disasm : false,
                                  func_name, out_ms, &ms_output_names);
        if (rc == 0) {
            out_ms->num_inline_samplers = static_cast<uint32_t>(inline_samplers.size());
            for (uint32_t i = 0u; i < out_ms->num_inline_samplers; ++i) {
                encode_air_inline_sampler_srd(inline_samplers[i], out_ms->inline_sampler_srds[i]);
            }
        } else {
            char saved_err[sizeof(out_ms->error_msg)];
            memcpy(saved_err, out_ms->error_msg, sizeof(saved_err));
            phx_compiled_vs_free(out_ms);
            memcpy(out_ms->error_msg, saved_err, sizeof(saved_err));
        }
        return rc;
    } catch (const std::bad_alloc &) {
        phx_compiled_vs_free(out_ms);
        set_err(out_ms, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_vs_free(out_ms);
        set_err(out_ms, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_metallib_vertex_v5(const uint8_t *mtlb,
                                              size_t mtlb_size,
                                              const char *func_name,
                                              const phx_vs_compile_opts_t *opts,
                                              phx_compiled_vs_t *out_vs) {
    if (!out_vs) return EINVAL;
    memset(out_vs, 0, sizeof(*out_vs));
    if (!mtlb || mtlb_size == 0u || !func_name || func_name[0] == '\0') {
        set_err(out_vs, "invalid argument to phx_compile_metallib_vertex_v5");
        return EINVAL;
    }
    const uint32_t num_verts_per_prim =
        (opts && opts->num_verts_per_prim != 0u) ? opts->num_verts_per_prim : 3u;
    if (num_verts_per_prim < 1u || num_verts_per_prim > 3u) {
        set_err(out_vs, "invalid num_verts_per_prim %u in phx_compile_metallib_vertex_v5 "
                "(expected 1, 2, or 3)", num_verts_per_prim);
        return EINVAL;
    }
    const char *cache_dir = (opts && opts->cache_dir && opts->cache_dir[0] != '\0')
                                ? opts->cache_dir : nullptr;
    const bool use_cache = (cache_dir != nullptr) && !(opts && opts->bypass_cache);
    char cache_hex[PHX_SHADER_CACHE_HEX_LEN + 1] = {};
    bool have_cache_key = false;

    try {
        if (use_cache && compute_vs_cache_key(mtlb, mtlb_size, func_name, opts,
                                              num_verts_per_prim, cache_hex)) {
            have_cache_key = true;
            if (phx_shader_cache_load_vs(cache_dir, cache_hex,
                                         PHX_COMPILER_CHIP_GFX1103, out_vs) == 0) {
                return 0;
            }
            memset(out_vs, 0, sizeof(*out_vs));
        }

        GlslTypeGuard guard;
        const ac_compiler_info comp_info = make_gfx1103_compiler_info();
        nir_shader_compiler_options nir_opts{};
        init_gfx1103_nir_options(&comp_info, /*allow_fp16=*/true, &nir_opts);
        int rc = 0;
        std::vector<NmAirInlineSamplerInfo> inline_samplers;
        std::unordered_map<uint32_t, std::string> vs_output_names;
        uint32_t patch_type = 0u;
        uint32_t patch_cp = 0u;
        nir_shader *vs_nir = lower_mtlb_stage_to_nir(
            &nir_opts, mtlb, mtlb_size, func_name, nm::air::AirStage::Vertex,
            opts ? opts->func_consts : nullptr,
            opts ? opts->num_func_consts : 0u,
            out_vs, &inline_samplers, &rc,
            /*sample_count=*/1u,
            opts ? opts->extra_mtlbs : nullptr,
            opts ? opts->extra_mtlb_lens : nullptr,
            opts ? opts->num_extra_mtlbs : 0u,
            opts ? opts->linked_funcs : nullptr,
            opts ? opts->num_linked_funcs : 0u,
            &vs_output_names,
            &patch_type,
            &patch_cp);
        if (!vs_nir) return rc;
        rc = compile_nir_ngg_vs(&comp_info, vs_nir,
                                opts ? opts->vtx_desc : nullptr,
                                opts ? opts->capture_disasm : false,
                                func_name, out_vs, num_verts_per_prim,
                                &vs_output_names,
                                patch_type, patch_cp);
        if (rc == 0) {
            out_vs->num_inline_samplers = static_cast<uint32_t>(inline_samplers.size());
            for (uint32_t i = 0u; i < out_vs->num_inline_samplers; ++i) {
                encode_air_inline_sampler_srd(inline_samplers[i], out_vs->inline_sampler_srds[i]);
            }
            if (have_cache_key) {
                (void)phx_shader_cache_store_vs(cache_dir, cache_hex,
                                                PHX_COMPILER_CHIP_GFX1103, out_vs);
            }
        } else {
            char saved_err[sizeof(out_vs->error_msg)];
            memcpy(saved_err, out_vs->error_msg, sizeof(saved_err));
            phx_compiled_vs_free(out_vs);
            memcpy(out_vs->error_msg, saved_err, sizeof(saved_err));
        }
        return rc;
    } catch (const std::bad_alloc &) {
        phx_compiled_vs_free(out_vs);
        set_err(out_vs, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_vs_free(out_vs);
        set_err(out_vs, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_metallib_vertex_v4(const uint8_t *mtlb,
                                              size_t mtlb_size,
                                              const char *func_name,
                                              const phx_vertex_input_desc_t *vtx_desc,
                                              const phx_func_const_t *func_consts,
                                              uint32_t num_func_consts,
                                              uint32_t num_verts_per_prim,
                                              const uint8_t *const *extra_mtlbs,
                                              const size_t *extra_mtlb_lens,
                                              uint32_t num_extra_mtlbs,
                                              bool capture_disasm,
                                              phx_compiled_vs_t *out_vs) {
    if (!out_vs) return EINVAL;
    if (num_verts_per_prim < 1u || num_verts_per_prim > 3u) {
        memset(out_vs, 0, sizeof(*out_vs));
        set_err(out_vs, "invalid num_verts_per_prim %u in phx_compile_metallib_vertex_v4 "
                "(expected 1, 2, or 3)", num_verts_per_prim);
        return EINVAL;
    }
    phx_vs_compile_opts_t opts{};
    opts.vtx_desc = vtx_desc;
    opts.func_consts = func_consts;
    opts.num_func_consts = num_func_consts;
    opts.num_verts_per_prim = num_verts_per_prim;
    opts.extra_mtlbs = extra_mtlbs;
    opts.extra_mtlb_lens = extra_mtlb_lens;
    opts.num_extra_mtlbs = num_extra_mtlbs;
    opts.capture_disasm = capture_disasm;
    return phx_compile_metallib_vertex_v5(mtlb, mtlb_size, func_name, &opts, out_vs);
}

extern "C" int phx_compile_metallib_vertex_v3(const uint8_t *mtlb,
                                              size_t mtlb_size,
                                              const char *func_name,
                                              const phx_vertex_input_desc_t *vtx_desc,
                                              const phx_func_const_t *func_consts,
                                              uint32_t num_func_consts,
                                              uint32_t num_verts_per_prim,
                                              bool capture_disasm,
                                              phx_compiled_vs_t *out_vs) {
    return phx_compile_metallib_vertex_v4(mtlb, mtlb_size, func_name, vtx_desc,
                                          func_consts, num_func_consts,
                                          num_verts_per_prim, nullptr, nullptr, 0u,
                                          capture_disasm, out_vs);
}

extern "C" int phx_compile_metallib_vertex_v2(const uint8_t *mtlb,
                                              size_t mtlb_size,
                                              const char *func_name,
                                              const phx_vertex_input_desc_t *vtx_desc,
                                              const phx_func_const_t *func_consts,
                                              uint32_t num_func_consts,
                                              bool capture_disasm,
                                              phx_compiled_vs_t *out_vs) {
    return phx_compile_metallib_vertex_v3(mtlb, mtlb_size, func_name, vtx_desc,
                                          func_consts, num_func_consts,
                                          3u, capture_disasm, out_vs);
}

extern "C" int phx_compile_metallib_vertex_ex(const uint8_t *mtlb,
                                              size_t mtlb_size,
                                              const char *func_name,
                                              const phx_vertex_input_desc_t *vtx_desc,
                                              bool capture_disasm,
                                              phx_compiled_vs_t *out_vs) {
    return phx_compile_metallib_vertex_v2(mtlb, mtlb_size, func_name, vtx_desc,
                                          nullptr, 0u, capture_disasm, out_vs);
}

extern "C" int phx_compile_metallib_vertex(const uint8_t *mtlb,
                                           size_t mtlb_size,
                                           const char *func_name,
                                           bool capture_disasm,
                                           phx_compiled_vs_t *out_vs) {
    return phx_compile_metallib_vertex_v2(mtlb, mtlb_size, func_name, nullptr,
                                          nullptr, 0u, capture_disasm, out_vs);
}

extern "C" int phx_compile_metallib_fragment_v6(const uint8_t *mtlb,
                                                size_t mtlb_size,
                                                const char *func_name,
                                                const phx_ps_compile_opts_t *opts,
                                                phx_compiled_ps_t *out_ps) {
    if (!out_ps) return EINVAL;
    memset(out_ps, 0, sizeof(*out_ps));
    if (!mtlb || mtlb_size == 0u || !func_name || func_name[0] == '\0') {
        set_err(out_ps, "invalid argument to phx_compile_metallib_fragment_v6");
        return EINVAL;
    }
    if (opts && opts->num_vs_params > PHX_GFX_MAX_VARYINGS) {
        set_err(out_ps, "invalid num_vs_params %u in phx_compile_metallib_fragment_v6 (max %u)",
                opts->num_vs_params, PHX_GFX_MAX_VARYINGS);
        return EINVAL;
    }
    const uint32_t sample_count = opts ? opts->sample_count : 1u;
    const uint32_t eff_samples = (sample_count == 0u) ? 1u : sample_count;
    if (!is_valid_sample_count(eff_samples)) {
        set_err(out_ps, "invalid sample_count %u in phx_compile_metallib_fragment_v6 "
                "(expected 0, 1, 2, or 4)", sample_count);
        return EINVAL;
    }
    const uint32_t *mrt_col_fmts = opts ? opts->mrt_col_fmts : nullptr;
    if (mrt_col_fmts) {
        for (unsigned mrt = 0u; mrt < 8u; ++mrt) {
            if (!is_valid_spi_col_fmt(mrt_col_fmts[mrt])) {
                set_err(out_ps, "invalid mrt_col_fmts[%u]=%u in phx_compile_metallib_fragment_v6 "
                        "(expected 0..%u)",
                        mrt, mrt_col_fmts[mrt],
                        static_cast<unsigned>(V_028714_SPI_SHADER_32_ABGR));
                return EINVAL;
            }
        }
    }
    const char *cache_dir = (opts && opts->cache_dir && opts->cache_dir[0] != '\0')
                                ? opts->cache_dir : nullptr;
    const bool use_cache = (cache_dir != nullptr) && !(opts && opts->bypass_cache);
    char cache_hex[PHX_SHADER_CACHE_HEX_LEN + 1] = {};
    bool have_cache_key = false;

    try {
        if (use_cache && compute_ps_cache_key(mtlb, mtlb_size, func_name, opts,
                                              eff_samples, cache_hex)) {
            have_cache_key = true;
            if (phx_shader_cache_load_ps(cache_dir, cache_hex,
                                         PHX_COMPILER_CHIP_GFX1103, out_ps) == 0) {
                return 0;
            }
            memset(out_ps, 0, sizeof(*out_ps));
        }

        GlslTypeGuard guard;
        const ac_compiler_info comp_info = make_gfx1103_compiler_info();
        nir_shader_compiler_options nir_opts{};
        init_gfx1103_nir_options(&comp_info, /*allow_fp16=*/true, &nir_opts);
        int rc = 0;
        std::vector<NmAirInlineSamplerInfo> inline_samplers;
        std::unordered_map<uint32_t, std::string> ps_input_names;
        nir_shader *ps_nir = lower_mtlb_stage_to_nir(
            &nir_opts, mtlb, mtlb_size, func_name, nm::air::AirStage::Fragment,
            opts ? opts->func_consts : nullptr,
            opts ? opts->num_func_consts : 0u,
            out_ps, &inline_samplers, &rc,
            eff_samples,
            opts ? opts->extra_mtlbs : nullptr,
            opts ? opts->extra_mtlb_lens : nullptr,
            opts ? opts->num_extra_mtlbs : 0u,
            opts ? opts->linked_funcs : nullptr,
            opts ? opts->num_linked_funcs : 0u,
            &ps_input_names);
        if (!ps_nir) return rc;
        rc = compile_nir_ps(&comp_info, ps_nir,
                            opts ? opts->vs_param_slots : nullptr,
                            opts ? opts->num_vs_params : 0u,
                            opts ? opts->capture_disasm : false,
                            func_name, out_ps, mrt_col_fmts, eff_samples,
                            opts ? opts->vs_param_names : nullptr,
                            &ps_input_names,
                            opts ? opts->dual_src_blend : false,
                            opts ? opts->a8_mrt_mask : 0u,
                            opts ? opts->vs_param_prim_mask : 0u);
        if (rc == 0) {
            out_ps->num_inline_samplers = static_cast<uint32_t>(inline_samplers.size());
            for (uint32_t i = 0u; i < out_ps->num_inline_samplers; ++i) {
                encode_air_inline_sampler_srd(inline_samplers[i], out_ps->inline_sampler_srds[i]);
            }
            if (have_cache_key) {
                (void)phx_shader_cache_store_ps(cache_dir, cache_hex,
                                                PHX_COMPILER_CHIP_GFX1103, out_ps);
            }
        } else {
            char saved_err[sizeof(out_ps->error_msg)];
            memcpy(saved_err, out_ps->error_msg, sizeof(saved_err));
            phx_compiled_ps_free(out_ps);
            memcpy(out_ps->error_msg, saved_err, sizeof(saved_err));
        }
        return rc;
    } catch (const std::bad_alloc &) {
        phx_compiled_ps_free(out_ps);
        set_err(out_ps, "out of memory");
        return ENOMEM;
    } catch (...) {
        phx_compiled_ps_free(out_ps);
        set_err(out_ps, "unexpected internal C++ exception");
        return EIO;
    }
}

extern "C" int phx_compile_metallib_fragment_v5(const uint8_t *mtlb,
                                                size_t mtlb_size,
                                                const char *func_name,
                                                const uint32_t *vs_param_slots,
                                                uint32_t num_vs_params,
                                                const phx_func_const_t *func_consts,
                                                uint32_t num_func_consts,
                                                const uint32_t mrt_col_fmts[8],
                                                uint32_t sample_count,
                                                const uint8_t *const *extra_mtlbs,
                                                const size_t *extra_mtlb_lens,
                                                uint32_t num_extra_mtlbs,
                                                bool capture_disasm,
                                                phx_compiled_ps_t *out_ps) {
    phx_ps_compile_opts_t opts{};
    opts.vs_param_slots = vs_param_slots;
    opts.num_vs_params = num_vs_params;
    opts.func_consts = func_consts;
    opts.num_func_consts = num_func_consts;
    opts.mrt_col_fmts = mrt_col_fmts;
    opts.sample_count = sample_count;
    opts.extra_mtlbs = extra_mtlbs;
    opts.extra_mtlb_lens = extra_mtlb_lens;
    opts.num_extra_mtlbs = num_extra_mtlbs;
    opts.capture_disasm = capture_disasm;
    return phx_compile_metallib_fragment_v6(mtlb, mtlb_size, func_name, &opts, out_ps);
}

extern "C" int phx_compile_metallib_fragment_v4(const uint8_t *mtlb,
                                                size_t mtlb_size,
                                                const char *func_name,
                                                const uint32_t *vs_param_slots,
                                                uint32_t num_vs_params,
                                                const phx_func_const_t *func_consts,
                                                uint32_t num_func_consts,
                                                const uint32_t mrt_col_fmts[8],
                                                uint32_t sample_count,
                                                bool capture_disasm,
                                                phx_compiled_ps_t *out_ps) {
    return phx_compile_metallib_fragment_v5(mtlb, mtlb_size, func_name, vs_param_slots,
                                            num_vs_params, func_consts, num_func_consts,
                                            mrt_col_fmts, sample_count,
                                            nullptr, nullptr, 0u,
                                            capture_disasm, out_ps);
}

extern "C" int phx_compile_metallib_fragment_v3(const uint8_t *mtlb,
                                                size_t mtlb_size,
                                                const char *func_name,
                                                const uint32_t *vs_param_slots,
                                                uint32_t num_vs_params,
                                                const phx_func_const_t *func_consts,
                                                uint32_t num_func_consts,
                                                uint32_t color0_spi_col_fmt,
                                                bool capture_disasm,
                                                phx_compiled_ps_t *out_ps) {
    if (!out_ps) return EINVAL;
    if (color0_spi_col_fmt != 0u &&
        color0_spi_col_fmt != V_028714_SPI_SHADER_32_ABGR &&
        color0_spi_col_fmt != V_028714_SPI_SHADER_FP16_ABGR) {
        memset(out_ps, 0, sizeof(*out_ps));
        set_err(out_ps, "invalid color0_spi_col_fmt %u in phx_compile_metallib_fragment_v3 "
                "(expected 0, %u, or %u)",
                color0_spi_col_fmt,
                static_cast<unsigned>(V_028714_SPI_SHADER_FP16_ABGR),
                static_cast<unsigned>(V_028714_SPI_SHADER_32_ABGR));
        return EINVAL;
    }
    const uint32_t mrt_fmts[8] = { color0_spi_col_fmt, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    return phx_compile_metallib_fragment_v4(mtlb, mtlb_size, func_name, vs_param_slots,
                                            num_vs_params, func_consts, num_func_consts,
                                            mrt_fmts, 1u, capture_disasm, out_ps);
}

extern "C" int phx_compile_metallib_fragment_v2(const uint8_t *mtlb,
                                                size_t mtlb_size,
                                                const char *func_name,
                                                const uint32_t *vs_param_slots,
                                                uint32_t num_vs_params,
                                                const phx_func_const_t *func_consts,
                                                uint32_t num_func_consts,
                                                bool capture_disasm,
                                                phx_compiled_ps_t *out_ps) {
    return phx_compile_metallib_fragment_v3(mtlb, mtlb_size, func_name, vs_param_slots,
                                            num_vs_params, func_consts, num_func_consts,
                                            0u, capture_disasm, out_ps);
}

extern "C" int phx_compile_metallib_fragment(const uint8_t *mtlb,
                                             size_t mtlb_size,
                                             const char *func_name,
                                             const uint32_t *vs_param_slots,
                                             uint32_t num_vs_params,
                                             bool capture_disasm,
                                             phx_compiled_ps_t *out_ps) {
    return phx_compile_metallib_fragment_v2(mtlb, mtlb_size, func_name, vs_param_slots,
                                            num_vs_params, nullptr, 0u, capture_disasm, out_ps);
}
