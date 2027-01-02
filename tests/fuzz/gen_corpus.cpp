// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ninpia Contributors
//
// gen_corpus.cpp — Materializes clean, self-contained seed corpora for the 4
// ninpia/metal fuzz targets into build/fuzz/corpus/<target>/ from:
//   1. In-tree builtin metallibs (kNinpiaHtileExpandMetallib, kNinpiaBlitMetallib,
//      kNinpiaBlitExtMetallib)
//   2. Synthesized container/bitstream/PM4 edge seeds (FAT32, legacy no-MDSZ MTLB,
//      wrapped/raw bitcode, full gfx11_pm4/gfx11_gfx opcode sweeps)
//   3. Optional compact host macOS AIR modules (SkyLight / CoreImage) when available
//   4. Checked-in ASCII .hex regression seeds under tests/fuzz/corpus/<target>/*.hex

#include "air_to_nir/mtlb_parser.hpp"
#include "frontend/ninpia_builtin_blit_metallibs.h"
#include "frontend/ninpia_htile_expand_metallib.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

void mkdir_p(const std::string &path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1u) {
            (void)mkdir(cur.c_str(), 0755);
        }
    }
    (void)mkdir(path.c_str(), 0755);
}

bool write_bytes(const std::string &path, const uint8_t *data, size_t size) {
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = (size == 0u) || (std::fwrite(data, 1u, size, f) == size);
    std::fclose(f);
    return ok;
}

bool read_bytes(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    long sz = std::ftell(f);
    if (sz < 0) { std::fclose(f); return false; }
    std::rewind(f);
    out.resize(static_cast<size_t>(sz));
    bool ok = (sz == 0) || (std::fread(out.data(), 1u, out.size(), f) == out.size());
    std::fclose(f);
    return ok;
}

void put_le16(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
}

void put_le32(std::vector<uint8_t> &v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
}

void put_le64(std::vector<uint8_t> &v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
}

