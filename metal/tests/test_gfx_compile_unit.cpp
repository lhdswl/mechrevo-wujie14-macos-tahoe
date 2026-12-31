/*
 * test_gfx_compile_unit.cpp — Unit + real-world metallib sweep test for
 *                             ninpia_aco_gfx.cpp (GFX11 NGG VS + PS via Mesa ACO).
 */

#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_metal/ninpia_gfx_compiler.h"

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"
#include "air_to_nir_internal.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

static void print_disasm_sample(const char *label, const char *disasm, size_t max_lines) {
    if (!disasm || disasm[0] == '\0') {
        printf("  [%s disasm: <empty>]\n", label);
        return;
    }
    printf("  --- %s disasm (first %zu lines) ---\n", label, max_lines);
    const char *p = disasm;
    size_t lines = 0u;
    while (*p && lines < max_lines) {
        const char *nl = strchr(p, '\n');
        if (nl) {
            printf("    %.*s\n", static_cast<int>(nl - p), p);
            p = nl + 1;
        } else {
            printf("    %s\n", p);
            break;
        }
        ++lines;
    }
    if (*p) printf("    ...\n");
}

static void print_vs(const char *name, const ninpia_compiled_vs_t *vs) {
    printf("[VS] %s: code_dw=%u sgprs=%u vgprs=%u lds=%u usgpr=%u pos_exp=%u param_exp=%u\n",
           name, vs->code_dw, vs->num_sgprs, vs->num_vgprs, vs->lds_bytes,
           vs->user_sgpr_count, vs->num_pos_exports, vs->num_param_exports);
    printf("     rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x rsrc4=0x%08x\n",
           vs->rsrc1, vs->rsrc2, vs->rsrc3, vs->rsrc4);
    printf("     spi_vs_out_config=0x%08x pa_cl_vs_out_cntl=0x%08x spi_shader_pos_format=0x%08x\n",
           vs->spi_vs_out_config, vs->pa_cl_vs_out_cntl, vs->spi_shader_pos_format);
    printf("     vgt_gs_max_vert_out=%u ge_max_output_per_subgroup=0x%08x ge_ngg_subgrp_cntl=0x%08x\n",
           vs->vgt_gs_max_vert_out, vs->ge_max_output_per_subgroup, vs->ge_ngg_subgrp_cntl);
    printf("     param_slots:");
    for (uint32_t i = 0; i < vs->num_param_exports; ++i) {
        printf(" [%u]=%u", i, vs->param_slots[i]);
    }
    printf("\n");
    print_disasm_sample(name, vs->disasm, 28u);
}

static void print_ps(const char *name, const ninpia_compiled_ps_t *ps) {
    printf("[PS] %s: code_dw=%u sgprs=%u vgprs=%u usgpr=%u inputs=%u writes_c0=%d uses_tex=%d\n",
           name, ps->code_dw, ps->num_sgprs, ps->num_vgprs, ps->user_sgpr_count,
           ps->num_ps_inputs, ps->writes_color0 ? 1 : 0, ps->uses_textures ? 1 : 0);
    printf("     rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x\n",
           ps->rsrc1, ps->rsrc2, ps->rsrc3);
    printf("     spi_ps_input_ena=0x%08x spi_ps_input_addr=0x%08x spi_ps_in_control=0x%08x\n",
           ps->spi_ps_input_ena, ps->spi_ps_input_addr, ps->spi_ps_in_control);
    printf("     spi_shader_col_format=0x%08x cb_shader_mask=0x%08x db_shader_control=0x%08x\n",
           ps->spi_shader_col_format, ps->cb_shader_mask, ps->db_shader_control);
    printf("     spi_ps_input_cntl:");
    for (uint32_t i = 0; i < ps->num_ps_inputs; ++i) {
        printf(" [%u]=0x%08x", i, ps->spi_ps_input_cntl[i]);
    }
    printf("\n");
    print_disasm_sample(name, ps->disasm, 28u);
}

static bool has_any_substr(const char *hay, const char *const *needles, size_t n) {
    if (!hay) return false;
    for (size_t i = 0; i < n; ++i) {
        if (strstr(hay, needles[i]) != nullptr) return true;
    }
    return false;
}

static bool load_file(const char *path, std::vector<uint8_t> &out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        fclose(f);
        return false;
    }
    rewind(f);
    out.resize(static_cast<size_t>(sz));
    size_t got = fread(out.data(), 1u, out.size(), f);
    fclose(f);
    return got == out.size();
}

static std::string bucket_error(const char *msg) {
    std::string s = msg ? msg : "unknown";
    auto colon = s.find(':');
    if (colon != std::string::npos && colon + 1u < s.size()) {
        std::string tail = s.substr(colon + 1u);
        while (!tail.empty() && tail.front() == ' ') tail.erase(tail.begin());
        if (tail.size() > 64u) tail.resize(64u);
        return tail;
    }
    if (s.size() > 64u) s.resize(64u);
    return s;
}

