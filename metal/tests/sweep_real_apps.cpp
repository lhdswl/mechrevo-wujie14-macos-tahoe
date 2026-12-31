/*
 * sweep_real_apps.cpp — Fork-isolated offline read-only compiler audit across
 *                       real macOS app .metallib corpora:
 *                         - VideoFusion / 剪映 (VEMetalBinary_Mac.bundle)
 *                         - Apple MPS (Geekbench 7 backend, 5 frameworks)
 *                         - Adobe Photoshop CrmSdk
 *
 * ZERO GPU submissions. ZERO Vulkan. ZERO NinpiaMTL. ZERO LLVM.
 */

#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_metal/ninpia_gfx_compiler.h"

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), sz));
}

bool ends_with(const std::string &s, const std::string &suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string basename_of(const std::string &p) {
    const size_t s = p.find_last_of('/');
    return (s == std::string::npos) ? p : p.substr(s + 1u);
}

std::string categorize_error(const std::string &err) {
    if (err.empty()) return "unknown_empty";
    auto has = [&](const char *sub) { return err.find(sub) != std::string::npos; };
    if (has("CRASH sig=")) return "compiler_crash_signal";
    if (has("scratch memory") || has("scratch_bytes_per_wave")) return "scratch_bytes_per_wave";
    if (has("non-array 2D") || has("DIM_") || has("dim=") || has("array=1") || has("3D") || has("cube"))
        return "non_2d_or_array_texture";
    if (has("unsupported compute nir_texop") || has("nir_texop"))
        return "unsupported_nir_texop";
    if (has("unsupported image op") || has("image_atomic") || has("image_samples") || has("image_size"))
        return "unsupported_image_op";
    if (has("framebuffer fetch") || has("slot 192") || has("color("))
        return "fb_fetch_limit";
    if (has("function constant") || has("func_const"))
        return "function_constant";
    if (has("shared_size") || has("LDS"))
        return "shared_lds_limit";
    if (has("vertex") || has("load_input") || has("stage_in"))
        return "vertex_attr_or_input";
    if (has("unsupported descriptor intrinsic"))
        return "unsupported_descriptor_intrinsic";
    if (has("unresolved external/linked function"))
        return "unresolved_linked_function";
    if (has("unsupported intrinsic") || has("UNSUPPORTED_INTRINSIC"))
        return "unsupported_air_intrinsic";
    if (has("argbuf") || has("argument buffer") || has("ArgumentBuffer") || has("bindless"))
        return "argument_buffer_or_bindless";
    if (has("simdgroup") || has("subgroup") || has("quad_") || has("matrix"))
        return "simdgroup_or_subgroup";
    if (has("atomic"))
        return "atomics";
    if (has("double") || has("float64") || has("64-bit"))
        return "fp64_or_64bit";
    if (has("user_sgpr") || has("SGPR") || has("VGPR") || has("register"))
        return "reg_or_usgpr_overflow";
    if (has("FUNCTION_BLOCK record code"))
        return "bitcode_record_unsupported";
    if (has("air_to_nir failed")) {
        size_t pos = err.find("): ");
        if (pos != std::string::npos && pos + 3u < err.size()) {
            std::string tail = err.substr(pos + 3u);
            if (tail.size() > 64u) tail.resize(64u);
            return "air_to_nir: " + tail;
        }
        return "air_to_nir_other";
    }
    if (has("ACO") || has("aco_compile")) return "aco_compile_error";
    if (has("NIR") || has("nir")) return "nir_validation_or_lower";
    std::string out = err;
    if (out.size() > 64u) out.resize(64u);
    return "other: " + out;
}

struct FailExample {
    uint32_t count = 0u;
    std::string stage;
    std::string file;
    std::string func;
    std::string error;
};

struct CorpusStats {
    std::string name;
    uint32_t files_total = 0u;
    uint32_t files_parsed = 0u;
    uint32_t files_parse_fail = 0u;
    uint32_t extern_funcs = 0u;
    uint32_t cs_ok = 0u, cs_fail = 0u;
    uint32_t vs_ok = 0u, vs_fail = 0u;
    uint32_t fs_ok = 0u, fs_fail = 0u;
    uint32_t other_funcs = 0u;
    uint32_t crashes = 0u;
    std::map<std::string, FailExample> fails;

    void record_fail(const std::string &stage,
                     const std::string &file,
                     const std::string &func,
                     const std::string &err) {
        const std::string cat = categorize_error(err);
        auto &fe = fails[cat];
        if (fe.count == 0u) {
            fe.stage = stage;
            fe.file = file;
            fe.func = func;
            fe.error = err;
        }
        ++fe.count;
    }
};

void write_str(FILE *f, const std::string &s) {
    const uint32_t n = static_cast<uint32_t>(s.size());
    fwrite(&n, sizeof(n), 1u, f);
    if (n > 0u) fwrite(s.data(), 1u, n, f);
}

bool read_str(FILE *f, std::string &s) {
    uint32_t n = 0u;
    if (fread(&n, sizeof(n), 1u, f) != 1u || n > 65536u) return false;
    s.resize(n);
    return (n == 0u) || (fread(&s[0], 1u, n, f) == n);
}

struct OneResult {
    char stage[4] = {};
    uint8_t ok = 0u;
    std::string func;
    std::string err;
};

int run_func_range(ninpia_compiler_t *compiler,
                   const std::vector<uint8_t> &mtlb,
                   const nm::air::MtlbArchive &archive,
                   size_t start_i,
                   size_t end_i,
                   const ninpia_func_const_t *default_fcs,
                   size_t num_default_fcs,
                   const std::vector<std::vector<uint8_t>> *extra_mtlbs,
                   int write_fd) {
    /* Silence ACO stderr spam inside forked worker only on crash check? No, leave minimal. */
    FILE *out = fdopen(write_fd, "wb");
    if (!out) return 1;

    std::vector<const uint8_t *> extra_ptrs;
    std::vector<size_t> extra_lens;
    if (extra_mtlbs && !extra_mtlbs->empty()) {
        extra_ptrs.reserve(extra_mtlbs->size());
        extra_lens.reserve(extra_mtlbs->size());
        for (const auto &blob : *extra_mtlbs) {
            if (blob.empty()) continue;
            extra_ptrs.push_back(blob.data());
            extra_lens.push_back(blob.size());
        }
    }

    for (size_t fi = start_i; fi < end_i && fi < archive.functions.size(); ++fi) {
        const auto &fn = archive.functions[fi];
        if (fn.type == 5u) {
            const uint8_t tag = 2u; /* extern */
            fwrite(&tag, 1u, 1u, out);
            fflush(out);
            continue;
        }
        bool is_vs = (fn.type == 0u);
        bool is_fs = (fn.type == 1u);
        bool is_cs = (fn.type == 2u);
        std::vector<uint32_t> vs_locs;

        if (fn.has_bitcode && fn.bitcode_ptr && fn.bitcode_size > 0u) {
            nm::air::AirModule mod;
            std::string merr;
            if (nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, merr) &&
                nm::air::parse_air_metadata(mod, merr)) {
                const std::string fn_base = nm::air::extract_itanium_base_name(fn.name);
                for (const auto &ep : mod.entries) {
                    const std::string ep_base = nm::air::extract_itanium_base_name(ep.func_name);
                    if (ep.func_name == fn.name ||
                        (!ep_base.empty() && ep_base == fn_base)) {
                        if (ep.stage == nm::air::AirStage::Vertex) {
                            is_vs = true; is_fs = false; is_cs = false;
                            uint32_t next_loc = 0u;
                            for (const auto &arg : ep.inputs) {
                                if (arg.kind == nm::air::AirArgKind::VertexInput) {
                                    uint32_t loc = arg.has_location_index ? arg.location_index : next_loc;
                                    next_loc = std::max(next_loc, loc + 1u);
                                    if (std::find(vs_locs.begin(), vs_locs.end(), loc) == vs_locs.end()) {
                                        vs_locs.push_back(loc);
                                    }
                                }
                            }
                        } else if (ep.stage == nm::air::AirStage::Fragment) {
                            is_fs = true; is_vs = false; is_cs = false;
                        } else if (ep.stage == nm::air::AirStage::Compute) {
                            is_cs = true; is_vs = false; is_fs = false;
                        }
                    }
                }
            }
        }

        const char *st = is_cs ? "CS" : (is_vs ? "VS" : (is_fs ? "FS" : "OT"));
        if (!is_cs && !is_vs && !is_fs) {
            const uint8_t tag = 3u; /* other */
            fwrite(&tag, 1u, 1u, out);
            fflush(out);
            continue;
        }

        bool ok = false;
        std::string err;
        if (is_cs) {
            ninpia_compile_opts_t opts{};
            opts.allow_fp16 = true;
            opts.bypass_cache = true;
            opts.workgroup_size[0] = 32u;
            opts.workgroup_size[1] = 1u;
            opts.workgroup_size[2] = 1u;
            ninpia_compiled_shader_t cs{};
            int rc = ninpia_compile_metallib_compute_v2(
                compiler, mtlb.data(), mtlb.size(), fn.name.c_str(), &opts,
                extra_ptrs.empty() ? nullptr : extra_ptrs.data(),
                extra_lens.empty() ? nullptr : extra_lens.data(),
                static_cast<uint32_t>(extra_ptrs.size()), &cs);
            if (rc != 0 && strstr(cs.error_msg, "function constant") != nullptr) {
                ninpia_compiled_shader_free(&cs);
                opts.func_consts = default_fcs;
                opts.num_func_consts = num_default_fcs;
                rc = ninpia_compile_metallib_compute_v2(
                    compiler, mtlb.data(), mtlb.size(), fn.name.c_str(), &opts,
                    extra_ptrs.empty() ? nullptr : extra_ptrs.data(),
                    extra_lens.empty() ? nullptr : extra_lens.data(),
                    static_cast<uint32_t>(extra_ptrs.size()), &cs);
            }
            ok = (rc == 0);
            if (!ok) err = cs.error_msg;
            ninpia_compiled_shader_free(&cs);
        } else if (is_vs) {
            ninpia_vertex_input_desc_t vdesc{};
            const ninpia_vertex_input_desc_t *vdesc_ptr = nullptr;
            if (!vs_locs.empty()) {
                uint32_t off = 0u;
                for (size_t i = 0; i < vs_locs.size() && i < NINPIA_GFX_MAX_VERTEX_ATTRS; ++i) {
                    vdesc.attrs[i].location = vs_locs[i];
                    vdesc.attrs[i].buffer_index = 0u;
                    vdesc.attrs[i].offset = off;
                    vdesc.attrs[i].step_rate = 1u;
                    vdesc.attrs[i].format = NINPIA_VTX_FMT_FLOAT4;
                    vdesc.attrs[i].step_func = NINPIA_VTX_STEP_PER_VERTEX;
                    off += 16u;
                }
                vdesc.num_attrs = static_cast<uint32_t>(
                    std::min<size_t>(vs_locs.size(), NINPIA_GFX_MAX_VERTEX_ATTRS));
                for (uint32_t i = 0u; i < vdesc.num_attrs; ++i) vdesc.attrs[i].stride = off;
                vdesc_ptr = &vdesc;
            }
            ninpia_compiled_vs_t vs{};
            int rc = ninpia_compile_metallib_vertex_v4(
                mtlb.data(), mtlb.size(), fn.name.c_str(), vdesc_ptr,
                default_fcs, num_default_fcs, 3u,
                extra_ptrs.empty() ? nullptr : extra_ptrs.data(),
                extra_lens.empty() ? nullptr : extra_lens.data(),
                static_cast<uint32_t>(extra_ptrs.size()),
                false, &vs);
            ok = (rc == 0);
            if (!ok) err = vs.error_msg;
            ninpia_compiled_vs_free(&vs);
        } else {
            ninpia_compiled_ps_t ps{};
            int rc = ninpia_compile_metallib_fragment_v5(
                mtlb.data(), mtlb.size(), fn.name.c_str(), nullptr, 0u,
                default_fcs, num_default_fcs, nullptr, 1u,
                extra_ptrs.empty() ? nullptr : extra_ptrs.data(),
                extra_lens.empty() ? nullptr : extra_lens.data(),
                static_cast<uint32_t>(extra_ptrs.size()),
                false, &ps);
            ok = (rc == 0);
            if (!ok) err = ps.error_msg;
            ninpia_compiled_ps_free(&ps);
        }

        const uint8_t tag = ok ? 1u : 0u;
        fwrite(&tag, 1u, 1u, out);
        fwrite(st, 1u, 2u, out);
        write_str(out, fn.name);
        if (!ok) write_str(out, err);
        fflush(out);
    }
    fclose(out);
    return 0;
}

