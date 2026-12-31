/*
 * test_air_aco_hw.cpp — End-to-end Milestone 2B verifier for NinpiaMetal:
 *   Part A: Offline AIR -> NIR -> ACO corpus compile + .phxaco disk cache test
 *           on Apple's CoreImage/default.metallib.
 *   Part B: Live AMD Radeon 780M (GFX11.0.3) hardware execution of real Apple
 *           .metallib compute kernel(s) via M1 ninpia_transport + gfx11_pm4.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO legacy_translator. ZERO legacy_llvm.
 */

#include "air_to_nir/mtlb_parser.hpp"
#include "ninpia_metal/gfx11_pm4.h"
#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_metal/ninpia_transport.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

uint64_t now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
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

void remove_dir_recursive(const std::string &path) {
    std::string cmd = "rm -rf '" + path + "'";
    (void)system(cmd.c_str());
}

void print_vm_diag(const char *label) {
    char buf[512] = {};
    size_t sz = sizeof(buf) - 1u;
    if (sysctlbyname("debug.ninpia_vm_diag", buf, &sz, nullptr, 0) == 0) {
        printf("[%s] debug.ninpia_vm_diag: %s\n", label, buf);
    } else {
        uint64_t v = 0;
        sz = sizeof(v);
        if (sysctlbyname("debug.ninpia_vm_diag", &v, &sz, nullptr, 0) == 0) {
            printf("[%s] debug.ninpia_vm_diag: 0x%" PRIx64 "\n", label, v);
        }
    }
}

bool is_pure_buffer_shader(const ninpia_compiled_shader_t &s) {
    if (s.num_bindings == 0u) return false;
    for (uint32_t i = 0; i < s.num_bindings; ++i) {
        const uint32_t k = s.bindings[i].kind;
        if (k == NINPIA_BIND_TEXTURE || k == NINPIA_BIND_SAMPLER || k == NINPIA_BIND_INLINE_SAMPLER) {
            return false;
        }
    }
    return true;
}

const char *bind_kind_str(uint32_t k) {
    switch (k) {
    case NINPIA_BIND_BUFFER_DEVICE:   return "device";
    case NINPIA_BIND_CONSTANT:        return "constant";
    case NINPIA_BIND_THREADGROUP:     return "threadgroup";
    case NINPIA_BIND_TEXTURE:         return "texture";
    case NINPIA_BIND_SAMPLER:         return "sampler";
    case NINPIA_BIND_INLINE_SAMPLER:  return "inline_sampler";
    case NINPIA_BIND_ARGUMENT_BUFFER: return "argbuf";
    default:                       return "unknown";
    }
}

} // namespace

