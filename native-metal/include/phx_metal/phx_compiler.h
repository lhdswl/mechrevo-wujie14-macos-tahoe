/*
 * phx_compiler.h — Public C11/C++20 ABI for PhxNativeMetal AIR -> NIR -> ACO
 * compute shader compiler targeting AMD Phoenix (GFX11.0.3 / RDNA3).
 */
#ifndef PHX_METAL_COMPILER_H
#define PHX_METAL_COMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PHX_SHADER_CACHE_MAGIC    0x50485843u /* 'PHXC' */
#define PHX_COMPILER_CHIP_GFX1103 0x000b0001u
#define PHX_MAX_BUF_SLOTS             32u
#define PHX_MAX_SHADER_BINDINGS      192u
#define PHX_MAX_INLINE_SAMPLERS       16u
#define PHX_MAX_SCRATCH_BYTES_PER_WAVE (2u * 1024u * 1024u)
#define PHX_COMPILER_ERROR_CAP        256u

typedef struct phx_compiler phx_compiler_t;

typedef struct phx_func_const {
    uint32_t index;
    uint32_t size;
    const uint8_t *data;
} phx_func_const_t;

typedef struct phx_linked_func {
    const char             *link_name;       /* visible/specialized name called from shader */
    const char             *entry_name;      /* original symbol inside mtlb */
    const uint8_t          *mtlb;            /* metallib blob containing entry_name */
    size_t                  mtlb_size;
    const phx_func_const_t *func_consts;     /* optional function constants */
    size_t                  num_func_consts;
} phx_linked_func_t;

typedef struct phx_compile_opts {
    bool allow_fp16;
    bool capture_disasm;
    bool capture_nir;
    bool bypass_cache;
    uint32_t workgroup_size[3];
    const phx_func_const_t *func_consts;
    size_t num_func_consts;
    const phx_linked_func_t *linked_funcs;
    size_t num_linked_funcs;
} phx_compile_opts_t;

typedef enum phx_bind_kind {
    PHX_BIND_BUFFER_DEVICE   = 1u,
    PHX_BIND_CONSTANT        = 2u,
    PHX_BIND_THREADGROUP     = 3u,
    PHX_BIND_TEXTURE         = 4u,
    PHX_BIND_SAMPLER         = 5u,
    PHX_BIND_INLINE_SAMPLER  = 6u,
    PHX_BIND_ARGUMENT_BUFFER = 8u,
} phx_bind_kind_t;

typedef struct phx_binding_desc {
    uint32_t metal_index;
    uint32_t kind;
    uint32_t access_flags;
    uint32_t type_size;
} phx_binding_desc_t;

typedef struct phx_compiled_shader {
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
    phx_binding_desc_t bindings[PHX_MAX_SHADER_BINDINGS];
    uint32_t num_bindings;
    uint32_t inline_sampler_srds[PHX_MAX_INLINE_SAMPLERS][4];
    uint32_t num_inline_samplers;
    char *disasm;
    char *nir_text;
    char error_msg[PHX_COMPILER_ERROR_CAP];
} phx_compiled_shader_t;

/*
 * Create a compiler instance. Passing cache_dir == NULL disables the disk cache.
 */
phx_compiler_t *phx_compiler_create(const char *cache_dir);

/*
 * Destroy a compiler instance (safe to call with NULL).
 */
void phx_compiler_destroy(phx_compiler_t *c);

/*
 * Compile a compute entry point named func_name from a Metal library blob.
 * Returns 0 on success, non-zero on failure (with out->error_msg populated).
 * Caller must release resources via phx_compiled_shader_free(out).
 */
int phx_compile_metallib_compute(phx_compiler_t *c,
                                 const uint8_t *mtlb,
                                 size_t mtlb_size,
                                 const char *func_name,
                                 const phx_compile_opts_t *opts,
                                 phx_compiled_shader_t *out);

/*
 * Compile a compute entry point with optional companion MTLDynamicLibrary
 * metallib blobs (e.g. *_dy.metallib) searched for unresolved symbols.
 * Existing callers may continue using phx_compile_metallib_compute().
 */
int phx_compile_metallib_compute_v2(phx_compiler_t *c,
                                    const uint8_t *mtlb,
                                    size_t mtlb_size,
                                    const char *func_name,
                                    const phx_compile_opts_t *opts,
                                    const uint8_t *const *extra_mtlbs,
                                    const size_t *extra_mtlb_lens,
                                    uint32_t num_extra_mtlbs,
                                    phx_compiled_shader_t *out);

/* M9D: Compile an Apple AIR [[object]] shader to GFX11 Compute ISA. */
int phx_compile_metallib_object(phx_compiler_t *c,
                                const uint8_t *mtlb,
                                size_t mtlb_size,
                                const char *func_name,
                                const phx_compile_opts_t *opts,
                                const uint8_t *const *extra_mtlbs,
                                const size_t *extra_mtlb_lens,
                                uint32_t num_extra_mtlbs,
                                phx_compiled_shader_t *out);

/*
 * Free heap allocations inside a phx_compiled_shader_t and zero the struct.
 * Safe to call with NULL or an already-freed struct.
 */
void phx_compiled_shader_free(phx_compiled_shader_t *s);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PHX_METAL_COMPILER_H */
