/*
 * ninpia_shader_cache.cpp — Atomic POSIX SHA-256 .phxaco disk cache using
 *                        macOS CommonCrypto CC_SHA256 (zero extra deps).
 */
#include "ninpia_shader_cache.h"
#include "ninpia_metal/gfx11_regs.h"

#include <CommonCrypto/CommonDigest.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <list>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

/* Process-local L1 in-memory LRU shader cache (1024 entries) verified via cheap lstat() mtime+size
 * so repeated PSO builds skip open/read/SHA-256 while still detecting any on-disk deletion or tampering. */
struct L1BlobEntry {
    off_t    fileSize{0};
    time_t   mtimeSec{0};
    long     mtimeNsec{0};
    ino_t    ino{0};
    std::vector<uint8_t> data;
    std::list<std::string>::iterator lruIt;
};

static pthread_mutex_t g_l1_lock = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_map<std::string, L1BlobEntry> g_l1_blobs;
static std::list<std::string> g_l1_lru;
static std::unordered_set<std::string> g_verified_dirs;
static constexpr size_t kL1MaxEntries = 1024u;

static std::string l1_make_key(const char *path, uint32_t magic, uint32_t version, uint32_t chip_id) {
    char prefix[40];
    snprintf(prefix, sizeof(prefix), "%08x:%u:%08x:", magic, version, chip_id);
    std::string k(prefix);
    k.append(path);
    return k;
}

static bool l1_lookup_verified(const std::string &key, const char *path, std::vector<uint8_t> &out) {
    struct stat st{};
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    pthread_mutex_lock(&g_l1_lock);
    auto it = g_l1_blobs.find(key);
    bool hit = false;
    if (it != g_l1_blobs.end() &&
        it->second.fileSize == st.st_size &&
        it->second.ino == st.st_ino &&
        it->second.mtimeSec == st.st_mtimespec.tv_sec &&
        it->second.mtimeNsec == st.st_mtimespec.tv_nsec) {
        g_l1_lru.splice(g_l1_lru.end(), g_l1_lru, it->second.lruIt);
        out = it->second.data;
        hit = true;
    }
    pthread_mutex_unlock(&g_l1_lock);
    return hit;
}

static void l1_insert_stat(const std::string &key, const struct stat &st, const uint8_t *data, size_t len) {
    if (!data || len == 0u || len > NINPIA_SHADER_CACHE_MAX_PAYLOAD + 64u) return;
    L1BlobEntry e;
    e.fileSize = st.st_size;
    e.mtimeSec = st.st_mtimespec.tv_sec;
    e.mtimeNsec = st.st_mtimespec.tv_nsec;
    e.ino = st.st_ino;
    e.data.assign(data, data + len);
    pthread_mutex_lock(&g_l1_lock);
    auto it = g_l1_blobs.find(key);
    if (it != g_l1_blobs.end()) {
        g_l1_lru.splice(g_l1_lru.end(), g_l1_lru, it->second.lruIt);
        e.lruIt = it->second.lruIt;
        it->second = std::move(e);
    } else {
        while (g_l1_blobs.size() >= kL1MaxEntries && !g_l1_lru.empty()) {
            g_l1_blobs.erase(g_l1_lru.front());
            g_l1_lru.pop_front();
        }
        g_l1_lru.push_back(key);
        e.lruIt = std::prev(g_l1_lru.end());
        g_l1_blobs.emplace(key, std::move(e));
    }
    pthread_mutex_unlock(&g_l1_lock);
}

} /* namespace */

namespace {

constexpr uint32_t kHeaderSize = 64u;
constexpr uint32_t kMetaFixedSize = 72u; /* 18 * uint32_t */
constexpr uint32_t kBindingWireSize = 16u; /* 4 * uint32_t */
constexpr uint32_t kInlineSampWireSize = 16u; /* 4 * uint32_t */
constexpr uint32_t kFlagHasTgidX      = (1u << 0);
constexpr uint32_t kFlagHasTgidY      = (1u << 1);
constexpr uint32_t kFlagHasTgidZ      = (1u << 2);
constexpr uint32_t kFlagUsesFp16      = (1u << 3);
constexpr uint32_t kFlagUsesShared    = (1u << 4);
constexpr uint32_t kFlagHasBarrier    = (1u << 5);
constexpr uint32_t kFlagUsesTextures  = (1u << 6);
constexpr uint32_t kFlagUsesImages    = (1u << 7);
constexpr uint32_t kFlagIsObject      = (1u << 8);
constexpr uint32_t kFlagUsesGlobalSz  = (1u << 9);

inline uint32_t pack_res_table_meta(uint16_t res_table_bytes, uint16_t res_table_tex_slots) {
    uint32_t bytes = res_table_bytes ? static_cast<uint32_t>(res_table_bytes)
                                     : NINPIA_RES_TABLE_MIN_BYTES;
    bytes = (bytes + 63u) & ~63u;
    if (bytes < 64u) bytes = 64u;
    if (bytes > NINPIA_RES_TABLE_MIN_BYTES) bytes = NINPIA_RES_TABLE_MIN_BYTES;
    uint32_t slots = res_table_bytes ? static_cast<uint32_t>(res_table_tex_slots)
                                     : NINPIA_GFX_MAX_TEX_SLOTS;
    if (slots > NINPIA_GFX_MAX_TEX_SLOTS) slots = NINPIA_GFX_MAX_TEX_SLOTS;
    return (slots << 16) | bytes;
}

inline bool valid_res_table_meta(uint32_t packed, uint16_t *out_bytes, uint16_t *out_slots) {
    const uint32_t bytes = packed & 0xFFFFu;
    const uint32_t slots = packed >> 16;
    if (bytes < 64u || bytes > NINPIA_RES_TABLE_MIN_BYTES || (bytes & 63u) != 0u ||
        slots > NINPIA_GFX_MAX_TEX_SLOTS) {
        return false;
    }
    *out_bytes = static_cast<uint16_t>(bytes);
    *out_slots = static_cast<uint16_t>(slots);
    return true;
}

struct ninpia_cache_header {
    uint32_t magic;
    uint32_t version;
    uint32_t chip_id;
    uint32_t payload_size;
    uint32_t flags;
    uint32_t reserved[3];
    uint8_t  sha256[32];
};
static_assert(sizeof(ninpia_cache_header) == kHeaderSize, "ninpia_cache_header must be 64 bytes");

inline void put_le32(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline uint32_t get_le32(const uint8_t *src) {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

inline void sha256_update_u32(CC_SHA256_CTX *ctx, uint32_t v) {
    uint8_t buf[4];
    put_le32(buf, v);
    CC_SHA256_Update(ctx, buf, sizeof(buf));
}

inline void sha256_update_bytes(CC_SHA256_CTX *ctx, const void *data, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    while (len > 0u) {
        const CC_LONG chunk = static_cast<CC_LONG>(std::min<size_t>(len, 0x40000000u));
        CC_SHA256_Update(ctx, p, chunk);
        p += chunk;
        len -= static_cast<size_t>(chunk);
    }
}

inline void sha256_compute(const uint8_t *data, size_t len, uint8_t out[32]) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    sha256_update_bytes(&ctx, data, len);
    CC_SHA256_Final(out, &ctx);
}

inline void digest_to_hex(const uint8_t digest[32], char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1]) {
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; ++i) {
        hex[i * 2u]      = kHex[(digest[i] >> 4) & 0xFu];
        hex[i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    hex[NINPIA_SHADER_CACHE_HEX_LEN] = '\0';
}

bool valid_hex64(const char *hex) {
    if (!hex) return false;
    for (size_t i = 0; i < NINPIA_SHADER_CACHE_HEX_LEN; ++i) {
        const char ch = hex[i];
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!ok) return false;
    }
    return hex[NINPIA_SHADER_CACHE_HEX_LEN] == '\0';
}

int mkdir_p_one(const char *path, bool allow_symlink, mode_t mode) {
    struct stat st{};
    const int sr0 = allow_symlink ? stat(path, &st) : lstat(path, &st);
    if (sr0 == 0) {
        return S_ISDIR(st.st_mode) ? 0 : ENOTDIR;
    }
    if (mkdir(path, mode) == 0 || errno == EEXIST) {
        const int sr = allow_symlink ? stat(path, &st) : lstat(path, &st);
        if (sr == 0 && S_ISDIR(st.st_mode)) return 0;
        return ENOTDIR;
    }
    return errno;
}

int ensure_parent_dirs(const char *file_path, size_t cache_root_len) {
    const size_t len = strlen(file_path);
    if (len == 0u) return EINVAL;
    std::string cur(file_path, len);
    const size_t last_slash = cur.rfind('/');
    if (last_slash == std::string::npos || last_slash == 0u) return 0;
    cur.resize(last_slash);

    std::string build;
    build.reserve(cur.size());
    size_t i = 0;
    if (cur[0] == '/') {
        build.push_back('/');
        i = 1;
    }
    while (i < cur.size()) {
        size_t next = cur.find('/', i);
        if (next == std::string::npos) next = cur.size();
        if (next > i) {
            if (!build.empty() && build.back() != '/') build.push_back('/');
            build.append(cur, i, next - i);
            /* Allow macOS system symlinks (/tmp -> /private/tmp, /var -> /private/var)
             * for caller's cache_root ancestors; enforce 0700 + lstat on shard dirs. */
            const bool is_shard = (build.size() > cache_root_len);
            int rc = mkdir_p_one(build.c_str(), !is_shard, is_shard ? 0700 : 0755);
            if (rc != 0) return rc;
        }
        i = next + 1;
    }
    return 0;
}

int write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (n == 0) return EIO;
        off += static_cast<size_t>(n);
    }
    return 0;
}

int read_all(int fd, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (n == 0) return EBADMSG;
        off += static_cast<size_t>(n);
    }
    return 0;
}

bool checked_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) return false;
    *out = a + b;
    return true;
}

bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) return false;
    *out = a * b;
    return true;
}

} // namespace

static constexpr size_t kMaxFuncConsts = 4096u;

