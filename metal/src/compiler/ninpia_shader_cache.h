/*
 * ninpia_shader_cache.h — Atomic POSIX SHA-256 disk cache (.phxaco) for compiled
 *                      AMD GFX11.0.3 (RDNA3 / Phoenix) compute shaders.
 */
#ifndef NINPIA_SHADER_CACHE_H
#define NINPIA_SHADER_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ninpia_metal/ninpia_compiler.h"
#include "ninpia_metal/ninpia_gfx_compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_SHADER_CACHE_VERSION 8u
#define NINPIA_GFX_VS_CACHE_MAGIC   0x50485653u /* 'PHVS' */
#define NINPIA_GFX_PS_CACHE_MAGIC   0x50485053u /* 'PHPS' */
#define NINPIA_GFX_CACHE_VERSION    8u
#define NINPIA_BIN_ARCHIVE_MAGIC    0x41424850u /* 'PHBA' */
#define NINPIA_BIN_ARCHIVE_VERSION  1u
#define NINPIA_SHADER_CACHE_HEX_LEN 64u
#define NINPIA_SHADER_CACHE_MAX_PAYLOAD (64u * 1024u * 1024u)
#define NINPIA_BIN_ARCHIVE_MAX_ENTRIES  65536u
#define NINPIA_BIN_ARCHIVE_MAX_TOTAL    (512u * 1024u * 1024u)

typedef struct ninpia_cache_key_desc {
    const char             *compiler_rev;
    uint32_t                chip_id;
    uint32_t                compile_flags;
    uint32_t                workgroup_size[3];
    const ninpia_func_const_t *func_consts;
    size_t                  num_func_consts;
    const uint8_t          *func_sha256; /* 32 bytes */
    const char             *func_name;   /* optional, may be NULL */
} ninpia_cache_key_desc_t;

/* Compute canonical SHA-256 cache key (32 raw bytes and 64-char lowercase hex).
 * Returns 0 on success, positive errno on failure. */
int ninpia_shader_cache_compute_key(const ninpia_cache_key_desc_t *desc,
                                 uint8_t out_digest[32],
                                 char out_hex[NINPIA_SHADER_CACHE_HEX_LEN + 1]);

/* Build sharded cache file path: <cache_dir>/<h01>/<h23>/<hex64>.phxaco.
 * Returns 0 on success, positive errno on failure. */
int ninpia_shader_cache_path(const char *cache_dir,
                          const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                          char *out_path,
                          size_t out_cap);

/* Load and fully validate a cached shader entry (magic, version, chip_id,
 * overflow-safe bounds, SHA-256 over payload).
 * Returns 0 on cache hit (out->from_cache = true), ENOENT if disabled/missing,
 * or another positive errno on corruption/error. */
int ninpia_shader_cache_load(const char *cache_dir,
                          const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                          uint32_t chip_id,
                          ninpia_compiled_shader_t *out);

/* Atomically serialize and write a compiled shader entry to the disk cache
 * via mkstemp + write loop + fsync + close + rename.
 * If cache_dir == NULL, returns 0 (cache disabled).
 * Returns 0 on success, positive errno on failure. */
int ninpia_shader_cache_store(const char *cache_dir,
                           const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                           uint32_t chip_id,
                           uint32_t flags,
                           const ninpia_compiled_shader_t *shader);

/* Load / atomically store compiled GFX11 NGG vertex shaders (.phxaco). */
int ninpia_shader_cache_load_vs(const char *cache_dir,
                             const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                             uint32_t chip_id,
                             ninpia_compiled_vs_t *out);

int ninpia_shader_cache_store_vs(const char *cache_dir,
                              const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                              uint32_t chip_id,
                              const ninpia_compiled_vs_t *vs);

/* Load / atomically store compiled GFX11 pixel shaders (.phxaco). */
int ninpia_shader_cache_load_ps(const char *cache_dir,
                             const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                             uint32_t chip_id,
                             ninpia_compiled_ps_t *out);

int ninpia_shader_cache_store_ps(const char *cache_dir,
                              const char hex[NINPIA_SHADER_CACHE_HEX_LEN + 1],
                              uint32_t chip_id,
                              const ninpia_compiled_ps_t *ps);

/* M10B: In-memory verified .phxaco blob serialize/deserialize (shared by disk cache & MTLBinaryArchive).
 * Output buffers from serialize_* are malloc()-allocated and freed by caller via free(). */
int ninpia_shader_cache_serialize_compute(uint32_t chip_id,
                                       uint32_t flags,
                                       const ninpia_compiled_shader_t *shader,
                                       uint8_t **out_blob,
                                       size_t *out_len);
int ninpia_shader_cache_deserialize_compute(const uint8_t *blob,
                                         size_t len,
                                         uint32_t chip_id,
                                         ninpia_compiled_shader_t *out);

int ninpia_shader_cache_serialize_vs(uint32_t chip_id,
                                  const ninpia_compiled_vs_t *vs,
                                  uint8_t **out_blob,
                                  size_t *out_len);
int ninpia_shader_cache_deserialize_vs(const uint8_t *blob,
                                    size_t len,
                                    uint32_t chip_id,
                                    ninpia_compiled_vs_t *out);

int ninpia_shader_cache_serialize_ps(uint32_t chip_id,
                                  const ninpia_compiled_ps_t *ps,
                                  uint8_t **out_blob,
                                  size_t *out_len);
int ninpia_shader_cache_deserialize_ps(const uint8_t *blob,
                                    size_t len,
                                    uint32_t chip_id,
                                    ninpia_compiled_ps_t *out);

/* M10B: Atomic SHA-256 verified PHBA binary archive file I/O (backing NinpiaMTLBinaryArchive). */
typedef struct ninpia_archive_entry {
    char     key_hex[NINPIA_SHADER_CACHE_HEX_LEN + 1];
    uint8_t *blob;
    size_t   blob_len;
} ninpia_archive_entry_t;

int ninpia_binary_archive_save_file(const char *path,
                                 uint32_t chip_id,
                                 const ninpia_archive_entry_t *entries,
                                 size_t num_entries);

int ninpia_binary_archive_load_file(const char *path,
                                 uint32_t chip_id,
                                 ninpia_archive_entry_t **out_entries,
                                 size_t *out_num_entries);

void ninpia_binary_archive_free_entries(ninpia_archive_entry_t *entries,
                                     size_t num_entries);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NINPIA_SHADER_CACHE_H */
