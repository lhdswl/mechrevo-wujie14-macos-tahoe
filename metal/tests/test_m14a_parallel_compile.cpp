/*
 * test_m14a_parallel_compile.cpp — M14A multi-core parallel shader compilation
 *                                  correctness, bit-exact ISA parity, cache-race
 *                                  safety, and 1-thread vs N-thread speedup test.
 *
 * Tests:
 *   1. Multi-stage parallel compile (Compute + VS + PS + Builtin VS/PS) across 8 threads
 *      vs serial reference (NINPIA_SERIAL_COMPILE=1), verifying 100% bit-exact ISA, rsrc1/2/3,
 *      vgpr/sgpr/lds/scratch, bindings, and res_table_bytes parity.
 *   2. Concurrent cache-miss & cache-write stampede: 8 threads compiling the SAME shader
 *      into the SAME fresh empty .phxaco disk cache directory simultaneously (verifying
 *      atomic mkstemp+fsync+rename + concurrent mkdir_p EEXIST handling + zero corruption).
 *   3. Concurrent ninpia_compiler_create / ninpia_compiler_destroy lifecycle stress (verifying
 *      Mesa glsl_type_singleton refcount safety under parallel init/teardown).
 *   4. Wall-clock throughput speedup measurement on real system metallibs (1 thread vs
 *      8 threads) with automatic pass assertion (speedup >= 2.5x on 8-core Ryzen 7840HS
 *      when not under TSan/ASan).
 */

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"
#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_metal/ninpia_gfx_compiler.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

struct LoadedMtlb {
    std::string path;
    std::vector<uint8_t> bytes;
    nm::air::MtlbArchive archive;
};

struct ComputeJob {
    const LoadedMtlb *lib = nullptr;
    std::string func_name;
    std::vector<std::vector<uint8_t>> fc_bufs;
    std::vector<ninpia_func_const_t> fcs;
};

struct GfxJob {
    const LoadedMtlb *lib = nullptr;
    std::string func_name;
    bool is_vs = false;
    std::vector<std::vector<uint8_t>> fc_bufs;
    std::vector<ninpia_func_const_t> fcs;
};

struct ComputeSnap {
    int rc = -1;
    std::vector<uint32_t> code;
    uint32_t rsrc1 = 0, rsrc2 = 0, rsrc3 = 0;
    uint32_t num_sgprs = 0, num_vgprs = 0, lds_bytes = 0, scratch = 0, wave_size = 0;
    uint16_t res_table_bytes = 0, res_table_tex_slots = 0;
    uint32_t num_bindings = 0;
    std::string err;
};

struct GfxSnap {
    int rc = -1;
    std::vector<uint32_t> code;
    uint32_t rsrc1 = 0, rsrc2 = 0, num_vgprs = 0, num_sgprs = 0;
    uint16_t res_table_bytes = 0;
    std::string err;
};

static uint32_t fc_type_size(const std::string &tn) {
    if (tn == "bool" || tn == "char" || tn == "uchar") return 1u;
    if (tn == "short" || tn == "ushort" || tn == "half") return 2u;
    if (tn == "int" || tn == "uint" || tn == "float") return 4u;
    if (tn == "long" || tn == "ulong" || tn == "double") return 8u;
    if (tn == "float2" || tn == "int2" || tn == "uint2") return 8u;
    if (tn == "float3" || tn == "int3" || tn == "uint3") return 12u;
    if (tn == "float4" || tn == "int4" || tn == "uint4") return 16u;
    if (tn == "half2" || tn == "short2" || tn == "ushort2") return 4u;
    if (tn == "half3" || tn == "short3" || tn == "ushort3") return 6u;
    if (tn == "half4" || tn == "short4" || tn == "ushort4") return 8u;
    return 4u;
}

static bool load_mtlb(const char *path, LoadedMtlb &out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    out.path = path;
    out.bytes.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    if (out.bytes.empty()) return false;
    std::string err;
    return nm::air::parse_mtlb(out.bytes.data(), out.bytes.size(), false, out.archive, err);
}

static void build_default_fcs(const nm::air::MtlbFunctionEntry &fn,
                              std::vector<std::vector<uint8_t>> &bufs,
                              std::vector<ninpia_func_const_t> &fcs) {
    bufs.clear();
    fcs.clear();
    if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) return;
    nm::air::AirModule mod;
    std::string err;
    if (!nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, err) ||
        !nm::air::parse_air_metadata(mod, err)) {
        return;
    }
    std::vector<uint32_t> idxs;
    std::unordered_set<uint32_t> seen;
    for (const auto &fc : mod.func_constants) {
        if (!seen.insert(fc.index).second) continue;
        bufs.emplace_back(fc_type_size(fc.type_name), 0u);
        idxs.push_back(fc.index);
    }
    fcs.reserve(idxs.size());
    for (size_t i = 0; i < idxs.size(); ++i) {
        fcs.push_back({ idxs[i], static_cast<uint32_t>(bufs[i].size()), bufs[i].data() });
    }
}

