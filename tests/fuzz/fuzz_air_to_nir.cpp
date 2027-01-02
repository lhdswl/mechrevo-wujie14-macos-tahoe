// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ninpia Contributors
//
// fuzz_air_to_nir.cpp — libFuzzer + ASan+UBSan target for Apple AIR -> Mesa 26.2
// NIR lowering (air_to_nir.cpp, air_imageblock.inc, air_raytracing.inc).
//
// Supports two complementary fuzzing modes on every run:
//   Mode 1 (raw bitcode / MTLB): end-to-end parse_mtlb -> parse_air_bitcode ->
//           parse_air_metadata -> resolve_entry_arg_fc_locations_locked -> lower_air_to_nir.
//   Mode 2 ("AIRM" structure-aware IR mutator): starts from a real parsed in-tree
//           AIR module and applies bitcode-reachable mutations directly to AirType,
//           AirInst, AirConstant, AirGlobalVar, AirMetadata, and CFG edges before
//           re-running precompute_type_layouts + parse_air_metadata + lower_air_to_nir.
//           This punches straight past bitstream syntax rejections deep into all
//           19,168 lines of air_to_nir.cpp & Mesa libnir.

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"
#include "air_to_nir_internal.hpp"
#include "frontend/ninpia_builtin_blit_metallibs.h"
#include "frontend/ninpia_htile_expand_metallib.h"

#include "amd/common/ac_gpu_info.h"
#include "amd/common/nir/ac_nir.h"
#include "compiler/glsl_types.h"
#include "util/ralloc.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

nir_shader_compiler_options g_nir_opts{};
bool g_initialized = false;
std::vector<nm::air::AirModule> g_base_modules;

ac_compiler_info make_fuzz_gfx1103_info() {
    ac_compiler_info info{};
    info.gfx_level = GFX11;
    info.max_waves_per_simd = 16;
    info.num_physical_sgprs_per_simd = 108 * 16;
    info.num_physical_wave64_vgprs_per_simd = 512;
    info.num_simd_per_compute_unit = 2;
    info.min_sgpr_alloc = 108;
    info.max_sgpr_alloc = 108;
    info.sgpr_alloc_granularity = 108;
    info.wave64_vgpr_alloc_granularity = 8;
    info.min_wave64_vgpr_alloc = 8;
    info.max_vgpr_alloc = 256;
    info.lds_size_per_workgroup = 65536;
    info.has_fast_fma32 = 1;
    info.has_fma_mix = 1;
    info.has_packed_math_16bit = 1;
    info.has_accelerated_dot_product = 1;
    info.has_image_bvh_intersect_ray = 1;
    info.has_ngg_passthru_no_msg = 1;
    info.local_invocation_ids_packed = 1;
    info.has_3d_cube_border_color_mipmap = 1;
    info.has_attr_ring = 1;
    info.has_attr_ring_wait_bug = 1;
    info.has_smem_with_null_prt_bug = 1;
    return info;
}

void harvest_base_modules(const uint8_t *mtlb, size_t sz, size_t limit) {
    nm::air::MtlbArchive arch;
    std::string err;
    if (!nm::air::parse_mtlb(mtlb, sz, /*verify_sha256=*/false, arch, err)) return;
    std::set<std::pair<const uint8_t *, size_t>> seen;
    size_t added = 0u;
    for (const auto &fn : arch.functions) {
        if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
        if (!seen.insert({fn.bitcode_ptr, fn.bitcode_size}).second) continue;
        nm::air::AirModule mod;
        std::string berr;
        if (nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, berr)) {
            g_base_modules.push_back(std::move(mod));
            if (++added >= limit) break;
        }
    }
}

