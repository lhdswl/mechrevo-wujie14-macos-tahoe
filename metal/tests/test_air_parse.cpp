// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone test for MTLB parser + LLVM bitcode reader + AIR metadata extractor
// (no NM_AIR_HAS_MESA dependency).

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"
#include "ninpia_metal/ninpia_compiler.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

const char *stage_name(nm::air::AirStage s) {
    switch (s) {
    case nm::air::AirStage::Vertex:   return "vertex";
    case nm::air::AirStage::Fragment: return "fragment";
    case nm::air::AirStage::Compute:  return "kernel";
    case nm::air::AirStage::Visible:  return "visible";
    default:                          return "unknown";
    }
}

const char *arg_kind_name(nm::air::AirArgKind k) {
    switch (k) {
    case nm::air::AirArgKind::Buffer:                  return "buffer";
    case nm::air::AirArgKind::Texture:                 return "texture";
    case nm::air::AirArgKind::Sampler:                 return "sampler";
    case nm::air::AirArgKind::ArgumentBuffer:          return "argbuf";
    case nm::air::AirArgKind::ThreadPosInGrid:         return "tg_pos_in_grid";
    case nm::air::AirArgKind::ThreadPosInThreadgroup:  return "t_pos_in_tg";
    case nm::air::AirArgKind::ThreadgroupPosInGrid:    return "tgid";
    case nm::air::AirArgKind::ThreadsPerThreadgroup:   return "threads_per_tg";
    case nm::air::AirArgKind::ThreadgroupsPerGrid:     return "tgs_per_grid";
    case nm::air::AirArgKind::ThreadIndexInThreadgroup:return "tid_in_tg";
    case nm::air::AirArgKind::ThreadIndexInSimdgroup:  return "tid_in_simd";
    case nm::air::AirArgKind::Position:                return "position";
    case nm::air::AirArgKind::VertexInput:             return "vertex_in";
    case nm::air::AirArgKind::FragmentInput:           return "fragment_in";
    case nm::air::AirArgKind::GridSize:                return "grid_size";
    case nm::air::AirArgKind::Imageblock:              return "imageblock";
    default:                                           return "other";
    }
}

bool read_file_bytes(const char *path, std::vector<uint8_t> &out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), sz));
}

