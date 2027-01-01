/*
 * ninpia_compiler.h — Public C11/C++20 ABI for NinpiaMetal AIR -> NIR -> ACO
 * compute shader compiler targeting AMD Phoenix (GFX11.0.3 / RDNA3).
 */
#ifndef NINPIA_METAL_COMPILER_H
#define NINPIA_METAL_COMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_SHADER_CACHE_MAGIC    0x50485843u /* 'PHXC' */
#define NINPIA_COMPILER_CHIP_GFX1103 0x000b0001u
#define NINPIA_MAX_BUF_SLOTS             32u
#define NINPIA_MAX_SHADER_BINDINGS      192u
#define NINPIA_MAX_INLINE_SAMPLERS       16u
#define NINPIA_MAX_STAGE_IN_ATTRS        31u
#define NINPIA_MAX_SCRATCH_BYTES_PER_WAVE (2u * 1024u * 1024u)
#define NINPIA_COMPILER_ERROR_CAP        256u

typedef enum ninpia_stage_in_step {
    NINPIA_CS_STEP_CONSTANT       = 0u,
    NINPIA_CS_STEP_GRID_X         = 1u,
    NINPIA_CS_STEP_GRID_Y         = 2u,
    NINPIA_CS_STEP_GRID_X_INDEXED = 3u,
    NINPIA_CS_STEP_GRID_Y_INDEXED = 4u,
} ninpia_stage_in_step_t;

typedef struct ninpia_stage_in_attr {
    uint32_t location;     /* [[attribute(location)]] 0..30 */
    uint32_t buffer_index; /* res_table buffer slot 0..31 */
    uint32_t offset;       /* byte offset within record */
    uint32_t stride;       /* byte stride between records */
    uint32_t step_rate;    /* 0 treated as 1 */
    uint32_t format;       /* ninpia_vertex_format_t numeric value (1..51) */
    uint32_t step_func;    /* ninpia_stage_in_step_t */
} ninpia_stage_in_attr_t;

typedef struct ninpia_compute_stage_in_desc {
    ninpia_stage_in_attr_t attrs[NINPIA_MAX_STAGE_IN_ATTRS];
    uint32_t num_attrs;
    uint32_t index_type;         /* 0=none, 1=uint16, 2=uint32 */
    uint32_t index_buffer_index; /* res_table buffer slot 0..31 for *Indexed steps */
} ninpia_compute_stage_in_desc_t;

typedef struct ninpia_compiler ninpia_compiler_t;

typedef struct ninpia_func_const {
    uint32_t index;
    uint32_t size;
    const uint8_t *data;
} ninpia_func_const_t;

typedef struct ninpia_linked_func {
    const char             *link_name;       /* visible/specialized name called from shader */
    const char             *entry_name;      /* original symbol inside mtlb */
    const uint8_t          *mtlb;            /* metallib blob containing entry_name */
    size_t                  mtlb_size;
    const ninpia_func_const_t *func_consts;     /* optional function constants */
    size_t                  num_func_consts;
    const uint8_t          *mtlb_sha256;     /* optional precomputed 32-byte SHA-256 of AIR MTLB slice */
} ninpia_linked_func_t;

typedef bool (*ninpia_archive_lookup_fn)(void *ctx,
                                      const char key_hex[65],
                                      uint8_t **out_blob,
                                      size_t *out_len);
typedef void (*ninpia_archive_store_fn)(void *ctx,
                                     const char key_hex[65],
                                     const uint8_t *blob,
                                     size_t len);

typedef struct ninpia_compile_opts {
    bool allow_fp16;
    bool capture_disasm;
    bool capture_nir;
    bool bypass_cache;
    bool partial_tg;
    uint32_t workgroup_size[3];
    const ninpia_func_const_t *func_consts;
    size_t num_func_consts;
    const ninpia_linked_func_t *linked_funcs;
    size_t num_linked_funcs;
    /* M10B: Optional MTLBinaryArchive lookup/record hooks. */
    ninpia_archive_lookup_fn archive_lookup;
    void *archive_lookup_ctx;
    ninpia_archive_store_fn archive_store;
    void *archive_store_ctx;
    bool fail_on_archive_miss;
    /* v73: Optional Metal compute [[stage_in]] descriptor (MTLStageInputOutputDescriptor). */
    const ninpia_compute_stage_in_desc_t *stage_in_desc;
} ninpia_compile_opts_t;

typedef enum ninpia_bind_kind {
    NINPIA_BIND_BUFFER_DEVICE   = 1u,
    NINPIA_BIND_CONSTANT        = 2u,
    NINPIA_BIND_THREADGROUP     = 3u,
    NINPIA_BIND_TEXTURE         = 4u,
    NINPIA_BIND_SAMPLER         = 5u,
    NINPIA_BIND_INLINE_SAMPLER  = 6u,
    NINPIA_BIND_ARGUMENT_BUFFER = 8u,
} ninpia_bind_kind_t;

typedef struct ninpia_binding_desc {
    uint32_t metal_index;
    uint32_t kind;
    uint32_t access_flags;
    uint32_t type_size;
} ninpia_binding_desc_t;