extern "C" int ninpia_shader_cache_compute_key(const ninpia_cache_key_desc_t *desc,
                                            uint8_t out_digest[32],
                                            char out_hex[NINPIA_SHADER_CACHE_HEX_LEN + 1]) {
    if (!desc || !desc->compiler_rev || !desc->func_sha256 || !out_digest || !out_hex) {
        return EINVAL;
    }
    if (desc->num_func_consts > kMaxFuncConsts) {
        return E2BIG;
    }
    try {
        CC_SHA256_CTX ctx;
        CC_SHA256_Init(&ctx);

        const uint32_t domain_tag = NINPIA_SHADER_CACHE_MAGIC;
        sha256_update_u32(&ctx, domain_tag);
        sha256_update_u32(&ctx, NINPIA_SHADER_CACHE_VERSION);

        const size_t rev_len = strlen(desc->compiler_rev);
        if (rev_len > UINT32_MAX) return EINVAL;
        sha256_update_u32(&ctx, static_cast<uint32_t>(rev_len));
        sha256_update_bytes(&ctx, desc->compiler_rev, rev_len);

        sha256_update_u32(&ctx, desc->chip_id);
        sha256_update_u32(&ctx, desc->compile_flags);
        sha256_update_u32(&ctx, desc->workgroup_size[0]);
        sha256_update_u32(&ctx, desc->workgroup_size[1]);
        sha256_update_u32(&ctx, desc->workgroup_size[2]);

        /* Sort function constants deterministically and reject duplicate indices. */
        std::vector<ninpia_func_const_t> sorted;
        if (desc->num_func_consts > 0u) {
            if (!desc->func_consts) return EINVAL;
            sorted.assign(desc->func_consts, desc->func_consts + desc->num_func_consts);
            for (const auto &fc : sorted) {
                if (fc.size > 0u && !fc.data) return EINVAL;
            }
            std::sort(sorted.begin(), sorted.end(),
                      [](const ninpia_func_const_t &a, const ninpia_func_const_t &b) {
                          if (a.index != b.index) return a.index < b.index;
                          if (a.size != b.size) return a.size < b.size;
                          if (a.size == 0u) return false;
                          return memcmp(a.data, b.data, a.size) < 0;
                      });
            for (size_t i = 1; i < sorted.size(); ++i) {
                if (sorted[i].index == sorted[i - 1].index) return EINVAL;
            }
        }
        sha256_update_u32(&ctx, static_cast<uint32_t>(sorted.size()));
        for (const auto &fc : sorted) {
            sha256_update_u32(&ctx, fc.index);
            sha256_update_u32(&ctx, fc.size);
            if (fc.size > 0u) {
                sha256_update_bytes(&ctx, fc.data, fc.size);
            }
        }

        sha256_update_bytes(&ctx, desc->func_sha256, 32u);

        const char *fn = desc->func_name ? desc->func_name : "";
        const size_t fn_len = strlen(fn);
        if (fn_len > UINT32_MAX) return EINVAL;
        sha256_update_u32(&ctx, static_cast<uint32_t>(fn_len));
        if (fn_len > 0u) {
            sha256_update_bytes(&ctx, fn, fn_len);
        }

        CC_SHA256_Final(out_digest, &ctx);
        digest_to_hex(out_digest, out_hex);
        return 0;
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_path(const char *cache_dir,
                                     const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                     char *out_path,
                                     size_t out_cap) {
    if (!cache_dir || cache_dir[0] == '\0' || !valid_hex64(hex) || !out_path || out_cap == 0u) {
        return EINVAL;
    }
    const char *sep = (cache_dir[strlen(cache_dir) - 1u] == '/') ? "" : "/";
    const int n = snprintf(out_path, out_cap, "%s%s%.2s/%.2s/%s.phxaco",
                           cache_dir, sep, hex, hex + 2, hex);
    if (n < 0 || static_cast<size_t>(n) >= out_cap) {
        return ENAMETOOLONG;
    }
    return 0;
}

static bool valid_bind_kind(uint32_t kind) {
    switch (kind) {
    case NINPIA_BIND_BUFFER_DEVICE:
    case NINPIA_BIND_CONSTANT:
    case NINPIA_BIND_THREADGROUP:
    case NINPIA_BIND_TEXTURE:
    case NINPIA_BIND_SAMPLER:
    case NINPIA_BIND_INLINE_SAMPLER:
    case NINPIA_BIND_ARGUMENT_BUFFER:
        return true;
    default:
        return false;
    }
}

static int verify_header_and_payload(const uint8_t *blob,
                                     size_t len,
                                     uint32_t expected_magic,
                                     uint32_t expected_version,
                                     uint32_t chip_id,
                                     size_t min_payload,
                                     const uint8_t **out_payload,
                                     uint32_t *out_payload_size) {
    if (!blob || len < kHeaderSize) return EBADMSG;
    const uint32_t magic        = get_le32(blob + 0);
    const uint32_t version      = get_le32(blob + 4);
    const uint32_t hdr_chip     = get_le32(blob + 8);
    const uint32_t payload_size = get_le32(blob + 12);
    const uint32_t rsv0         = get_le32(blob + 20);
    const uint32_t rsv1         = get_le32(blob + 24);
    const uint32_t rsv2         = get_le32(blob + 28);
    const uint8_t *hdr_sha      = blob + 32;

    if (magic != expected_magic ||
        version != expected_version ||
        hdr_chip != chip_id ||
        rsv0 != 0u || rsv1 != 0u || rsv2 != 0u ||
        payload_size < min_payload ||
        payload_size > NINPIA_SHADER_CACHE_MAX_PAYLOAD ||
        static_cast<uint64_t>(len) != static_cast<uint64_t>(kHeaderSize) + payload_size) {
        return EBADMSG;
    }

    uint8_t computed_sha[32];
    sha256_compute(blob + kHeaderSize, payload_size, computed_sha);
    if (timingsafe_bcmp(computed_sha, hdr_sha, sizeof(computed_sha)) != 0) {
        return EBADMSG;
    }
    *out_payload = blob + kHeaderSize;
    *out_payload_size = payload_size;
    return 0;
}

static int pack_header_and_payload(uint32_t magic,
                                   uint32_t version,
                                   uint32_t chip_id,
                                   uint32_t flags,
                                   const std::vector<uint8_t> &payload,
                                   uint8_t **out_blob,
                                   size_t *out_len) {
    if (!out_blob || !out_len) return EINVAL;
    if (payload.size() > NINPIA_SHADER_CACHE_MAX_PAYLOAD) return EOVERFLOW;
    const size_t total = kHeaderSize + payload.size();
    uint8_t *buf = static_cast<uint8_t *>(malloc(total));
    if (!buf) return ENOMEM;
    memset(buf, 0, kHeaderSize);
    put_le32(buf + 0,  magic);
    put_le32(buf + 4,  version);
    put_le32(buf + 8,  chip_id);
    put_le32(buf + 12, static_cast<uint32_t>(payload.size()));
    put_le32(buf + 16, flags);
    sha256_compute(payload.data(), payload.size(), buf + 32);
    if (!payload.empty()) {
        memcpy(buf + kHeaderSize, payload.data(), payload.size());
    }
    *out_blob = buf;
    *out_len = total;
    return 0;
}

static int deserialize_compute_payload(const uint8_t *p,
                                       uint32_t payload_size,
                                       ninpia_compiled_shader_t *out) {
    const uint32_t code_dw                = get_le32(p + 0);
    const uint32_t rsrc1                  = get_le32(p + 4);
    const uint32_t rsrc2                  = get_le32(p + 8);
    const uint32_t rsrc3                  = get_le32(p + 12);
    const uint32_t num_sgprs              = get_le32(p + 16);
    const uint32_t num_vgprs              = get_le32(p + 20);
    const uint32_t lds_bytes              = get_le32(p + 24);
    const uint32_t wave_size              = get_le32(p + 28);
    const uint32_t user_sgpr_count        = get_le32(p + 32);
    const uint32_t bool_flags             = get_le32(p + 36);
    const uint32_t num_bindings           = get_le32(p + 40);
    const uint32_t disasm_len             = get_le32(p + 44);
    const uint32_t nir_len                = get_le32(p + 48);
    const uint32_t scratch_bytes_per_wave = get_le32(p + 52);
    const uint32_t num_inline_samplers    = get_le32(p + 56);
    const uint32_t obj_payload_size       = get_le32(p + 60);
    const uint32_t imageblock_stride      = get_le32(p + 64);
    const uint32_t res_table_meta         = get_le32(p + 68);
    uint16_t res_table_bytes = 0u, res_table_tex_slots = 0u;

    if (code_dw == 0u || num_bindings > NINPIA_MAX_SHADER_BINDINGS ||
        num_inline_samplers > NINPIA_MAX_INLINE_SAMPLERS ||
        imageblock_stride > 32768u ||
        !valid_res_table_meta(res_table_meta, &res_table_bytes, &res_table_tex_slots) ||
        (bool_flags & ~0x3FFu) != 0u ||
        (wave_size != 32u && wave_size != 64u) ||
        num_vgprs == 0u || num_vgprs > 256u ||
        num_sgprs > 108u ||
        lds_bytes > 65536u ||
        user_sgpr_count > 16u ||
        (scratch_bytes_per_wave & 255u) != 0u ||
        scratch_bytes_per_wave > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE ||
        ((scratch_bytes_per_wave != 0u) != ((rsrc2 & GFX11_RSRC2_SCRATCH_EN) != 0u))) {
        return EBADMSG;
    }

    uint64_t bind_bytes = 0, inline_samp_bytes = 0, code_bytes = 0, total = kMetaFixedSize;
    if (!checked_mul_u64(num_bindings, kBindingWireSize, &bind_bytes) ||
        !checked_mul_u64(num_inline_samplers, kInlineSampWireSize, &inline_samp_bytes) ||
        !checked_mul_u64(code_dw, 4u, &code_bytes) ||
        !checked_add_u64(total, bind_bytes, &total) ||
        !checked_add_u64(total, inline_samp_bytes, &total) ||
        !checked_add_u64(total, code_bytes, &total) ||
        !checked_add_u64(total, disasm_len, &total) ||
        !checked_add_u64(total, nir_len, &total) ||
        total != payload_size) {
        return EBADMSG;
    }

    size_t boff = kMetaFixedSize;
    for (uint32_t i = 0; i < num_bindings; ++i) {
        const uint32_t midx = get_le32(p + boff + 0);
        const uint32_t kind = get_le32(p + boff + 4);
        if (midx >= NINPIA_MAX_SHADER_BINDINGS || !valid_bind_kind(kind)) {
            return EBADMSG;
        }
        boff += kBindingWireSize;
    }

    uint32_t *code_copy = static_cast<uint32_t *>(malloc(static_cast<size_t>(code_bytes)));
    if (!code_copy) return ENOMEM;

    char *disasm_copy = nullptr;
    if (disasm_len > 0u) {
        disasm_copy = static_cast<char *>(malloc(static_cast<size_t>(disasm_len) + 1u));
        if (!disasm_copy) {
            free(code_copy);
            return ENOMEM;
        }
    }

    char *nir_copy = nullptr;
    if (nir_len > 0u) {
        nir_copy = static_cast<char *>(malloc(static_cast<size_t>(nir_len) + 1u));
        if (!nir_copy) {
            free(disasm_copy);
            free(code_copy);
            return ENOMEM;
        }
    }

    memset(out, 0, sizeof(*out));
    size_t off = kMetaFixedSize;
    for (uint32_t i = 0; i < num_bindings; ++i) {
        out->bindings[i].metal_index  = get_le32(p + off + 0);
        out->bindings[i].kind         = get_le32(p + off + 4);
        out->bindings[i].access_flags = get_le32(p + off + 8);
        out->bindings[i].type_size    = get_le32(p + off + 12);
        off += kBindingWireSize;
    }
    for (uint32_t i = 0; i < num_inline_samplers; ++i) {
        out->inline_sampler_srds[i][0] = get_le32(p + off + 0);
        out->inline_sampler_srds[i][1] = get_le32(p + off + 4);
        out->inline_sampler_srds[i][2] = get_le32(p + off + 8);
        out->inline_sampler_srds[i][3] = get_le32(p + off + 12);
        off += kInlineSampWireSize;
    }
    for (uint32_t i = 0; i < code_dw; ++i) {
        code_copy[i] = get_le32(p + off);
        off += 4u;
    }
    if (disasm_len > 0u) {
        memcpy(disasm_copy, p + off, disasm_len);
        disasm_copy[disasm_len] = '\0';
        off += disasm_len;
    }
    if (nir_len > 0u) {
        memcpy(nir_copy, p + off, nir_len);
        nir_copy[nir_len] = '\0';
        off += nir_len;
    }

    out->code                   = code_copy;
    out->code_dw                = code_dw;
    out->rsrc1                  = rsrc1;
    out->rsrc2                  = rsrc2;
    out->rsrc3                  = rsrc3;
    out->num_sgprs              = num_sgprs;
    out->num_vgprs              = num_vgprs;
    out->lds_bytes              = lds_bytes;
    out->scratch_bytes_per_wave = scratch_bytes_per_wave;
    out->wave_size              = wave_size;
    out->user_sgpr_count        = user_sgpr_count;
    out->has_tgid_x             = (bool_flags & kFlagHasTgidX) != 0u;
    out->has_tgid_y             = (bool_flags & kFlagHasTgidY) != 0u;
    out->has_tgid_z             = (bool_flags & kFlagHasTgidZ) != 0u;
    out->uses_fp16              = (bool_flags & kFlagUsesFp16) != 0u;
    out->uses_shared_mem        = (bool_flags & kFlagUsesShared) != 0u;
    out->has_barrier            = (bool_flags & kFlagHasBarrier) != 0u;
    out->uses_textures          = (bool_flags & kFlagUsesTextures) != 0u;
    out->uses_images            = (bool_flags & kFlagUsesImages) != 0u;
    out->is_object              = (bool_flags & kFlagIsObject) != 0u;
    out->uses_global_size       = (bool_flags & kFlagUsesGlobalSz) != 0u;
    out->payload_size           = obj_payload_size;
    out->imageblock_stride      = imageblock_stride;
    out->res_table_bytes        = res_table_bytes;
    out->res_table_tex_slots    = res_table_tex_slots;
    out->from_cache             = true;
    out->num_bindings           = num_bindings;
    out->num_inline_samplers    = num_inline_samplers;
    out->disasm                 = disasm_copy;
    out->nir_text               = nir_copy;
    return 0;
}

static int serialize_compute_payload(const ninpia_compiled_shader_t *shader,
                                     std::vector<uint8_t> &payload) {
    if (!shader || !shader->code || shader->code_dw == 0u) return EINVAL;
    if (shader->num_bindings > NINPIA_MAX_SHADER_BINDINGS ||
        shader->num_inline_samplers > NINPIA_MAX_INLINE_SAMPLERS) return EINVAL;

    const size_t disasm_len = shader->disasm ? strlen(shader->disasm) : 0u;
    const size_t nir_len    = shader->nir_text ? strlen(shader->nir_text) : 0u;

    uint64_t bind_bytes = 0, inline_samp_bytes = 0, code_bytes = 0, payload_u64 = kMetaFixedSize;
    if (!checked_mul_u64(shader->num_bindings, kBindingWireSize, &bind_bytes) ||
        !checked_mul_u64(shader->num_inline_samplers, kInlineSampWireSize, &inline_samp_bytes) ||
        !checked_mul_u64(shader->code_dw, 4u, &code_bytes) ||
        !checked_add_u64(payload_u64, bind_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, inline_samp_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, code_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, disasm_len, &payload_u64) ||
        !checked_add_u64(payload_u64, nir_len, &payload_u64) ||
        payload_u64 > NINPIA_SHADER_CACHE_MAX_PAYLOAD) {
        return EOVERFLOW;
    }

    payload.assign(static_cast<size_t>(payload_u64), 0u);
    uint8_t *p = payload.data();

    uint32_t bool_flags = 0u;
    if (shader->has_tgid_x)      bool_flags |= kFlagHasTgidX;
    if (shader->has_tgid_y)      bool_flags |= kFlagHasTgidY;
    if (shader->has_tgid_z)      bool_flags |= kFlagHasTgidZ;
    if (shader->uses_fp16)       bool_flags |= kFlagUsesFp16;
    if (shader->uses_shared_mem) bool_flags |= kFlagUsesShared;
    if (shader->has_barrier)     bool_flags |= kFlagHasBarrier;
    if (shader->uses_textures)   bool_flags |= kFlagUsesTextures;
    if (shader->uses_images)     bool_flags |= kFlagUsesImages;
    if (shader->is_object)       bool_flags |= kFlagIsObject;
    if (shader->uses_global_size) bool_flags |= kFlagUsesGlobalSz;

    put_le32(p + 0,  shader->code_dw);
    put_le32(p + 4,  shader->rsrc1);
    put_le32(p + 8,  shader->rsrc2);
    put_le32(p + 12, shader->rsrc3);
    put_le32(p + 16, shader->num_sgprs);
    put_le32(p + 20, shader->num_vgprs);
    put_le32(p + 24, shader->lds_bytes);
    put_le32(p + 28, shader->wave_size);
    put_le32(p + 32, shader->user_sgpr_count);
    put_le32(p + 36, bool_flags);
    put_le32(p + 40, shader->num_bindings);
    put_le32(p + 44, static_cast<uint32_t>(disasm_len));
    put_le32(p + 48, static_cast<uint32_t>(nir_len));
    put_le32(p + 52, shader->scratch_bytes_per_wave);
    put_le32(p + 56, shader->num_inline_samplers);
    put_le32(p + 60, shader->payload_size);
    put_le32(p + 64, shader->imageblock_stride);
    put_le32(p + 68, pack_res_table_meta(shader->res_table_bytes, shader->res_table_tex_slots));

    size_t off = kMetaFixedSize;
    for (uint32_t i = 0; i < shader->num_bindings; ++i) {
        put_le32(p + off + 0,  shader->bindings[i].metal_index);
        put_le32(p + off + 4,  shader->bindings[i].kind);
        put_le32(p + off + 8,  shader->bindings[i].access_flags);
        put_le32(p + off + 12, shader->bindings[i].type_size);
        off += kBindingWireSize;
    }
    for (uint32_t i = 0; i < shader->num_inline_samplers; ++i) {
        put_le32(p + off + 0,  shader->inline_sampler_srds[i][0]);
        put_le32(p + off + 4,  shader->inline_sampler_srds[i][1]);
        put_le32(p + off + 8,  shader->inline_sampler_srds[i][2]);
        put_le32(p + off + 12, shader->inline_sampler_srds[i][3]);
        off += kInlineSampWireSize;
    }
    for (uint32_t i = 0; i < shader->code_dw; ++i) {
        put_le32(p + off, shader->code[i]);
        off += 4u;
    }
    if (disasm_len > 0u) {
        memcpy(p + off, shader->disasm, disasm_len);
        off += disasm_len;
    }
    if (nir_len > 0u) {
        memcpy(p + off, shader->nir_text, nir_len);
        off += nir_len;
    }
    return 0;
}

extern "C" int ninpia_shader_cache_serialize_compute(uint32_t chip_id,
                                                  uint32_t flags,
                                                  const ninpia_compiled_shader_t *shader,
                                                  uint8_t **out_blob,
                                                  size_t *out_len) {
    try {
        std::vector<uint8_t> payload;
        int rc = serialize_compute_payload(shader, payload);
        if (rc != 0) return rc;
        return pack_header_and_payload(NINPIA_SHADER_CACHE_MAGIC, NINPIA_SHADER_CACHE_VERSION,
                                       chip_id, flags, payload, out_blob, out_len);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_deserialize_compute(const uint8_t *blob,
                                                    size_t len,
                                                    uint32_t chip_id,
                                                    ninpia_compiled_shader_t *out) {
    if (!out) return EINVAL;
    try {
        const uint8_t *p = nullptr;
        uint32_t psz = 0u;
        int rc = verify_header_and_payload(blob, len, NINPIA_SHADER_CACHE_MAGIC,
                                           NINPIA_SHADER_CACHE_VERSION, chip_id,
                                           kMetaFixedSize, &p, &psz);
        if (rc != 0) return rc;
        return deserialize_compute_payload(p, psz, out);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_load(const char *cache_dir,
                                     const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                     uint32_t chip_id,
                                     ninpia_compiled_shader_t *out) {
    if (!out) return EINVAL;
    if (!cache_dir || cache_dir[0] == '\0') return ENOENT;
    if (!valid_hex64(hex)) return EINVAL;

    try {
        char path[4096];
        int rc = ninpia_shader_cache_path(cache_dir, hex, path, sizeof(path));
        if (rc != 0) return rc;

        const std::string l1Key = l1_make_key(path, NINPIA_SHADER_CACHE_MAGIC, NINPIA_SHADER_CACHE_VERSION, chip_id);
        std::vector<uint8_t> cachedRaw;
        if (l1_lookup_verified(l1Key, path, cachedRaw)) {
            return ninpia_shader_cache_deserialize_compute(cachedRaw.data(), cachedRaw.size(), chip_id, out);
        }

        const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return (errno == ELOOP) ? EBADMSG : errno;

        struct stat st{};
        if (fstat(fd, &st) != 0) {
            rc = errno;
            close(fd);
            return rc;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kHeaderSize) ||
            static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(kHeaderSize) + NINPIA_SHADER_CACHE_MAX_PAYLOAD) {
            close(fd);
            return EBADMSG;
        }

        std::vector<uint8_t> raw(static_cast<size_t>(st.st_size));
        rc = read_all(fd, raw.data(), raw.size());
        close(fd);
        if (rc != 0) return rc;
        rc = ninpia_shader_cache_deserialize_compute(raw.data(), raw.size(), chip_id, out);
        if (rc == 0) {
            l1_insert_stat(l1Key, st, raw.data(), raw.size());
        }
        return rc;
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_store(const char *cache_dir,
                                      const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                      uint32_t chip_id,
                                      uint32_t flags,
                                      const ninpia_compiled_shader_t *shader) {
    if (!cache_dir || cache_dir[0] == '\0') return 0;
    if (!valid_hex64(hex)) return EINVAL;

    try {
        uint8_t *blob = nullptr;
        size_t blob_len = 0u;
        int rc = ninpia_shader_cache_serialize_compute(chip_id, flags, shader, &blob, &blob_len);
        if (rc != 0) return rc;

        char final_path[4096];
        rc = ninpia_shader_cache_path(cache_dir, hex, final_path, sizeof(final_path));
        if (rc != 0) { free(blob); return rc; }

        std::string dir(final_path);
        const size_t slash = dir.rfind('/');
        if (slash == std::string::npos) { free(blob); return EINVAL; }
        dir.resize(slash);

        bool dirKnown = false;
        pthread_mutex_lock(&g_l1_lock);
        dirKnown = (g_verified_dirs.find(dir) != g_verified_dirs.end());
        pthread_mutex_unlock(&g_l1_lock);
        if (!dirKnown) {
            size_t norm_root_len = strlen(cache_dir);
            while (norm_root_len > 1u && cache_dir[norm_root_len - 1u] == '/') {
                --norm_root_len;
            }
            rc = ensure_parent_dirs(final_path, norm_root_len);
            if (rc != 0) { free(blob); return rc; }
            pthread_mutex_lock(&g_l1_lock);
            if (g_verified_dirs.size() < 512u) g_verified_dirs.insert(dir);
            pthread_mutex_unlock(&g_l1_lock);
        }

        std::string tmp_path = dir + "/.tmp.XXXXXX";
        const int fd = mkstemp(tmp_path.data());
        if (fd < 0) { rc = errno; free(blob); return rc; }

        rc = write_all(fd, blob, blob_len);
        /* Omit synchronous APFS fsync(): self-verifying SHA-256 + atomic rename handles power loss safely
         * while eliminating 1-5 ms storage barrier stalls per compiled shader. */
        if (close(fd) != 0 && rc == 0) rc = errno;
        if (rc != 0) {
            free(blob);
            unlink(tmp_path.c_str());
            return rc;
        }
        if (rename(tmp_path.c_str(), final_path) != 0) {
            rc = errno;
            free(blob);
            unlink(tmp_path.c_str());
            return rc;
        }
        struct stat st{};
        if (lstat(final_path, &st) == 0 && S_ISREG(st.st_mode)) {
            l1_insert_stat(l1_make_key(final_path, NINPIA_SHADER_CACHE_MAGIC, NINPIA_SHADER_CACHE_VERSION, chip_id),
                           st, blob, blob_len);
        }
        free(blob);
        return 0;
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

namespace {

int write_atomic_cache_blob(const char *cache_dir,
                            const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                            uint32_t magic,
                            uint32_t version,
                            uint32_t chip_id,
                            uint32_t flags,
                            const std::vector<uint8_t> &payload) {
    if (payload.size() > NINPIA_SHADER_CACHE_MAX_PAYLOAD) return EOVERFLOW;
    uint8_t hdr_buf[kHeaderSize];
    memset(hdr_buf, 0, sizeof(hdr_buf));
    put_le32(hdr_buf + 0,  magic);
    put_le32(hdr_buf + 4,  version);
    put_le32(hdr_buf + 8,  chip_id);
    put_le32(hdr_buf + 12, static_cast<uint32_t>(payload.size()));
    put_le32(hdr_buf + 16, flags);
    sha256_compute(payload.data(), payload.size(), hdr_buf + 32);

    char final_path[4096];
    int rc = ninpia_shader_cache_path(cache_dir, hex, final_path, sizeof(final_path));
    if (rc != 0) return rc;

    std::string dir(final_path);
    const size_t slash = dir.rfind('/');
    if (slash == std::string::npos) return EINVAL;
    dir.resize(slash);

    bool dirKnown = false;
    pthread_mutex_lock(&g_l1_lock);
    dirKnown = (g_verified_dirs.find(dir) != g_verified_dirs.end());
    pthread_mutex_unlock(&g_l1_lock);
    if (!dirKnown) {
        size_t norm_root_len = strlen(cache_dir);
        while (norm_root_len > 1u && cache_dir[norm_root_len - 1u] == '/') {
            --norm_root_len;
        }
        rc = ensure_parent_dirs(final_path, norm_root_len);
        if (rc != 0) return rc;
        pthread_mutex_lock(&g_l1_lock);
        if (g_verified_dirs.size() < 512u) g_verified_dirs.insert(dir);
        pthread_mutex_unlock(&g_l1_lock);
    }

    std::string tmp_path = dir + "/.tmp.XXXXXX";
    const int fd = mkstemp(tmp_path.data());
    if (fd < 0) return errno;

    rc = write_all(fd, hdr_buf, kHeaderSize);
    if (rc == 0) rc = write_all(fd, payload.data(), payload.size());
    if (close(fd) != 0 && rc == 0) rc = errno;
    if (rc != 0) {
        unlink(tmp_path.c_str());
        return rc;
    }
    if (rename(tmp_path.c_str(), final_path) != 0) {
        rc = errno;
        unlink(tmp_path.c_str());
        return rc;
    }
    struct stat st{};
    if (lstat(final_path, &st) == 0 && S_ISREG(st.st_mode)) {
        l1_insert_stat(l1_make_key(final_path, magic, version, chip_id),
                       st, payload.data(), payload.size());
    }
    return 0;
}

int read_verified_cache_blob(const char *cache_dir,
                             const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                             uint32_t expected_magic,
                             uint32_t expected_version,
                             uint32_t chip_id,
                             size_t min_payload,
                             std::vector<uint8_t> &out_payload) {
    char path[4096];
    int rc = ninpia_shader_cache_path(cache_dir, hex, path, sizeof(path));
    if (rc != 0) return rc;

    const std::string l1Key = l1_make_key(path, expected_magic, expected_version, chip_id);
    if (l1_lookup_verified(l1Key, path, out_payload) && out_payload.size() >= min_payload) {
        return 0;
    }

    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return (errno == ELOOP) ? EBADMSG : errno;

    struct stat st{};
    if (fstat(fd, &st) != 0) {
        rc = errno;
        close(fd);
        return rc;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kHeaderSize)) {
        close(fd);
        return EBADMSG;
    }

    uint8_t hdr_buf[kHeaderSize];
    rc = read_all(fd, hdr_buf, kHeaderSize);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    const uint32_t magic        = get_le32(hdr_buf + 0);
    const uint32_t version      = get_le32(hdr_buf + 4);
    const uint32_t hdr_chip     = get_le32(hdr_buf + 8);
    const uint32_t payload_size = get_le32(hdr_buf + 12);
    const uint32_t rsv0         = get_le32(hdr_buf + 20);
    const uint32_t rsv1         = get_le32(hdr_buf + 24);
    const uint32_t rsv2         = get_le32(hdr_buf + 28);
    const uint8_t *hdr_sha      = hdr_buf + 32;

    if (magic != expected_magic ||
        version != expected_version ||
        hdr_chip != chip_id ||
        rsv0 != 0u || rsv1 != 0u || rsv2 != 0u ||
        payload_size < min_payload ||
        payload_size > NINPIA_SHADER_CACHE_MAX_PAYLOAD ||
        static_cast<uint64_t>(st.st_size) != static_cast<uint64_t>(kHeaderSize) + payload_size) {
        close(fd);
        return EBADMSG;
    }

    out_payload.resize(payload_size);
    rc = read_all(fd, out_payload.data(), payload_size);
    close(fd);
    if (rc != 0) return rc;

    uint8_t computed_sha[32];
    sha256_compute(out_payload.data(), out_payload.size(), computed_sha);
    if (timingsafe_bcmp(computed_sha, hdr_sha, sizeof(computed_sha)) != 0) {
        return EBADMSG;
    }
    l1_insert_stat(l1Key, st, out_payload.data(), out_payload.size());
    return 0;
}

constexpr uint32_t kVsFixedWords = 43u; /* 172 bytes (30 VS + 11 Mesh + 1 M12D res_table + 1 M14C ge_pc_alloc) */
constexpr uint32_t kVsFlagBaseVertex     = (1u << 0);
constexpr uint32_t kVsFlagBaseInstance   = (1u << 1);
constexpr uint32_t kVsFlagPointSize      = (1u << 2);
constexpr uint32_t kVsFlagUsesImages     = (1u << 3);
constexpr uint32_t kVsFlagIsMesh         = (1u << 4);
constexpr uint32_t kVsFlagUsesGridSize   = (1u << 5);
constexpr uint32_t kVsFlagWritesMemory   = (1u << 6);
constexpr uint32_t kVsFlagNggPassthrough = (1u << 7);

constexpr uint32_t kPsFixedWords = 29u; /* 116 bytes (28 PS + 1 M12D res_table word) */
constexpr uint32_t kPsFlagWritesColor0  = (1u << 0);
constexpr uint32_t kPsFlagUsesTextures  = (1u << 1);
constexpr uint32_t kPsFlagUsesFbFetch   = (1u << 2);
constexpr uint32_t kPsFlagUsesImages    = (1u << 3);
constexpr uint32_t kPsFlagDualSrcBlend  = (1u << 4);
constexpr uint32_t kPsFlagWritesMemory  = (1u << 5);

int deserialize_vs_payload(const uint8_t *p, uint32_t payload_size, ninpia_compiled_vs_t *out) {
    const uint32_t fixed_bytes                = kVsFixedWords * 4u;
    const uint32_t code_dw                    = get_le32(p + 0);
    const uint32_t rsrc1                      = get_le32(p + 4);
    const uint32_t rsrc2                      = get_le32(p + 8);
    const uint32_t rsrc3                      = get_le32(p + 12);
    const uint32_t rsrc4                      = get_le32(p + 16);
    const uint32_t num_sgprs                  = get_le32(p + 20);
    const uint32_t num_vgprs                  = get_le32(p + 24);
    const uint32_t lds_bytes                  = get_le32(p + 28);
    const uint32_t user_sgpr_count            = get_le32(p + 32);
    const uint32_t num_pos_exports            = get_le32(p + 36);
    const uint32_t num_param_exports          = get_le32(p + 40);
    const uint32_t spi_vs_out_config          = get_le32(p + 44);
    const uint32_t pa_cl_vs_out_cntl          = get_le32(p + 48);
    const uint32_t spi_shader_pos_format      = get_le32(p + 52);
    const uint32_t vgt_gs_max_vert_out        = get_le32(p + 56);
    const uint32_t ge_max_output_per_subgroup = get_le32(p + 60);
    const uint32_t ge_ngg_subgrp_cntl         = get_le32(p + 64);
    const uint32_t ge_cntl                    = get_le32(p + 68);
    const uint32_t vgt_gs_out_prim_type       = get_le32(p + 72);
    const uint32_t num_verts_per_prim         = get_le32(p + 76);
    const uint32_t scratch_bytes_per_wave     = get_le32(p + 80);
    const uint32_t image_write_mask0          = get_le32(p + 84);
    const uint32_t image_write_mask1          = get_le32(p + 88);
    const uint32_t image_write_mask2          = get_le32(p + 92);
    const uint32_t image_write_mask3          = get_le32(p + 96);
    const uint32_t num_inline_samplers        = get_le32(p + 100);
    const uint32_t bool_flags                 = get_le32(p + 104);
    const uint32_t disasm_len                 = get_le32(p + 108);
    const uint32_t patch_type                 = get_le32(p + 112);
    const uint32_t patch_control_points       = get_le32(p + 116);
    const uint32_t num_prim_param_exports     = get_le32(p + 120);
    const uint32_t param_prim_mask            = get_le32(p + 124);
    const uint32_t mesh_wg0                   = get_le32(p + 128);
    const uint32_t mesh_wg1                   = get_le32(p + 132);
    const uint32_t mesh_wg2                   = get_le32(p + 136);
    const uint32_t mesh_max_vertices          = get_le32(p + 140);
    const uint32_t mesh_max_primitives        = get_le32(p + 144);
    const uint32_t spi_shader_idx_format      = get_le32(p + 148);
    const uint32_t spi_shader_gs_meshlet_dim  = get_le32(p + 152);
    const uint32_t spi_shader_gs_meshlet_exp  = get_le32(p + 156);
    const uint32_t payload_size_mesh          = get_le32(p + 160);
    const uint32_t res_table_meta             = get_le32(p + 164);
    const uint32_t ge_pc_alloc                = get_le32(p + 168);
    uint16_t res_table_bytes = 0u, res_table_tex_slots = 0u;

    if (code_dw == 0u ||
        num_param_exports > NINPIA_GFX_MAX_VARYINGS ||
        num_inline_samplers > NINPIA_GFX_MAX_INLINE_SAMP_SLOTS ||
        num_verts_per_prim < 1u || num_verts_per_prim > 3u ||
        vgt_gs_max_vert_out > 0x7FFu ||
        vgt_gs_out_prim_type > 0x3Fu ||
        num_vgprs == 0u || num_vgprs > 256u ||
        num_sgprs > 108u || lds_bytes > 65536u || user_sgpr_count > 16u ||
        (scratch_bytes_per_wave & 255u) != 0u ||
        scratch_bytes_per_wave > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE ||
        ((scratch_bytes_per_wave != 0u) != ((rsrc2 & GFX11_RSRC2_SCRATCH_EN) != 0u)) ||
        !valid_res_table_meta(res_table_meta, &res_table_bytes, &res_table_tex_slots) ||
        (bool_flags & ~0xFFu) != 0u) {
        return EBADMSG;
    }

    uint64_t param_slot_bytes = 0, param_name_bytes = 0, ismp_bytes = 0, code_bytes = 0;
    uint64_t total = fixed_bytes;
    if (!checked_mul_u64(num_param_exports, 4u, &param_slot_bytes) ||
        !checked_mul_u64(num_param_exports, 64u, &param_name_bytes) ||
        !checked_mul_u64(num_inline_samplers, kInlineSampWireSize, &ismp_bytes) ||
        !checked_mul_u64(code_dw, 4u, &code_bytes) ||
        !checked_add_u64(total, param_slot_bytes, &total) ||
        !checked_add_u64(total, param_name_bytes, &total) ||
        !checked_add_u64(total, ismp_bytes, &total) ||
        !checked_add_u64(total, code_bytes, &total) ||
        !checked_add_u64(total, disasm_len, &total) ||
        total != payload_size) {
        return EBADMSG;
    }

    uint32_t *code_copy = static_cast<uint32_t *>(malloc(static_cast<size_t>(code_bytes)));
    if (!code_copy) return ENOMEM;
    char *disasm_copy = nullptr;
    if (disasm_len > 0u) {
        disasm_copy = static_cast<char *>(malloc(static_cast<size_t>(disasm_len) + 1u));
        if (!disasm_copy) {
            free(code_copy);
            return ENOMEM;
        }
    }

    memset(out, 0, sizeof(*out));
    size_t off = fixed_bytes;
    for (uint32_t i = 0u; i < num_param_exports; ++i) {
        out->param_slots[i] = get_le32(p + off);
        off += 4u;
    }
    for (uint32_t i = 0u; i < num_param_exports; ++i) {
        memcpy(out->param_names[i], p + off, 64u);
        out->param_names[i][63] = '\0';
        off += 64u;
    }
    for (uint32_t i = 0u; i < num_inline_samplers; ++i) {
        out->inline_sampler_srds[i][0] = get_le32(p + off + 0);
        out->inline_sampler_srds[i][1] = get_le32(p + off + 4);
        out->inline_sampler_srds[i][2] = get_le32(p + off + 8);
        out->inline_sampler_srds[i][3] = get_le32(p + off + 12);
        off += kInlineSampWireSize;
    }
    for (uint32_t i = 0u; i < code_dw; ++i) {
        code_copy[i] = get_le32(p + off);
        off += 4u;
    }
    if (disasm_len > 0u) {
        memcpy(disasm_copy, p + off, disasm_len);
        disasm_copy[disasm_len] = '\0';
    }

    out->code                       = code_copy;
    out->code_dw                    = code_dw;
    out->rsrc1                      = rsrc1;
    out->rsrc2                      = rsrc2;
    out->rsrc3                      = rsrc3;
    out->rsrc4                      = rsrc4;
    out->num_sgprs                  = num_sgprs;
    out->num_vgprs                  = num_vgprs;
    out->lds_bytes                  = lds_bytes;
    out->user_sgpr_count            = user_sgpr_count;
    out->num_pos_exports            = num_pos_exports;
    out->num_param_exports          = num_param_exports;
    out->spi_vs_out_config          = spi_vs_out_config;
    out->pa_cl_vs_out_cntl          = pa_cl_vs_out_cntl;
    out->spi_shader_pos_format      = spi_shader_pos_format;
    out->vgt_gs_max_vert_out        = vgt_gs_max_vert_out;
    out->ge_max_output_per_subgroup = ge_max_output_per_subgroup;
    out->ge_ngg_subgrp_cntl         = ge_ngg_subgrp_cntl;
    out->ge_cntl                    = ge_cntl;
    out->vgt_gs_out_prim_type       = vgt_gs_out_prim_type;
    out->num_verts_per_prim         = num_verts_per_prim;
    out->scratch_bytes_per_wave     = scratch_bytes_per_wave;
    out->image_write_mask[0]        = image_write_mask0;
    out->image_write_mask[1]        = image_write_mask1;
    out->image_write_mask[2]        = image_write_mask2;
    out->image_write_mask[3]        = image_write_mask3;
    out->num_inline_samplers        = num_inline_samplers;
    out->uses_base_vertex           = (bool_flags & kVsFlagBaseVertex) != 0u;
    out->uses_base_instance         = (bool_flags & kVsFlagBaseInstance) != 0u;
    out->uses_point_size            = (bool_flags & kVsFlagPointSize) != 0u;
    out->uses_images                = (bool_flags & kVsFlagUsesImages) != 0u;
    out->is_mesh                    = (bool_flags & kVsFlagIsMesh) != 0u;
    out->uses_grid_size             = (bool_flags & kVsFlagUsesGridSize) != 0u;
    out->writes_memory              = (bool_flags & kVsFlagWritesMemory) != 0u;
    out->ngg_passthrough            = (bool_flags & kVsFlagNggPassthrough) != 0u;
    out->ge_pc_alloc                = ge_pc_alloc;
    out->patch_type                 = patch_type;
    out->patch_control_points       = patch_control_points;
    out->num_prim_param_exports     = num_prim_param_exports;
    out->param_prim_mask            = param_prim_mask;
    out->mesh_wg_size[0]            = mesh_wg0;
    out->mesh_wg_size[1]            = mesh_wg1;
    out->mesh_wg_size[2]            = mesh_wg2;
    out->mesh_max_vertices          = mesh_max_vertices;
    out->mesh_max_primitives        = mesh_max_primitives;
    out->spi_shader_idx_format      = spi_shader_idx_format;
    out->spi_shader_gs_meshlet_dim  = spi_shader_gs_meshlet_dim;
    out->spi_shader_gs_meshlet_exp_alloc = spi_shader_gs_meshlet_exp;
    out->payload_size               = payload_size_mesh;
    out->res_table_bytes            = res_table_bytes;
    out->res_table_tex_slots        = res_table_tex_slots;
    out->from_cache                 = true;
    out->disasm                     = disasm_copy;
    return 0;
}

int serialize_vs_payload(const ninpia_compiled_vs_t *vs, std::vector<uint8_t> &payload) {
    if (!vs || !vs->code || vs->code_dw == 0u ||
        vs->num_param_exports > NINPIA_GFX_MAX_VARYINGS ||
        vs->num_inline_samplers > NINPIA_GFX_MAX_INLINE_SAMP_SLOTS) {
        return EINVAL;
    }
    const size_t disasm_len = vs->disasm ? strlen(vs->disasm) : 0u;
    const uint32_t fixed_bytes = kVsFixedWords * 4u;
    uint64_t param_slot_bytes = 0, param_name_bytes = 0, ismp_bytes = 0, code_bytes = 0;
    uint64_t payload_u64 = fixed_bytes;
    if (!checked_mul_u64(vs->num_param_exports, 4u, &param_slot_bytes) ||
        !checked_mul_u64(vs->num_param_exports, 64u, &param_name_bytes) ||
        !checked_mul_u64(vs->num_inline_samplers, kInlineSampWireSize, &ismp_bytes) ||
        !checked_mul_u64(vs->code_dw, 4u, &code_bytes) ||
        !checked_add_u64(payload_u64, param_slot_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, param_name_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, ismp_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, code_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, disasm_len, &payload_u64) ||
        payload_u64 > NINPIA_SHADER_CACHE_MAX_PAYLOAD) {
        return EOVERFLOW;
    }

    payload.assign(static_cast<size_t>(payload_u64), 0u);
    uint8_t *p = payload.data();
    uint32_t bool_flags = 0u;
    if (vs->uses_base_vertex)   bool_flags |= kVsFlagBaseVertex;
    if (vs->uses_base_instance) bool_flags |= kVsFlagBaseInstance;
    if (vs->uses_point_size)    bool_flags |= kVsFlagPointSize;
    if (vs->uses_images)        bool_flags |= kVsFlagUsesImages;
    if (vs->is_mesh)            bool_flags |= kVsFlagIsMesh;
    if (vs->uses_grid_size)     bool_flags |= kVsFlagUsesGridSize;
    if (vs->writes_memory)      bool_flags |= kVsFlagWritesMemory;
    if (vs->ngg_passthrough)    bool_flags |= kVsFlagNggPassthrough;

    put_le32(p + 0,   vs->code_dw);
    put_le32(p + 4,   vs->rsrc1);
    put_le32(p + 8,   vs->rsrc2);
    put_le32(p + 12,  vs->rsrc3);
    put_le32(p + 16,  vs->rsrc4);
    put_le32(p + 20,  vs->num_sgprs);
    put_le32(p + 24,  vs->num_vgprs);
    put_le32(p + 28,  vs->lds_bytes);
    put_le32(p + 32,  vs->user_sgpr_count);
    put_le32(p + 36,  vs->num_pos_exports);
    put_le32(p + 40,  vs->num_param_exports);
    put_le32(p + 44,  vs->spi_vs_out_config);
    put_le32(p + 48,  vs->pa_cl_vs_out_cntl);
    put_le32(p + 52,  vs->spi_shader_pos_format);
    put_le32(p + 56,  vs->vgt_gs_max_vert_out);
    put_le32(p + 60,  vs->ge_max_output_per_subgroup);
    put_le32(p + 64,  vs->ge_ngg_subgrp_cntl);
    put_le32(p + 68,  vs->ge_cntl);
    put_le32(p + 72,  vs->vgt_gs_out_prim_type);
    put_le32(p + 76,  vs->num_verts_per_prim ? vs->num_verts_per_prim : 3u);
    put_le32(p + 80,  vs->scratch_bytes_per_wave);
    put_le32(p + 84,  vs->image_write_mask[0]);
    put_le32(p + 88,  vs->image_write_mask[1]);
    put_le32(p + 92,  vs->image_write_mask[2]);
    put_le32(p + 96,  vs->image_write_mask[3]);
    put_le32(p + 100, vs->num_inline_samplers);
    put_le32(p + 104, bool_flags);
    put_le32(p + 108, static_cast<uint32_t>(disasm_len));
    put_le32(p + 112, vs->patch_type);
    put_le32(p + 116, vs->patch_control_points);
    put_le32(p + 120, vs->num_prim_param_exports);
    put_le32(p + 124, vs->param_prim_mask);
    put_le32(p + 128, vs->mesh_wg_size[0]);
    put_le32(p + 132, vs->mesh_wg_size[1]);
    put_le32(p + 136, vs->mesh_wg_size[2]);
    put_le32(p + 140, vs->mesh_max_vertices);
    put_le32(p + 144, vs->mesh_max_primitives);
    put_le32(p + 148, vs->spi_shader_idx_format);
    put_le32(p + 152, vs->spi_shader_gs_meshlet_dim);
    put_le32(p + 156, vs->spi_shader_gs_meshlet_exp_alloc);
    put_le32(p + 160, vs->payload_size);
    put_le32(p + 164, pack_res_table_meta(vs->res_table_bytes, vs->res_table_tex_slots));
    put_le32(p + 168, vs->ge_pc_alloc);

    size_t off = fixed_bytes;
    for (uint32_t i = 0u; i < vs->num_param_exports; ++i) {
        put_le32(p + off, vs->param_slots[i]);
        off += 4u;
    }
    for (uint32_t i = 0u; i < vs->num_param_exports; ++i) {
        memcpy(p + off, vs->param_names[i], 64u);
        off += 64u;
    }
    for (uint32_t i = 0u; i < vs->num_inline_samplers; ++i) {
        put_le32(p + off + 0,  vs->inline_sampler_srds[i][0]);
        put_le32(p + off + 4,  vs->inline_sampler_srds[i][1]);
        put_le32(p + off + 8,  vs->inline_sampler_srds[i][2]);
        put_le32(p + off + 12, vs->inline_sampler_srds[i][3]);
        off += kInlineSampWireSize;
    }
    for (uint32_t i = 0u; i < vs->code_dw; ++i) {
        put_le32(p + off, vs->code[i]);
        off += 4u;
    }
    if (disasm_len > 0u) {
        memcpy(p + off, vs->disasm, disasm_len);
    }
    return 0;
}

int deserialize_ps_payload(const uint8_t *p, uint32_t payload_size, ninpia_compiled_ps_t *out) {
    const uint32_t fixed_bytes            = kPsFixedWords * 4u;
    const uint32_t code_dw                = get_le32(p + 0);
    const uint32_t rsrc1                  = get_le32(p + 4);
    const uint32_t rsrc2                  = get_le32(p + 8);
    const uint32_t rsrc3                  = get_le32(p + 12);
    const uint32_t rsrc4                  = get_le32(p + 16);
    const uint32_t num_sgprs              = get_le32(p + 20);
    const uint32_t num_vgprs              = get_le32(p + 24);
    const uint32_t user_sgpr_count        = get_le32(p + 28);
    const uint32_t wave_size              = get_le32(p + 32);
    const uint32_t spi_ps_input_ena       = get_le32(p + 36);
    const uint32_t spi_ps_input_addr      = get_le32(p + 40);
    const uint32_t spi_ps_in_control      = get_le32(p + 44);
    const uint32_t num_ps_inputs          = get_le32(p + 48);
    const uint32_t spi_shader_col_format  = get_le32(p + 52);
    const uint32_t cb_shader_mask         = get_le32(p + 56);
    const uint32_t db_shader_control      = get_le32(p + 60);
    const uint32_t writes_mrt_mask        = get_le32(p + 64);
    const uint32_t sample_count           = get_le32(p + 68);
    const uint32_t scratch_bytes_per_wave = get_le32(p + 72);
    const uint32_t image_write_mask0      = get_le32(p + 76);
    const uint32_t image_write_mask1      = get_le32(p + 80);
    const uint32_t image_write_mask2      = get_le32(p + 84);
    const uint32_t image_write_mask3      = get_le32(p + 88);
    const uint32_t fb_fetch_mask          = get_le32(p + 92);
    const uint32_t num_inline_samplers    = get_le32(p + 96);
    const uint32_t bool_flags             = get_le32(p + 100);
    const uint32_t disasm_len             = get_le32(p + 104);
    const uint32_t spi_shader_z_format    = get_le32(p + 108);
    const uint32_t res_table_meta         = get_le32(p + 112);
    uint16_t res_table_bytes = 0u, res_table_tex_slots = 0u;

    if (code_dw == 0u ||
        num_ps_inputs > 32u ||
        num_inline_samplers > NINPIA_GFX_MAX_INLINE_SAMP_SLOTS ||
        (wave_size != 32u && wave_size != 64u) ||
        (sample_count != 1u && sample_count != 2u && sample_count != 4u && sample_count != 8u) ||
        num_vgprs == 0u || num_vgprs > 256u ||
        num_sgprs > 108u || user_sgpr_count > 16u ||
        (scratch_bytes_per_wave & 255u) != 0u ||
        scratch_bytes_per_wave > NINPIA_MAX_SCRATCH_BYTES_PER_WAVE ||
        ((scratch_bytes_per_wave != 0u) != ((rsrc2 & GFX11_RSRC2_SCRATCH_EN) != 0u)) ||
        fb_fetch_mask > 0xFFu ||
        spi_shader_z_format > 15u ||
        !valid_res_table_meta(res_table_meta, &res_table_bytes, &res_table_tex_slots) ||
        (bool_flags & ~0x3Fu) != 0u) {
        return EBADMSG;
    }

    uint64_t ps_in_bytes = 0, ismp_bytes = 0, code_bytes = 0;
    uint64_t total = fixed_bytes;
    if (!checked_mul_u64(num_ps_inputs, 4u, &ps_in_bytes) ||
        !checked_mul_u64(num_inline_samplers, kInlineSampWireSize, &ismp_bytes) ||
        !checked_mul_u64(code_dw, 4u, &code_bytes) ||
        !checked_add_u64(total, ps_in_bytes, &total) ||
        !checked_add_u64(total, ismp_bytes, &total) ||
        !checked_add_u64(total, code_bytes, &total) ||
        !checked_add_u64(total, disasm_len, &total) ||
        total != payload_size) {
        return EBADMSG;
    }

    uint32_t *code_copy = static_cast<uint32_t *>(malloc(static_cast<size_t>(code_bytes)));
    if (!code_copy) return ENOMEM;
    char *disasm_copy = nullptr;
    if (disasm_len > 0u) {
        disasm_copy = static_cast<char *>(malloc(static_cast<size_t>(disasm_len) + 1u));
        if (!disasm_copy) {
            free(code_copy);
            return ENOMEM;
        }
    }

    memset(out, 0, sizeof(*out));
    size_t off = fixed_bytes;
    for (uint32_t i = 0u; i < num_ps_inputs; ++i) {
        out->spi_ps_input_cntl[i] = get_le32(p + off);
        off += 4u;
    }
    for (uint32_t i = 0u; i < num_inline_samplers; ++i) {
        out->inline_sampler_srds[i][0] = get_le32(p + off + 0);
        out->inline_sampler_srds[i][1] = get_le32(p + off + 4);
        out->inline_sampler_srds[i][2] = get_le32(p + off + 8);
        out->inline_sampler_srds[i][3] = get_le32(p + off + 12);
        off += kInlineSampWireSize;
    }
    for (uint32_t i = 0u; i < code_dw; ++i) {
        code_copy[i] = get_le32(p + off);
        off += 4u;
    }
    if (disasm_len > 0u) {
        memcpy(disasm_copy, p + off, disasm_len);
        disasm_copy[disasm_len] = '\0';
    }

    out->code                   = code_copy;
    out->code_dw                = code_dw;
    out->rsrc1                  = rsrc1;
    out->rsrc2                  = rsrc2;
    out->rsrc3                  = rsrc3;
    out->rsrc4                  = rsrc4;
    out->num_sgprs              = num_sgprs;
    out->num_vgprs              = num_vgprs;
    out->user_sgpr_count        = user_sgpr_count;
    out->wave_size              = wave_size;
    out->spi_ps_input_ena       = spi_ps_input_ena;
    out->spi_ps_input_addr      = spi_ps_input_addr;
    out->spi_ps_in_control      = spi_ps_in_control;
    out->num_ps_inputs          = num_ps_inputs;
    out->spi_shader_z_format    = spi_shader_z_format;
    out->spi_shader_col_format  = spi_shader_col_format;
    out->cb_shader_mask         = cb_shader_mask;
    out->db_shader_control      = db_shader_control;
    out->writes_mrt_mask        = writes_mrt_mask;
    out->sample_count           = sample_count;
    out->scratch_bytes_per_wave = scratch_bytes_per_wave;
    out->image_write_mask[0]    = image_write_mask0;
    out->image_write_mask[1]    = image_write_mask1;
    out->image_write_mask[2]    = image_write_mask2;
    out->image_write_mask[3]    = image_write_mask3;
    out->fb_fetch_mask          = static_cast<uint8_t>(fb_fetch_mask);
    out->num_inline_samplers    = num_inline_samplers;
    out->writes_color0          = (bool_flags & kPsFlagWritesColor0) != 0u;
    out->uses_textures          = (bool_flags & kPsFlagUsesTextures) != 0u;
    out->uses_fb_fetch          = (bool_flags & kPsFlagUsesFbFetch) != 0u;
    out->uses_images            = (bool_flags & kPsFlagUsesImages) != 0u;
    out->dual_src_blend         = (bool_flags & kPsFlagDualSrcBlend) != 0u;
    out->writes_memory          = (bool_flags & kPsFlagWritesMemory) != 0u;
    out->res_table_bytes        = res_table_bytes;
    out->res_table_tex_slots    = res_table_tex_slots;
    out->from_cache             = true;
    out->disasm                 = disasm_copy;
    return 0;
}

int serialize_ps_payload(const ninpia_compiled_ps_t *ps, std::vector<uint8_t> &payload) {
    if (!ps || !ps->code || ps->code_dw == 0u ||
        ps->num_ps_inputs > 32u ||
        ps->num_inline_samplers > NINPIA_GFX_MAX_INLINE_SAMP_SLOTS) {
        return EINVAL;
    }
    const size_t disasm_len = ps->disasm ? strlen(ps->disasm) : 0u;
    const uint32_t fixed_bytes = kPsFixedWords * 4u;
    uint64_t ps_in_bytes = 0, ismp_bytes = 0, code_bytes = 0;
    uint64_t payload_u64 = fixed_bytes;
    if (!checked_mul_u64(ps->num_ps_inputs, 4u, &ps_in_bytes) ||
        !checked_mul_u64(ps->num_inline_samplers, kInlineSampWireSize, &ismp_bytes) ||
        !checked_mul_u64(ps->code_dw, 4u, &code_bytes) ||
        !checked_add_u64(payload_u64, ps_in_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, ismp_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, code_bytes, &payload_u64) ||
        !checked_add_u64(payload_u64, disasm_len, &payload_u64) ||
        payload_u64 > NINPIA_SHADER_CACHE_MAX_PAYLOAD) {
        return EOVERFLOW;
    }

    payload.assign(static_cast<size_t>(payload_u64), 0u);
    uint8_t *p = payload.data();
    uint32_t bool_flags = 0u;
    if (ps->writes_color0)  bool_flags |= kPsFlagWritesColor0;
    if (ps->uses_textures)  bool_flags |= kPsFlagUsesTextures;
    if (ps->uses_fb_fetch)  bool_flags |= kPsFlagUsesFbFetch;
    if (ps->uses_images)    bool_flags |= kPsFlagUsesImages;
    if (ps->dual_src_blend) bool_flags |= kPsFlagDualSrcBlend;
    if (ps->writes_memory)  bool_flags |= kPsFlagWritesMemory;

    put_le32(p + 0,  ps->code_dw);
    put_le32(p + 4,  ps->rsrc1);
    put_le32(p + 8,  ps->rsrc2);
    put_le32(p + 12, ps->rsrc3);
    put_le32(p + 16, ps->rsrc4);
    put_le32(p + 20, ps->num_sgprs);
    put_le32(p + 24, ps->num_vgprs);
    put_le32(p + 28, ps->user_sgpr_count);
    put_le32(p + 32, ps->wave_size ? ps->wave_size : 64u);
    put_le32(p + 36, ps->spi_ps_input_ena);
    put_le32(p + 40, ps->spi_ps_input_addr);
    put_le32(p + 44, ps->spi_ps_in_control);
    put_le32(p + 48, ps->num_ps_inputs);
    put_le32(p + 52, ps->spi_shader_col_format);
    put_le32(p + 56, ps->cb_shader_mask);
    put_le32(p + 60, ps->db_shader_control);
    put_le32(p + 64, ps->writes_mrt_mask);
    put_le32(p + 68, ps->sample_count ? ps->sample_count : 1u);
    put_le32(p + 72, ps->scratch_bytes_per_wave);
    put_le32(p + 76, ps->image_write_mask[0]);
    put_le32(p + 80, ps->image_write_mask[1]);
    put_le32(p + 84, ps->image_write_mask[2]);
    put_le32(p + 88, ps->image_write_mask[3]);
    put_le32(p + 92, ps->fb_fetch_mask);
    put_le32(p + 96, ps->num_inline_samplers);
    put_le32(p + 100, bool_flags);
    put_le32(p + 104, static_cast<uint32_t>(disasm_len));
    put_le32(p + 108, ps->spi_shader_z_format);
    put_le32(p + 112, pack_res_table_meta(ps->res_table_bytes, ps->res_table_tex_slots));

    size_t off = fixed_bytes;
    for (uint32_t i = 0u; i < ps->num_ps_inputs; ++i) {
        put_le32(p + off, ps->spi_ps_input_cntl[i]);
        off += 4u;
    }
    for (uint32_t i = 0u; i < ps->num_inline_samplers; ++i) {
        put_le32(p + off + 0,  ps->inline_sampler_srds[i][0]);
        put_le32(p + off + 4,  ps->inline_sampler_srds[i][1]);
        put_le32(p + off + 8,  ps->inline_sampler_srds[i][2]);
        put_le32(p + off + 12, ps->inline_sampler_srds[i][3]);
        off += kInlineSampWireSize;
    }
    for (uint32_t i = 0u; i < ps->code_dw; ++i) {
        put_le32(p + off, ps->code[i]);
        off += 4u;
    }
    if (disasm_len > 0u) {
        memcpy(p + off, ps->disasm, disasm_len);
    }
    return 0;
}

} // namespace

extern "C" int ninpia_shader_cache_serialize_vs(uint32_t chip_id,
                                             const ninpia_compiled_vs_t *vs,
                                             uint8_t **out_blob,
                                             size_t *out_len) {
    try {
        std::vector<uint8_t> payload;
        int rc = serialize_vs_payload(vs, payload);
        if (rc != 0) return rc;
        return pack_header_and_payload(NINPIA_GFX_VS_CACHE_MAGIC, NINPIA_GFX_CACHE_VERSION,
                                       chip_id, 0u, payload, out_blob, out_len);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_deserialize_vs(const uint8_t *blob,
                                               size_t len,
                                               uint32_t chip_id,
                                               ninpia_compiled_vs_t *out) {
    if (!out) return EINVAL;
    try {
        const uint8_t *p = nullptr;
        uint32_t psz = 0u;
        int rc = verify_header_and_payload(blob, len, NINPIA_GFX_VS_CACHE_MAGIC,
                                           NINPIA_GFX_CACHE_VERSION, chip_id,
                                           kVsFixedWords * 4u, &p, &psz);
        if (rc != 0) return rc;
        return deserialize_vs_payload(p, psz, out);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_load_vs(const char *cache_dir,
                                        const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                        uint32_t chip_id,
                                        ninpia_compiled_vs_t *out) {
    if (!out) return EINVAL;
    if (!cache_dir || cache_dir[0] == '\0') return ENOENT;
    if (!valid_hex64(hex)) return EINVAL;

    try {
        std::vector<uint8_t> payload;
        int rc = read_verified_cache_blob(cache_dir, hex, NINPIA_GFX_VS_CACHE_MAGIC,
                                          NINPIA_GFX_CACHE_VERSION, chip_id,
                                          kVsFixedWords * 4u, payload);
        if (rc != 0) return rc;
        return deserialize_vs_payload(payload.data(), static_cast<uint32_t>(payload.size()), out);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_store_vs(const char *cache_dir,
                                         const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                         uint32_t chip_id,
                                         const ninpia_compiled_vs_t *vs) {
    if (!cache_dir || cache_dir[0] == '\0') return 0;
    if (!valid_hex64(hex)) return EINVAL;
    try {
        std::vector<uint8_t> payload;
        int rc = serialize_vs_payload(vs, payload);
        if (rc != 0) return rc;
        return write_atomic_cache_blob(cache_dir, hex, NINPIA_GFX_VS_CACHE_MAGIC,
                                       NINPIA_GFX_CACHE_VERSION, chip_id, 0u, payload);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_serialize_ps(uint32_t chip_id,
                                             const ninpia_compiled_ps_t *ps,
                                             uint8_t **out_blob,
                                             size_t *out_len) {
    try {
        std::vector<uint8_t> payload;
        int rc = serialize_ps_payload(ps, payload);
        if (rc != 0) return rc;
        return pack_header_and_payload(NINPIA_GFX_PS_CACHE_MAGIC, NINPIA_GFX_CACHE_VERSION,
                                       chip_id, 0u, payload, out_blob, out_len);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_deserialize_ps(const uint8_t *blob,
                                               size_t len,
                                               uint32_t chip_id,
                                               ninpia_compiled_ps_t *out) {
    if (!out) return EINVAL;
    try {
        const uint8_t *p = nullptr;
        uint32_t psz = 0u;
        int rc = verify_header_and_payload(blob, len, NINPIA_GFX_PS_CACHE_MAGIC,
                                           NINPIA_GFX_CACHE_VERSION, chip_id,
                                           kPsFixedWords * 4u, &p, &psz);
        if (rc != 0) return rc;
        return deserialize_ps_payload(p, psz, out);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_load_ps(const char *cache_dir,
                                        const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                        uint32_t chip_id,
                                        ninpia_compiled_ps_t *out) {
    if (!out) return EINVAL;
    if (!cache_dir || cache_dir[0] == '\0') return ENOENT;
    if (!valid_hex64(hex)) return EINVAL;

    try {
        std::vector<uint8_t> payload;
        int rc = read_verified_cache_blob(cache_dir, hex, NINPIA_GFX_PS_CACHE_MAGIC,
                                          NINPIA_GFX_CACHE_VERSION, chip_id,
                                          kPsFixedWords * 4u, payload);
        if (rc != 0) return rc;
        return deserialize_ps_payload(payload.data(), static_cast<uint32_t>(payload.size()), out);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_shader_cache_store_ps(const char *cache_dir,
                                         const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                                         uint32_t chip_id,
                                         const ninpia_compiled_ps_t *ps) {
    if (!cache_dir || cache_dir[0] == '\0') return 0;
    if (!valid_hex64(hex)) return EINVAL;
    try {
        std::vector<uint8_t> payload;
        int rc = serialize_ps_payload(ps, payload);
        if (rc != 0) return rc;
        return write_atomic_cache_blob(cache_dir, hex, NINPIA_GFX_PS_CACHE_MAGIC,
                                       NINPIA_GFX_CACHE_VERSION, chip_id, 0u, payload);
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" void ninpia_binary_archive_free_entries(ninpia_archive_entry_t *entries,
                                                size_t num_entries) {
    if (!entries) return;
    for (size_t i = 0u; i < num_entries; ++i) {
        free(entries[i].blob);
    }
    free(entries);
}

extern "C" int ninpia_binary_archive_save_file(const char *path,
                                            uint32_t chip_id,
                                            const ninpia_archive_entry_t *entries,
                                            size_t num_entries) {
    if (!path || path[0] == '\0') return EINVAL;
    if (num_entries > NINPIA_BIN_ARCHIVE_MAX_ENTRIES) return E2BIG;
    if (num_entries > 0u && !entries) return EINVAL;

    try {
        uint64_t payload_u64 = 0u;
        for (size_t i = 0u; i < num_entries; ++i) {
            if (!valid_hex64(entries[i].key_hex)) return EINVAL;
            if (!entries[i].blob || entries[i].blob_len == 0u ||
                entries[i].blob_len > NINPIA_SHADER_CACHE_MAX_PAYLOAD) {
                return EINVAL;
            }
            if (!checked_add_u64(payload_u64, 68u, &payload_u64) ||
                !checked_add_u64(payload_u64, entries[i].blob_len, &payload_u64) ||
                payload_u64 > NINPIA_BIN_ARCHIVE_MAX_TOTAL) {
                return EOVERFLOW;
            }
        }

        std::vector<uint8_t> payload(static_cast<size_t>(payload_u64));
        size_t off = 0u;
        for (size_t i = 0u; i < num_entries; ++i) {
            memcpy(payload.data() + off, entries[i].key_hex, NINPIA_SHADER_CACHE_HEX_LEN);
            off += NINPIA_SHADER_CACHE_HEX_LEN;
            put_le32(payload.data() + off, static_cast<uint32_t>(entries[i].blob_len));
            off += 4u;
            memcpy(payload.data() + off, entries[i].blob, entries[i].blob_len);
            off += entries[i].blob_len;
        }

        uint8_t hdr[kHeaderSize];
        memset(hdr, 0, sizeof(hdr));
        put_le32(hdr + 0,  NINPIA_BIN_ARCHIVE_MAGIC);
        put_le32(hdr + 4,  NINPIA_BIN_ARCHIVE_VERSION);
        put_le32(hdr + 8,  chip_id);
        put_le32(hdr + 12, static_cast<uint32_t>(payload.size()));
        put_le32(hdr + 16, static_cast<uint32_t>(num_entries));
        sha256_compute(payload.data(), payload.size(), hdr + 32);

        int rc = ensure_parent_dirs(path, strlen(path));
        if (rc != 0) return rc;

        std::string dir(path);
        const size_t slash = dir.rfind('/');
        if (slash != std::string::npos) {
            dir.resize(slash);
        } else {
            dir = ".";
        }
        std::string tmp_path = dir + "/.phxba.XXXXXX";
        const int fd = mkstemp(tmp_path.data());
        if (fd < 0) return errno;

        rc = write_all(fd, hdr, kHeaderSize);
        if (rc == 0 && !payload.empty()) rc = write_all(fd, payload.data(), payload.size());
        if (rc == 0 && fsync(fd) != 0) rc = errno;
        if (close(fd) != 0 && rc == 0) rc = errno;
        if (rc != 0) {
            unlink(tmp_path.c_str());
            return rc;
        }
        if (rename(tmp_path.c_str(), path) != 0) {
            rc = errno;
            unlink(tmp_path.c_str());
            return rc;
        }
        return 0;
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}

extern "C" int ninpia_binary_archive_load_file(const char *path,
                                            uint32_t chip_id,
                                            ninpia_archive_entry_t **out_entries,
                                            size_t *out_num_entries) {
    if (!out_entries || !out_num_entries) return EINVAL;
    *out_entries = nullptr;
    *out_num_entries = 0u;
    if (!path || path[0] == '\0') return EINVAL;

    try {
        const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return errno;

        struct stat st{};
        if (fstat(fd, &st) != 0) {
            int rc = errno;
            close(fd);
            return rc;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kHeaderSize)) {
            close(fd);
            return EBADMSG;
        }

        uint8_t hdr[kHeaderSize];
        int rc = read_all(fd, hdr, kHeaderSize);
        if (rc != 0) {
            close(fd);
            return rc;
        }

        const uint32_t magic        = get_le32(hdr + 0);
        const uint32_t version      = get_le32(hdr + 4);
        const uint32_t hdr_chip     = get_le32(hdr + 8);
        const uint32_t payload_size = get_le32(hdr + 12);
        const uint32_t num_entries  = get_le32(hdr + 16);
        const uint32_t rsv0         = get_le32(hdr + 20);
        const uint32_t rsv1         = get_le32(hdr + 24);
        const uint32_t rsv2         = get_le32(hdr + 28);
        const uint8_t *hdr_sha      = hdr + 32;

        if (magic != NINPIA_BIN_ARCHIVE_MAGIC ||
            version != NINPIA_BIN_ARCHIVE_VERSION ||
            hdr_chip != chip_id ||
            num_entries > NINPIA_BIN_ARCHIVE_MAX_ENTRIES ||
            payload_size > NINPIA_BIN_ARCHIVE_MAX_TOTAL ||
            rsv0 != 0u || rsv1 != 0u || rsv2 != 0u ||
            static_cast<uint64_t>(st.st_size) != static_cast<uint64_t>(kHeaderSize) + payload_size) {
            close(fd);
            return EBADMSG;
        }

        std::vector<uint8_t> payload(payload_size);
        if (payload_size > 0u) {
            rc = read_all(fd, payload.data(), payload_size);
            close(fd);
            if (rc != 0) return rc;
        } else {
            close(fd);
        }

        uint8_t computed_sha[32];
        sha256_compute(payload.data(), payload.size(), computed_sha);
        if (timingsafe_bcmp(computed_sha, hdr_sha, sizeof(computed_sha)) != 0) {
            return EBADMSG;
        }

        if (num_entries == 0u) {
            return (payload_size == 0u) ? 0 : EBADMSG;
        }

        auto *arr = static_cast<ninpia_archive_entry_t *>(
            calloc(num_entries, sizeof(ninpia_archive_entry_t)));
        if (!arr) return ENOMEM;

        size_t off = 0u;
        for (uint32_t i = 0u; i < num_entries; ++i) {
            if (payload.size() - off < 68u) {
                ninpia_binary_archive_free_entries(arr, i);
                return EBADMSG;
            }
            memcpy(arr[i].key_hex, payload.data() + off, NINPIA_SHADER_CACHE_HEX_LEN);
            arr[i].key_hex[NINPIA_SHADER_CACHE_HEX_LEN] = '\0';
            off += NINPIA_SHADER_CACHE_HEX_LEN;
            if (!valid_hex64(arr[i].key_hex)) {
                ninpia_binary_archive_free_entries(arr, i);
                return EBADMSG;
            }
            const uint32_t blen = get_le32(payload.data() + off);
            off += 4u;
            if (blen == 0u || blen > NINPIA_SHADER_CACHE_MAX_PAYLOAD || (payload.size() - off) < blen) {
                ninpia_binary_archive_free_entries(arr, i);
                return EBADMSG;
            }
            arr[i].blob = static_cast<uint8_t *>(malloc(blen));
            if (!arr[i].blob) {
                ninpia_binary_archive_free_entries(arr, i);
                return ENOMEM;
            }
            memcpy(arr[i].blob, payload.data() + off, blen);
            arr[i].blob_len = blen;
            off += blen;
        }

        if (off != payload.size()) {
            ninpia_binary_archive_free_entries(arr, num_entries);
            return EBADMSG;
        }

        *out_entries = arr;
        *out_num_entries = num_entries;
        return 0;
    } catch (const std::bad_alloc &) {
        return ENOMEM;
    } catch (...) {
        return EIO;
    }
}
