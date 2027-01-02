// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ninpia Contributors
//
// fuzz_bitcode_reader.cpp — libFuzzer + ASan+UBSan target for Apple AIR LLVM
// Bitcode Reader (bitcode_reader.cpp) + AIR Metadata Extractor (air_metadata.cpp)
// + AirModule layout/lookup invariants.

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>

static void exercise_module(const uint8_t *bc, size_t bc_sz) {
    nm::air::AirModule mod;
    std::string err;
    if (!nm::air::parse_air_bitcode(bc, bc_sz, mod, err)) {
        return;
    }

    // Exercise metadata extraction regardless of partial/mutated IR.
    std::string md_err;
    (void)nm::air::parse_air_metadata(mod, md_err);

    // Exercise type layout queries (both cached and out-of-range IDs).
    const size_t ntypes = mod.types.size();
    const size_t type_cap = ntypes > 512u ? 512u : ntypes;
    for (size_t i = 0; i < type_cap; ++i) {
        const uint32_t tid = static_cast<uint32_t>(i);
        volatile uint32_t sz = mod.type_size_bytes(tid);
        volatile uint32_t al = mod.type_align_bytes(tid);
        (void)sz;
        (void)al;
        if (mod.types[i].kind == nm::air::TypeKind::Struct) {
            const size_t nf = mod.types[i].fields.size();
            const size_t fcap = nf > 32u ? 32u : nf;
            for (size_t f = 0; f <= fcap; ++f) {
                volatile uint32_t off = mod.struct_field_offset(tid, static_cast<uint32_t>(f));
                (void)off;
            }
        }
    }
    volatile uint32_t oob_sz = mod.type_size_bytes(UINT32_MAX);
    volatile uint32_t oob_al = mod.type_align_bytes(UINT32_MAX);
    volatile uint32_t oob_off = mod.struct_field_offset(UINT32_MAX, 0u);
    (void)oob_sz;
    (void)oob_al;
    (void)oob_off;

    // Exercise module value / global / function / instruction lookups and bounds invariants.
    const size_t nvals = mod.values.size() > 512u ? 512u : mod.values.size();
    for (size_t v = 0; v < nvals; ++v) {
        const uint32_t vid = static_cast<uint32_t>(v);
        (void)mod.lookup_value(nullptr, vid);
        (void)mod.lookup_constant(nullptr, vid);
        (void)mod.lookup_global(vid);
        (void)mod.lookup_function(vid);
    }

    const size_t nfuncs = mod.functions.size() > 64u ? 64u : mod.functions.size();
    for (size_t fi = 0; fi < nfuncs; ++fi) {
        const auto &fn = mod.functions[fi];
        if (!fn.name.empty()) {
            (void)mod.find_function_by_name(fn.name);
        }
        const size_t nloc = fn.local_values.size() > 512u ? 512u : fn.local_values.size();
        for (size_t lv = 0; lv < nloc; ++lv) {
            const uint32_t vid = fn.local_value_base + static_cast<uint32_t>(lv);
            (void)mod.lookup_value(&fn, vid);
            (void)mod.lookup_constant(&fn, vid);
            const nm::air::AirInst *inst = fn.get_inst(vid);
            if (inst != nullptr) {
                volatile uint32_t op = inst->opcode;
                (void)op;
            }
        }
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!data || size < 4u) return 0;

    // Direct raw/wrapped bitcode path.
    exercise_module(data, size);

    // If the mutated input is an MTLB or FAT32 container, also unwrap up to 2 unique modules.
    nm::air::MtlbArchive arch;
    std::string err;
    if (nm::air::parse_mtlb(data, size, /*verify_sha256=*/false, arch, err)) {
        std::set<std::pair<const uint8_t *, size_t>> seen;
        size_t tested = 0u;
        for (const auto &fn : arch.functions) {
            if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
            if (!seen.insert({fn.bitcode_ptr, fn.bitcode_size}).second) continue;
            exercise_module(fn.bitcode_ptr, fn.bitcode_size);
            if (++tested >= 2u) break;
        }
    }

    return 0;
}