int main(int argc, char **argv) {
    const char *mtlb_path =
        "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib";
    bool dump_nir = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--dump-nir") == 0) dump_nir = true;
    }

    printf("=== NinpiaMetal Milestone 2B: AIR -> NIR -> ACO Pipeline Verifier ===\n");
    std::vector<uint8_t> mtlb;
    if (!read_file_bytes(mtlb_path, mtlb)) {
        fprintf(stderr, "ERROR: failed to read %s\n", mtlb_path);
        return 1;
    }
    printf("Loaded %s (%zu bytes)\n", mtlb_path, mtlb.size());

    nm::air::MtlbArchive archive;
    std::string parse_err;
    if (!nm::air::parse_mtlb(mtlb.data(), mtlb.size(), true, archive, parse_err)) {
        fprintf(stderr, "ERROR: parse_mtlb failed: %s\n", parse_err.c_str());
        return 1;
    }

    char cache_tmpl[] = "/tmp/ninpia_aco_cache_XXXXXX";
    char *cache_dir = mkdtemp(cache_tmpl);
    if (!cache_dir) {
        fprintf(stderr, "ERROR: mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    printf("Using temp .phxaco cache dir: %s\n", cache_dir);

    ninpia_compiler_t *comp = ninpia_compiler_create(cache_dir);
    if (!comp) {
        fprintf(stderr, "ERROR: ninpia_compiler_create failed\n");
        remove_dir_recursive(cache_dir);
        return 1;
    }

    /* ---------------- Part A: Offline Corpus Compile + Cache Test ---------------- */
    printf("\n--- Part A: Offline Corpus Compile (%zu functions) ---\n",
           archive.functions.size());

    size_t attempted = 0;
    size_t compiled = 0;
    std::vector<std::string> compiled_names;
    std::vector<uint32_t> ref_code_dw;
    std::vector<uint32_t> ref_rsrc1;
    std::vector<uint32_t> ref_rsrc2;
    std::vector<std::vector<uint32_t>> ref_codes;
    std::map<std::string, size_t> err_buckets;
    bool printed_sample_disasm = false;

    const uint64_t t_cold0 = now_ns();
    for (const auto &fn : archive.functions) {
        if (!fn.has_bitcode) continue;
        ++attempted;
        fflush(stdout);

        ninpia_compile_opts_t opts{};
        opts.allow_fp16 = true;
        opts.capture_disasm = true;
        opts.capture_nir = dump_nir && (fn.name == "convert_rgb8_to_rgba8_buffer");
        opts.workgroup_size[0] = 32u;
        opts.workgroup_size[1] = 1u;
        opts.workgroup_size[2] = 1u;

        ninpia_compiled_shader_t sh{};
        const int rc = ninpia_compile_metallib_compute(comp, mtlb.data(), mtlb.size(),
                                                    fn.name.c_str(), &opts, &sh);
        if (rc == 0) {
            ++compiled;
            compiled_names.push_back(fn.name);
            ref_code_dw.push_back(sh.code_dw);
            ref_rsrc1.push_back(sh.rsrc1);
            ref_rsrc2.push_back(sh.rsrc2);
            ref_codes.emplace_back(sh.code, sh.code + sh.code_dw);

            const bool pure_buf = is_pure_buffer_shader(sh);
            printf("  [OK%s] %-40s %4u dw | sgpr=%3u vgpr=%3u lds=%u usgpr=%u tgid=%d%d%d fp16=%d bar=%d binds=%u\n",
                   pure_buf ? "/BUF" : "    ",
                   fn.name.c_str(), sh.code_dw, sh.num_sgprs, sh.num_vgprs,
                   sh.lds_bytes, sh.user_sgpr_count,
                   sh.has_tgid_x ? 1 : 0, sh.has_tgid_y ? 1 : 0, sh.has_tgid_z ? 1 : 0,
                   sh.uses_fp16 ? 1 : 0, sh.has_barrier ? 1 : 0, sh.num_bindings);

            if (pure_buf) {
                for (uint32_t bi = 0; bi < sh.num_bindings; ++bi) {
                    const auto &b = sh.bindings[bi];
                    printf("         bind[%u]: [[buffer(%u)]] kind=%s access=0x%x type_size=%u\n",
                           bi, b.metal_index, bind_kind_str(b.kind), b.access_flags, b.type_size);
                }
            }
            if (dump_nir && sh.nir_text) {
                printf("\n=== NIR for %s ===\n%s\n", fn.name.c_str(), sh.nir_text);
            }
            if (!printed_sample_disasm && sh.disasm &&
                (fn.name == "convert_rgb8_to_rgba8_buffer" || compiled == 1u)) {
                printed_sample_disasm = true;
                printf("\n=== Sample GFX11 ACO Output (%s, %u dw, rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x) ===\n",
                       fn.name.c_str(), sh.code_dw, sh.rsrc1, sh.rsrc2, sh.rsrc3);
                const size_t show = std::min<size_t>(strlen(sh.disasm), 1800u);
                fwrite(sh.disasm, 1, show, stdout);
                if (strlen(sh.disasm) > show) printf("\n... (truncated)\n");
                printf("\n");
            }
        } else {
            std::string key = sh.error_msg;
            const size_t colon = key.find(':');
            if (colon != std::string::npos) key.resize(colon);
            ++err_buckets[key];
            if (err_buckets.size() <= 12) {
                printf("  [SKIP] %-40s rc=%d: %s\n", fn.name.c_str(), rc, sh.error_msg);
            }
        }
        ninpia_compiled_shader_free(&sh);
    }
    const uint64_t t_cold1 = now_ns();
    const double cold_ms = static_cast<double>(t_cold1 - t_cold0) / 1e6;

    printf("\nCorpus Summary: %zu / %zu compiled cleanly in %.2f ms (avg %.2f ms/attempted)\n",
           compiled, attempted, cold_ms,
           attempted ? (cold_ms / static_cast<double>(attempted)) : 0.0);
    for (const auto &kv : err_buckets) {
        printf("  Skip reason: %-38s x%zu\n", kv.first.c_str(), kv.second);
    }

    if (compiled == 0) {
        fprintf(stderr, "FAIL: 0 shaders compiled!\n");
        ninpia_compiler_destroy(comp);
        remove_dir_recursive(cache_dir);
        return 2;
    }

    /* Warm cache pass: verify 100% cache hits + bit-identical machine code. */
    size_t cache_hits = 0;
    const uint64_t t_warm0 = now_ns();
    for (size_t i = 0; i < compiled_names.size(); ++i) {
        ninpia_compile_opts_t opts{};
        opts.allow_fp16 = true;
        opts.capture_disasm = true;
        opts.workgroup_size[0] = 32u;
        opts.workgroup_size[1] = 1u;
        opts.workgroup_size[2] = 1u;

        ninpia_compiled_shader_t sh{};
        const int rc = ninpia_compile_metallib_compute(comp, mtlb.data(), mtlb.size(),
                                                    compiled_names[i].c_str(), &opts, &sh);
        if (rc != 0 || !sh.from_cache || sh.code_dw != ref_code_dw[i] ||
            sh.rsrc1 != ref_rsrc1[i] || sh.rsrc2 != ref_rsrc2[i] ||
            memcmp(sh.code, ref_codes[i].data(), ref_codes[i].size() * 4u) != 0) {
            fprintf(stderr, "FAIL: cache mismatch for %s (rc=%d hit=%d dw=%u/%u)\n",
                    compiled_names[i].c_str(), rc, sh.from_cache ? 1 : 0,
                    sh.code_dw, ref_code_dw[i]);
            ninpia_compiled_shader_free(&sh);
            ninpia_compiler_destroy(comp);
            remove_dir_recursive(cache_dir);
            return 3;
        }
        ++cache_hits;
        ninpia_compiled_shader_free(&sh);
    }
    const uint64_t t_warm1 = now_ns();
    const double warm_ms = static_cast<double>(t_warm1 - t_warm0) / 1e6;
    printf("[PASS] .phxaco Disk Cache: %zu / %zu hits bit-identical in %.2f ms (avg %.3f ms/shader)\n",
           cache_hits, compiled_names.size(), warm_ms,
           compiled_names.empty() ? 0.0 : (warm_ms / static_cast<double>(compiled_names.size())));

    ninpia_compiler_destroy(comp);
    print_vm_diag("post-part-a");

    /* ---------------- Part B: Live Radeon 780M Execution ---------------- */
    printf("\n--- Part B: Live Radeon 780M Hardware Execution (Real Apple AIR) ---\n");
    ninpia_dev_t *dev = nullptr;
    int rc = ninpia_dev_open(&dev);
    if (rc != 0) {
        fprintf(stderr, "ERROR: ninpia_dev_open failed: %d (%s)\n", rc, strerror(rc));
        remove_dir_recursive(cache_dir);
        return 4;
    }

    auto submit_and_wait = [&](ninpia_bo_t *ib_bo, pm4_cmdbuf_t *cb, uint64_t *out_us) -> int {
        while ((cb->len_dw & 7u) != 0u) {
            int prc = pm4_emit_nop(cb, 0u);
            if (prc != 0) return -prc;
        }
        ninpia_ib_t ib{};
        ib.va_start = ib_bo->gpu_va;
        ib.ib_bytes = pm4_bytes(cb);
        ib.flags = 0u;
        uint64_t seq = 0, retired = 0;
        const uint64_t t0 = now_ns();
        int s_rc = ninpia_submit_ibs(dev, NINPIA_AMDGPU_HW_IP_GFX, &ib, 1u, &seq);
        if (s_rc != 0) return s_rc;
        s_rc = ninpia_wait_seq(dev, seq, NINPIAN_WAIT_CAP_NS, &retired);
        const uint64_t t1 = now_ns();
        if (out_us) *out_us = (t1 - t0) / 1000ull;
        return s_rc;
    };

    auto dispatch_compiled = [&](const ninpia_compiled_shader_t &sh,
                                 const uint64_t buf_vas[32],
                                 const uint64_t buf_sizes[32],
                                 uint32_t wg_x, uint32_t wg_y, uint32_t wg_z,
                                 uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                                 uint64_t *out_us) -> int {
        ninpia_bo_t *ib_bo = nullptr;
        ninpia_bo_t *sh_bo = nullptr;
        ninpia_bo_t *tbl_bo = nullptr;
        int d_rc = 0;
        const uint64_t sh_alloc = (static_cast<uint64_t>(sh.code_dw) * 4u + 4095u) & ~4095ull;

        d_rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                            NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                            NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &ib_bo);
        if (d_rc != 0) goto out_disp;
        d_rc = ninpia_bo_alloc(dev, sh_alloc, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                            NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                            NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &sh_bo);
        if (d_rc != 0) goto out_disp;
        d_rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                            NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                            NINPIA_BO_CPU_MAP, 0u, &tbl_bo);
        if (d_rc != 0) goto out_disp;

        memcpy(sh_bo->cpu_ptr, sh.code, static_cast<size_t>(sh.code_dw) * 4u);
        {
            uint64_t *tbl = static_cast<uint64_t *>(tbl_bo->cpu_ptr);
            memset(tbl, 0, 4096u);
            for (uint32_t i = 0; i < 32u; ++i) {
                tbl[i]      = buf_vas[i] ? ninpia_va_canonical(buf_vas[i]) : 0ull;
                tbl[32 + i] = buf_sizes[i];
            }
        }

        {
            const uint64_t tbl_va = ninpia_va_canonical(tbl_bo->gpu_va);
            gfx11_compute_state_t st{};
            st.pgm_va = sh_bo->gpu_va;
            st.pgm_rsrc1 = sh.rsrc1;
            st.pgm_rsrc2 = sh.rsrc2;
            st.pgm_rsrc3 = sh.rsrc3;
            st.num_thread_x = wg_x;
            st.num_thread_y = wg_y;
            st.num_thread_z = wg_z;
            st.resource_limits = 0u;
            st.emit_static_mgmt = true;
            st.cu_en_se0 = 0xFFFFFFFFu;
            st.user_data[0] = static_cast<uint32_t>(tbl_va & 0xFFFFFFFFu);
            st.user_data[1] = static_cast<uint32_t>(tbl_va >> 32);
            st.num_user_data = 2u;
            if (sh.user_sgpr_count >= 5u) {
                st.user_data[2] = dim_x;
                st.user_data[3] = dim_y;
                st.user_data[4] = dim_z;
                st.num_user_data = 5u;
            }

            pm4_cmdbuf_t cb{};
            pm4_init(&cb, static_cast<uint32_t *>(ib_bo->cpu_ptr),
                     static_cast<uint32_t>(ib_bo->size / 4u));
            d_rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            if (d_rc == 0) d_rc = pm4_emit_compute_state(&cb, &st);
            if (d_rc == 0) {
                d_rc = pm4_emit_dispatch_direct(&cb, dim_x, dim_y, dim_z,
                                                GFX11_TEST_KERNEL_DISPATCH_INITIATOR);
            }
            if (d_rc == 0) {
                d_rc = pm4_emit_cs_partial_flush(&cb);
            }
            if (d_rc == 0) {
                d_rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
            }
            if (d_rc != 0) goto out_disp;
            d_rc = submit_and_wait(ib_bo, &cb, out_us);
        }

    out_disp:
        ninpia_bo_free(dev, tbl_bo);
        ninpia_bo_free(dev, sh_bo);
        ninpia_bo_free(dev, ib_bo);
        return d_rc;
    };

    ninpia_compiler_t *hw_comp = ninpia_compiler_create(cache_dir);
    bool hw_ok = (hw_comp != nullptr);

    /* HW Kernel 1: CoreImage convert_rgb8_to_rgba8_buffer (2D multi-WG, partial row) */
    if (hw_ok) {
        ninpia_compile_opts_t opts{};
        opts.allow_fp16 = true;
        opts.workgroup_size[0] = 32u;
        opts.workgroup_size[1] = 1u;
        opts.workgroup_size[2] = 1u;
        ninpia_compiled_shader_t sh{};
        rc = ninpia_compile_metallib_compute(hw_comp, mtlb.data(), mtlb.size(),
                                          "convert_rgb8_to_rgba8_buffer", &opts, &sh);
        if (rc != 0) {
            fprintf(stderr, "FAIL: compile convert_rgb8_to_rgba8_buffer: %s\n", sh.error_msg);
            hw_ok = false;
        } else {
            /* Test width = 244 px (61 threads active out of 64 per row -> tests bounds branch!), 4 rows */
            const uint32_t width = 244u;
            const uint32_t height = 4u;
            const uint32_t src_stride = 784u; /* padded > 244*3 = 732 */
            const uint32_t dst_stride = 1056u; /* padded > 244*4 = 976 */
            ninpia_bo_t *params_bo = nullptr, *src_bo = nullptr, *dst_bo = nullptr;
            const int a1 = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                        NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, NINPIA_BO_CPU_MAP, 0u, &params_bo);
            const int a2 = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                        NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, NINPIA_BO_CPU_MAP, 0u, &src_bo);
            const int a3 = ninpia_bo_alloc(dev, 8192u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                        NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, NINPIA_BO_CPU_MAP, 0u, &dst_bo);
            if (a1 || a2 || a3) {
                fprintf(stderr, "FAIL: BO alloc failed for kernel 1\n");
                hw_ok = false;
            } else {
                uint32_t *params = static_cast<uint32_t *>(params_bo->cpu_ptr);
                params[0] = width;
                params[1] = src_stride;
                params[2] = dst_stride;

                uint8_t *src = static_cast<uint8_t *>(src_bo->cpu_ptr);
                uint32_t x = 0x13579BDFu;
                for (size_t i = 0; i < 4096u; ++i) {
                    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
                    src[i] = static_cast<uint8_t>(x & 0xFFu);
                }
                memset(dst_bo->cpu_ptr, 0xA5, 8192u);

                uint64_t vas[32] = {};
                uint64_t sizes[32] = {};
                vas[0] = params_bo->gpu_va; sizes[0] = 12u;
                vas[1] = src_bo->gpu_va;    sizes[1] = 4096u;
                vas[2] = dst_bo->gpu_va;    sizes[2] = 8192u;

                uint64_t us = 0;
                const int d_rc = dispatch_compiled(sh, vas, sizes, 32u, 1u, 1u, 2u, height, 1u, &us);
                if (d_rc != 0) {
                    fprintf(stderr, "FAIL: dispatch convert_rgb8_to_rgba8_buffer: rc=%d (%s)\n",
                            d_rc, strerror(d_rc));
                    hw_ok = false;
                } else {
                    const uint8_t *dst = static_cast<const uint8_t *>(dst_bo->cpu_ptr);
                    size_t mismatches = 0;
                    for (uint32_t row = 0; row < height; ++row) {
                        for (uint32_t px = 0; px < width; ++px) {
                            const uint8_t r = src[row * src_stride + px * 3u + 0u];
                            const uint8_t g = src[row * src_stride + px * 3u + 1u];
                            const uint8_t b = src[row * src_stride + px * 3u + 2u];
                            const uint8_t *o = dst + row * dst_stride + px * 4u;
                            if (o[0] != r || o[1] != g || o[2] != b || o[3] != 0xFFu) {
                                if (mismatches < 4) {
                                    fprintf(stderr, "  mismatch (%u,%u): got %02x %02x %02x %02x, exp %02x %02x %02x ff\n",
                                            px, row, o[0], o[1], o[2], o[3], r, g, b);
                                }
                                ++mismatches;
                            }
                        }
                        /* Verify sentinel untouched past width (OOB guard in shader worked!). */
                        if (dst[row * dst_stride + width * 4u] != 0xA5u) {
                            fprintf(stderr, "  OOB write detected at row %u px %u!\n", row, width);
                            ++mismatches;
                        }
                    }
                    if (mismatches == 0) {
                        printf("[PASS] HW Kernel 1: CoreImage convert_rgb8_to_rgba8_buffer "
                               "(%ux%u=976 px, cache=%s, %" PRIu64 " us, 0 mismatches, OOB clean)\n",
                               width, height, sh.from_cache ? "HIT" : "MISS", us);
                    } else {
                        fprintf(stderr, "FAIL: convert_rgb8_to_rgba8_buffer had %zu mismatches\n", mismatches);
                        hw_ok = false;
                    }
                }
            }
            ninpia_bo_free(dev, dst_bo);
            ninpia_bo_free(dev, src_bo);
            ninpia_bo_free(dev, params_bo);
        }
        ninpia_compiled_shader_free(&sh);
    }

    /* HW Kernel 2: CoreImage fpr_slm_shiftmap_calcminmax0 (writes INT32_MAX, INT32_MIN) */
    if (hw_ok) {
        ninpia_compile_opts_t opts{};
        opts.allow_fp16 = true;
        opts.workgroup_size[0] = 32u; opts.workgroup_size[1] = 1u; opts.workgroup_size[2] = 1u;
        ninpia_compiled_shader_t sh{};
        rc = ninpia_compile_metallib_compute(hw_comp, mtlb.data(), mtlb.size(),
                                          "fpr_slm_shiftmap_calcminmax0", &opts, &sh);
        if (rc != 0) {
            fprintf(stderr, "FAIL: compile fpr_slm_shiftmap_calcminmax0: %s\n", sh.error_msg);
            hw_ok = false;
        } else {
            ninpia_bo_t *out_bo = nullptr;
            if (ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                             NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, NINPIA_BO_CPU_MAP, 0u, &out_bo) != 0) {
                hw_ok = false;
            } else {
                memset(out_bo->cpu_ptr, 0, 4096u);
                uint64_t vas[32] = {}; uint64_t sizes[32] = {};
                vas[0] = out_bo->gpu_va; sizes[0] = 8u;
                uint64_t us = 0;
                const int d_rc = dispatch_compiled(sh, vas, sizes, 32u, 1u, 1u, 1u, 1u, 1u, &us);
                const uint32_t *o = static_cast<const uint32_t *>(out_bo->cpu_ptr);
                if (d_rc == 0 && o[0] == 0x7FFFFFFFu && o[1] == 0x80000000u) {
                    printf("[PASS] HW Kernel 2: CoreImage fpr_slm_shiftmap_calcminmax0 "
                           "(0x%08x 0x%08x exact, cache=%s, %" PRIu64 " us)\n",
                           o[0], o[1], sh.from_cache ? "HIT" : "MISS", us);
                } else {
                    fprintf(stderr, "FAIL: calcminmax0 rc=%d got 0x%08x 0x%08x\n", d_rc, o[0], o[1]);
                    hw_ok = false;
                }
            }
            ninpia_bo_free(dev, out_bo);
        }
        ninpia_compiled_shader_free(&sh);
    }

    /* HW Kernel 3: CoreImage fpr_slm_shiftmap_calcminmax2 (i2f32, fmul, fsub, v_rcp_f32) */
    if (hw_ok) {
        ninpia_compile_opts_t opts{};
        opts.allow_fp16 = true;
        opts.workgroup_size[0] = 32u; opts.workgroup_size[1] = 1u; opts.workgroup_size[2] = 1u;
        ninpia_compiled_shader_t sh{};
        rc = ninpia_compile_metallib_compute(hw_comp, mtlb.data(), mtlb.size(),
                                          "fpr_slm_shiftmap_calcminmax2", &opts, &sh);
        if (rc != 0) {
            fprintf(stderr, "FAIL: compile fpr_slm_shiftmap_calcminmax2: %s\n", sh.error_msg);
            hw_ok = false;
        } else {
            ninpia_bo_t *in_bo = nullptr, *out_bo = nullptr;
            if (ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                             NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, NINPIA_BO_CPU_MAP, 0u, &in_bo) != 0 ||
                ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                             NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED, NINPIA_BO_CPU_MAP, 0u, &out_bo) != 0) {
                hw_ok = false;
            } else {
                int32_t *in = static_cast<int32_t *>(in_bo->cpu_ptr);
                in[0] = 1024;
                in[1] = 66560;
                memset(out_bo->cpu_ptr, 0, 4096u);
                uint64_t vas[32] = {}; uint64_t sizes[32] = {};
                vas[0] = in_bo->gpu_va;  sizes[0] = 8u;
                vas[1] = out_bo->gpu_va; sizes[1] = 16u;
                uint64_t us = 0;
                const int d_rc = dispatch_compiled(sh, vas, sizes, 32u, 1u, 1u, 1u, 1u, 1u, &us);
                const float *o = static_cast<const float *>(out_bo->cpu_ptr);
                const float scale = 1.0f / 65536.0f;
                const float exp_min = static_cast<float>(in[0]) * scale;
                const float exp_max = static_cast<float>(in[1]) * scale;
                const float exp_diff = exp_max - exp_min;
                const float exp_inv = 1.0f / exp_diff;
                if (d_rc == 0 && o[0] == exp_min && o[1] == exp_max && o[2] == exp_diff && o[3] == exp_inv) {
                    printf("[PASS] HW Kernel 3: CoreImage fpr_slm_shiftmap_calcminmax2 "
                           "(min=%.6f max=%.6f diff=%.6f inv=%.6f BIT-EXACT, cache=%s, %" PRIu64 " us)\n",
                           o[0], o[1], o[2], o[3], sh.from_cache ? "HIT" : "MISS", us);
                } else {
                    fprintf(stderr, "FAIL: calcminmax2 rc=%d got %.8f %.8f %.8f %.8f exp %.8f %.8f %.8f %.8f\n",
                            d_rc, o[0], o[1], o[2], o[3], exp_min, exp_max, exp_diff, exp_inv);
                    hw_ok = false;
                }
            }
            ninpia_bo_free(dev, out_bo);
            ninpia_bo_free(dev, in_bo);
        }
        ninpia_compiled_shader_free(&sh);
    }

    ninpia_compiler_destroy(hw_comp);
    ninpia_dev_close(dev);
    remove_dir_recursive(cache_dir);
    print_vm_diag("post-part-b");
    if (!hw_ok) return 5;
    printf("\nALL PART A + PART B TESTS PASSED ON LIVE RADEON 780M (ZERO VULKAN / ZERO NinpiaMTL / ZERO LLVM)\n");
    return 0;
}