bool test_metallib(const char *path) {
    std::printf("\n=== Testing %s ===\n", path);
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes)) {
        std::fprintf(stderr, "ERROR: failed to read %s\n", path);
        return false;
    }
    std::printf("File size: %zu bytes\n", bytes.size());

    nm::air::MtlbArchive archive;
    std::string err;
    bool sha_verified = true;
    if (!nm::air::parse_mtlb(bytes.data(), bytes.size(), /*verify_sha256=*/true, archive, err)) {
        std::printf("NOTE: parse_mtlb(verify_sha256=true) returned: %s; retrying with verify_sha256=false\n",
                    err.c_str());
        sha_verified = false;
        archive = nm::air::MtlbArchive{};
        err.clear();
        if (!nm::air::parse_mtlb(bytes.data(), bytes.size(), /*verify_sha256=*/false, archive, err)) {
            std::fprintf(stderr, "ERROR: parse_mtlb failed: %s\n", err.c_str());
            return false;
        }
    }

    std::printf("MTLB v%u.%u platform=%u file_type=%u sha256_verified=%s slice=[%zu, +%zu) functions=%zu\n",
                archive.version_major, archive.version_minor,
                archive.platform, archive.file_type,
                sha_verified ? "yes" : "no",
                archive.slice_offset, archive.slice_size,
                archive.functions.size());

    if (archive.functions.empty()) {
        std::fprintf(stderr, "ERROR: archive has 0 functions\n");
        return false;
    }

    size_t fn_with_bc = 0;
    size_t bc_modules_ok = 0;
    size_t bc_modules_fail = 0;
    size_t count_vertex = 0;
    size_t count_fragment = 0;
    size_t count_kernel = 0;
    size_t count_visible = 0;
    size_t count_func_consts = 0;
    size_t count_bindings = 0;
    size_t total_ir_funcs = 0;
    size_t total_ir_globals = 0;
    size_t sample_printed = 0;

    std::set<std::pair<const uint8_t *, size_t>> seen_bc;

    for (const auto &fn : archive.functions) {
        if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0) {
            continue;
        }
        ++fn_with_bc;
        const auto key = std::make_pair(fn.bitcode_ptr, fn.bitcode_size);
        if (!seen_bc.insert(key).second) {
            continue;
        }

        nm::air::AirModule mod;
        std::string bc_err;
        if (!nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, bc_err)) {
            std::fprintf(stderr, "WARN: parse_air_bitcode failed for %s: %s\n",
                         fn.name.c_str(), bc_err.c_str());
            ++bc_modules_fail;
            continue;
        }

        std::string md_err;
        if (!nm::air::parse_air_metadata(mod, md_err)) {
            std::fprintf(stderr, "WARN: parse_air_metadata failed for %s: %s\n",
                         fn.name.c_str(), md_err.c_str());
            ++bc_modules_fail;
            continue;
        }

        ++bc_modules_ok;
        total_ir_funcs += mod.functions.size();
        total_ir_globals += mod.globals.size();
        count_func_consts += mod.func_constants.size();

        for (const auto &ep : mod.entries) {
            switch (ep.stage) {
            case nm::air::AirStage::Vertex:   ++count_vertex; break;
            case nm::air::AirStage::Fragment: ++count_fragment; break;
            case nm::air::AirStage::Compute:  ++count_kernel; break;
            case nm::air::AirStage::Visible:  ++count_visible; break;
            default: break;
            }
            count_bindings += ep.inputs.size();

            if (sample_printed < 5) {
                ++sample_printed;
                std::printf("  Sample entry [%s] %s (air %u.%u.%u, inputs=%zu, outputs=%zu, fcs=%zu",
                            stage_name(ep.stage), ep.func_name.c_str(),
                            mod.air_version[0], mod.air_version[1], mod.air_version[2],
                            ep.inputs.size(), ep.outputs.size(), mod.func_constants.size());
                if (ep.reqd_workgroup_size[0] || ep.reqd_workgroup_size[1] || ep.reqd_workgroup_size[2]) {
                    std::printf(", reqd_wg=%ux%ux%u",
                                ep.reqd_workgroup_size[0],
                                ep.reqd_workgroup_size[1],
                                ep.reqd_workgroup_size[2]);
                }
                std::printf(")\n");
                for (size_t i = 0; i < ep.inputs.size() && i < 6; ++i) {
                    const auto &a = ep.inputs[i];
                    std::printf("    arg[%u]: kind=%s idx=%u as=%u acc=%u type=%s name=%s\n",
                                a.arg_index, arg_kind_name(a.kind),
                                a.location_index, a.address_space, a.access,
                                a.type_name.c_str(), a.arg_name.c_str());
                }
                if (ep.inputs.size() > 6) {
                    std::printf("    ... (%zu more args)\n", ep.inputs.size() - 6);
                }
            }
        }

        if (!mod.func_constants.empty() && sample_printed <= 5) {
            for (size_t i = 0; i < mod.func_constants.size() && i < 3; ++i) {
                const auto &fc = mod.func_constants[i];
                std::printf("    fc[%u]: user=%s type=%s required=%d\n",
                            fc.index, fc.user_name.c_str(),
                            fc.type_name.c_str(), fc.required ? 1 : 0);
            }
        }
    }

    // Also test a dedicated pass verifying error handling on truncated data.
    {
        nm::air::MtlbArchive bad;
        std::string bad_err;
        const uint8_t bogus[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        if (nm::air::parse_mtlb(bogus, sizeof(bogus), false, bad, bad_err)) {
            std::fprintf(stderr, "ERROR: bogus input unexpectedly succeeded\n");
            return false;
        }
    }

    std::printf("Summary: funcs=%zu (with_bc=%zu, unique_bc=%zu, ok=%zu, fail=%zu, ir_funcs=%zu, ir_globals=%zu)\n",
                archive.functions.size(), fn_with_bc, seen_bc.size(), bc_modules_ok, bc_modules_fail,
                total_ir_funcs, total_ir_globals);
    if (count_vertex == 0 && count_fragment == 0 && count_kernel == 0 && count_visible == 0) {
        size_t shown = 0;
        for (const auto &fn : archive.functions) {
            if (shown >= 5) break;
            std::printf("  Sample symbol[%zu]: type=%u name=%s (air %u.%u, bc=%zu B)\n",
                        shown, fn.type, fn.name.c_str(), fn.air_major, fn.air_minor, fn.bitcode_size);
            ++shown;
        }
    }
    std::printf("Entries: vertex=%zu fragment=%zu kernel=%zu visible=%zu total_inputs=%zu func_consts=%zu\n",
                count_vertex, count_fragment, count_kernel, count_visible,
                count_bindings, count_func_consts);

    return bc_modules_ok > 0 && bc_modules_fail == 0;
}

} // namespace

int main() {
    static_assert(NINPIA_COMPILER_CHIP_GFX1103 == 0x000b0001u, "chip constant mismatch");
    static_assert(NINPIA_SHADER_CACHE_MAGIC == 0x50485843u, "cache magic mismatch");

    const char *libs[] = {
        "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib",
        "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_filters.metallib",
    };

    bool all_ok = true;
    for (const char *path : libs) {
        if (!test_metallib(path)) {
            all_ok = false;
        }
    }

    if (!all_ok) {
        std::fprintf(stderr, "\nFAIL: test_air_parse encountered errors.\n");
        return 1;
    }
    std::printf("\nPASS: test_air_parse completed cleanly.\n");
    return 0;
}