void put_be32(std::vector<uint8_t> &v, uint32_t x) {
    for (int i = 3; i >= 0; --i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
}

void put_tag(std::vector<uint8_t> &v, const char t[4]) {
    v.insert(v.end(), t, t + 4);
}

// Wrap a raw MTLB slice inside a valid Mach-O FAT32 universal container with an extra dummy slice.
std::vector<uint8_t> build_fat32_mtlb(const uint8_t *mtlb, size_t sz) {
    std::vector<uint8_t> out;
    put_be32(out, 0xcafebabeu); // FAT_MAGIC
    put_be32(out, 2u);          // nfat_arch = 2
    // Arch 0: dummy non-MTLB slice at offset 64, size 32
    put_be32(out, 0x01000007u);
    put_be32(out, 3u);
    put_be32(out, 64u);
    put_be32(out, 32u);
    put_be32(out, 4u);
    // Arch 1: real AIR MTLB slice at offset 96, size sz
    put_be32(out, 0x01000013u);
    put_be32(out, 0u);
    put_be32(out, 96u);
    put_be32(out, static_cast<uint32_t>(sz));
    put_be32(out, 4u);
    out.resize(96u, 0u);
    out.insert(out.end(), mtlb, mtlb + sz);
    return out;
}

// Build a legacy MTLB archive (<= v2.2) WITHOUT MDSZ tags so the legacy size inference path is seeded.
std::vector<uint8_t> build_legacy_no_mdsz_mtlb(const uint8_t *bc1, size_t bc1_sz,
                                               const uint8_t *bc2, size_t bc2_sz) {
    auto wrap_bc = [](const uint8_t *bc, size_t sz) {
        std::vector<uint8_t> w;
        put_le32(w, 0x0b17c0deu);
        put_le32(w, 0u);
        put_le32(w, 20u);
        put_le32(w, static_cast<uint32_t>(sz));
        put_le32(w, 0xFFFFFFFFu);
        w.insert(w.end(), bc, bc + sz);
        while (w.size() & 15u) w.push_back(0u);
        return w;
    };
    const std::vector<uint8_t> w1 = wrap_bc(bc1, bc1_sz);
    const std::vector<uint8_t> w2 = wrap_bc(bc2, bc2_sz);
    uint8_t sha1[32] = {}, sha2[32] = {};
    nm::air::sha256_bytes(w1.data(), w1.size(), sha1);
    nm::air::sha256_bytes(w2.data(), w2.size(), sha2);

    auto make_rec = [](const char *name, uint8_t ftype, const uint8_t sha[32], uint64_t rel_off) {
        std::vector<uint8_t> body;
        put_tag(body, "NAME");
        put_le16(body, static_cast<uint16_t>(std::strlen(name) + 1u));
        body.insert(body.end(), name, name + std::strlen(name) + 1u);
        put_tag(body, "TYPE");
        put_le16(body, 1u);
        body.push_back(ftype);
        put_tag(body, "HASH");
        put_le16(body, 32u);
        body.insert(body.end(), sha, sha + 32u);
        put_tag(body, "OFFT");
        put_le16(body, 24u);
        put_le64(body, 0u);
        put_le64(body, 0u);
        put_le64(body, rel_off);
        put_tag(body, "VERS");
        put_le16(body, 8u);
        put_le16(body, 2u); put_le16(body, 2u); put_le16(body, 2u); put_le16(body, 2u);
        put_tag(body, "ENDT");
        std::vector<uint8_t> rec;
        put_le32(rec, static_cast<uint32_t>(4u + body.size()));
        rec.insert(rec.end(), body.begin(), body.end());
        return rec;
    };

    const std::vector<uint8_t> r1 = make_rec("legacy_vs", 0u, sha1, 0u);
    const std::vector<uint8_t> r2 = make_rec("legacy_fs", 1u, sha2, w1.size());
    std::vector<uint8_t> fn_sec;
    fn_sec.insert(fn_sec.end(), r1.begin(), r1.end());
    fn_sec.insert(fn_sec.end(), r2.begin(), r2.end());

    const uint64_t fn_off = 88u;
    const uint64_t fn_len = fn_sec.size();
    const uint64_t bc_off = fn_off + 4u + fn_len;
    const uint64_t bc_len = w1.size() + w2.size();
    const uint64_t total_sz = bc_off + bc_len;

    std::vector<uint8_t> out;
    put_tag(out, "MTLB");
    put_le16(out, 0x8001u);
    put_le16(out, 2u); put_le16(out, 2u);
    out.push_back(0u); out.push_back(0x81u);
    put_le16(out, 15u); put_le16(out, 0u);
    put_le64(out, total_sz);
    // 4 section descriptors (off, len)
    put_le64(out, fn_off); put_le64(out, fn_len);
    put_le64(out, bc_off); put_le64(out, 0u);
    put_le64(out, bc_off); put_le64(out, 0u);
    put_le64(out, bc_off); put_le64(out, bc_len);
    // Function count + records
    put_le32(out, 2u);
    out.insert(out.end(), fn_sec.begin(), fn_sec.end());
    // Bitcode wrappers
    out.insert(out.end(), w1.begin(), w1.end());
    out.insert(out.end(), w2.begin(), w2.end());
    return out;
}

void decode_hex_dir(const std::string &hex_dir, const std::string &out_dir) {
    DIR *dp = opendir(hex_dir.c_str());
    if (!dp) return;
    std::vector<std::string> names;
    while (struct dirent *de = readdir(dp)) {
        std::string n = de->d_name;
        if (n.size() > 4u && n.substr(n.size() - 4u) == ".hex") {
            names.push_back(n);
        }
    }
    closedir(dp);
    std::sort(names.begin(), names.end());
    size_t loaded = 0u;
    for (const auto &n : names) {
        std::vector<uint8_t> txt;
        if (!read_bytes(hex_dir + "/" + n, txt)) continue;
        std::vector<uint8_t> raw;
        int hi = -1;
        bool in_comment = false;
        for (uint8_t c : txt) {
            if (c == '#') { in_comment = true; continue; }
            if (c == '\n') { in_comment = false; continue; }
            if (in_comment) continue;
            int nib = -1;
            if (c >= '0' && c <= '9') nib = c - '0';
            else if (c >= 'a' && c <= 'f') nib = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'F') nib = 10 + (c - 'A');
            if (nib >= 0) {
                if (hi < 0) hi = nib;
                else {
                    raw.push_back(static_cast<uint8_t>((hi << 4) | nib));
                    hi = -1;
                }
            }
        }
        const std::string stem = n.substr(0, n.size() - 4u);
        (void)write_bytes(out_dir + "/reg_" + stem + ".seed", raw.data(), raw.size());
        ++loaded;
    }
    if (loaded > 0u) {
        std::printf("  decoded %zu checked-in regression .hex seeds from %s\n",
                    loaded, hex_dir.c_str());
    }
}