void sweep_range_isolated(ninpia_compiler_t *compiler,
                          const std::string &bname,
                          const std::vector<uint8_t> &mtlb,
                          const nm::air::MtlbArchive &archive,
                          size_t start_i,
                          size_t end_i,
                          const ninpia_func_const_t *default_fcs,
                          size_t num_default_fcs,
                          const std::vector<std::vector<uint8_t>> *extra_mtlbs,
                          CorpusStats &stats) {
    if (start_i >= end_i) return;
    int pfd[2] = { -1, -1 };
    if (pipe(pfd) != 0) {
        stats.record_fail("PIPE", bname, "-", "pipe() failed");
        return;
    }
    fflush(stdout);
    fflush(stderr);
    const pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        /* Redirect stderr inside child so ACO abort noise doesn't flood output. */
        freopen("/dev/null", "w", stderr);
        const int rc = run_func_range(compiler, mtlb, archive, start_i, end_i,
                                      default_fcs, num_default_fcs, extra_mtlbs, pfd[1]);
        _exit(rc);
    }
    close(pfd[1]);
    FILE *in = fdopen(pfd[0], "rb");
    size_t processed = 0u;
    if (in) {
        uint8_t tag = 0u;
        while (fread(&tag, 1u, 1u, in) == 1u) {
            if (tag == 2u) {
                ++stats.extern_funcs;
                ++processed;
            } else if (tag == 3u) {
                ++stats.other_funcs;
                ++processed;
            } else if (tag == 1u || tag == 0u) {
                char st[3] = {};
                if (fread(st, 1u, 2u, in) != 2u) break;
                std::string fname, err;
                if (!read_str(in, fname)) break;
                if (tag == 0u && !read_str(in, err)) break;
                if (st[0] == 'C') {
                    if (tag) ++stats.cs_ok; else ++stats.cs_fail;
                } else if (st[0] == 'V') {
                    if (tag) ++stats.vs_ok; else ++stats.vs_fail;
                } else {
                    if (tag) ++stats.fs_ok; else ++stats.fs_fail;
                }
                if (tag == 0u) stats.record_fail(st, bname, fname, err);
                ++processed;
            } else {
                break;
            }
        }
        fclose(in);
    } else {
        close(pfd[0]);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0)) {
        const size_t crash_idx = start_i + processed;
        const int sig = WIFSIGNALED(status) ? WTERMSIG(status) : -1;
        if (end_i - start_i > 1u && crash_idx < end_i) {
            /* Isolate the single crashing function, then continue with the remainder. */
            const auto &cfn = archive.functions[crash_idx];
            ++stats.crashes;
            ++stats.cs_fail;
            char buf[256];
            snprintf(buf, sizeof(buf), "CRASH sig=%d during compile", sig);
            stats.record_fail("CRASH", bname, cfn.name, buf);
            sweep_range_isolated(compiler, bname, mtlb, archive,
                                 crash_idx + 1u, end_i, default_fcs, num_default_fcs,
                                 extra_mtlbs, stats);
        } else if (crash_idx < archive.functions.size()) {
            const auto &cfn = archive.functions[crash_idx];
            ++stats.crashes;
            ++stats.cs_fail;
            char buf[256];
            snprintf(buf, sizeof(buf), "CRASH sig=%d during compile", sig);
            stats.record_fail("CRASH", bname, cfn.name, buf);
        }
    }
}