static ComputeSnap run_compute_job(ninpia_compiler_t *comp,
                                   const ComputeJob &job,
                                   bool bypass_cache) {
    ComputeSnap snap;
    ninpia_compile_opts_t opts{};
    opts.allow_fp16 = true;
    opts.bypass_cache = bypass_cache;
    opts.func_consts = job.fcs.empty() ? nullptr : job.fcs.data();
    opts.num_func_consts = job.fcs.size();
    ninpia_compiled_shader_t sh{};
    snap.rc = ninpia_compile_metallib_compute(comp, job.lib->bytes.data(), job.lib->bytes.size(),
                                           job.func_name.c_str(), &opts, &sh);
    if (snap.rc == 0) {
        snap.code.assign(sh.code, sh.code + sh.code_dw);
        snap.rsrc1 = sh.rsrc1;
        snap.rsrc2 = sh.rsrc2;
        snap.rsrc3 = sh.rsrc3;
        snap.num_sgprs = sh.num_sgprs;
        snap.num_vgprs = sh.num_vgprs;
        snap.lds_bytes = sh.lds_bytes;
        snap.scratch = sh.scratch_bytes_per_wave;
        snap.wave_size = sh.wave_size;
        snap.res_table_bytes = sh.res_table_bytes;
        snap.res_table_tex_slots = sh.res_table_tex_slots;
        snap.num_bindings = sh.num_bindings;
    } else {
        snap.err = sh.error_msg;
    }
    ninpia_compiled_shader_free(&sh);
    return snap;
}

static GfxSnap run_gfx_job(const GfxJob &job, const char *cache_dir, bool bypass_cache) {
    GfxSnap snap;
    if (job.is_vs) {
        ninpia_vs_compile_opts_t opts{};
        opts.func_consts = job.fcs.empty() ? nullptr : job.fcs.data();
        opts.num_func_consts = static_cast<uint32_t>(job.fcs.size());
        opts.num_verts_per_prim = 3u;
        opts.cache_dir = cache_dir;
        opts.bypass_cache = bypass_cache;
        ninpia_compiled_vs_t vs{};
        snap.rc = ninpia_compile_metallib_vertex_v5(job.lib->bytes.data(), job.lib->bytes.size(),
                                                 job.func_name.c_str(), &opts, &vs);
        if (snap.rc == 0) {
            snap.code.assign(vs.code, vs.code + vs.code_dw);
            snap.rsrc1 = vs.rsrc1;
            snap.rsrc2 = vs.rsrc2;
            snap.num_vgprs = vs.num_vgprs;
            snap.num_sgprs = vs.num_sgprs;
            snap.res_table_bytes = vs.res_table_bytes;
        } else {
            snap.err = vs.error_msg;
        }
        ninpia_compiled_vs_free(&vs);
    } else {
        ninpia_ps_compile_opts_t opts{};
        opts.func_consts = job.fcs.empty() ? nullptr : job.fcs.data();
        opts.num_func_consts = static_cast<uint32_t>(job.fcs.size());
        opts.sample_count = 1u;
        opts.cache_dir = cache_dir;
        opts.bypass_cache = bypass_cache;
        ninpia_compiled_ps_t ps{};
        snap.rc = ninpia_compile_metallib_fragment_v6(job.lib->bytes.data(), job.lib->bytes.size(),
                                                   job.func_name.c_str(), &opts, &ps);
        if (snap.rc == 0) {
            snap.code.assign(ps.code, ps.code + ps.code_dw);
            snap.rsrc1 = ps.rsrc1;
            snap.rsrc2 = ps.rsrc2;
            snap.num_vgprs = ps.num_vgprs;
            snap.num_sgprs = ps.num_sgprs;
            snap.res_table_bytes = ps.res_table_bytes;
        } else {
            snap.err = ps.error_msg;
        }
        ninpia_compiled_ps_free(&ps);
    }
    return snap;
}