typedef struct ninpia_compiled_shader {
    uint32_t *code;
    uint32_t code_dw;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t num_sgprs;
    uint32_t num_vgprs;
    uint32_t lds_bytes;
    uint32_t scratch_bytes_per_wave;
    uint32_t wave_size;
    uint32_t user_sgpr_count;
    bool has_tgid_x;
    bool has_tgid_y;
    bool has_tgid_z;
    bool uses_fp16;
    bool uses_shared_mem;
    bool has_barrier;
    bool uses_textures;
    bool uses_images;
    bool from_cache;
    bool is_object;
    uint32_t payload_size;
    uint32_t imageblock_stride;
    uint16_t res_table_bytes;
    uint16_t res_table_tex_slots;
    bool uses_global_size;
    ninpia_binding_desc_t bindings[NINPIA_MAX_SHADER_BINDINGS];
    uint32_t num_bindings;
    /* Precomputed O(1) texture binding masks for hot compute dispatch & IOSurface write scan. */
    uint64_t tex_found_mask[2];
    uint64_t tex_read_mask[2];
    uint64_t tex_write_mask[2];
    uint32_t inline_sampler_srds[NINPIA_MAX_INLINE_SAMPLERS][4];
    uint32_t num_inline_samplers;
    char *disasm;
    char *nir_text;
    char error_msg[NINPIA_COMPILER_ERROR_CAP];
} ninpia_compiled_shader_t;

static inline void ninpia_shader_populate_tex_masks(ninpia_compiled_shader_t *sh)
{
    if (!sh) return;
    sh->tex_found_mask[0] = 0ull;
    sh->tex_found_mask[1] = 0ull;
    sh->tex_read_mask[0] = 0ull;
    sh->tex_read_mask[1] = 0ull;
    sh->tex_write_mask[0] = 0ull;
    sh->tex_write_mask[1] = 0ull;
    uint8_t acc_by_slot[128] = {0};
    const uint32_t n = (sh->num_bindings < NINPIA_MAX_SHADER_BINDINGS)
                           ? sh->num_bindings
                           : NINPIA_MAX_SHADER_BINDINGS;
    for (uint32_t i = 0u; i < n; ++i) {
        if (sh->bindings[i].kind != NINPIA_BIND_TEXTURE) continue;
        const uint32_t ti = sh->bindings[i].metal_index;
        if (ti >= 128u) continue;
        sh->tex_found_mask[ti >> 6] |= (1ull << (ti & 63u));
        acc_by_slot[ti] |= (uint8_t)(sh->bindings[i].access_flags & 0xFFu);
    }
    for (uint32_t ti = 0u; ti < 128u; ++ti) {
        if (((sh->tex_found_mask[ti >> 6] >> (ti & 63u)) & 1ull) == 0ull) continue;
        const uint8_t acc = acc_by_slot[ti];
        if (acc == 0u || (acc & 1u) != 0u) {
            sh->tex_read_mask[ti >> 6] |= (1ull << (ti & 63u));
        }
        if ((acc & 2u) != 0u) {
            sh->tex_write_mask[ti >> 6] |= (1ull << (ti & 63u));
        }
    }
}

/*
 * Create a compiler instance. Passing cache_dir == NULL disables the disk cache.
 */
ninpia_compiler_t *ninpia_compiler_create(const char *cache_dir);

/*
 * Destroy a compiler instance (safe to call with NULL).
 */
void ninpia_compiler_destroy(ninpia_compiler_t *c);

/*
 * Compile a compute entry point named func_name from a Metal library blob.
 * Returns 0 on success, non-zero on failure (with out->error_msg populated).
 * Caller must release resources via ninpia_compiled_shader_free(out).
 */
int ninpia_compile_metallib_compute(ninpia_compiler_t *c,
                                 const uint8_t *mtlb,
                                 size_t mtlb_size,
                                 const char *func_name,
                                 const ninpia_compile_opts_t *opts,
                                 ninpia_compiled_shader_t *out);

/*
 * Compile a compute entry point with optional companion MTLDynamicLibrary
 * metallib blobs (e.g. *_dy.metallib) searched for unresolved symbols.
 * Existing callers may continue using ninpia_compile_metallib_compute().
 */
int ninpia_compile_metallib_compute_v2(ninpia_compiler_t *c,
                                    const uint8_t *mtlb,
                                    size_t mtlb_size,
                                    const char *func_name,
                                    const ninpia_compile_opts_t *opts,
                                    const uint8_t *const *extra_mtlbs,
                                    const size_t *extra_mtlb_lens,
                                    uint32_t num_extra_mtlbs,
                                    ninpia_compiled_shader_t *out);

/* M9D: Compile an Apple AIR [[object]] shader to GFX11 Compute ISA. */
int ninpia_compile_metallib_object(ninpia_compiler_t *c,
                                const uint8_t *mtlb,
                                size_t mtlb_size,
                                const char *func_name,
                                const ninpia_compile_opts_t *opts,
                                const uint8_t *const *extra_mtlbs,
                                const size_t *extra_mtlb_lens,
                                uint32_t num_extra_mtlbs,
                                ninpia_compiled_shader_t *out);

/*
 * Free heap allocations inside a ninpia_compiled_shader_t and zero the struct.
 * Safe to call with NULL or an already-freed struct.
 */
void ninpia_compiled_shader_free(ninpia_compiled_shader_t *s);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NINPIA_METAL_COMPILER_H */