int main() {
    int failures = 0;

    /* 0. Defensive argument checks. */
    {
        ninpia_compiled_vs_t vs{};
        ninpia_compiled_ps_t ps{};
        if (ninpia_compile_builtin_triangle_vs_ps(false, nullptr, &ps) != EINVAL) ++failures;
        if (ninpia_compile_builtin_triangle_vs_ps(false, &vs, nullptr) != EINVAL) ++failures;
        if (ninpia_compile_metallib_vertex(nullptr, 0, "foo", false, &vs) != EINVAL) ++failures;
        if (ninpia_compile_metallib_fragment(nullptr, 0, "foo", nullptr, 0, false, &ps) != EINVAL) ++failures;
        ninpia_compiled_vs_free(nullptr);
        ninpia_compiled_ps_free(nullptr);
        printf("=== Test 0: defensive API checks: %s ===\n", failures == 0 ? "PASS" : "FAIL");
    }

    /* 1. Built-in RGB gradient triangle VS(NGG) + PS. */
    printf("\n=== Test 1: Built-in RGB gradient triangle VS(NGG) + PS ===\n");
    {
        ninpia_compiled_vs_t vs{};
        ninpia_compiled_ps_t ps{};
        int rc = ninpia_compile_builtin_triangle_vs_ps(true, &vs, &ps);
        if (rc != 0) {
            printf("FAIL: rc=%d vs_err='%s' ps_err='%s'\n", rc, vs.error_msg, ps.error_msg);
            ++failures;
        } else {
            print_vs("triangle_vs", &vs);
            print_ps("triangle_ps", &ps);
            if (!vs.code || vs.code_dw == 0u || vs.num_param_exports != 1u ||
                vs.num_pos_exports != 1u || vs.user_sgpr_count != 12u ||
                vs.res_table_bytes != 64u ||
                !ps.code || ps.code_dw == 0u || !ps.writes_color0 || ps.uses_textures ||
                ps.num_ps_inputs != 1u || (ps.spi_ps_input_cntl[0] & 0x3Fu) != 0u ||
                ps.cb_shader_mask != 0xFu) {
                printf("FAIL: unexpected triangle metadata (usgpr=%u rtbl=%u)!\n",
                       vs.user_sgpr_count, vs.res_table_bytes);
                ++failures;
            } else if (ps.disasm && strstr(ps.disasm, "discard_early_exit") != nullptr) {
                printf("FAIL: triangle_ps unexpectedly contains discard_early_exit (alpha_func bug)!\n");
                ++failures;
            } else {
                printf("PASS: triangle VS(NGG) + PS verified\n");
            }
        }
        ninpia_compiled_vs_free(&vs);
        ninpia_compiled_ps_free(&ps);
    }

    /* 2. Built-in textured quad VS(NGG) + PS. */
    printf("\n=== Test 2: Built-in textured quad VS(NGG) + PS ===\n");
    {
        ninpia_compiled_vs_t vs{};
        ninpia_compiled_ps_t ps{};
        int rc = ninpia_compile_builtin_textured_quad_vs_ps(true, &vs, &ps);
        if (rc != 0) {
            printf("FAIL: rc=%d vs_err='%s' ps_err='%s'\n", rc, vs.error_msg, ps.error_msg);
            ++failures;
        } else {
            print_vs("textured_quad_vs", &vs);
            print_ps("textured_quad_ps", &ps);
            const char *srd8[] = {"s_load_dwordx8", "s_load_b256"};
            const char *srd4[] = {"s_load_dwordx4", "s_load_b128"};
            const char *samp[] = {"image_sample"};
            bool has_srd8 = has_any_substr(ps.disasm, srd8, 2);
            bool has_srd8_split = ps.disasm &&
                                  strstr(ps.disasm, "0x200") != nullptr &&
                                  strstr(ps.disasm, "0x210") != nullptr;
            bool has_srd4 = has_any_substr(ps.disasm, srd4, 2) &&
                            ps.disasm && strstr(ps.disasm, "0x1200") != nullptr;
            bool has_samp = has_any_substr(ps.disasm, samp, 1);
            printf("  checks: uses_tex=%d has_srd8=%d has_srd8_split(0x200+0x210)=%d has_srd4(0x1200)=%d has_image_sample=%d\n",
                   ps.uses_textures ? 1 : 0, has_srd8 ? 1 : 0,
                   has_srd8_split ? 1 : 0, has_srd4 ? 1 : 0, has_samp ? 1 : 0);
            if (!vs.code || vs.code_dw == 0u || vs.num_param_exports != 1u ||
                !ps.code || ps.code_dw == 0u || !ps.writes_color0 || !ps.uses_textures ||
                !(has_srd8 || has_srd8_split) || !has_srd4 || !has_samp) {
                printf("FAIL: textured quad missing expected SRD/sample instructions!\n");
                ++failures;
            } else {
                printf("PASS: textured quad VS(NGG) + PS verified\n");
            }
        }
        ninpia_compiled_vs_free(&vs);
        ninpia_compiled_ps_free(&ps);
    }

    /* 3. Offline compile sweep against real macOS Tahoe SkyLightShaders.air64.metallib. */
    printf("\n=== Test 3: SkyLightShaders.air64.metallib offline compile sweep ===\n");
    const char *sl_path =
        "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib";
    std::vector<uint8_t> mtlb;
    if (!load_file(sl_path, mtlb)) {
        printf("SKIP/FAIL: could not read %s\n", sl_path);
        ++failures;
    } else {
        nm::air::MtlbArchive archive;
        std::string parse_err;
        if (!nm::air::parse_mtlb(mtlb.data(), mtlb.size(), false, archive, parse_err)) {
            printf("FAIL: parse_mtlb failed: %s\n", parse_err.c_str());
            ++failures;
        } else {
            uint32_t vs_attempted = 0u, vs_compiled = 0u;
            uint32_t fs_attempted = 0u, fs_compiled = 0u, fs_fb_fetch = 0u;
            uint32_t cs_count = 0u, other_count = 0u;
            std::map<std::string, uint32_t> vs_errs;
            std::map<std::string, uint32_t> fs_errs;

            /* Default bool=false function constants for indices 0..63 so
             * specialized SkyLight shaders compile cleanly. */
            const uint8_t fc_false = 0u;
            ninpia_func_const_t default_fcs[64];
            for (uint32_t i = 0u; i < 64u; ++i) {
                default_fcs[i].index = i;
                default_fcs[i].size = 1u;
                default_fcs[i].data = &fc_false;
            }

            for (const auto &fn : archive.functions) {
                if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
                nm::air::AirModule mod;
                std::string err;
                if (!nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, err)) continue;
                if (!nm::air::parse_air_metadata(mod, err)) continue;

                bool is_vs = false, is_fs = false, is_cs = false;
                std::vector<uint32_t> vs_locs;
                for (const auto &ep : mod.entries) {
                    const std::string ep_base = nm::air::extract_itanium_base_name(ep.func_name);
                    const std::string fn_base = nm::air::extract_itanium_base_name(fn.name);
                    if (ep.func_name == fn.name ||
                        (!ep_base.empty() && ep_base == fn_base)) {
                        if (ep.stage == nm::air::AirStage::Vertex) {
                            is_vs = true;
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
                            is_fs = true;
                        } else if (ep.stage == nm::air::AirStage::Compute) {
                            is_cs = true;
                        }
                    }
                }
                if (is_vs) {
                    ++vs_attempted;
                    ninpia_vertex_input_desc_t vdesc{};
                    const ninpia_vertex_input_desc_t *vdesc_ptr = nullptr;
                    if (!vs_locs.empty()) {
                        uint32_t off = 0u;
                        for (size_t i = 0; i < vs_locs.size() && i < NINPIA_GFX_MAX_VERTEX_ATTRS; ++i) {
                            vdesc.attrs[i].location = vs_locs[i];
                            vdesc.attrs[i].buffer_index = 0u;
                            vdesc.attrs[i].offset = off;
                            vdesc.attrs[i].step_rate = 1u;
                            vdesc.attrs[i].format = (i == 0u) ? NINPIA_VTX_FMT_FLOAT2 : NINPIA_VTX_FMT_FLOAT4;
                            vdesc.attrs[i].step_func = NINPIA_VTX_STEP_PER_VERTEX;
                            off += (i == 0u) ? 8u : 16u;
                        }
                        vdesc.num_attrs = static_cast<uint32_t>(
                            std::min<size_t>(vs_locs.size(), NINPIA_GFX_MAX_VERTEX_ATTRS));
                        for (uint32_t i = 0; i < vdesc.num_attrs; ++i) vdesc.attrs[i].stride = off;
                        vdesc_ptr = &vdesc;
                    }
                    ninpia_compiled_vs_t vs{};
                    int rc = ninpia_compile_metallib_vertex_v2(mtlb.data(), mtlb.size(),
                                                            fn.name.c_str(), vdesc_ptr,
                                                            default_fcs, 64u, false, &vs);
                    if (rc == 0) {
                        ++vs_compiled;
                    } else {
                        ++vs_errs[bucket_error(vs.error_msg)];
                    }
                    ninpia_compiled_vs_free(&vs);
                } else if (is_fs) {
                    ++fs_attempted;
                    ninpia_compiled_ps_t ps{};
                    int rc = ninpia_compile_metallib_fragment_v2(mtlb.data(), mtlb.size(),
                                                              fn.name.c_str(), nullptr, 0u,
                                                              default_fcs, 64u, false, &ps);
                    if (rc == 0) {
                        ++fs_compiled;
                        if (ps.uses_fb_fetch) ++fs_fb_fetch;
                    } else {
                        ++fs_errs[bucket_error(ps.error_msg)];
                    }
                    ninpia_compiled_ps_free(&ps);
                } else if (is_cs) {
                    ++cs_count;
                } else {
                    ++other_count;
                }
            }

            printf("  SkyLight archive functions: %zu (CS=%u, other=%u)\n",
                   archive.functions.size(), cs_count, other_count);
            printf("  VS compiled / attempted: %u / %u\n", vs_compiled, vs_attempted);
            for (const auto &kv : vs_errs) {
                printf("    VS fail [%u]: %s\n", kv.second, kv.first.c_str());
            }
            printf("  FS compiled / attempted: %u / %u (fb_fetch=%u)\n",
                   fs_compiled, fs_attempted, fs_fb_fetch);
            for (const auto &kv : fs_errs) {
                printf("    FS fail [%u]: %s\n", kv.second, kv.first.c_str());
            }
            if (vs_compiled != vs_attempted || fs_compiled != fs_attempted || fs_fb_fetch < 3u) {
                printf("FAIL: expected 100%% SkyLight VS/FS compile and >=3 fb_fetch PS!\n");
                ++failures;
            } else {
                printf("PASS: SkyLight %u/%u VS + %u/%u FS (%u fb_fetch) compiled!\n",
                       vs_compiled, vs_attempted, fs_compiled, fs_attempted, fs_fb_fetch);
            }
        }
    }

    /* 3b. Built-in Null PS (depth/stencil-only pipeline). */
    printf("\n=== Test 3b: Built-in Null PS (depth/stencil-only) ===\n");
    {
        ninpia_compiled_ps_t nps{};
        int rc = ninpia_compile_builtin_null_ps(true, &nps);
        if (rc != 0 || !nps.code || nps.code_dw == 0u || nps.writes_color0 ||
            nps.cb_shader_mask != 0u || nps.spi_shader_col_format != 0u) {
            printf("FAIL: null PS rc=%d code_dw=%u writes_c0=%d mask=0x%x col_fmt=0x%x err='%s'\n",
                   rc, nps.code_dw, nps.writes_color0 ? 1 : 0, nps.cb_shader_mask,
                   nps.spi_shader_col_format, nps.error_msg);
            ++failures;
        } else {
            printf("PASS: null PS code_dw=%u writes_c0=0 cb_shader_mask=0\n", nps.code_dw);
        }
        ninpia_compiled_ps_free(&nps);
    }

    /* 4. Compute texture & image lowering against CoreImage metallibs. */
    printf("\n=== Test 4: Compute texture/image lowering (CoreImage metallibs) ===\n");
    {
        const char *ci_paths[] = {
            "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib",
            "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_filters.metallib",
        };
        char cache_tmpl[] = "/tmp/ninpia_5a2_cache_XXXXXX";
        char *cache_dir = mkdtemp(cache_tmpl);
        ninpia_compiler_t *comp = ninpia_compiler_create(cache_dir);
        if (!comp) {
            printf("FAIL: ninpia_compiler_create failed\n");
            ++failures;
        } else {
            uint32_t cs_tex_ok = 0u;
            uint32_t cs_img_ok = 0u;
            uint32_t cs_both_ok = 0u;
            uint32_t cs_buf_ok = 0u;
            uint32_t cs_rejected = 0u;
            bool printed_tex = false;
            bool printed_img = false;
            std::string cache_check_mtlb_path;
            std::string cache_check_fn;
            bool cache_check_tex = false;
            bool cache_check_img = false;
            std::map<std::string, uint32_t> cs_errs;

            ninpia_compile_opts_t opts{};
            opts.allow_fp16 = true;
            opts.capture_disasm = true;

            for (const char *path : ci_paths) {
                std::vector<uint8_t> ci_mtlb;
                if (!load_file(path, ci_mtlb)) {
                    printf("  SKIP missing %s\n", path);
                    continue;
                }
                nm::air::MtlbArchive arch;
                std::string perr;
                if (!nm::air::parse_mtlb(ci_mtlb.data(), ci_mtlb.size(), false, arch, perr)) {
                    printf("  SKIP unparseable %s: %s\n", path, perr.c_str());
                    continue;
                }
                for (const auto &fn : arch.functions) {
                    if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
                    /* Cap sweep once we have plenty of coverage to keep unit tests fast. */
                    if (cs_tex_ok >= 10u && cs_img_ok >= 10u && cs_both_ok >= 5u && cs_rejected >= 5u) {
                        break;
                    }
                    nm::air::AirModule mod;
                    std::string err;
                    if (!nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, err)) continue;
                    if (!nm::air::parse_air_metadata(mod, err)) continue;
                    bool is_cs = false;
                    for (const auto &ep : mod.entries) {
                        if (ep.stage == nm::air::AirStage::Compute) {
                            is_cs = true;
                            break;
                        }
                    }
                    if (!is_cs) continue;

                    ninpia_compiled_shader_t sh{};
                    int rc = ninpia_compile_metallib_compute(comp, ci_mtlb.data(), ci_mtlb.size(),
                                                          fn.name.c_str(), &opts, &sh);
                    if (rc == 0) {
                        if (!sh.code || sh.code_dw == 0u) {
                            printf("FAIL: compute shader %s returned rc=0 with empty code!\n",
                                   fn.name.c_str());
                            ++failures;
                        } else if (sh.uses_textures && sh.uses_images) {
                            ++cs_both_ok;
                            ++cs_tex_ok;
                            ++cs_img_ok;
                            if (cache_check_fn.empty()) {
                                cache_check_mtlb_path = path;
                                cache_check_fn = fn.name;
                                cache_check_tex = sh.uses_textures;
                                cache_check_img = sh.uses_images;
                            }
                        } else if (sh.uses_textures) {
                            ++cs_tex_ok;
                            if (cache_check_fn.empty()) {
                                cache_check_mtlb_path = path;
                                cache_check_fn = fn.name;
                                cache_check_tex = sh.uses_textures;
                                cache_check_img = sh.uses_images;
                            }
                        } else if (sh.uses_images) {
                            ++cs_img_ok;
                        } else {
                            ++cs_buf_ok;
                        }
                        if (sh.uses_textures && !printed_tex) {
                            printed_tex = true;
                            printf("  [CS tex sample] %s: code_dw=%u sgpr=%u vgpr=%u tex=%d img=%d\n",
                                   fn.name.c_str(), sh.code_dw, sh.num_sgprs, sh.num_vgprs,
                                   sh.uses_textures ? 1 : 0, sh.uses_images ? 1 : 0);
                            print_disasm_sample("cs_tex", sh.disasm, 24u);
                        }
                        if (sh.uses_images && !printed_img) {
                            printed_img = true;
                            printf("  [CS img sample] %s: code_dw=%u sgpr=%u vgpr=%u tex=%d img=%d\n",
                                   fn.name.c_str(), sh.code_dw, sh.num_sgprs, sh.num_vgprs,
                                   sh.uses_textures ? 1 : 0, sh.uses_images ? 1 : 0);
                            print_disasm_sample("cs_img", sh.disasm, 24u);
                        }
                    } else {
                        ++cs_rejected;
                        if (sh.error_msg[0] == '\0') {
                            printf("FAIL: compute shader %s failed rc=%d with empty error_msg!\n",
                                   fn.name.c_str(), rc);
                            ++failures;
                        }
                        ++cs_errs[bucket_error(sh.error_msg)];
                    }
                    ninpia_compiled_shader_free(&sh);
                }
            }

            printf("  CS results: tex_ok=%u img_ok=%u both_ok=%u buf_ok=%u rejected=%u\n",
                   cs_tex_ok, cs_img_ok, cs_both_ok, cs_buf_ok, cs_rejected);
            for (const auto &kv : cs_errs) {
                printf("    CS reject [%u]: %s\n", kv.second, kv.first.c_str());
            }

            /* Verify texture/image flags are never dropped on repeat compile with cache enabled. */
            if (!cache_check_fn.empty()) {
                std::vector<uint8_t> cm;
                if (load_file(cache_check_mtlb_path.c_str(), cm)) {
                    ninpia_compiled_shader_t sh2{};
                    int rc2 = ninpia_compile_metallib_compute(comp, cm.data(), cm.size(),
                                                           cache_check_fn.c_str(), &opts, &sh2);
                    if (rc2 != 0 || sh2.uses_textures != cache_check_tex ||
                        sh2.uses_images != cache_check_img || !sh2.from_cache) {
                        printf("FAIL: repeat compile flag mismatch for %s (rc=%d tex=%d img=%d cache=%d)\n",
                               cache_check_fn.c_str(), rc2, sh2.uses_textures ? 1 : 0,
                               sh2.uses_images ? 1 : 0, sh2.from_cache ? 1 : 0);
                        ++failures;
                    } else {
                        printf("  PASS: repeat compile preserved uses_textures=%d uses_images=%d (cache hit)\n",
                               sh2.uses_textures ? 1 : 0, sh2.uses_images ? 1 : 0);
                    }
                    ninpia_compiled_shader_free(&sh2);
                }
            }

            if (cs_tex_ok == 0u || cs_img_ok == 0u) {
                printf("FAIL: expected >=1 compute texture shader and >=1 compute image shader!\n");
                ++failures;
            } else {
                printf("PASS: compute texture/image lowering verified\n");
            }

            ninpia_compiler_destroy(comp);
        }
        if (cache_dir) {
            std::string rm = std::string("rm -rf '") + cache_dir + "'";
            (void)system(rm.c_str());
        }
    }

    /* 5. VS vertex input descriptor lowering (SkyLightShaders [[stage_in]]). */
    printf("\n=== Test 5: VS vertex input descriptor lowering ===\n");
    if (mtlb.empty()) {
        printf("FAIL: SkyLight metallib not loaded\n");
        ++failures;
    } else {
        nm::air::MtlbArchive archive;
        std::string parse_err;
        if (!nm::air::parse_mtlb(mtlb.data(), mtlb.size(), false, archive, parse_err)) {
            printf("FAIL: parse_mtlb failed: %s\n", parse_err.c_str());
            ++failures;
        } else {
            struct VsAttrTarget {
                std::string name;
                std::vector<uint32_t> locs;
            };
            std::vector<VsAttrTarget> targets;
            for (const auto &fn : archive.functions) {
                if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
                nm::air::AirModule mod;
                std::string err;
                if (!nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, err)) continue;
                if (!nm::air::parse_air_metadata(mod, err)) continue;
                for (const auto &ep : mod.entries) {
                    if (ep.stage != nm::air::AirStage::Vertex) continue;
                    std::vector<uint32_t> locs;
                    uint32_t next_loc = 0u;
                    for (const auto &arg : ep.inputs) {
                        if (arg.kind == nm::air::AirArgKind::VertexInput) {
                            uint32_t loc = arg.has_location_index ? arg.location_index : next_loc;
                            next_loc = std::max(next_loc, loc + 1u);
                            if (std::find(locs.begin(), locs.end(), loc) == locs.end()) {
                                locs.push_back(loc);
                            }
                        }
                    }
                    if (!locs.empty()) {
                        targets.push_back({fn.name, std::move(locs)});
                    }
                }
            }

            printf("  Found %zu SkyLight VS functions with [[stage_in]] attributes\n",
                   targets.size());
            if (targets.empty()) {
                printf("FAIL: expected at least 1 VS with [[stage_in]] attributes!\n");
                ++failures;
            } else {
                const VsAttrTarget &t0 = targets[0];
                printf("  Testing target[0]: %s (locs:", t0.name.c_str());
                for (uint32_t l : t0.locs) printf(" %u", l);
                printf(")\n");

                /* 5a. Without vtx_desc -> clean ENOTSUP rejection. */
                {
                    ninpia_compiled_vs_t vs{};
                    int rc = ninpia_compile_metallib_vertex(mtlb.data(), mtlb.size(),
                                                         t0.name.c_str(), false, &vs);
                    if (rc != ENOTSUP || vs.error_msg[0] == '\0') {
                        printf("FAIL: 5a expected ENOTSUP without vtx_desc, got rc=%d err='%s'\n",
                               rc, vs.error_msg);
                        ++failures;
                    } else {
                        printf("  PASS 5a: rejected without vtx_desc: %s\n", vs.error_msg);
                    }
                    ninpia_compiled_vs_free(&vs);
                }

                /* 5b. Invalid descriptors -> clean EINVAL / ENOTSUP rejections. */
                {
                    ninpia_vertex_input_desc_t bad{};
                    bad.num_attrs = NINPIA_GFX_MAX_VERTEX_ATTRS + 1u;
                    ninpia_compiled_vs_t vs{};
                    int rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                            t0.name.c_str(), &bad, false, &vs);
                    if (rc != EINVAL) { printf("FAIL: 5b(num_attrs) rc=%d\n", rc); ++failures; }
                    ninpia_compiled_vs_free(&vs);

                    bad = ninpia_vertex_input_desc_t{};
                    bad.num_attrs = 1u;
                    bad.attrs[0] = {t0.locs[0], 32u, 0u, 16u, 1u, NINPIA_VTX_FMT_FLOAT4, NINPIA_VTX_STEP_PER_VERTEX};
                    rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                        t0.name.c_str(), &bad, false, &vs);
                    if (rc != EINVAL) { printf("FAIL: 5b(buf_idx) rc=%d\n", rc); ++failures; }
                    ninpia_compiled_vs_free(&vs);

                    bad = ninpia_vertex_input_desc_t{};
                    bad.num_attrs = 1u;
                    bad.attrs[0] = {t0.locs[0], 0u, 0u, 16u, 1u, NINPIA_VTX_FMT_INVALID, NINPIA_VTX_STEP_PER_VERTEX};
                    rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                        t0.name.c_str(), &bad, false, &vs);
                    if (rc != EINVAL) { printf("FAIL: 5b(fmt_invalid) rc=%d\n", rc); ++failures; }
                    ninpia_compiled_vs_free(&vs);

                    bad = ninpia_vertex_input_desc_t{};
                    bad.num_attrs = 2u;
                    bad.attrs[0] = {0u, 0u, 0u, 16u, 1u, NINPIA_VTX_FMT_FLOAT4, NINPIA_VTX_STEP_PER_VERTEX};
                    bad.attrs[1] = {0u, 0u, 0u, 16u, 1u, NINPIA_VTX_FMT_FLOAT4, NINPIA_VTX_STEP_PER_VERTEX};
                    rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                        t0.name.c_str(), &bad, false, &vs);
                    if (rc != EINVAL) { printf("FAIL: 5b(dup_loc) rc=%d\n", rc); ++failures; }
                    ninpia_compiled_vs_free(&vs);

                    bad = ninpia_vertex_input_desc_t{};
                    bad.num_attrs = 0u;
                    rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                        t0.name.c_str(), &bad, false, &vs);
                    if (rc != ENOTSUP) { printf("FAIL: 5b(missing_loc) rc=%d\n", rc); ++failures; }
                    ninpia_compiled_vs_free(&vs);
                    printf("  PASS 5b: invalid vertex descriptor checks\n");
                }

                /* 5c. Compile ALL [[stage_in]] VS targets with FLOAT2/FLOAT4 PER_VERTEX. */
                uint32_t vs_desc_ok = 0u;
                for (const auto &t : targets) {
                    ninpia_vertex_input_desc_t desc{};
                    uint32_t off = 0u;
                    for (size_t i = 0; i < t.locs.size() && i < NINPIA_GFX_MAX_VERTEX_ATTRS; ++i) {
                        desc.attrs[i].location = t.locs[i];
                        desc.attrs[i].buffer_index = 0u;
                        desc.attrs[i].offset = off;
                        desc.attrs[i].step_rate = 1u;
                        desc.attrs[i].format = (i == 0u) ? NINPIA_VTX_FMT_FLOAT2 : NINPIA_VTX_FMT_FLOAT4;
                        desc.attrs[i].step_func = NINPIA_VTX_STEP_PER_VERTEX;
                        off += (i == 0u) ? 8u : 16u;
                    }
                    desc.num_attrs = static_cast<uint32_t>(
                        std::min<size_t>(t.locs.size(), NINPIA_GFX_MAX_VERTEX_ATTRS));
                    for (uint32_t i = 0; i < desc.num_attrs; ++i) desc.attrs[i].stride = off;

                    ninpia_compiled_vs_t vs{};
                    int rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                            t.name.c_str(), &desc, true, &vs);
                    if (rc == 0) {
                        ++vs_desc_ok;
                        const uint32_t exp_usgpr =
                            (vs.num_param_exports > 0u)
                                ? 12u
                                : (2u + (vs.uses_base_vertex ? 1u : 0u) +
                                   (vs.uses_base_instance ? 1u : 0u));
                        if (!vs.code || vs.code_dw == 0u || vs.user_sgpr_count != exp_usgpr) {
                            printf("FAIL: 5c %s bad metadata code_dw=%u usgpr=%u exp=%u\n",
                                   t.name.c_str(), vs.code_dw, vs.user_sgpr_count, exp_usgpr);
                            ++failures;
                        }
                        if (vs_desc_ok == 1u) {
                            print_vs(t.name.c_str(), &vs);
                        }
                    } else {
                        printf("  [VS desc fail] %s: rc=%d err='%s'\n",
                               t.name.c_str(), rc, vs.error_msg);
                    }
                    ninpia_compiled_vs_free(&vs);
                }
                printf("  PASS 5c: compiled %u / %zu SkyLight [[stage_in]] VS with FLOAT2/FLOAT4\n",
                       vs_desc_ok, targets.size());
                if (vs_desc_ok == 0u) ++failures;

                /* 5d. HALF2 + UCHAR4_NORM + PER_INSTANCE (step_rate=2) + CONSTANT. */
                {
                    ninpia_vertex_input_desc_t desc{};
                    desc.num_attrs = static_cast<uint32_t>(
                        std::min<size_t>(t0.locs.size(), NINPIA_GFX_MAX_VERTEX_ATTRS));
                    for (uint32_t i = 0; i < desc.num_attrs; ++i) {
                        auto &a = desc.attrs[i];
                        a.location = t0.locs[i];
                        a.buffer_index = (i == 1u) ? 1u : 0u;
                        a.offset = (i == 0u) ? 0u : (i == 1u ? 0u : (i * 8u));
                        a.stride = (i == 1u) ? 4u : 32u;
                        a.step_rate = (i == 1u) ? 2u : 1u;
                        if (i == 0u) {
                            a.format = NINPIA_VTX_FMT_HALF2;
                            a.step_func = NINPIA_VTX_STEP_PER_VERTEX;
                        } else if (i == 1u) {
                            a.format = NINPIA_VTX_FMT_UCHAR4_NORM;
                            a.step_func = NINPIA_VTX_STEP_PER_INSTANCE;
                        } else {
                            a.format = NINPIA_VTX_FMT_FLOAT4;
                            a.step_func = NINPIA_VTX_STEP_CONSTANT;
                        }
                    }
                    ninpia_compiled_vs_t vs{};
                    int rc = ninpia_compile_metallib_vertex_ex(mtlb.data(), mtlb.size(),
                                                            t0.name.c_str(), &desc, true, &vs);
                    if (rc != 0 || !vs.code || vs.code_dw == 0u) {
                        printf("FAIL: 5d mixed HALF2/UCHAR4_NORM/PER_INSTANCE failed: rc=%d err='%s'\n",
                               rc, vs.error_msg);
                        ++failures;
                    } else {
                        const uint32_t exp_usgpr =
                            (vs.num_param_exports > 0u)
                                ? 12u
                                : (2u + (vs.uses_base_vertex ? 1u : 0u) +
                                   (vs.uses_base_instance ? 1u : 0u));
                        printf("  PASS 5d: HALF2+UCHAR4_NORM+PER_INSTANCE+CONSTANT code_dw=%u bv=%d bi=%d usgpr=%u\n",
                               vs.code_dw, vs.uses_base_vertex ? 1 : 0,
                               vs.uses_base_instance ? 1 : 0, vs.user_sgpr_count);
                        if (vs.user_sgpr_count != exp_usgpr) {
                            printf("FAIL: 5d usgpr=%u expected=%u\n", vs.user_sgpr_count, exp_usgpr);
                            ++failures;
                        }
                        if (desc.num_attrs >= 2u && !vs.uses_base_instance) {
                            printf("FAIL: 5d expected uses_base_instance=1 for PER_INSTANCE attr\n");
                            ++failures;
                        }
                    }
                    ninpia_compiled_vs_free(&vs);
                }
            }
        }
    }

    printf("\n=== Test 6: M7B multi-MRT + MSAA fragment_v4 & backwards-compat ===\n");
    {
        const uint8_t fc0 = 0u;
        ninpia_func_const_t fcs[64];
        for (uint32_t i = 0u; i < 64u; ++i) {
            fcs[i] = { i, 1u, &fc0 };
        }
        /* 6a. Argument validation on fragment_v4. */
        if (!mtlb.empty()) {
            ninpia_compiled_ps_t ps{};
            const uint32_t bad_fmts[8] = { 4u, 10u, 0u, 0u, 0u, 0u, 0u, 0u };
            int rc = ninpia_compile_metallib_fragment_v4(
                mtlb.data(), mtlb.size(), "ColorFillYCbCr",
                nullptr, 0u, fcs, 64u, bad_fmts, 1u, false, &ps);
            if (rc != EINVAL) {
                printf("FAIL: 6a(bad_fmt) expected EINVAL got %d\n", rc);
                ++failures;
            }
            ninpia_compiled_ps_free(&ps);

            rc = ninpia_compile_metallib_fragment_v4(
                mtlb.data(), mtlb.size(), "ColorFillYCbCr",
                nullptr, 0u, fcs, 64u, nullptr, 3u, false, &ps);
            if (rc != EINVAL) {
                printf("FAIL: 6a(bad_samples) expected EINVAL got %d\n", rc);
                ++failures;
            }
            ninpia_compiled_ps_free(&ps);

            /* 6b. Mixed MRT formats: FP16_ABGR (4) + UNORM16_ABGR (5). */
            const uint32_t fmts_fp_unorm[8] = { 4u, 5u, 0u, 0u, 0u, 0u, 0u, 0u };
            rc = ninpia_compile_metallib_fragment_v4(
                mtlb.data(), mtlb.size(), "ColorFillYCbCr",
                nullptr, 0u, fcs, 64u, fmts_fp_unorm, 1u, false, &ps);
            if (rc != 0 || ps.spi_shader_col_format != 0x00000054u ||
                ps.writes_mrt_mask != 0x3u || ps.cb_shader_mask != 0xFFu ||
                ps.sample_count != 1u) {
                printf("FAIL: 6b fp16/unorm rc=%d col_fmt=0x%08x mrt=0x%x cb=0x%x sc=%u err='%s'\n",
                       rc, ps.spi_shader_col_format, ps.writes_mrt_mask,
                       ps.cb_shader_mask, ps.sample_count, ps.error_msg);
                ++failures;
            } else {
                printf("  PASS 6b: ColorFillYCbCr FP16+UNORM16 col_fmt=0x%08x mrt=0x%x\n",
                       ps.spi_shader_col_format, ps.writes_mrt_mask);
            }
            ninpia_compiled_ps_free(&ps);

            /* 6c. Mixed MRT formats: UINT16_ABGR (7) + SINT16_ABGR (8). */
            const uint32_t fmts_u_s[8] = { 7u, 8u, 0u, 0u, 0u, 0u, 0u, 0u };
            rc = ninpia_compile_metallib_fragment_v4(
                mtlb.data(), mtlb.size(), "ColorFillYCbCr",
                nullptr, 0u, fcs, 64u, fmts_u_s, 1u, false, &ps);
            if (rc != 0 || ps.spi_shader_col_format != 0x00000087u ||
                ps.writes_mrt_mask != 0x3u || ps.cb_shader_mask != 0xFFu) {
                printf("FAIL: 6c uint16/sint16 rc=%d col_fmt=0x%08x mrt=0x%x err='%s'\n",
                       rc, ps.spi_shader_col_format, ps.writes_mrt_mask, ps.error_msg);
                ++failures;
            } else {
                printf("  PASS 6c: ColorFillYCbCr UINT16+SINT16 col_fmt=0x%08x mrt=0x%x\n",
                       ps.spi_shader_col_format, ps.writes_mrt_mask);
            }
            ninpia_compiled_ps_free(&ps);

            /* 6d. MSAA 4x & default (0 -> 1) & v3 backwards-compat. */
            rc = ninpia_compile_metallib_fragment_v4(
                mtlb.data(), mtlb.size(), "ColorFillYCbCr",
                nullptr, 0u, fcs, 64u, fmts_fp_unorm, 4u, false, &ps);
            if (rc != 0 || ps.sample_count != 4u || ps.writes_mrt_mask != 0x3u) {
                printf("FAIL: 6d msaa4x rc=%d sc=%u mrt=0x%x err='%s'\n",
                       rc, ps.sample_count, ps.writes_mrt_mask, ps.error_msg);
                ++failures;
            } else {
                printf("  PASS 6d: ColorFillYCbCr MSAA 4x sc=%u col_fmt=0x%08x\n",
                       ps.sample_count, ps.spi_shader_col_format);
            }
            ninpia_compiled_ps_free(&ps);

            rc = ninpia_compile_metallib_fragment_v3(
                mtlb.data(), mtlb.size(), "ColorFillYCbCr",
                nullptr, 0u, fcs, 64u, 4u, false, &ps);
            if (rc != 0 || ps.spi_shader_col_format != 0x00000094u ||
                ps.sample_count != 1u || ps.writes_mrt_mask != 0x3u) {
                printf("FAIL: 6e v3 compat rc=%d col_fmt=0x%08x sc=%u err='%s'\n",
                       rc, ps.spi_shader_col_format, ps.sample_count, ps.error_msg);
                ++failures;
            } else {
                printf("  PASS 6e: fragment_v3 wrapper compat col_fmt=0x%08x sc=%u\n",
                       ps.spi_shader_col_format, ps.sample_count);
            }
            ninpia_compiled_ps_free(&ps);
        } else {
            printf("FAIL: SkyLight metallib not loaded\n");
            ++failures;
        }
    }

    /* 7 & 8. SceneKit real-world NGG Point/Line/Triangle + PSIZ + 1D/3D/Cube/CubeArray/VS tex. */
    printf("\n=== Test 7 & 8: M7B Point/Line/Tri NGG VS + PSIZ + Multi-Dim Textures ===\n");
    {
        const char *scn_path =
            "/System/Library/Frameworks/SceneKit.framework/Versions/A/Resources/default.metallib";
        std::vector<uint8_t> scn;
        if (!load_file(scn_path, scn)) {
            printf("  SKIP: missing %s\n", scn_path);
        } else {
            nm::air::MtlbArchive sarch;
            std::string serr;
            if (!nm::air::parse_mtlb(scn.data(), scn.size(), false, sarch, serr)) {
                printf("FAIL: SceneKit parse_mtlb failed: %s\n", serr.c_str());
                ++failures;
            } else {
                auto prep_vs = [&](const char *vname, bool enable_pt,
                                   ninpia_vertex_input_desc_t &vd,
                                   std::vector<ninpia_func_const_t> &fcs) -> bool {
                    vd = ninpia_vertex_input_desc_t{};
                    fcs.clear();
                    static const uint8_t kZero[16] = {};
                    static const uint8_t kOne = 1u;
                    for (const auto &fn : sarch.functions) {
                        if (fn.name != vname || !fn.has_bitcode) continue;
                        nm::air::AirModule mod;
                        std::string err;
                        if (!nm::air::parse_air_bitcode(fn.bitcode_ptr, fn.bitcode_size, mod, err)) return false;
                        if (!nm::air::parse_air_metadata(mod, err)) return false;
                        std::set<uint32_t> seen;
                        for (const auto &fc : mod.func_constants) {
                            if (!seen.insert(fc.index).second) continue;
                            uint32_t sz = 4u;
                            if (fc.type_name == "bool" || fc.type_name == "uchar" || fc.type_name == "char") sz = 1u;
                            else if (fc.type_name == "ushort" || fc.type_name == "short" || fc.type_name == "half") sz = 2u;
                            const bool is_pt = enable_pt && (fc.user_name == "use_point_rendering");
                            fcs.push_back({ fc.index, is_pt ? 1u : sz, is_pt ? &kOne : kZero });
                        }
                        uint32_t off = 0u;
                        for (const auto &ep : mod.entries) {
                            if (ep.stage != nm::air::AirStage::Vertex) continue;
                            uint32_t next_loc = 0u;
                            for (const auto &a : ep.inputs) {
                                if (a.kind != nm::air::AirArgKind::VertexInput) continue;
                                uint32_t loc = a.has_location_index ? a.location_index : next_loc;
                                next_loc = std::max(next_loc, loc + 1u);
                                bool dup = false;
                                for (uint32_t k = 0u; k < vd.num_attrs; ++k) {
                                    if (vd.attrs[k].location == loc) dup = true;
                                }
                                if (dup || vd.num_attrs >= NINPIA_GFX_MAX_VERTEX_ATTRS) continue;
                                vd.attrs[vd.num_attrs++] = {
                                    loc, 0u, off, 0u, 1u, NINPIA_VTX_FMT_FLOAT4, NINPIA_VTX_STEP_PER_VERTEX
                                };
                                off += 16u;
                            }
                        }
                        for (uint32_t k = 0u; k < vd.num_attrs; ++k) vd.attrs[k].stride = off;
                        return true;
                    }
                    return false;
                };

                /* Test 7a: invalid num_verts_per_prim rejections. */
                ninpia_vertex_input_desc_t vd{};
                std::vector<ninpia_func_const_t> fcs;
                if (prep_vs("standard_vert", true, vd, fcs)) {
                    ninpia_compiled_vs_t vs{};
                    if (ninpia_compile_metallib_vertex_v3(scn.data(), scn.size(), "standard_vert",
                            &vd, fcs.data(), static_cast<uint32_t>(fcs.size()), 0u, false, &vs) != EINVAL ||
                        ninpia_compile_metallib_vertex_v3(scn.data(), scn.size(), "standard_vert",
                            &vd, fcs.data(), static_cast<uint32_t>(fcs.size()), 4u, false, &vs) != EINVAL) {
                        printf("FAIL: 7a expected EINVAL for num_verts_per_prim=0/4\n");
                        ++failures;
                    }
                    ninpia_compiled_vs_free(&vs);

                    /* Test 7b: Point (1), Line (2), Triangle (3) with PSIZ export.
                     * M14C: NGG passthrough packs all 3 vertex offsets in VGPR0 -> gs_comp=0. */
                    for (uint32_t n = 1u; n <= 3u; ++n) {
                        const uint32_t exp_outprim = n - 1u; /* POINTLIST=0, LINESTRIP=1, TRISTRIP=2 */
                        int rc = ninpia_compile_metallib_vertex_v3(
                            scn.data(), scn.size(), "standard_vert",
                            vd.num_attrs ? &vd : nullptr,
                            fcs.data(), static_cast<uint32_t>(fcs.size()),
                            n, false, &vs);
                        const uint32_t exp_gs_comp = (!vs.ngg_passthrough && n >= 3u) ? 1u : 0u;
                        const uint32_t gs_comp = (vs.rsrc1 >> 29) & 0x3u;
                        const bool psiz_bit = (vs.pa_cl_vs_out_cntl & (1u << 16)) != 0u;
                        if (rc != 0 || !vs.code || vs.code_dw == 0u ||
                            vs.vgt_gs_out_prim_type != exp_outprim ||
                            vs.num_verts_per_prim != n ||
                            !vs.uses_point_size || !psiz_bit ||
                            gs_comp != exp_gs_comp) {
                            printf("FAIL: 7b standard_vert n=%u rc=%d outprim=%u(exp %u) gs_comp=%u(exp %u) psiz=%d/%d err='%s'\n",
                                   n, rc, vs.vgt_gs_out_prim_type, exp_outprim,
                                   gs_comp, exp_gs_comp, vs.uses_point_size ? 1 : 0,
                                   psiz_bit ? 1 : 0, vs.error_msg);
                            ++failures;
                        } else {
                            printf("  PASS 7b: standard_vert n=%u outprim=%u gs_comp=%u passthru=%d ge_pc=0x%x psiz=1 dw=%u\n",
                                   n, vs.vgt_gs_out_prim_type, gs_comp, vs.ngg_passthrough ? 1 : 0,
                                   vs.ge_pc_alloc, vs.code_dw);
                        }
                        ninpia_compiled_vs_free(&vs);
                    }
                } else {
                    printf("FAIL: 7b could not locate standard_vert in SceneKit\n");
                    ++failures;
                }

                /* Test 8: Multi-dim PS textures + VS texture + SceneKit MRT=2. */
                struct TexCase { const char *tag; const std::vector<uint8_t> *m; const char *fn; };
                const TexCase tex_cases[] = {
                    { "1D PS (SL RippleFragment)",            &mtlb, "RippleFragment" },
                    { "1DArray PS (SL UberCompositeFragment)",&mtlb, "UberCompositeFragment" },
                    { "1D+3D PS (SCN scn_postprocess)",       &scn,  "scn_postprocess" },
                    { "3D PS (SCN debug_cluster_frag)",       &scn,  "debug_cluster_frag" },
                    { "Cube PS (SCN quad_display_cube)",      &scn,  "quad_display_cube" },
                    { "CubeArray PS (SCN debug_probe_cube)",  &scn,  "debug_probe_frag_cube_array" },
                };
                const uint8_t fc0 = 0u;
                ninpia_func_const_t fcs64[64];
                for (uint32_t i = 0u; i < 64u; ++i) fcs64[i] = { i, 1u, &fc0 };
                for (const auto &tc : tex_cases) {
                    if (tc.m->empty()) continue;
                    ninpia_compiled_ps_t ps{};
                    int rc = ninpia_compile_metallib_fragment_v4(
                        tc.m->data(), tc.m->size(), tc.fn,
                        nullptr, 0u, fcs64, 64u, nullptr, 1u, false, &ps);
                    if (rc != 0 || !ps.code || ps.code_dw == 0u || !ps.uses_textures) {
                        printf("FAIL: 8 %s rc=%d dw=%u tex=%d err='%s'\n",
                               tc.tag, rc, ps.code_dw, ps.uses_textures ? 1 : 0, ps.error_msg);
                        ++failures;
                    } else {
                        printf("  PASS 8: %s dw=%u tex=1\n", tc.tag, ps.code_dw);
                    }
                    ninpia_compiled_ps_free(&ps);
                }

                /* Test 8b: VS texture sampling (uberparticle_vert). */
                if (prep_vs("uberparticle_vert", false, vd, fcs)) {
                    ninpia_compiled_vs_t vs{};
                    int rc = ninpia_compile_metallib_vertex_v3(
                        scn.data(), scn.size(), "uberparticle_vert",
                        vd.num_attrs ? &vd : nullptr,
                        fcs.data(), static_cast<uint32_t>(fcs.size()),
                        1u, false, &vs);
                    if (rc != 0 || !vs.code || vs.code_dw == 0u || vs.vgt_gs_out_prim_type != 0u) {
                        printf("FAIL: 8b uberparticle_vert (pt) rc=%d outprim=%u err='%s'\n",
                               rc, vs.vgt_gs_out_prim_type, vs.error_msg);
                        ++failures;
                    } else {
                        printf("  PASS 8b: uberparticle_vert (VS tex + Point) dw=%u outprim=%u\n",
                               vs.code_dw, vs.vgt_gs_out_prim_type);
                    }
                    ninpia_compiled_vs_free(&vs);
                }

                /* Test 8c: SceneKit MRT=2 mixed FP16/UNORM16. */
                const uint32_t fmts2[8] = { 4u, 5u, 0u, 0u, 0u, 0u, 0u, 0u };
                ninpia_compiled_ps_t ps{};
                int rc = ninpia_compile_metallib_fragment_v4(
                    scn.data(), scn.size(), "scn_ssr_raytrace_frag",
                    nullptr, 0u, fcs64, 64u, fmts2, 1u, false, &ps);
                if (rc != 0 || ps.spi_shader_col_format != 0x00000054u || ps.writes_mrt_mask != 0x3u) {
                    printf("FAIL: 8c scn_ssr_raytrace_frag rc=%d col_fmt=0x%08x mrt=0x%x err='%s'\n",
                           rc, ps.spi_shader_col_format, ps.writes_mrt_mask, ps.error_msg);
                    ++failures;
                } else {
                    printf("  PASS 8c: scn_ssr_raytrace_frag MRT2 col_fmt=0x%08x mrt=0x%x dw=%u\n",
                           ps.spi_shader_col_format, ps.writes_mrt_mask, ps.code_dw);
                }
                ninpia_compiled_ps_free(&ps);
            }
        }
    }

    /* Test 9: AIR 1.x `inttoptr (i64 0x8000... to %struct._sampler_t addrspace(2)*)` inline samplers
     * (VideoFusion Bug #9 regression: libAGFX.dylib blitLinearFragment & VEMetalBinary compute). */
    printf("\n=== Test 9: AIR 1.x inttoptr Inline Constexpr Samplers & Null-GEP Guards ===\n");
    {
        auto make_air1_sample_mod = [](uint64_t smp_raw0, bool multi_block,
                                       uint64_t smp_raw1, bool test_null_gep) -> nm::air::AirModule {
            using namespace nm::air;
            AirModule m;
            m.air_version[0] = 1; m.air_version[1] = 11; m.air_version[2] = 0;

            /* Types:
             * 0: void, 1: i1, 2: i32, 3: i64, 4: f32, 5: <2 x f32>, 6: <4 x f32>,
             * 7: struct._texture2d_t, 8: ptr as1 texture2d,
             * 9: struct._sampler_t, 10: ptr as2 sampler,
             * 11: opaque ptr as2 (for null-GEP guard),
             * 12: sample fn type, 13: entry fn type */
            auto add_t = [&](AirType t) -> uint32_t {
                m.types.push_back(std::move(t));
                return static_cast<uint32_t>(m.types.size() - 1u);
            };
            AirType t;
            t = {}; t.kind = TypeKind::Void; const uint32_t tid_void = add_t(t); (void)tid_void;
            t = {}; t.kind = TypeKind::Integer; t.bit_width = 1; const uint32_t tid_i1 = add_t(t);
            t = {}; t.kind = TypeKind::Integer; t.bit_width = 32; const uint32_t tid_i32 = add_t(t);
            t = {}; t.kind = TypeKind::Integer; t.bit_width = 64; const uint32_t tid_i64 = add_t(t);
            t = {}; t.kind = TypeKind::Float; t.bit_width = 32; const uint32_t tid_f32 = add_t(t);
            t = {}; t.kind = TypeKind::Vector; t.elem_type = tid_f32; t.count = 2; const uint32_t tid_v2f = add_t(t);
            t = {}; t.kind = TypeKind::Vector; t.elem_type = tid_f32; t.count = 4; const uint32_t tid_v4f = add_t(t);
            t = {}; t.kind = TypeKind::Struct; t.name = "struct._texture2d_t"; const uint32_t tid_tex_s = add_t(t);
            t = {}; t.kind = TypeKind::Pointer; t.addr_space = 1; t.elem_type = tid_tex_s; const uint32_t tid_tex_p = add_t(t);
            t = {}; t.kind = TypeKind::Struct; t.name = "struct._sampler_t"; const uint32_t tid_smp_s = add_t(t);
            t = {}; t.kind = TypeKind::Pointer; t.addr_space = 2; t.elem_type = tid_smp_s; const uint32_t tid_smp_p = add_t(t);
            t = {}; t.kind = TypeKind::Pointer; t.addr_space = 2; t.is_opaque_ptr = true; const uint32_t tid_op_as2 = add_t(t);
            t = {}; t.kind = TypeKind::Function; t.elem_type = tid_v4f; const uint32_t tid_sfn = add_t(t);
            t = {}; t.kind = TypeKind::Function; t.elem_type = tid_v4f;
            t.fields = { tid_v4f, tid_tex_p };
            const uint32_t tid_efn = add_t(t);

            auto add_mod_const = [&](AirConstant c) -> uint32_t {
                const uint32_t cid = static_cast<uint32_t>(m.constants.size());
                const uint32_t vid = static_cast<uint32_t>(m.values.size());
                AirValueRef vr; vr.kind = c.kind; vr.type_id = c.type_id; vr.index = cid;
                m.constants.push_back(std::move(c));
                m.values.push_back(vr);
                return vid;
            };

            /* Functions: val 0 = entry, val 1 = air.sample_texture_2d.v4f32 */
            AirFunction entry_fn;
            entry_fn.name = "test_air1_fs";
            entry_fn.value_id = 0;
            entry_fn.func_type_id = tid_efn;
            entry_fn.is_declaration = false;
            m.functions.push_back(entry_fn);
            m.values.push_back({ ValueKind::Function, tid_efn, 0 });

            AirFunction sample_fn;
            sample_fn.name = "air.sample_texture_2d.v4f32";
            sample_fn.value_id = 1;
            sample_fn.func_type_id = tid_sfn;
            sample_fn.is_declaration = true;
            m.functions.push_back(sample_fn);
            m.values.push_back({ ValueKind::Function, tid_sfn, 1 });

            AirConstant c_raw0; c_raw0.kind = ValueKind::ConstInt; c_raw0.type_id = tid_i64; c_raw0.int_val = smp_raw0;
            const uint32_t v_raw0 = add_mod_const(c_raw0);
            AirConstant c_smp0; c_smp0.kind = ValueKind::ConstExprCast; c_smp0.type_id = tid_smp_p;
            c_smp0.opcode = 10u; c_smp0.elems = { v_raw0 };
            const uint32_t v_smp0 = add_mod_const(c_smp0);

            AirConstant c_raw1; c_raw1.kind = ValueKind::ConstInt; c_raw1.type_id = tid_i64; c_raw1.int_val = smp_raw1;
            const uint32_t v_raw1 = add_mod_const(c_raw1);
            AirConstant c_smp1; c_smp1.kind = ValueKind::ConstExprCast; c_smp1.type_id = tid_smp_p;
            c_smp1.opcode = 10u; c_smp1.elems = { v_raw1 };
            const uint32_t v_smp1 = add_mod_const(c_smp1);

            AirConstant c_smp0_dup; c_smp0_dup.kind = ValueKind::ConstExprCast; c_smp0_dup.type_id = tid_smp_p;
            c_smp0_dup.opcode = 10u; c_smp0_dup.elems = { v_raw0 };
            const uint32_t v_smp0_dup = add_mod_const(c_smp0_dup);

            AirConstant c_f0; c_f0.kind = ValueKind::ConstFloat; c_f0.type_id = tid_f32; c_f0.int_val = 0;
            const uint32_t v_f0 = add_mod_const(c_f0);
            AirConstant c_i0; c_i0.kind = ValueKind::ConstInt; c_i0.type_id = tid_i32; c_i0.int_val = 0;
            const uint32_t v_i0 = add_mod_const(c_i0);
            AirConstant c_i1; c_i1.kind = ValueKind::ConstInt; c_i1.type_id = tid_i32; c_i1.int_val = 1;
            const uint32_t v_i1 = add_mod_const(c_i1);
            AirConstant c_b0; c_b0.kind = ValueKind::ConstInt; c_b0.type_id = tid_i1; c_b0.int_val = 0;
            const uint32_t v_b0 = add_mod_const(c_b0);
            AirConstant c_uv; c_uv.kind = ValueKind::ConstDataSeq; c_uv.type_id = tid_v2f;
            c_uv.data = { 0x3F800000u, 0x40000000u }; /* (1.0, 2.0) */
            const uint32_t v_uv = add_mod_const(c_uv);

            /* Null-GEP positive (16) and negative (-4 = 0xFFFFFFFFFFFFFFFC) opaque ptr constants */
            AirConstant c_pos16; c_pos16.kind = ValueKind::ConstInt; c_pos16.type_id = tid_i64; c_pos16.int_val = 16ull;
            const uint32_t v_pos16 = add_mod_const(c_pos16);
            AirConstant c_neg4; c_neg4.kind = ValueKind::ConstInt; c_neg4.type_id = tid_i64; c_neg4.int_val = 0xFFFFFFFFFFFFFFFCull;
            const uint32_t v_neg4 = add_mod_const(c_neg4);
            AirConstant c_null_pos; c_null_pos.kind = ValueKind::ConstExprCast; c_null_pos.type_id = tid_op_as2;
            c_null_pos.opcode = 10u; c_null_pos.elems = { v_pos16 };
            const uint32_t v_null_pos = add_mod_const(c_null_pos);
            AirConstant c_null_neg; c_null_neg.kind = ValueKind::ConstExprCast; c_null_neg.type_id = tid_op_as2;
            c_null_neg.opcode = 10u; c_null_neg.elems = { v_neg4 };
            const uint32_t v_null_neg = add_mod_const(c_null_neg);

            AirFunction &fn = m.functions[0];
            fn.local_value_base = static_cast<uint32_t>(m.values.size());
            auto add_arg = [&](uint32_t tid) -> uint32_t {
                const uint32_t idx = static_cast<uint32_t>(fn.local_values.size());
                const uint32_t vid = fn.local_value_base + idx;
                fn.arg_value_ids.push_back(vid);
                fn.arg_type_ids.push_back(tid);
                fn.local_values.push_back({ ValueKind::Argument, tid, static_cast<uint32_t>(fn.arg_value_ids.size() - 1u) });
                fn.inst_locs.push_back({ UINT32_MAX, UINT32_MAX });
                return vid;
            };
            const uint32_t v_pos = add_arg(tid_v4f);
            const uint32_t v_tex = add_arg(tid_tex_p);

            auto add_inst = [&](uint32_t bb_idx, AirInst inst, bool has_res) -> uint32_t {
                if (bb_idx >= fn.blocks.size()) {
                    fn.blocks.resize(bb_idx + 1u);
                    for (uint32_t i = 0; i < fn.blocks.size(); ++i) fn.blocks[i].index = i;
                }
                uint32_t vid = 0;
                if (has_res) {
                    const uint32_t idx = static_cast<uint32_t>(fn.local_values.size());
                    vid = fn.local_value_base + idx;
                    inst.value_id = vid;
                    fn.local_values.push_back({ ValueKind::Instruction, inst.type_id, idx });
                    fn.inst_locs.push_back({ bb_idx, static_cast<uint32_t>(fn.blocks[bb_idx].insts.size()) });
                }
                fn.blocks[bb_idx].insts.push_back(std::move(inst));
                return vid;
            };

            if (test_null_gep) {
                /* Compare opaque null-GEP constants to null (uses them without sampling) and return v_pos */
                AirInst c1; c1.kind = InstKind::Cmp; c1.type_id = tid_i1; c1.opcode = 32; /* eq */
                c1.operands = { v_null_pos, v_null_neg };
                (void)add_inst(0, c1, true);
                AirInst ret; ret.kind = InstKind::Ret; ret.operands = { v_pos };
                add_inst(0, ret, false);
            } else if (!multi_block) {
                AirInst call; call.kind = InstKind::Call; call.type_id = tid_v4f;
                call.callee_val_id = 1u;
                call.operands = { v_tex, v_smp0, v_uv, v_b0, v_f0, v_i0, v_i1 };
                const uint32_t v_col = add_inst(0, call, true);
                AirInst ret; ret.kind = InstKind::Ret; ret.operands = { v_col };
                add_inst(0, ret, false);
            } else {
                /* Multi-block CFG: bb0 branches on pos.x > 0 -> bb1/bb2 -> bb3 phi(v_smp0, v_smp1) + dup sample */
                AirInst extx; extx.kind = InstKind::ExtractElement; extx.type_id = tid_f32;
                extx.operands = { v_pos, v_i0 };
                const uint32_t v_px = add_inst(0, extx, true);
                AirInst cmp; cmp.kind = InstKind::Cmp; cmp.type_id = tid_i1; cmp.opcode = 2; /* ogt */
                cmp.operands = { v_px, v_f0 };
                const uint32_t v_cond = add_inst(0, cmp, true);
                AirInst br0; br0.kind = InstKind::Br; br0.br_is_cond = true;
                br0.br_cond_val = v_cond; br0.br_true_bb = 1; br0.br_false_bb = 2;
                add_inst(0, br0, false);

                AirInst br1; br1.kind = InstKind::Br; br1.br_is_cond = false; br1.br_true_bb = 3;
                add_inst(1, br1, false);
                AirInst br2; br2.kind = InstKind::Br; br2.br_is_cond = false; br2.br_true_bb = 3;
                add_inst(2, br2, false);

                AirInst phi; phi.kind = InstKind::Phi; phi.type_id = tid_smp_p;
                phi.phi = { { v_smp0, 1u }, { v_smp1, 2u } };
                const uint32_t v_phi_smp = add_inst(3, phi, true);

                AirInst call1; call1.kind = InstKind::Call; call1.type_id = tid_v4f;
                call1.callee_val_id = 1u;
                call1.operands = { v_tex, v_phi_smp, v_uv, v_b0, v_f0, v_i0, v_i1 };
                const uint32_t v_c1 = add_inst(3, call1, true);

                AirInst call2; call2.kind = InstKind::Call; call2.type_id = tid_v4f;
                call2.callee_val_id = 1u;
                call2.operands = { v_tex, v_smp0_dup, v_uv, v_b0, v_f0, v_i0, v_i1 };
                const uint32_t v_c2 = add_inst(3, call2, true);

                AirInst addc; addc.kind = InstKind::BinOp; addc.type_id = tid_v4f; addc.opcode = 0; /* fadd */
                addc.operands = { v_c1, v_c2 };
                const uint32_t v_sum = add_inst(3, addc, true);

                AirInst ret; ret.kind = InstKind::Ret; ret.operands = { v_sum };
                add_inst(3, ret, false);
            }

            AirEntryPointMeta ep;
            ep.stage = AirStage::Fragment;
            ep.func_val_id = 0;
            ep.func_name = "test_air1_fs";
            AirArgMeta a0; a0.arg_index = 0; a0.kind = AirArgKind::Position; a0.type_name = "float4"; a0.arg_name = "pos";
            AirArgMeta a1; a1.arg_index = 1; a1.kind = AirArgKind::Texture; a1.location_index = 0;
            a1.has_location_index = true; a1.tex_dim = 2; a1.access = 1; a1.type_name = "texture2d<float, sample>"; a1.arg_name = "tex";
            ep.inputs = { a0, a1 };
            AirOutputMeta o0; o0.kind = AirOutputKind::RenderTarget; o0.rt_index = 0; o0.type_name = "float4";
            ep.outputs = { o0 };
            m.entries.push_back(ep);
            return m;
        };

        nir_shader_compiler_options nir_opts{};
        nm::air::LoweringOptions lopts{};
        lopts.bindless = false;
        glsl_type_singleton_init_or_ref();

        /* 9a: AIR 1.x pixel+linear+clamp_to_edge (0x8000000000088a49) */
        {
            auto m = make_air1_sample_mod(0x8000000000088a49ull, false, 0ull, false);
            auto out = nm::air::lower_air_to_nir(&nir_opts, m, m.entries[0], lopts);
            bool tex_uses_inline16 = false;
            if (out.nir) {
                nir_foreach_function_impl(impl, out.nir) {
                    nir_foreach_block(block, impl) {
                        nir_foreach_instr(instr, block) {
                            if (instr->type == nir_instr_type_tex) {
                                if (nir_instr_as_tex(instr)->sampler_index == 16u) tex_uses_inline16 = true;
                            }
                        }
                    }
                }
            }
            if (out.status != NM_AIR_OK || out.meta.inline_samplers.size() != 1u || !tex_uses_inline16 ||
                out.meta.inline_samplers[0].unnormalized_coords != 1u ||
                out.meta.inline_samplers[0].mag_filter != 1u ||
                out.meta.inline_samplers[0].min_filter != 1u ||
                out.meta.inline_samplers[0].address_s != 1u ||
                out.meta.inline_samplers[0].address_t != 1u ||
                out.meta.inline_samplers[0].mip_filter != 0u) {
                printf("FAIL: 9a AIR 1.x inline sampler status=%d cnt=%zu tex16=%d err='%s'\n",
                       (int)out.status, out.meta.inline_samplers.size(), (int)tex_uses_inline16,
                       out.error_detail.c_str());
                ++failures;
            } else {
                printf("  PASS 9a: AIR 1.x 0x8000000000088a49 -> inline_samplers[0] unnorm=1 lin=1 clamp=1 tex.smp=16\n");
            }
            if (out.nir) ralloc_free(out.nir);
        }

        /* 9b: AIR 1.x mip_filter=linear with bits[55:24]==0 + border_color=2 (opaque_white) */
        {
            auto m = make_air1_sample_mod(0x8200000000084a49ull, false, 0ull, false);
            auto out = nm::air::lower_air_to_nir(&nir_opts, m, m.entries[0], lopts);
            if (out.status != NM_AIR_OK || out.meta.inline_samplers.size() != 1u ||
                out.meta.inline_samplers[0].mip_filter != 2u ||
                out.meta.inline_samplers[0].lod_min != 0.0f ||
                out.meta.inline_samplers[0].lod_max != 65504.0f ||
                out.meta.inline_samplers[0].border_color != 2u) {
                printf("FAIL: 9b AIR 1.x mip lod_max/border status=%d cnt=%zu mip=%u lod=[%f,%f] border=%u err='%s'\n",
                       (int)out.status, out.meta.inline_samplers.size(),
                       out.meta.inline_samplers.empty() ? 0u : out.meta.inline_samplers[0].mip_filter,
                       out.meta.inline_samplers.empty() ? -1.0f : out.meta.inline_samplers[0].lod_min,
                       out.meta.inline_samplers.empty() ? -1.0f : out.meta.inline_samplers[0].lod_max,
                       out.meta.inline_samplers.empty() ? 99u : out.meta.inline_samplers[0].border_color,
                       out.error_detail.c_str());
                ++failures;
            } else {
                printf("  PASS 9b: AIR 1.x mip_filter=2 bits[55:24]=0 border=2 -> lod_max=65504.0 border=2\n");
            }
            if (out.nir) ralloc_free(out.nir);
        }

        /* 9c: Multi-block CFG PHI over 2 distinct AIR 1.x samplers + duplicate dedup + dynamic sampler_offset verify */
        {
            auto m = make_air1_sample_mod(0x8000000000088a49ull, true, 0x8000000000088049ull, false);
            auto out = nm::air::lower_air_to_nir(&nir_opts, m, m.entries[0], lopts);
            bool saw_static16 = false, saw_dyn_16_17 = false, saw_bad = false;
            auto collect_const_u32s = [](auto &self, nir_def *def, bool &has16, bool &has17) -> void {
                if (!def) return;
                nir_instr *pi = nir_def_instr(def);
                if (!pi) return;
                if (pi->type == nir_instr_type_load_const) {
                    const uint32_t v = nir_src_as_uint(nir_src_for_ssa(def));
                    if (v == 16u) has16 = true;
                    if (v == 17u) has17 = true;
                } else if (pi->type == nir_instr_type_alu) {
                    nir_alu_instr *alu = nir_instr_as_alu(pi);
                    if (alu->op == nir_op_bcsel) {
                        self(self, alu->src[1].src.ssa, has16, has17);
                        self(self, alu->src[2].src.ssa, has16, has17);
                    } else if (alu->op == nir_op_mov) {
                        self(self, alu->src[0].src.ssa, has16, has17);
                    }
                }
            };
            if (out.nir) {
                nir_foreach_function_impl(impl, out.nir) {
                    nir_foreach_block(block, impl) {
                        nir_foreach_instr(instr, block) {
                            if (instr->type == nir_instr_type_tex) {
                                nir_tex_instr *tex = nir_instr_as_tex(instr);
                                const int off_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset);
                                if (off_idx < 0 && tex->sampler_index == 16u) {
                                    saw_static16 = true;
                                } else if (off_idx >= 0 && tex->sampler_index == 0u && tex->sampler_non_uniform) {
                                    bool h16 = false, h17 = false;
                                    collect_const_u32s(collect_const_u32s, tex->src[off_idx].src.ssa, h16, h17);
                                    if (h16 && h17) saw_dyn_16_17 = true;
                                    else saw_bad = true;
                                } else {
                                    saw_bad = true;
                                }
                            }
                        }
                    }
                }
            }
            if (out.status != NM_AIR_OK || out.meta.inline_samplers.size() != 2u ||
                !saw_static16 || !saw_dyn_16_17 || saw_bad) {
                printf("FAIL: 9c multi-block AIR 1.x PHI status=%d cnt=%zu static16=%d dyn16_17=%d bad=%d err='%s'\n",
                       (int)out.status, out.meta.inline_samplers.size(),
                       (int)saw_static16, (int)saw_dyn_16_17, (int)saw_bad, out.error_detail.c_str());
                ++failures;
            } else {
                printf("  PASS 9c: multi-block AIR 1.x PHI + duplicate dedup -> inline_samplers=2 (static smp=16 + dyn bcsel(16,17))\n");
            }
            if (out.nir) ralloc_free(out.nir);
        }

        /* 9d: Null-GEP positive (+16) and negative (-4 = 0xFFFFFFFFFFFFFFFC) AND AIR 2.x opaque ptr guard */
        {
            auto m = make_air1_sample_mod(0x8000000000088a49ull, false, 0ull, true);
            auto out = nm::air::lower_air_to_nir(&nir_opts, m, m.entries[0], lopts);
            if (out.status != NM_AIR_OK || !out.meta.inline_samplers.empty()) {
                printf("FAIL: 9d null-GEP guard status=%d cnt=%zu err='%s'\n",
                       (int)out.status, out.meta.inline_samplers.size(), out.error_detail.c_str());
                ++failures;
            } else {
                printf("  PASS 9d: positive (+16) & negative (-4) null-GEP inttoptr ignored (inline_samplers=0)\n");
            }
            if (out.nir) ralloc_free(out.nir);
        }

        glsl_type_singleton_decref();

        /* 9e: Real VideoFusion AIR 1.x compute shader (if VideoFusion is installed) */
        {
            const char *ve_path =
                "/Applications/VideoFusion-macOS.app/Contents/Resources/VEMetalBinary_Mac.bundle/"
                "COLORSDR2SDR_Y_CB_CR_420_TO_RGBA_4X4_compute.metallib";
            std::vector<uint8_t> ve_mtlb;
            if (load_file(ve_path, ve_mtlb)) {
                ninpia_compiler_t *comp = ninpia_compiler_create(nullptr);
                const uint8_t fc0 = 0u;
                ninpia_func_const_t ve_fcs[16];
                for (uint32_t i = 0u; i < 16u; ++i) ve_fcs[i] = { i, 1u, &fc0 };
                ninpia_compile_opts_t copts{};
                copts.bypass_cache = true;
                copts.func_consts = ve_fcs;
                copts.num_func_consts = 16u;
                ninpia_compiled_shader_t cs{};
                int rc = ninpia_compile_metallib_compute(comp, ve_mtlb.data(), ve_mtlb.size(),
                                                      "computeShader", &copts, &cs);
                const bool has_unnorm = (cs.num_inline_samplers >= 1u) &&
                                        ((cs.inline_sampler_srds[0][0] & (1u << 15)) != 0u);
                if (rc != 0 || !has_unnorm) {
                    printf("FAIL: 9e VideoFusion AIR 1.x compute rc=%d inl=%u w0=0x%08x err='%s'\n",
                           rc, cs.num_inline_samplers,
                           cs.num_inline_samplers ? cs.inline_sampler_srds[0][0] : 0u, cs.error_msg);
                    ++failures;
                } else {
                    printf("  PASS 9e: VideoFusion AIR 1.x computeShader inl=%u w0=0x%08x (FORCE_UNNORMALIZED=1)\n",
                           cs.num_inline_samplers, cs.inline_sampler_srds[0][0]);
                }
                ninpia_compiled_shader_free(&cs);
                ninpia_compiler_destroy(comp);
            } else {
                printf("  SKIP 9e: VideoFusion not installed\n");
            }
        }
    }

    /* Test 10: VS & PS .phxaco disk cache round-trip, bit-exactness, and key isolation. */
    printf("\n=== Test 10: M7C VS & PS .phxaco Disk Cache Round-Trip ===\n");
    {
        if (!mtlb.empty()) {
            char tmp_tmpl[] = "/tmp/ninpia_gfx_cache_unit_XXXXXX";
            char *cdir = mkdtemp(tmp_tmpl);
            if (!cdir) {
                printf("FAIL: 10 mkdtemp failed\n");
                ++failures;
            } else {
                const uint8_t fc0 = 0u;
                ninpia_func_const_t fcs64[64];
                for (uint32_t i = 0u; i < 64u; ++i) fcs64[i] = { i, 1u, &fc0 };

                /* 10a: VS miss -> store -> hit -> bypass -> distinct num_verts_per_prim miss */
                ninpia_vertex_input_desc_t vd{};
                vd.num_attrs = 2u;
                vd.attrs[0] = { 0u, 0u, 0u, 32u, 1u, NINPIA_VTX_FMT_FLOAT4, NINPIA_VTX_STEP_PER_VERTEX };
                vd.attrs[1] = { 1u, 0u, 16u, 32u, 1u, NINPIA_VTX_FMT_FLOAT4, NINPIA_VTX_STEP_PER_VERTEX };
                ninpia_vs_compile_opts_t vopts{};
                vopts.vtx_desc = &vd;
                vopts.func_consts = fcs64;
                vopts.num_func_consts = 64u;
                vopts.num_verts_per_prim = 3u;
                vopts.cache_dir = cdir;

                ninpia_compiled_vs_t vs1{}, vs2{}, vs3{}, vs_pt{};
                int rc1 = ninpia_compile_metallib_vertex_v5(
                    mtlb.data(), mtlb.size(), "SimpleVertexShadow", &vopts, &vs1);
                int rc2 = ninpia_compile_metallib_vertex_v5(
                    mtlb.data(), mtlb.size(), "SimpleVertexShadow", &vopts, &vs2);
                vopts.bypass_cache = true;
                int rc3 = ninpia_compile_metallib_vertex_v5(
                    mtlb.data(), mtlb.size(), "SimpleVertexShadow", &vopts, &vs3);
                vopts.bypass_cache = false;
                vopts.num_verts_per_prim = 1u;
                int rc4 = ninpia_compile_metallib_vertex_v5(
                    mtlb.data(), mtlb.size(), "SimpleVertexShadow", &vopts, &vs_pt);

                const bool vs_eq =
                    (rc1 == 0 && rc2 == 0 && rc3 == 0 && rc4 == 0) &&
                    !vs1.from_cache && vs2.from_cache && !vs3.from_cache && !vs_pt.from_cache &&
                    vs1.code_dw == vs2.code_dw &&
                    vs1.rsrc1 == vs2.rsrc1 && vs1.rsrc2 == vs2.rsrc2 &&
                    vs1.rsrc3 == vs2.rsrc3 && vs1.rsrc4 == vs2.rsrc4 &&
                    vs1.num_param_exports == vs2.num_param_exports &&
                    memcmp(vs1.code, vs2.code, vs1.code_dw * 4u) == 0 &&
                    memcmp(vs1.param_slots, vs2.param_slots, sizeof(vs1.param_slots)) == 0 &&
                    memcmp(vs1.param_names, vs2.param_names, sizeof(vs1.param_names)) == 0;
                if (!vs_eq) {
                    printf("FAIL: 10a VS cache rc=%d/%d/%d/%d hit=%d/%d/%d/%d dw=%u/%u err='%s'\n",
                           rc1, rc2, rc3, rc4,
                           vs1.from_cache ? 1 : 0, vs2.from_cache ? 1 : 0,
                           vs3.from_cache ? 1 : 0, vs_pt.from_cache ? 1 : 0,
                           vs1.code_dw, vs2.code_dw, vs1.error_msg);
                    ++failures;
                } else {
                    printf("  PASS 10a: VS cache miss->hit bit-exact (dw=%u params=%u) + bypass + prim key isolation\n",
                           vs1.code_dw, vs1.num_param_exports);
                }

                /* 10b: PS miss -> store -> hit -> distinct dual_src / mrt_fmt / vs_param_names miss */
                const uint32_t mrt_fp16[8] = { 4u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
                ninpia_ps_compile_opts_t popts{};
                popts.vs_param_slots = vs1.param_slots;
                popts.vs_param_names = vs1.param_names;
                popts.num_vs_params = vs1.num_param_exports;
                popts.func_consts = fcs64;
                popts.num_func_consts = 64u;
                popts.mrt_col_fmts = mrt_fp16;
                popts.sample_count = 1u;
                popts.cache_dir = cdir;

                ninpia_compiled_ps_t ps1{}, ps2{}, ps_dual{}, ps_standalone{};
                int prc1 = ninpia_compile_metallib_fragment_v6(
                    mtlb.data(), mtlb.size(), "RippleFragment", &popts, &ps1);
                int prc2 = ninpia_compile_metallib_fragment_v6(
                    mtlb.data(), mtlb.size(), "RippleFragment", &popts, &ps2);
                popts.dual_src_blend = true;
                int prc3 = ninpia_compile_metallib_fragment_v6(
                    mtlb.data(), mtlb.size(), "RippleFragment", &popts, &ps_dual);
                popts.dual_src_blend = false;
                popts.vs_param_slots = nullptr;
                popts.vs_param_names = nullptr;
                popts.num_vs_params = 0u;
                int prc4 = ninpia_compile_metallib_fragment_v6(
                    mtlb.data(), mtlb.size(), "RippleFragment", &popts, &ps_standalone);

                const bool ps_eq =
                    (prc1 == 0 && prc2 == 0 && prc3 == 0 && prc4 == 0) &&
                    !ps1.from_cache && ps2.from_cache && !ps_dual.from_cache && !ps_standalone.from_cache &&
                    ps1.code_dw == ps2.code_dw &&
                    ps1.rsrc1 == ps2.rsrc1 && ps1.rsrc2 == ps2.rsrc2 &&
                    ps1.spi_shader_col_format == ps2.spi_shader_col_format &&
                    ps1.num_ps_inputs == ps2.num_ps_inputs &&
                    memcmp(ps1.code, ps2.code, ps1.code_dw * 4u) == 0 &&
                    memcmp(ps1.spi_ps_input_cntl, ps2.spi_ps_input_cntl,
                           sizeof(ps1.spi_ps_input_cntl)) == 0 &&
                    ps_dual.dual_src_blend;
                if (!ps_eq) {
                    printf("FAIL: 10b PS cache rc=%d/%d/%d/%d hit=%d/%d/%d/%d dw=%u/%u err='%s'\n",
                           prc1, prc2, prc3, prc4,
                           ps1.from_cache ? 1 : 0, ps2.from_cache ? 1 : 0,
                           ps_dual.from_cache ? 1 : 0, ps_standalone.from_cache ? 1 : 0,
                           ps1.code_dw, ps2.code_dw, ps1.error_msg);
                    ++failures;
                } else {
                    printf("  PASS 10b: PS cache miss->hit bit-exact (dw=%u inputs=%u) + dual_src/standalone key isolation\n",
                           ps1.code_dw, ps1.num_ps_inputs);
                }

                /* 10c (v62): FAT32->AIR trimmed slice + precomputed mtlb_sha256 MUST hit
                 * the exact same cache keys populated in 10a/10b from the full FAT32 container. */
                {
                    size_t slice_off = 0u, slice_size = 0u;
                    std::string slice_err;
                    const bool loc_ok = nm::air::locate_mtlb_slice(
                        mtlb.data(), mtlb.size(), slice_off, slice_size, slice_err);
                    if (!loc_ok || slice_size == 0u) {
                        printf("FAIL: 10c locate_mtlb_slice failed: %s\n", slice_err.c_str());
                        ++failures;
                    } else {
                        uint8_t slice_sha[32] = {};
                        nm::air::sha256_bytes(mtlb.data() + slice_off, slice_size, slice_sha);

                        ninpia_vs_compile_opts_t vopts_pre = vopts;
                        vopts_pre.num_verts_per_prim = 3u;
                        vopts_pre.bypass_cache = false;
                        vopts_pre.mtlb_sha256 = slice_sha;
                        ninpia_compiled_vs_t vs_pre{};
                        const int rc_vpre = ninpia_compile_metallib_vertex_v5(
                            mtlb.data() + slice_off, slice_size,
                            "SimpleVertexShadow", &vopts_pre, &vs_pre);

                        ninpia_ps_compile_opts_t popts_pre{};
                        popts_pre.vs_param_slots = vs1.param_slots;
                        popts_pre.vs_param_names = vs1.param_names;
                        popts_pre.num_vs_params = vs1.num_param_exports;
                        popts_pre.func_consts = fcs64;
                        popts_pre.num_func_consts = 64u;
                        popts_pre.mrt_col_fmts = mrt_fp16;
                        popts_pre.sample_count = 1u;
                        popts_pre.cache_dir = cdir;
                        popts_pre.mtlb_sha256 = slice_sha;
                        ninpia_compiled_ps_t ps_pre{};
                        const int rc_ppre = ninpia_compile_metallib_fragment_v6(
                            mtlb.data() + slice_off, slice_size,
                            "RippleFragment", &popts_pre, &ps_pre);

                        const bool parity_ok =
                            (rc_vpre == 0 && rc_ppre == 0) &&
                            vs_pre.from_cache && ps_pre.from_cache &&
                            vs_pre.code_dw == vs1.code_dw &&
                            memcmp(vs_pre.code, vs1.code, vs1.code_dw * 4u) == 0 &&
                            ps_pre.code_dw == ps1.code_dw &&
                            memcmp(ps_pre.code, ps1.code, ps1.code_dw * 4u) == 0;
                        if (!parity_ok) {
                            printf("FAIL: 10c v62 precomputed-sha/AIR-slice parity rc=%d/%d hit=%d/%d\n",
                                   rc_vpre, rc_ppre,
                                   vs_pre.from_cache ? 1 : 0, ps_pre.from_cache ? 1 : 0);
                            ++failures;
                        } else {
                            printf("  PASS 10c: v62 AIR-slice (%zu/%zu B) + precomputed mtlb_sha256 cache-key parity bit-exact\n",
                                   slice_size, mtlb.size());
                        }
                        ninpia_compiled_vs_free(&vs_pre);
                        ninpia_compiled_ps_free(&ps_pre);
                    }
                }

                ninpia_compiled_vs_free(&vs1);
                ninpia_compiled_vs_free(&vs2);
                ninpia_compiled_vs_free(&vs3);
                ninpia_compiled_vs_free(&vs_pt);
                ninpia_compiled_ps_free(&ps1);
                ninpia_compiled_ps_free(&ps2);
                ninpia_compiled_ps_free(&ps_dual);
                ninpia_compiled_ps_free(&ps_standalone);

                /* Clean up temp cache directory. */
                std::string rm_cmd = std::string("rm -rf '") + cdir + "'";
                (void)system(rm_cmd.c_str());
            }
        } else {
            printf("  SKIP 10: SkyLight metallib not available\n");
        }
    }

    printf("\n=== SUMMARY: %d failure(s) ===\n", failures);
    return failures ? 1 : 0;
}