void sweep_file(ninpia_compiler_t *compiler,
                const std::string &path,
                const ninpia_func_const_t *default_fcs,
                size_t num_default_fcs,
                CorpusStats &stats,
                const std::vector<std::vector<uint8_t>> *extra_mtlbs = nullptr) {
    ++stats.files_total;
    const std::string bname = basename_of(path);
    std::vector<uint8_t> mtlb;
    if (!read_file_bytes(path, mtlb)) {
        ++stats.files_parse_fail;
        stats.record_fail("PARSE", bname, "-", "failed to read file");
        return;
    }

    nm::air::MtlbArchive archive;
    std::string perr;
    if (!nm::air::parse_mtlb(mtlb.data(), mtlb.size(), /*verify_sha256=*/false, archive, perr)) {
        ++stats.files_parse_fail;
        stats.record_fail("PARSE", bname, "-", perr);
        return;
    }
    ++stats.files_parsed;

    /* Run in chunks of 32 functions inside fork(); isolate exact culprit on crash. */
    constexpr size_t kChunk = 32u;
    for (size_t i = 0u; i < archive.functions.size(); i += kChunk) {
        const size_t end_i = std::min<size_t>(i + kChunk, archive.functions.size());
        sweep_range_isolated(compiler, bname, mtlb, archive, i, end_i,
                             default_fcs, num_default_fcs, extra_mtlbs, stats);
    }
}

