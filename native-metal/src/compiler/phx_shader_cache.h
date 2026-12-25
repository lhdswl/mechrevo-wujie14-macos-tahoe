/*
 * phx_shader_cache.h — Atomic POSIX SHA-256 disk cache (.phxaco) for compiled
 *                      AMD GFX11.0.3 (RDNA3 / Phoenix) compute shaders.
 */
#ifndef PHX_SHADER_CACHE_H
#define PHX_SHADER_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "phx_metal/phx_compiler.h"
#include "phx_metal/phx_gfx_compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PHX_SHADER_CACHE_VERSION 5u
#define PHX_GFX_VS_CACHE_MAGIC   0x50485653u /* 'PHVS' */
#define PHX_GFX_PS_CACHE_MAGIC   0x50485053u /* 'PHPS' */
#define PHX_GFX_CACHE_VERSION    4u
#define PHX_SHADER_CACHE_HEX_LEN 64u
#define PHX_SHADER_CACHE_MAX_PAYLOAD (64u * 1024u * 1024u)

typedef struct phx_cache_key_desc {
    const char             *compiler_rev;
    uint32_t                chip_id;
    uint32_t                compile_flags;
    uint32_t                workgroup_size[3];
    const phx_func_const_t *func_consts;
    size_t                  num_func_consts;
    const uint8_t          *func_sha256; /* 32 bytes */
    const char             *func_name;   /* optional, may be NULL */
} phx_cache_key_desc_t;

/* Compute canonical SHA-256 cache key (32 raw bytes and 64-char lowercase hex).
 * Returns 0 on success, positive errno on failure. */
int phx_shader_cache_compute_key(const phx_cache_key_desc_t *desc,
                                 uint8_t out_digest[32],
                                 char out_hex[PHX_SHADER_CACHE_HEX_LEN + 1]);

/* Build sharded cache file path: <cache_dir>/<h01>/<h23>/<hex64>.phxaco.
 * Returns 0 on success, positive errno on failure. */
int phx_shader_cache_path(const char *cache_dir,
                          const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                          char *out_path,
                          size_t out_cap);

/* Load and fully validate a cached shader entry (magic, version, chip_id,
 * overflow-safe bounds, SHA-256 over payload).
 * Returns 0 on cache hit (out->from_cache = true), ENOENT if disabled/missing,
 * or another positive errno on corruption/error. */
int phx_shader_cache_load(const char *cache_dir,
                          const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                          uint32_t chip_id,
                          phx_compiled_shader_t *out);

/* Atomically serialize and write a compiled shader entry to the disk cache
 * via mkstemp + write loop + fsync + close + rename.
 * If cache_dir == NULL, returns 0 (cache disabled).
 * Returns 0 on success, positive errno on failure. */
int phx_shader_cache_store(const char *cache_dir,
                           const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                           uint32_t chip_id,
                           uint32_t flags,
                           const phx_compiled_shader_t *shader);

/* Load / atomically store compiled GFX11 NGG vertex shaders (.phxaco). */
int phx_shader_cache_load_vs(const char *cache_dir,
                             const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                             uint32_t chip_id,
                             phx_compiled_vs_t *out);

int phx_shader_cache_store_vs(const char *cache_dir,
                              const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                              uint32_t chip_id,
                              const phx_compiled_vs_t *vs);

/* Load / atomically store compiled GFX11 pixel shaders (.phxaco). */
int phx_shader_cache_load_ps(const char *cache_dir,
                             const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                             uint32_t chip_id,
                             phx_compiled_ps_t *out);

int phx_shader_cache_store_ps(const char *cache_dir,
                              const char hex[PHX_SHADER_CACHE_HEX_LEN + 1],
                              uint32_t chip_id,
                              const phx_compiled_ps_t *ps);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PHX_SHADER_CACHE_H */