void harvest_mtlb_bitcode(const uint8_t *mtlb, size_t sz,
                          const std::string &prefix,
                          size_t max_modules,
                          size_t max_bc_bytes,
                          const std::string &bc_dir,
                          const std::string &nir_dir,
                          size_t &bc_count) {
    nm::air::MtlbArchive arch;
    std::string err;
    if (!nm::air::parse_mtlb(mtlb, sz, /*verify_sha256=*/false, arch, err)) return;
    std::set<std::pair<const uint8_t *, size_t>> seen;
    size_t added = 0u;
    for (const auto &fn : arch.functions) {
        if (!fn.has_bitcode || !fn.bitcode_ptr || fn.bitcode_size == 0u) continue;
        if (fn.bitcode_size > max_bc_bytes) continue;
        if (!seen.insert({fn.bitcode_ptr, fn.bitcode_size}).second) continue;
        char fname[128];
        std::snprintf(fname, sizeof(fname), "%s_%02zu.seed", prefix.c_str(), added);
        (void)write_bytes(bc_dir + "/" + fname, fn.bitcode_ptr, fn.bitcode_size);
        (void)write_bytes(nir_dir + "/" + fname, fn.bitcode_ptr, fn.bitcode_size);
        if (added < 2u && fn.wrapper_ptr && fn.wrapper_size <= max_bc_bytes) {
            std::snprintf(fname, sizeof(fname), "%s_wrap_%02zu.seed", prefix.c_str(), added);
            (void)write_bytes(bc_dir + "/" + fname, fn.wrapper_ptr, fn.wrapper_size);
        }
        ++added;
        ++bc_count;
        if (added >= max_modules) break;
    }
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <out_corpus_root> <checked_in_hex_root> [--host-metallibs]\n", argv[0]);
        return 1;
    }
    const std::string out_root = argv[1];
    const std::string hex_root = argv[2];
    bool use_host = false;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--host-metallibs") == 0) use_host = true;
    }

    const std::string mtlb_dir = out_root + "/mtlb_parser";
    const std::string bc_dir   = out_root + "/bitcode_reader";
    const std::string nir_dir  = out_root + "/air_to_nir";
    const std::string pm4_dir  = out_root + "/gfx11_pm4";
    mkdir_p(mtlb_dir);
    mkdir_p(bc_dir);
    mkdir_p(nir_dir);
    mkdir_p(pm4_dir);

    // 1. MTLB parser seeds
    (void)write_bytes(mtlb_dir + "/00_htile_expand.seed",
                      kNinpiaHtileExpandMetallib, sizeof(kNinpiaHtileExpandMetallib));
    (void)write_bytes(mtlb_dir + "/01_blit_core.seed",
                      kNinpiaBlitMetallib, sizeof(kNinpiaBlitMetallib));
    {
        const auto fat = build_fat32_mtlb(kNinpiaHtileExpandMetallib, sizeof(kNinpiaHtileExpandMetallib));
        (void)write_bytes(mtlb_dir + "/02_fat32_universal.seed", fat.data(), fat.size());
    }
    {
        nm::air::MtlbArchive ht;
        std::string err;
        if (nm::air::parse_mtlb(kNinpiaHtileExpandMetallib, sizeof(kNinpiaHtileExpandMetallib),
                                false, ht, err) && ht.functions.size() >= 2u &&
            ht.functions[0].has_bitcode && ht.functions[1].has_bitcode) {
            const auto leg = build_legacy_no_mdsz_mtlb(
                ht.functions[0].bitcode_ptr, ht.functions[0].bitcode_size,
                ht.functions[1].bitcode_ptr, ht.functions[1].bitcode_size);
            (void)write_bytes(mtlb_dir + "/03_legacy_no_mdsz.seed", leg.data(), leg.size());
            (void)write_bytes(mtlb_dir + "/04_raw_bitcode.seed",
                              ht.functions[0].bitcode_ptr, ht.functions[0].bitcode_size);
            if (ht.functions[0].wrapper_ptr) {
                (void)write_bytes(mtlb_dir + "/05_wrapped_bitcode.seed",
                                  ht.functions[0].wrapper_ptr, ht.functions[0].wrapper_size);
            }
        }
    }
    {
        const uint8_t tiny_bc[8] = {'B', 'C', 0xc0, 0xde, 0, 0, 0, 0};
        (void)write_bytes(mtlb_dir + "/06_tiny_bc.seed", tiny_bc, sizeof(tiny_bc));
        (void)write_bytes(bc_dir + "/00_tiny_bc.seed", tiny_bc, sizeof(tiny_bc));
        (void)write_bytes(nir_dir + "/00_tiny_bc.seed", tiny_bc, sizeof(tiny_bc));
    }

    // 2. Bitcode & air_to_nir seeds harvested from in-tree builtin metallibs
    size_t bc_count = 0u;
    harvest_mtlb_bitcode(kNinpiaHtileExpandMetallib, sizeof(kNinpiaHtileExpandMetallib),
                         "htile", 4u, 32768u, bc_dir, nir_dir, bc_count);
    harvest_mtlb_bitcode(kNinpiaBlitMetallib, sizeof(kNinpiaBlitMetallib),
                         "blit", 16u, 32768u, bc_dir, nir_dir, bc_count);
    harvest_mtlb_bitcode(kNinpiaBlitExtMetallib, sizeof(kNinpiaBlitExtMetallib),
                         "blitext", 20u, 32768u, bc_dir, nir_dir, bc_count);

    // Optional compact host macOS system AIR modules (adds VS/FS/FC/fb_fetch/stage_in diversity).
    if (use_host) {
        const char *host_libs[] = {
            "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib",
            "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib",
        };
        const char *host_tags[] = {"skylight", "coreimage"};
        for (size_t i = 0; i < 2u; ++i) {
            std::vector<uint8_t> buf;
            if (read_bytes(host_libs[i], buf)) {
                harvest_mtlb_bitcode(buf.data(), buf.size(), host_tags[i],
                                     12u, 20480u, bc_dir, nir_dir, bc_count);
            }
        }
    }

    // 2b. Structure-aware "AIRM" seeds for fuzz_air_to_nir (hits all 18 IR mutation ops directly!)
    for (uint8_t k = 0u; k < 16u; ++k) {
        std::vector<uint8_t> airm = {'A', 'I', 'R', 'M', k, static_cast<uint8_t>(k & 0x0Fu)};
        for (uint8_t s = 0u; s < 6u; ++s) {
            airm.push_back(static_cast<uint8_t>((k * 3u + s) % 18u));
            for (uint8_t b = 0u; b < 10u; ++b) {
                airm.push_back(static_cast<uint8_t>((k * 29u + s * 11u + b * 5u) & 0xFFu));
            }
        }
        char fname[64];
        std::snprintf(fname, sizeof(fname), "airm_struct_%02u.seed", k);
        (void)write_bytes(nir_dir + "/" + fname, airm.data(), airm.size());
    }

    // 3. Structured PM4 command-stream seeds exercising all 38 opcodes and capacity regimes
    for (uint8_t seed_id = 0u; seed_id < 12u; ++seed_id) {
        std::vector<uint8_t> s;
        // Byte 0: capacity selector (mix of tiny 0..32, preamble ~280, and large 2048)
        if (seed_id < 4u) s.push_back(static_cast<uint8_t>(seed_id * 8u));
        else if (seed_id < 8u) s.push_back(static_cast<uint8_t>(64u + seed_id * 4u));
        else { s.push_back(200u); put_le16(s, 2048u); }

        for (uint8_t k = 0u; k < 16u; ++k) {
            const uint8_t op = static_cast<uint8_t>((seed_id * 5u + k) % 38u);
            s.push_back(op);
            // Supply deterministic structured payload bytes per op
            for (uint8_t b = 0u; b < 48u; ++b) {
                s.push_back(static_cast<uint8_t>((seed_id * 37u + k * 13u + b * 7u) & 0xFFu));
            }
        }
        char fname[64];
        std::snprintf(fname, sizeof(fname), "pm4_seed_%02u.seed", seed_id);
        (void)write_bytes(pm4_dir + "/" + fname, s.data(), s.size());
    }

    // 4. Decode any checked-in ASCII .hex regression seeds for all 4 targets
    decode_hex_dir(hex_root + "/mtlb_parser", mtlb_dir);
    decode_hex_dir(hex_root + "/bitcode_reader", bc_dir);
    decode_hex_dir(hex_root + "/air_to_nir", nir_dir);
    decode_hex_dir(hex_root + "/gfx11_pm4", pm4_dir);

    std::printf("PASS: materialized fuzz seed corpora in %s (extracted %zu AIR bitcode modules)\n",
                out_root.c_str(), bc_count);
    return 0;
}