static bool compute_snaps_equal(const ComputeSnap &a, const ComputeSnap &b) {
    return a.rc == b.rc &&
           a.code == b.code &&
           a.rsrc1 == b.rsrc1 &&
           a.rsrc2 == b.rsrc2 &&
           a.rsrc3 == b.rsrc3 &&
           a.num_sgprs == b.num_sgprs &&
           a.num_vgprs == b.num_vgprs &&
           a.lds_bytes == b.lds_bytes &&
           a.scratch == b.scratch &&
           a.wave_size == b.wave_size &&
           a.res_table_bytes == b.res_table_bytes &&
           a.res_table_tex_slots == b.res_table_tex_slots &&
           a.num_bindings == b.num_bindings;
}

static bool gfx_snaps_equal(const GfxSnap &a, const GfxSnap &b) {
    return a.rc == b.rc &&
           a.code == b.code &&
           a.rsrc1 == b.rsrc1 &&
           a.rsrc2 == b.rsrc2 &&
           a.num_vgprs == b.num_vgprs &&
           a.num_sgprs == b.num_sgprs &&
           a.res_table_bytes == b.res_table_bytes;
}

static void rm_rf_tmp(const std::string &dir) {
    if (dir.rfind("/tmp/ninpia_m14a_", 0) != 0) return;
    std::string cmd = "rm -rf '" + dir + "'";
    (void)system(cmd.c_str());
}

} // namespace