std::vector<std::string> list_metallibs_in_dir(const std::string &dir) {
    std::vector<std::string> out;
    DIR *d = opendir(dir.c_str());
    if (!d) return out;
    while (struct dirent *ent = readdir(d)) {
        std::string n = ent->d_name;
        if (n == "." || n == "..") continue;
        if (ends_with(n, ".metallib")) out.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

void print_stats(const CorpusStats &s) {
    const uint32_t ok_all = s.cs_ok + s.vs_ok + s.fs_ok;
    const uint32_t tot_all = ok_all + s.cs_fail + s.vs_fail + s.fs_fail;
    const double pct = tot_all ? (100.0 * static_cast<double>(ok_all) / static_cast<double>(tot_all)) : 0.0;
    printf("\n=== Corpus: %s ===\n", s.name.c_str());
    printf("  Files : %u total (%u parsed, %u parse_fail)\n",
           s.files_total, s.files_parsed, s.files_parse_fail);
    printf("  Funcs : %u / %u compiled OK (%.1f%%) | crashes=%u extern(type=5)=%u other=%u\n",
           ok_all, tot_all, pct, s.crashes, s.extern_funcs, s.other_funcs);
    printf("  By stage: CS=%u/%u  VS=%u/%u  FS=%u/%u\n",
           s.cs_ok, s.cs_ok + s.cs_fail,
           s.vs_ok, s.vs_ok + s.vs_fail,
           s.fs_ok, s.fs_ok + s.fs_fail);

    std::vector<std::pair<std::string, FailExample>> sorted(s.fails.begin(), s.fails.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto &a, const auto &b) { return a.second.count > b.second.count; });
    const size_t limit = std::min<size_t>(sorted.size(), 12u);
    if (limit > 0u) {
        printf("  Top %zu failure categories:\n", limit);
        for (size_t i = 0; i < limit; ++i) {
            const auto &cat = sorted[i].first;
            const auto &fe = sorted[i].second;
            printf("    [%3u] %-34s | ex(%s) %s:%s -> %s\n",
                   fe.count, cat.c_str(), fe.stage.c_str(),
                   fe.file.c_str(), fe.func.c_str(), fe.error.c_str());
        }
    }
}

bool file_exists(const std::string &p) {
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

} /* namespace */

int main(int argc, char **argv) {
    bool only_compositor = false;
    std::string single_file;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--only-compositor") == 0) only_compositor = true;
        else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) single_file = argv[++i];
    }

    ninpia_compiler_t *compiler = ninpia_compiler_create(nullptr);
    if (!compiler) {
        fprintf(stderr, "ERROR: ninpia_compiler_create failed\n");
        return 1;
    }

    constexpr size_t kNumDefaultFCs = 128u;
    uint8_t zero_buf[4] = { 0u, 0u, 0u, 0u };
    ninpia_func_const_t default_fcs[kNumDefaultFCs]{};
    for (size_t i = 0; i < kNumDefaultFCs; ++i) {
        default_fcs[i].index = static_cast<uint32_t>(i);
        default_fcs[i].size = 4u;
        default_fcs[i].data = zero_buf;
    }

    if (!single_file.empty()) {
        CorpusStats stats{};
        stats.name = single_file;
        printf("[sweep] Scanning %s...\n", single_file.c_str());
        fflush(stdout);
        sweep_file(compiler, single_file, default_fcs, kNumDefaultFCs, stats);
        print_stats(stats);
        ninpia_compiler_destroy(compiler);
        return (stats.crashes == 0) ? 0 : 1;
    }

    /* 1. VideoFusion / 剪映 */
    if (!only_compositor) {
        const std::string dir = "/Applications/VideoFusion-macOS.app/Contents/Resources/VEMetalBinary_Mac.bundle";
        auto files = list_metallibs_in_dir(dir);
        CorpusStats stats{};
        stats.name = "VideoFusion (剪映)";
        if (files.empty()) {
            printf("\n=== Corpus: %s — SKIPPED (not found) ===\n", stats.name.c_str());
        } else {
            std::vector<std::vector<uint8_t>> dy_blobs;
            for (const auto &f : files) {
                if (ends_with(f, "_dy.metallib")) {
                    std::vector<uint8_t> blob;
                    if (read_file_bytes(f, blob)) {
                        dy_blobs.push_back(std::move(blob));
                    }
                }
            }
            printf("[sweep] Scanning %s (%zu metallibs, %zu companion *_dy.metallib)...\n",
                   stats.name.c_str(), files.size(), dy_blobs.size());
            fflush(stdout);
            for (const auto &f : files) {
                const auto *extra = ends_with(f, "_dy.metallib") ? nullptr : &dy_blobs;
                sweep_file(compiler, f, default_fcs, kNumDefaultFCs, stats, extra);
            }
            print_stats(stats);
        }
    }

    /* 2. Apple MPS (Geekbench 7 backend) */
    if (!only_compositor) {
        const std::vector<std::string> mps_files = {
            "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSCore.framework/Versions/A/Resources/default.metallib",
            "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSImage.framework/Versions/A/Resources/default.metallib",
            "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSMatrix.framework/Versions/A/Resources/default.metallib",
            "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSNDArray.framework/Versions/A/Resources/default.metallib",
            "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSNeuralNetwork.framework/Versions/A/Resources/default.metallib",
        };
        CorpusStats stats{};
        stats.name = "Apple MPS (Geekbench 7 backend)";
        bool any = false;
        for (const auto &f : mps_files) {
            if (!file_exists(f)) continue;
            any = true;
            printf("[sweep] Scanning %s...\n", f.c_str());
            fflush(stdout);
            sweep_file(compiler, f, default_fcs, kNumDefaultFCs, stats);
        }
        if (!any) {
            printf("\n=== Corpus: %s — SKIPPED (not found) ===\n", stats.name.c_str());
        } else {
            print_stats(stats);
        }
    }

    /* 2b. Apple Espresso + Vision ML Frameworks */
    if (!only_compositor) {
        const std::vector<std::string> nn_files = {
            "/System/Library/PrivateFrameworks/Espresso.framework/Versions/A/Resources/default.metallib",
            "/System/Library/Frameworks/Vision.framework/Versions/A/Resources/default.metallib",
        };
        CorpusStats stats{};
        stats.name = "Apple Espresso + Vision ML";
        bool any = false;
        for (const auto &f : nn_files) {
            if (!file_exists(f)) continue;
            any = true;
            printf("[sweep] Scanning %s...\n", f.c_str());
            fflush(stdout);
            sweep_file(compiler, f, default_fcs, kNumDefaultFCs, stats);
        }
        if (!any) {
            printf("\n=== Corpus: %s — SKIPPED (not found) ===\n", stats.name.c_str());
        } else {
            print_stats(stats);
        }
    }

    /* 3. Adobe Photoshop CrmSdk */
    if (!only_compositor) {
        const std::string ps_path =
            "/Applications/Adobe Photoshop 2025/Adobe Photoshop 2025.app/Contents/MacOS/"
            "DynamicLinkMediaServer/dynamiclinkmediaserver.app/Contents/Frameworks/"
            "CrmSdk.framework/Versions/A/Resources/default.metallib";
        CorpusStats stats{};
        stats.name = "Adobe Photoshop CrmSdk";
        if (!file_exists(ps_path)) {
            printf("\n=== Corpus: %s — SKIPPED (not found) ===\n", stats.name.c_str());
        } else {
            printf("[sweep] Scanning %s...\n", ps_path.c_str());
            fflush(stdout);
            sweep_file(compiler, ps_path, default_fcs, kNumDefaultFCs, stats);
            print_stats(stats);
        }
    }

    /* 4. macOS WindowServer Compositor (SkyLight + QuartzCore + CoreUI + CoreImage) */
    {
        uint8_t one_buf[4] = { 1u, 0u, 0u, 0u };
        ninpia_func_const_t ones_fcs[kNumDefaultFCs]{};
        for (size_t i = 0; i < kNumDefaultFCs; ++i) {
            ones_fcs[i].index = static_cast<uint32_t>(i);
            ones_fcs[i].size = 4u;
            ones_fcs[i].data = one_buf;
        }
        struct CompItem { const char *name; const char *path; const ninpia_func_const_t *fcs; };
        const CompItem items[] = {
            { "SkyLight (WindowServer, FC=0)",   "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib", default_fcs },
            { "SkyLight (WindowServer, FC=1)",   "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib", ones_fcs },
            { "QuartzCore (WindowServer, FC=0)", "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib", default_fcs },
            { "QuartzCore (WindowServer, FC=1)", "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib", ones_fcs },
            { "IconRendering (default)",         "/System/Library/PrivateFrameworks/IconRendering.framework/Versions/A/Resources/default.metallib", default_fcs },
            { "IconRendering (binary)",          "/System/Library/PrivateFrameworks/IconRendering.framework/Versions/A/Resources/binary.metallib", default_fcs },
            { "RenderBox (default)",             "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib", default_fcs },
            { "CoreUI (WindowServer)",           "/System/Library/PrivateFrameworks/CoreUI.framework/Versions/A/Resources/default.metallib", default_fcs },
            { "CoreImage (default)",             "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib", default_fcs },
        };
        for (const auto &it : items) {
            CorpusStats stats{};
            stats.name = it.name;
            if (!file_exists(it.path)) {
                printf("\n=== Corpus: %s — SKIPPED (not found) ===\n", stats.name.c_str());
                continue;
            }
            printf("[sweep] Scanning %s...\n", it.path);
            fflush(stdout);
            sweep_file(compiler, it.path, it.fcs, kNumDefaultFCs, stats);
            print_stats(stats);
        }
    }

    ninpia_compiler_destroy(compiler);
    return 0;
}