void ensure_mesa_init() {
    if (g_initialized) return;
    glsl_type_singleton_init_or_ref();
    ac_compiler_info info = make_fuzz_gfx1103_info();
    ac_nir_set_options(&info, /*use_llvm=*/false, &g_nir_opts);
    g_nir_opts.support_16bit_alu = true;
    g_nir_opts.vectorize_vec2_16bit = true;
    g_nir_opts.max_unroll_iterations = 16;
    g_nir_opts.max_unroll_iterations_aggressive = 32;

    harvest_base_modules(kNinpiaHtileExpandMetallib, sizeof(kNinpiaHtileExpandMetallib), 4u);
    harvest_base_modules(kNinpiaBlitMetallib, sizeof(kNinpiaBlitMetallib), 12u);
    harvest_base_modules(kNinpiaBlitExtMetallib, sizeof(kNinpiaBlitExtMetallib), 16u);
    g_initialized = true;
}

void lower_parsed_module(nm::air::AirModule &mod, uint8_t flags) {
    std::string md_err;
    if (!nm::air::parse_air_metadata(mod, md_err)) {
        return;
    }

    for (size_t i = 0; i < mod.functions.size() && i < 8u; ++i) {
        volatile size_t n = nm::air::extract_itanium_base_name(mod.functions[i].name).size();
        (void)n;
    }
    for (size_t i = 0; i < mod.func_constants.size() && i < 8u; ++i) {
        volatile uint32_t t = nm::air::encode_air_fc_type_str(mod.func_constants[i].type_name);
        (void)t;
    }

    size_t total_insts = 0u;
    for (const auto &fn : mod.functions) {
        for (const auto &bb : fn.blocks) {
            total_insts += bb.insts.size();
            if (total_insts > 16384u) return;
        }
    }

    nm::air::LoweringOptions lopts{};
    lopts.allow_fp16 = (flags & 1u) != 0u;
    lopts.bindless = false;
    lopts.tier2_argbuf = (flags & 2u) != 0u;
    lopts.single_sample = (flags & 4u) != 0u;
    lopts.partial_tg = (flags & 8u) != 0u;
    lopts.local_size_override[0] = 32u;
    lopts.local_size_override[1] = 1u;
    lopts.local_size_override[2] = 1u;

    for (uint32_t fc_i = 0u; fc_i < 8u; ++fc_i) {
        nm::air::FuncConstBinding b{};
        b.index = fc_i;
        b.size = 4u;
        b.data[0] = static_cast<uint8_t>((flags >> (fc_i & 3u)) & 1u);
        lopts.func_constants[fc_i] = b;
    }

    auto run_entry = [&](const nm::air::AirEntryPointMeta &ep) {
        nm::air::AirEntryPointMeta ep_copy = ep;
        nm::air::resolve_entry_arg_fc_locations_locked(&g_nir_opts, mod, ep_copy, lopts.func_constants);
        nm::air::NirBuildOutput out = nm::air::lower_air_to_nir(&g_nir_opts, mod, ep_copy, lopts);
        if (out.nir != nullptr) {
            ralloc_free(out.nir);
            out.nir = nullptr;
        }
    };

    if (!mod.entries.empty()) {
        const size_t cap = mod.entries.size() > 2u ? 2u : mod.entries.size();
        for (size_t i = 0; i < cap; ++i) {
            run_entry(mod.entries[i]);
        }
    } else {
        for (const auto &fn : mod.functions) {
            if (fn.is_declaration || fn.blocks.empty()) continue;
            nm::air::AirEntryPointMeta syn{};
            syn.stage = nm::air::AirStage::Compute;
            syn.func_val_id = fn.value_id;
            syn.func_name = fn.name;
            run_entry(syn);
            break;
        }
    }
}

void lower_module(const uint8_t *bc, size_t bc_sz, uint8_t flags) {
    nm::air::AirModule mod;
    std::string err;
    if (!nm::air::parse_air_bitcode(bc, bc_sz, mod, err)) {
        return;
    }
    lower_parsed_module(mod, flags);
}