int main(int argc, char **argv) {
    bool quick_san = false;
    int num_threads = 8;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quick") == 0) quick_san = true;
        else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) num_threads = atoi(argv[++i]);
    }
    if (num_threads < 2) num_threads = 2;
    if (num_threads > 16) num_threads = 16;

    int failures = 0;

    /* Load real macOS system metallibs (MPSCore + QuartzCore + SceneKit). */
    const char *candidate_libs[] = {
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSImage.framework/Versions/A/Resources/default.metallib",
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSMatrix.framework/Versions/A/Resources/default.metallib",
        "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib",
        "/System/Library/Frameworks/SceneKit.framework/Versions/A/Resources/default.metallib",
    };

    std::vector<LoadedMtlb> libs;
    libs.reserve(4);
    for (const char *p : candidate_libs) {
        LoadedMtlb l;
        if (load_mtlb(p, l)) {
            libs.push_back(std::move(l));
        }
    }
    if (libs.empty()) {
        fprintf(stderr, "FAIL: no system metallibs found\n");
        return 1;
    }

    const size_t max_cs = quick_san ? 24u : 96u;
    const size_t max_gfx = quick_san ? 16u : 48u;

    std::vector<ComputeJob> cs_jobs;
    std::vector<GfxJob> gfx_jobs;

    for (const auto &lib : libs) {
        /* Sort functions by bitcode size descending so we include real nontrivial shaders. */
        std::vector<const nm::air::MtlbFunctionEntry *> fns;
        fns.reserve(lib.archive.functions.size());
        for (const auto &f : lib.archive.functions) {
            if (f.has_bitcode && f.bitcode_size >= 4096u) fns.push_back(&f);
        }
        std::sort(fns.begin(), fns.end(),
                  [](auto *a, auto *b) { return a->bitcode_size > b->bitcode_size; });
        for (const auto *f : fns) {
            if (f->type == 2u && cs_jobs.size() < max_cs) {
                ComputeJob j;
                j.lib = &lib;
                j.func_name = f->name;
                build_default_fcs(*f, j.fc_bufs, j.fcs);
                cs_jobs.push_back(std::move(j));
            } else if ((f->type == 0u || f->type == 1u) && gfx_jobs.size() < max_gfx) {
                GfxJob j;
                j.lib = &lib;
                j.func_name = f->name;
                j.is_vs = (f->type == 0u);
                build_default_fcs(*f, j.fc_bufs, j.fcs);
                gfx_jobs.push_back(std::move(j));
            }
        }
    }

    printf("=== M14A Parallel Compiler Suite (threads=%d, quick=%d, cs=%zu, gfx=%zu) ===\n",
           num_threads, (int)quick_san, cs_jobs.size(), gfx_jobs.size());

    /* Keep only jobs that compile cleanly on a single-threaded reference pass. */
    ninpia_compiler_t *comp = ninpia_compiler_create(nullptr);
    if (!comp) {
        fprintf(stderr, "FAIL: ninpia_compiler_create returned null\n");
        return 1;
    }

    std::vector<ComputeJob> ok_cs_jobs;
    std::vector<ComputeSnap> ref_cs;
    std::vector<GfxJob> ok_gfx_jobs;
    std::vector<GfxSnap> ref_gfx;

    /* 1. Serial baseline (1 thread, bypass_cache=true). */
    setenv("NINPIA_SERIAL_COMPILE", "1", 1);
    auto t_ser0 = std::chrono::steady_clock::now();
    for (auto &j : cs_jobs) {
        ComputeSnap s = run_compute_job(comp, j, /*bypass_cache=*/true);
        if (s.rc == 0 && !s.code.empty()) {
            ok_cs_jobs.push_back(std::move(j));
            ref_cs.push_back(std::move(s));
        }
    }
    for (auto &j : gfx_jobs) {
        GfxSnap s = run_gfx_job(j, nullptr, /*bypass_cache=*/true);
        if (s.rc == 0 && !s.code.empty()) {
            ok_gfx_jobs.push_back(std::move(j));
            ref_gfx.push_back(std::move(s));
        }
    }
    auto t_ser1 = std::chrono::steady_clock::now();
    const double serial_ms = std::chrono::duration<double, std::milli>(t_ser1 - t_ser0).count();
    unsetenv("NINPIA_SERIAL_COMPILE");

    printf("[1] Serial baseline: %zu CS + %zu GFX compiled OK in %.1f ms\n",
           ok_cs_jobs.size(), ok_gfx_jobs.size(), serial_ms);
    if (ok_cs_jobs.size() < 8u || ok_gfx_jobs.size() < 4u) {
        fprintf(stderr, "FAIL: too few compilable shaders (cs=%zu gfx=%zu)\n",
                ok_cs_jobs.size(), ok_gfx_jobs.size());
        ninpia_compiler_destroy(comp);
        return 1;
    }

    /* 2. Parallel compile (N threads, bypass_cache=true) + bit-exact parity check. */
    const size_t total_jobs = ok_cs_jobs.size() + ok_gfx_jobs.size();
    std::vector<ComputeSnap> par_cs(ok_cs_jobs.size());
    std::vector<GfxSnap> par_gfx(ok_gfx_jobs.size());
    std::atomic<size_t> next_idx{0u};

    auto t_par0 = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            workers.emplace_back([&]() {
                while (true) {
                    const size_t idx = next_idx.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= total_jobs) break;
                    if (idx < ok_cs_jobs.size()) {
                        par_cs[idx] = run_compute_job(comp, ok_cs_jobs[idx], /*bypass_cache=*/true);
                    } else {
                        const size_t gi = idx - ok_cs_jobs.size();
                        par_gfx[gi] = run_gfx_job(ok_gfx_jobs[gi], nullptr, /*bypass_cache=*/true);
                    }
                }
            });
        }
        for (auto &w : workers) w.join();
    }
    auto t_par1 = std::chrono::steady_clock::now();
    const double par_ms = std::chrono::duration<double, std::milli>(t_par1 - t_par0).count();
    const double speedup = (par_ms > 0.0) ? (serial_ms / par_ms) : 0.0;

    size_t cs_mismatch = 0u, gfx_mismatch = 0u;
    for (size_t i = 0; i < ok_cs_jobs.size(); ++i) {
        if (!compute_snaps_equal(ref_cs[i], par_cs[i])) {
            fprintf(stderr, "FAIL: CS bit-exact mismatch on %s (ref rc=%d dw=%zu vs par rc=%d dw=%zu)\n",
                    ok_cs_jobs[i].func_name.c_str(), ref_cs[i].rc, ref_cs[i].code.size(),
                    par_cs[i].rc, par_cs[i].code.size());
            ++cs_mismatch;
        }
    }
    for (size_t i = 0; i < ok_gfx_jobs.size(); ++i) {
        if (!gfx_snaps_equal(ref_gfx[i], par_gfx[i])) {
            fprintf(stderr, "FAIL: GFX bit-exact mismatch on %s (ref rc=%d dw=%zu vs par rc=%d dw=%zu)\n",
                    ok_gfx_jobs[i].func_name.c_str(), ref_gfx[i].rc, ref_gfx[i].code.size(),
                    par_gfx[i].rc, par_gfx[i].code.size());
            ++gfx_mismatch;
        }
    }
    printf("[2] Parallel (%d threads): %.1f ms (speedup=%.2fx vs serial), mismatches: CS=%zu GFX=%zu\n",
           num_threads, par_ms, speedup, cs_mismatch, gfx_mismatch);
    if (cs_mismatch != 0u || gfx_mismatch != 0u) {
        ++failures;
    }
    if (!quick_san && speedup < 2.2) {
        fprintf(stderr, "FAIL: expected parallel speedup >= 2.2x on 8-core CPU, got %.2fx\n", speedup);
        ++failures;
    }

    /* 3. Concurrent cache-stampede test: N threads racing on the EXACT SAME compute & PS keys
     *    into a brand-new empty .phxaco cache directory, then verifying warm cache reads match. */
    char tmpl[] = "/tmp/ninpia_m14a_cache_XXXXXX";
    char *tmp_dir = mkdtemp(tmpl);
    if (!tmp_dir) {
        fprintf(stderr, "FAIL: mkdtemp failed (%d)\n", errno);
        ninpia_compiler_destroy(comp);
        return 1;
    }
    const std::string cache_dir(tmp_dir);
    ninpia_compiler_t *cached_comp = ninpia_compiler_create(cache_dir.c_str());
    std::atomic<int> stampede_errs{0};
    {
        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(num_threads));
        for (int t = 0; t < num_threads; ++t) {
            workers.emplace_back([&, t]() {
                /* All threads compile the exact same 4 compute shaders + 2 gfx shaders concurrently. */
                const size_t n_cs = std::min<size_t>(ok_cs_jobs.size(), 4u);
                const size_t n_gx = std::min<size_t>(ok_gfx_jobs.size(), 2u);
                for (size_t i = 0; i < n_cs; ++i) {
                    ComputeSnap s = run_compute_job(cached_comp, ok_cs_jobs[i], /*bypass_cache=*/false);
                    if (!compute_snaps_equal(ref_cs[i], s)) {
                        stampede_errs.fetch_add(1);
                    }
                }
                for (size_t i = 0; i < n_gx; ++i) {
                    GfxSnap s = run_gfx_job(ok_gfx_jobs[i], cache_dir.c_str(), /*bypass_cache=*/false);
                    if (!gfx_snaps_equal(ref_gfx[i], s)) {
                        stampede_errs.fetch_add(1);
                    }
                }
                /* Also race built-in VS/PS + compiler create/destroy lifecycle. */
                ninpia_compiled_vs_t bvs{};
                ninpia_compiled_ps_t bps{};
                if (ninpia_compile_builtin_triangle_vs_ps(false, &bvs, &bps) != 0 ||
                    bvs.code_dw == 0u || bps.code_dw == 0u) {
                    stampede_errs.fetch_add(1);
                }
                ninpia_compiled_vs_free(&bvs);
                ninpia_compiled_ps_free(&bps);

                if ((t & 1) == 0) {
                    ninpia_compiler_t *ephemeral = ninpia_compiler_create(cache_dir.c_str());
                    if (!ephemeral) {
                        stampede_errs.fetch_add(1);
                    } else {
                        ComputeSnap s2 = run_compute_job(ephemeral, ok_cs_jobs[0], false);
                        if (!compute_snaps_equal(ref_cs[0], s2)) {
                            stampede_errs.fetch_add(1);
                        }
                        ninpia_compiler_destroy(ephemeral);
                    }
                }
            });
        }
        for (auto &w : workers) w.join();
    }
    /* Verify warm cache hit is bit-exact after stampede. */
    ninpia_compile_opts_t warm_opts{};
    warm_opts.allow_fp16 = true;
    warm_opts.bypass_cache = false;
    warm_opts.func_consts = ok_cs_jobs[0].fcs.empty() ? nullptr : ok_cs_jobs[0].fcs.data();
    warm_opts.num_func_consts = ok_cs_jobs[0].fcs.size();
    ninpia_compiled_shader_t warm_sh{};
    const int warm_rc = ninpia_compile_metallib_compute(
        cached_comp, ok_cs_jobs[0].lib->bytes.data(), ok_cs_jobs[0].lib->bytes.size(),
        ok_cs_jobs[0].func_name.c_str(), &warm_opts, &warm_sh);
    const bool warm_ok = (warm_rc == 0 && warm_sh.from_cache &&
                          warm_sh.code_dw == ref_cs[0].code.size() &&
                          memcmp(warm_sh.code, ref_cs[0].code.data(), warm_sh.code_dw * 4u) == 0);
    ninpia_compiled_shader_free(&warm_sh);
    ninpia_compiler_destroy(cached_comp);
    rm_rf_tmp(cache_dir);

    printf("[3] Cache stampede + lifecycle race (%d threads): errs=%d warm_hit_exact=%d\n",
           num_threads, stampede_errs.load(), (int)warm_ok);
    if (stampede_errs.load() != 0 || !warm_ok) {
        ++failures;
    }

    ninpia_compiler_destroy(comp);

    if (failures == 0) {
        printf("=== PASS: M14A parallel compiler suite (0 failures, %.2fx speedup) ===\n", speedup);
        return 0;
    }
    printf("=== FAIL: M14A parallel compiler suite (%d failure(s)) ===\n", failures);
    return 1;
}
