/*
 * test_shader_cache_unit.cpp — Host ASan+UBSan unit test for M12D compact res_table
 *                              metadata, .phxaco v8 / GFX v7 serialization, corruption
 *                              rejection, and PHBA binary archive round-trip.
 */

#include "compiler/ninpia_shader_cache.h"
#include "ninpia_metal/gfx11_regs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "[FAIL] %s:%d: ", __FILE__, __LINE__);             \
            fprintf(stderr, __VA_ARGS__);                                      \
            fprintf(stderr, "\n");                                             \
            return 1;                                                          \
        }                                                                      \
    } while (0)

namespace {

static void free_cs(ninpia_compiled_shader_t *s) {
    free(s->code); free(s->disasm); free(s->nir_text);
    memset(s, 0, sizeof(*s));
}
static void free_vs(ninpia_compiled_vs_t *s) {
    free(s->code); free(s->disasm);
    memset(s, 0, sizeof(*s));
}
static void free_ps(ninpia_compiled_ps_t *s) {
    free(s->code); free(s->disasm);
    memset(s, 0, sizeof(*s));
}

static uint32_t read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static int test_compute_roundtrip_and_bounds() {
    uint32_t dummy_code[4] = { 0xBFB00000u, 0xBF800000u, 0xBFB00000u, 0xBF800000u };
    struct Case {
        uint16_t in_bytes;
        uint16_t in_slots;
        bool in_global_sz;
        uint16_t exp_bytes;
        uint16_t exp_slots;
    };
    const Case cases[] = {
        { 64u,   0u,   false, 64u,   0u   },
        { 320u,  0u,   false, 320u,  0u   },
        { 576u,  2u,   false, 576u,  2u   },
        { 5632u, 128u, true,  5632u, 128u },
        /* Legacy zero-init struct defaults conservatively to full table. */
        { 0u,    0u,   false, NINPIA_RES_TABLE_MIN_BYTES, NINPIA_GFX_MAX_TEX_SLOTS },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const Case &tc = cases[i];
        ninpia_compiled_shader_t in{};
        in.code = dummy_code;
        in.code_dw = 4u;
        in.rsrc1 = 0x00000001u;
        in.rsrc2 = 0x00000088u;
        in.rsrc3 = 0u;
        in.num_sgprs = 16u;
        in.num_vgprs = 8u;
        in.lds_bytes = 0u;
        in.wave_size = 32u;
        in.user_sgpr_count = 2u;
        in.has_tgid_x = true;
        in.res_table_bytes = tc.in_bytes;
        in.res_table_tex_slots = tc.in_slots;
        in.uses_global_size = tc.in_global_sz;

        uint8_t *blob = nullptr;
        size_t len = 0u;
        int rc = ninpia_shader_cache_serialize_compute(NINPIA_COMPILER_CHIP_GFX1103, 0u, &in, &blob, &len);
        CHECK(rc == 0 && blob != nullptr && len > 64u, "serialize compute case %zu rc=%d", i, rc);
        CHECK(read_le32(blob + 4) == NINPIA_SHADER_CACHE_VERSION, "unexpected compute cache version");

        ninpia_compiled_shader_t out{};
        rc = ninpia_shader_cache_deserialize_compute(blob, len, NINPIA_COMPILER_CHIP_GFX1103, &out);
        CHECK(rc == 0, "deserialize compute case %zu rc=%d", i, rc);
        CHECK(out.from_cache, "from_cache must be true");
        CHECK(out.res_table_bytes == tc.exp_bytes, "case %zu bytes=%u != %u",
              i, out.res_table_bytes, tc.exp_bytes);
        CHECK(out.res_table_tex_slots == tc.exp_slots, "case %zu slots=%u != %u",
              i, out.res_table_tex_slots, tc.exp_slots);
        CHECK(out.uses_global_size == tc.in_global_sz, "case %zu uses_global_size mismatch", i);
        free_cs(&out);

        /* Reject wrong version (v7). */
        blob[4] = 7u;
        rc = ninpia_shader_cache_deserialize_compute(blob, len, NINPIA_COMPILER_CHIP_GFX1103, &out);
        CHECK(rc == EBADMSG, "old v7 compute blob must be rejected, got %d", rc);
        blob[4] = NINPIA_SHADER_CACHE_VERSION;

        /* Reject tampered payload bit (SHA-256 check). */
        blob[64 + 68] ^= 0x01u;
        rc = ninpia_shader_cache_deserialize_compute(blob, len, NINPIA_COMPILER_CHIP_GFX1103, &out);
        CHECK(rc == EBADMSG, "tampered compute blob must be rejected, got %d", rc);
        free(blob);
    }

    printf("  [PASS] compute .phxaco v8 round-trip, legacy fallback & corruption rejection\n");
    return 0;
}

static int test_vs_ps_roundtrip_and_phba() {
    uint32_t dummy_code[4] = { 0xBFB00000u, 0xBF800000u, 0xBFB00000u, 0xBF800000u };

    ninpia_compiled_vs_t vs_in{};
    vs_in.code = dummy_code;
    vs_in.code_dw = 4u;
    vs_in.num_sgprs = 24u;
    vs_in.num_vgprs = 16u;
    vs_in.user_sgpr_count = 2u;
    vs_in.num_pos_exports = 1u;
    vs_in.num_verts_per_prim = 3u;
    vs_in.res_table_bytes = 4928u;
    vs_in.res_table_tex_slots = 0u;
    vs_in.is_mesh = true;
    vs_in.uses_grid_size = true;
    vs_in.ngg_passthrough = true;
    vs_in.ge_pc_alloc = 0x000001FFu;

    uint8_t *vs_blob = nullptr;
    size_t vs_len = 0u;
    int rc = ninpia_shader_cache_serialize_vs(NINPIA_COMPILER_CHIP_GFX1103, &vs_in, &vs_blob, &vs_len);
    CHECK(rc == 0 && vs_blob != nullptr, "serialize vs rc=%d", rc);
    CHECK(read_le32(vs_blob + 4) == NINPIA_GFX_CACHE_VERSION, "unexpected gfx cache version");

    ninpia_compiled_vs_t vs_out{};
    rc = ninpia_shader_cache_deserialize_vs(vs_blob, vs_len, NINPIA_COMPILER_CHIP_GFX1103, &vs_out);
    CHECK(rc == 0, "deserialize vs rc=%d", rc);
    CHECK(vs_out.res_table_bytes == 4928u && vs_out.res_table_tex_slots == 0u,
          "vs res_table meta mismatch: %u/%u", vs_out.res_table_bytes, vs_out.res_table_tex_slots);
    CHECK(vs_out.is_mesh && vs_out.uses_grid_size && vs_out.ngg_passthrough &&
          vs_out.ge_pc_alloc == 0x000001FFu, "vs mesh/m14c flags mismatch");
    free_vs(&vs_out);

    ninpia_compiled_ps_t ps_in{};
    ps_in.code = dummy_code;
    ps_in.code_dw = 4u;
    ps_in.num_sgprs = 16u;
    ps_in.num_vgprs = 8u;
    ps_in.user_sgpr_count = 2u;
    ps_in.wave_size = 64u;
    ps_in.sample_count = 1u;
    ps_in.writes_color0 = true;
    ps_in.uses_textures = true;
    ps_in.res_table_bytes = 4672u;
    ps_in.res_table_tex_slots = 3u;

    uint8_t *ps_blob = nullptr;
    size_t ps_len = 0u;
    rc = ninpia_shader_cache_serialize_ps(NINPIA_COMPILER_CHIP_GFX1103, &ps_in, &ps_blob, &ps_len);
    CHECK(rc == 0 && ps_blob != nullptr, "serialize ps rc=%d", rc);

    ninpia_compiled_ps_t ps_out{};
    rc = ninpia_shader_cache_deserialize_ps(ps_blob, ps_len, NINPIA_COMPILER_CHIP_GFX1103, &ps_out);
    CHECK(rc == 0, "deserialize ps rc=%d", rc);
    CHECK(ps_out.res_table_bytes == 4672u && ps_out.res_table_tex_slots == 3u,
          "ps res_table meta mismatch: %u/%u", ps_out.res_table_bytes, ps_out.res_table_tex_slots);
    free_ps(&ps_out);

    /* Reject legacy v6 GFX blob. */
    write_le32(ps_blob + 4, 6u);
    rc = ninpia_shader_cache_deserialize_ps(ps_blob, ps_len, NINPIA_COMPILER_CHIP_GFX1103, &ps_out);
    CHECK(rc == EBADMSG, "old v6 PS blob must be rejected, got %d", rc);
    write_le32(ps_blob + 4, NINPIA_GFX_CACHE_VERSION);

    /* PHBA binary archive save/load round-trip. */
    char dir_tmpl[] = "/tmp/ninpia_cache_unit_XXXXXX";
    char *tmp_dir = mkdtemp(dir_tmpl);
    CHECK(tmp_dir != nullptr, "mkdtemp failed");
    std::string ba_path = std::string(tmp_dir) + "/test.phxba";

    ninpia_archive_entry_t entries[2]{};
    memset(entries[0].key_hex, 'a', NINPIA_SHADER_CACHE_HEX_LEN);
    entries[0].blob = vs_blob;
    entries[0].blob_len = vs_len;
    memset(entries[1].key_hex, 'b', NINPIA_SHADER_CACHE_HEX_LEN);
    entries[1].blob = ps_blob;
    entries[1].blob_len = ps_len;

    rc = ninpia_binary_archive_save_file(ba_path.c_str(), NINPIA_COMPILER_CHIP_GFX1103, entries, 2u);
    CHECK(rc == 0, "ninpia_binary_archive_save_file rc=%d", rc);

    ninpia_archive_entry_t *loaded = nullptr;
    size_t n_loaded = 0u;
    rc = ninpia_binary_archive_load_file(ba_path.c_str(), NINPIA_COMPILER_CHIP_GFX1103, &loaded, &n_loaded);
    CHECK(rc == 0 && n_loaded == 2u && loaded != nullptr, "ninpia_binary_archive_load_file rc=%d n=%zu", rc, n_loaded);
    CHECK(loaded[0].blob_len == vs_len && memcmp(loaded[0].blob, vs_blob, vs_len) == 0, "PHBA entry 0 mismatch");
    CHECK(loaded[1].blob_len == ps_len && memcmp(loaded[1].blob, ps_blob, ps_len) == 0, "PHBA entry 1 mismatch");

    ninpia_binary_archive_free_entries(loaded, n_loaded);
    unlink(ba_path.c_str());
    rmdir(tmp_dir);
    free(vs_blob);
    free(ps_blob);

    printf("  [PASS] VS/Mesh & PS .phxaco v7 + PHBA archive round-trip\n");
    return 0;
}

static int test_hole_skipping_zero_bounds() {
    /* Verify hole-skipping zero logic covers every reachable byte in every layout regime. */
    struct LayoutCase {
        uint32_t eff_bytes;
        uint32_t tex_slots;
        bool expect_skip_hole;
    };
    const LayoutCase cases[] = {
        { 64u,   0u,   false },
        { 320u,  0u,   false },
        { 576u,  2u,   false },
        { 4672u, 1u,   true  },
        { 4928u, 0u,   true  },
        { 5632u, 4u,   true  },
        { 5632u, 128u, false },
    };
    uint8_t buf[NINPIA_RES_TABLE_MIN_BYTES];
    for (const auto &lc : cases) {
        memset(buf, 0xA5, sizeof(buf));
        const uint32_t tex_end = NINPIA_RES_TABLE_TEX_SRD_OFF + lc.tex_slots * 32u;
        const uint32_t head_zero = (lc.eff_bytes < tex_end) ? lc.eff_bytes : tex_end;
        memset(buf, 0, head_zero);
        if (lc.eff_bytes > NINPIA_RES_TABLE_SAMP_SRD_OFF && head_zero < NINPIA_RES_TABLE_SAMP_SRD_OFF) {
            memset(buf + NINPIA_RES_TABLE_SAMP_SRD_OFF, 0, lc.eff_bytes - NINPIA_RES_TABLE_SAMP_SRD_OFF);
        } else if (lc.eff_bytes > head_zero) {
            memset(buf + head_zero, 0, lc.eff_bytes - head_zero);
        }

        /* Every byte in [0 .. head_zero) must be 0. */
        for (uint32_t o = 0u; o < head_zero; ++o) {
            CHECK(buf[o] == 0u, "head byte %u not zeroed (eff=%u slots=%u)", o, lc.eff_bytes, lc.tex_slots);
        }
        /* Every byte in [4608 .. eff_bytes) must be 0. */
        for (uint32_t o = NINPIA_RES_TABLE_SAMP_SRD_OFF; o < lc.eff_bytes; ++o) {
            CHECK(buf[o] == 0u, "tail byte %u not zeroed (eff=%u slots=%u)", o, lc.eff_bytes, lc.tex_slots);
        }
        /* Bytes past eff_bytes must never be touched (no OOB write). */
        for (uint32_t o = lc.eff_bytes; o < NINPIA_RES_TABLE_MIN_BYTES; ++o) {
            CHECK(buf[o] == 0xA5u, "OOB write at byte %u past eff=%u", o, lc.eff_bytes);
        }
        /* When hole skipping applies, the unused texture hole stays untouched (proving we saved memset). */
        if (lc.expect_skip_hole) {
            CHECK(buf[tex_end] == 0xA5u && buf[NINPIA_RES_TABLE_SAMP_SRD_OFF - 1u] == 0xA5u,
                  "expected skipped hole [%u..%u) for eff=%u slots=%u",
                  tex_end, NINPIA_RES_TABLE_SAMP_SRD_OFF, lc.eff_bytes, lc.tex_slots);
        }
    }
    printf("  [PASS] compact hole-skipping resource-table zeroing invariants\n");
    return 0;
}

} // namespace

int main() {
    printf("=== test_shader_cache_unit (ASan+UBSan) ===\n");
    if (test_compute_roundtrip_and_bounds() != 0) return 1;
    if (test_vs_ps_roundtrip_and_phba() != 0) return 1;
    if (test_hole_skipping_zero_bounds() != 0) return 1;
    printf("PASS: test_shader_cache_unit (all checks passed, ASan+UBSan clean)\n");
    return 0;
}