// Applies bitcode-reachable structural mutations to a real AirModule.
// Every mutated field corresponds to raw values that bitcode_reader.cpp can
// legally emit from a malformed LLVM bitcode file.
void fuzz_structured_air_module(const uint8_t *data, size_t size) {
    if (g_base_modules.empty() || size < 6u) return;
    size_t pos = 4u;
    auto u8 = [&]() -> uint8_t { return pos < size ? data[pos++] : 0u; };
    auto u16 = [&]() -> uint16_t {
        uint16_t lo = u8();
        uint16_t hi = u8();
        return static_cast<uint16_t>(lo | (hi << 8));
    };
    auto u32 = [&]() -> uint32_t {
        uint32_t lo = u16();
        uint32_t hi = u16();
        return lo | (hi << 16);
    };

    const uint8_t base_idx = u8();
    const uint8_t flags = u8();
    nm::air::AirModule mod = g_base_modules[base_idx % g_base_modules.size()];

    // Apply up to 12 targeted structural mutations driven by the fuzz bytes.
    for (int step = 0; step < 12 && pos < size; ++step) {
        const uint8_t op = u8() % 18u;
        switch (op) {
        case 0: { // Mutate an AirType's bit_width / count / elem_type / addr_space
            if (mod.types.empty()) break;
            auto &t = mod.types[u16() % mod.types.size()];
            const uint8_t field = u8() % 5u;
            if (field == 0u) t.bit_width = (u8() & 1u) ? (1u << (u8() % 7u)) : (u32() & 0x1FFu);
            else if (field == 1u) t.count = (u8() & 3u) ? (1u + (u8() % 64u)) : u32();
            else if (field == 2u) t.elem_type = (u8() & 3u) ? static_cast<uint32_t>(u16() % mod.types.size())
                                                            : static_cast<uint32_t>(mod.types.size() + (u8() & 7u));
            else if (field == 3u) t.addr_space = u8() % 16u;
            else t.is_opaque_ptr = !t.is_opaque_ptr;
            break;
        }
        case 1: { // Mutate AirType.kind or struct/function fields (mostly in-bounds to penetrate air_to_nir!)
            if (mod.types.empty()) break;
            const size_t tidx = u16() % mod.types.size();
            auto &t = mod.types[tidx];
            if (u8() & 1u) {
                t.kind = static_cast<nm::air::TypeKind>(u8() % 14u);
                if (t.count == 0u) t.count = 1u + (u8() & 3u);
                if (t.elem_type >= mod.types.size()) t.elem_type = 0u;
            } else if (!t.fields.empty()) {
                const size_t fi = u8() % t.fields.size();
                t.fields[fi] = (u8() & 3u) ? static_cast<uint32_t>(u16() % mod.types.size()) : u32();
            } else {
                t.fields.push_back(static_cast<uint32_t>(u16() % mod.types.size()));
            }
            break;
        }
        case 2: { // Mutate an instruction's opcode, flags, type_id, or aux_type_id
            if (mod.functions.empty() || mod.types.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.blocks.empty()) break;
            auto &bb = fn.blocks[u8() % fn.blocks.size()];
            if (bb.insts.empty()) break;
            auto &inst = bb.insts[u16() % bb.insts.size()];
            const uint8_t which = u8() % 5u;
            if (which == 0u) inst.opcode = u8();
            else if (which == 1u) inst.type_id = (u8() & 3u) ? static_cast<uint32_t>(u16() % mod.types.size())
                                                             : static_cast<uint32_t>(mod.types.size());
            else if (which == 2u) inst.aux_type_id = (u8() & 3u) ? static_cast<uint32_t>(u16() % mod.types.size())
                                                                 : static_cast<uint32_t>(mod.types.size());
            else if (which == 3u) inst.flags = u32();
            else {
                inst.kind = static_cast<nm::air::InstKind>(u8() % 24u);
                while (inst.operands.size() < 3u) inst.operands.push_back(u16() % 64u);
            }
            break;
        }
        case 3: { // Mutate instruction operands (wrong-type val_id, truncate, push)
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.blocks.empty()) break;
            auto &bb = fn.blocks[u8() % fn.blocks.size()];
            if (bb.insts.empty()) break;
            auto &inst = bb.insts[u16() % bb.insts.size()];
            const uint8_t sub = u8() % 4u;
            const uint32_t max_vid = fn.local_value_base + static_cast<uint32_t>(fn.local_values.size()) + 4u;
            if (sub == 0u && !inst.operands.empty()) {
                inst.operands[u8() % inst.operands.size()] = u16() % max_vid;
            } else if (sub == 1u && inst.operands.size() < 16u) {
                inst.operands.push_back(u16() % max_vid);
            } else if (sub == 2u && !inst.operands.empty()) {
                inst.operands.pop_back();
            } else if (!inst.operands.empty()) {
                inst.operands[u8() % inst.operands.size()] = u32();
            }
            break;
        }
        case 4: { // Mutate ExtractValue/InsertValue indices (OOB field/array indices)
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.blocks.empty()) break;
            auto &bb = fn.blocks[u8() % fn.blocks.size()];
            if (bb.insts.empty()) break;
            auto &inst = bb.insts[u16() % bb.insts.size()];
            if (u8() & 1u) inst.indices.push_back((u8() & 1u) ? (u8() % 16u) : u32());
            else if (!inst.indices.empty()) inst.indices[u8() % inst.indices.size()] = u32();
            else inst.indices.clear();
            break;
        }
        case 5: { // Mutate branch/switch/phi BB targets (both in-bounds cyclic CFG & OOB bb_idx)
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.blocks.empty()) break;
            auto &bb = fn.blocks[u8() % fn.blocks.size()];
            if (bb.insts.empty()) break;
            auto &inst = bb.insts[u16() % bb.insts.size()];
            const uint32_t nbbs = static_cast<uint32_t>(fn.blocks.size());
            inst.br_true_bb = (u8() & 3u) ? (u8() % nbbs) : nbbs;
            inst.br_false_bb = (u8() & 3u) ? (u8() % nbbs) : (nbbs + 1u);
            inst.br_is_cond = (u8() & 1u) != 0u;
            inst.br_cond_val = u16() % (fn.local_value_base + static_cast<uint32_t>(fn.local_values.size()) + 2u);
            if (!inst.phi.empty()) {
                auto &p = inst.phi[u8() % inst.phi.size()];
                p.val_id = u16();
                p.bb_idx = (u8() & 3u) ? (u8() % nbbs) : u32();
            } else if (inst.kind == nm::air::InstKind::Phi) {
                inst.phi.push_back({u16(), u8() % nbbs});
            }
            if (!inst.sw_cases.empty()) {
                auto &c = inst.sw_cases[u8() % inst.sw_cases.size()];
                c.val = u32();
                c.bb_idx = (u8() & 3u) ? (u8() % nbbs) : u32();
            }
            break;
        }
        case 6: { // Mutate Call callee_val_id or function name (hit air.* intrinsic parsers!)
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (u8() & 1u) {
                static const char *kIntrinsics[] = {
                    "air.sample_texture_2d.v4f32",
                    "air.read_texture_2d.v4f32",
                    "air.write_texture_2d.v4f32",
                    "air.gather_texture_2d.v4f32",
                    "air.get_width.texture_2d",
                    "air.atomic.global.add.i32",
                    "air.atomic.local.xchg.i32",
                    "air.simdgroup_matrix_8x8_load.v64f16",
                    "air.simdgroup_matrix_8x8_multiply_accumulate.v64f32",
                    "air.convert.f.f32.s.i32",
                    "air.convert.f.f16.u.i64",
                    "air.intersect_triangle",
                    "air.imageblock_read.v4f32",
                    "air.imageblock_write.v4f32",
                    "air.quad_shuffle.f32",
                    "air.simd_shuffle.i32",
                    "llvm.fma.f32",
                    "llvm.memcpy.p1.p1.i64",
                    "air.",
                    "",
                };
                fn.name = kIntrinsics[u8() % (sizeof(kIntrinsics) / sizeof(kIntrinsics[0]))];
            } else if (!fn.blocks.empty()) {
                auto &bb = fn.blocks[u8() % fn.blocks.size()];
                if (!bb.insts.empty()) {
                    bb.insts[u16() % bb.insts.size()].callee_val_id = u32();
                }
            }
            break;
        }
        case 7: { // Mutate a module or local constant (type_id, elems, data, opcode, kind)
            if (mod.constants.empty()) break;
            auto &c = mod.constants[u16() % mod.constants.size()];
            const uint8_t sub = u8() % 5u;
            if (sub == 0u) c.type_id = u32();
            else if (sub == 1u) c.int_val = (static_cast<uint64_t>(u32()) << 32) | u32();
            else if (sub == 2u) c.elems.push_back(u32());
            else if (sub == 3u) c.data.push_back(u32());
            else c.kind = static_cast<nm::air::ValueKind>(u8() % 16u);
            break;
        }
        case 8: { // Mutate AirGlobalVar (types, addr_space, init_val_id)
            if (mod.globals.empty()) break;
            auto &gv = mod.globals[u8() % mod.globals.size()];
            const uint8_t sub = u8() % 4u;
            if (sub == 0u) gv.ptr_type_id = u32();
            else if (sub == 1u) gv.value_type_id = u32();
            else if (sub == 2u) gv.init_val_id = u32();
            else gv.addr_space = u8() % 8u;
            break;
        }
        case 9: { // Mutate AirMetadata operands or strings
            if (mod.metadata.size() <= 1u) break;
            auto &md = mod.metadata[1u + (u16() % (mod.metadata.size() - 1u))];
            const uint8_t sub = u8() % 4u;
            if (sub == 0u && !md.operands.empty()) {
                md.operands[u8() % md.operands.size()] = u32();
            } else if (sub == 1u) {
                md.operands.push_back(u32());
            } else if (sub == 2u) {
                md.val_id = u32();
                md.val_type_id = u32();
            } else {
                md.kind = static_cast<nm::air::MdKind>(u8() % 4u);
            }
            break;
        }
        case 10: { // Mutate function arg_type_ids / func_type_id
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (u8() & 1u) {
                fn.func_type_id = u32();
            } else if (!fn.arg_type_ids.empty()) {
                fn.arg_type_ids[u8() % fn.arg_type_ids.size()] = u32();
            }
            break;
        }
        case 11: { // Mutate local_values type_id / index / kind
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.local_values.empty()) break;
            auto &lv = fn.local_values[u16() % fn.local_values.size()];
            const uint8_t sub = u8() % 3u;
            if (sub == 0u) lv.type_id = u32();
            else if (sub == 1u) lv.index = u32();
            else lv.kind = static_cast<nm::air::ValueKind>(u8() % 16u);
            break;
        }
        case 12: { // Drop or duplicate a basic block or drop last instruction (no terminator)
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.blocks.empty()) break;
            auto &bb = fn.blocks[u8() % fn.blocks.size()];
            if ((u8() & 1u) && !bb.insts.empty()) {
                bb.insts.pop_back();
            } else if (fn.blocks.size() > 1u) {
                fn.blocks.pop_back();
            }
            break;
        }
        case 13: { // Mutate named_metadata stage mapping (vertex <-> fragment <-> compute <-> mesh)
            static const char *kKeys[] = {
                "air.kernel", "air.vertex", "air.fragment", "air.visible",
                "air.mesh", "air.object", "air.intersection", "air.function_constants"
            };
            const char *src_k = kKeys[u8() % 8u];
            const char *dst_k = kKeys[u8() % 8u];
            auto it = mod.named_metadata.find(src_k);
            if (it != mod.named_metadata.end()) {
                mod.named_metadata[dst_k] = it->second;
            }
            break;
        }
        case 14: { // Mutate module values table type_id / index
            if (mod.values.empty()) break;
            auto &vr = mod.values[u16() % mod.values.size()];
            if (u8() & 1u) vr.type_id = u32();
            else vr.index = u32();
            break;
        }
        case 15: { // Insert synthetic weird instruction (ShuffleVector / GEP / Cast / Atomic / CmpXchg)
            if (mod.functions.empty()) break;
            auto &fn = mod.functions[u8() % mod.functions.size()];
            if (fn.blocks.empty()) break;
            auto &bb = fn.blocks[u8() % fn.blocks.size()];
            nm::air::AirInst ins{};
            ins.kind = static_cast<nm::air::InstKind>(u8() % 24u);
            ins.type_id = mod.types.empty() ? 0u : (u16() % static_cast<uint16_t>(mod.types.size() + 2u));
            ins.aux_type_id = u16();
            ins.opcode = u8();
            const uint8_t nops = u8() % 5u;
            for (uint8_t k = 0; k < nops; ++k) ins.operands.push_back(u16());
            ins.value_id = fn.local_value_base + static_cast<uint32_t>(fn.local_values.size());
            const uint32_t bb_i = bb.index;
            const uint32_t ii = static_cast<uint32_t>(bb.insts.size());
            if (!bb.insts.empty()) {
                bb.insts.insert(bb.insts.begin(), std::move(ins));
            } else {
                bb.insts.push_back(std::move(ins));
            }
            const uint32_t loc_i = static_cast<uint32_t>(fn.inst_locs.size());
            fn.inst_locs.push_back({bb_i, ii});
            fn.local_values.push_back({nm::air::ValueKind::Instruction, bb.insts[0].type_id, loc_i});
            break;
        }
        case 16: { // Mutate global_to_fc_index / inline_sampler_global_idx
            mod.global_to_fc_index[u16()] = u8() % 16u;
            break;
        }
        case 17: { // Clear or shrink mod.types (tests missing type IDs across all instructions)
            if (mod.types.size() > 2u) {
                mod.types.resize(1u + (u8() % (mod.types.size() - 1u)));
            }
            break;
        }
        default:
            break;
        }
    }

    mod.precompute_type_layouts();
    lower_parsed_module(mod, flags);
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    ensure_mesa_init();
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ensure_mesa_init();
    if (!data || size < 4u) return 0;

    // Mode 2: "AIRM" structure-aware AirModule mutation directly into air_to_nir.
    if (data[0] == 'A' && data[1] == 'I' && data[2] == 'R' && data[3] == 'M') {
        fuzz_structured_air_module(data, size);
        return 0;
    }

    const uint8_t flags = data[size - 1u];

    if (size <= 128u) {
        std::string s(reinterpret_cast<const char *>(data), size);
        volatile size_t r1 = nm::air::extract_itanium_base_name(s).size();
        volatile uint32_t r2 = nm::air::encode_air_fc_type_str(s);
        (void)r1;
        (void)r2;
    }

    const uint32_t m0 = static_cast<uint32_t>(data[0]) |
                        (static_cast<uint32_t>(data[1]) << 8) |
                        (static_cast<uint32_t>(data[2]) << 16) |
                        (static_cast<uint32_t>(data[3]) << 24);
    if (m0 == 0xdec04342u || m0 == 0x0b17c0deu) {
        lower_module(data, size, flags);
    } else {
        nm::air::MtlbArchive arch;
        std::string err;
        if (nm::air::parse_mtlb(data, size, /*verify_sha256=*/false, arch, err)) {
            std::set<std::pair<const uint8_t *, size_t>> seen;
            size_t tested = 0u;
            for (const auto &fn : arch.functions) {
                if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
                if (!seen.insert({fn.bitcode_ptr, fn.bitcode_size}).second) continue;
                lower_module(fn.bitcode_ptr, fn.bitcode_size, flags);
                if (++tested >= 1u) break;
            }
        }
    }

    return 0;
}
