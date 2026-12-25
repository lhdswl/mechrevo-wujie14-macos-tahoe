/*
 * phx_planner.h — O(1) GPU resource hazard tracker and transient linear ring
 *                 sub-allocator for PhxNativeMetal (GFX11.0.3 / Phoenix).
 *
 * Return values follow POSIX errno conventions (0 on success, positive errno
 * on failure).
 */
#ifndef PHX_METAL_PLANNER_H
#define PHX_METAL_PLANNER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Resource usage bitmask
 * -------------------------------------------------------------------------- */
typedef enum phx_usage {
    PHX_USAGE_NONE       = 0u,
    PHX_USAGE_CS_READ    = 1u << 0,
    PHX_USAGE_CS_WRITE   = 1u << 1,
    PHX_USAGE_VS_READ    = 1u << 2,
    PHX_USAGE_PS_READ    = 1u << 3,
    PHX_USAGE_CB_WRITE   = 1u << 4,
    PHX_USAGE_DB_WRITE   = 1u << 5,
    PHX_USAGE_DMA_READ   = 1u << 6,
    PHX_USAGE_DMA_WRITE  = 1u << 7,
    PHX_USAGE_HOST_WRITE = 1u << 8,
} phx_usage_t;

#define PHX_USAGE_ALL_READS                                                     \
    (PHX_USAGE_CS_READ | PHX_USAGE_VS_READ | PHX_USAGE_PS_READ |                \
     PHX_USAGE_DMA_READ)

#define PHX_USAGE_ALL_WRITES                                                    \
    (PHX_USAGE_CS_WRITE | PHX_USAGE_CB_WRITE | PHX_USAGE_DB_WRITE |             \
     PHX_USAGE_DMA_WRITE | PHX_USAGE_HOST_WRITE)

#define PHX_USAGE_ALL_MASK (PHX_USAGE_ALL_READS | PHX_USAGE_ALL_WRITES)

/* --------------------------------------------------------------------------
 * Emitted pipeline / cache barrier bitmask
 * -------------------------------------------------------------------------- */
typedef enum phx_barrier {
    PHX_BARRIER_NONE             = 0u,
    PHX_BARRIER_CS_PARTIAL_FLUSH = 1u << 0,
    PHX_BARRIER_PS_PARTIAL_FLUSH = 1u << 1,
    PHX_BARRIER_CB_FLUSH_INV     = 1u << 2,
    PHX_BARRIER_DB_FLUSH_INV     = 1u << 3,
    PHX_BARRIER_GCR_INV_L0_L1    = 1u << 4,
    PHX_BARRIER_GCR_WB_L2        = 1u << 5,
    PHX_BARRIER_GCR_INV_L2       = 1u << 6,
    PHX_BARRIER_DMA_SYNC         = 1u << 7,
} phx_barrier_t;

/* --------------------------------------------------------------------------
 * O(1) open-addressed hazard tracker (linear probing, power-of-two table,
 * load factor <= 0.65).
 * -------------------------------------------------------------------------- */
#define PHX_PLANNER_DEFAULT_CAP 64u

typedef struct phx_hazard_entry {
    uint64_t res_id;      /* 0 indicates an empty slot */
    uint32_t last_writes; /* active un-flushed write usages */
    uint32_t last_reads;  /* accumulated read usages since last write */
} phx_hazard_entry_t;

typedef struct phx_hazard_tracker {
    phx_hazard_entry_t *entries;
    size_t capacity;
    size_t count;
    bool   initialized;
} phx_hazard_tracker_t;

/*
 * Initialize the hazard tracker. `initial_cap == 0` selects the default (64);
 * smaller non-zero values are raised to 64 and rounded up to a power of two.
 * Returns 0 on success, EINVAL on NULL/overflow, ENOMEM on allocation failure.
 */
int phx_planner_init(phx_hazard_tracker_t *t, size_t initial_cap);

/* Free backing storage and zero the tracker. Safe on NULL/uninitialized. */
void phx_planner_destroy(phx_hazard_tracker_t *t);

/* Clear all tracked entries for the next command buffer without freeing. */
void phx_planner_reset(phx_hazard_tracker_t *t);

/*
 * Record a transition of `res_id` to `next_usage` and output the minimal
 * required `phx_barrier_t` bitmask in `*out_barrier`.
 * Rejects NULL args, uninitialized tracker, `res_id == 0`, `next_usage == 0`,
 * or unknown usage bits with EINVAL. Returns ENOMEM if table growth fails.
 */
int phx_planner_transition(phx_hazard_tracker_t *t, uint64_t res_id,
                           uint32_t next_usage, uint32_t *out_barrier);

/* Return number of tracked resources (0 if NULL or uninitialized). */
size_t phx_planner_entry_count(const phx_hazard_tracker_t *t);

/* Map PHX_BARRIER_GCR_* flags to verified GFX11 GCR_CNTL bits (gfx11_regs.h). */
uint32_t phx_planner_barrier_to_gcr_cntl(uint32_t barrier);

/* --------------------------------------------------------------------------
 * Transient linear sub-allocator over a GPU-visible BO
 * -------------------------------------------------------------------------- */
typedef struct phx_ring_alloc {
    uint8_t *cpu_base;
    uint64_t gpu_va;
    size_t   size_bytes;
    size_t   offset;
} phx_ring_alloc_t;

/*
 * Initialize a linear ring sub-allocator covering [gpu_va, gpu_va+size_bytes).
 * Rejects NULL `r`/`cpu_base`, `size_bytes == 0`, or address overflow (EINVAL).
 */
int phx_ring_init(phx_ring_alloc_t *r, void *cpu_base, uint64_t gpu_va,
                  size_t size_bytes);

/* Reset allocation cursor back to 0 without touching the backing buffer. */
void phx_ring_reset(phx_ring_alloc_t *r);

size_t phx_ring_used(const phx_ring_alloc_t *r);
size_t phx_ring_remaining(const phx_ring_alloc_t *r);

/*
 * Sub-allocate `bytes` (> 0) aligned to `align` (power of two in [4, 4096]).
 * Alignment is guaranteed for `*out_gpu_va`. Returns 0 on success, EINVAL on
 * bad arguments, ENOSPC on exhaustion without advancing `r->offset`.
 */
int phx_ring_alloc(phx_ring_alloc_t *r, size_t bytes, size_t align,
                   void **out_cpu, uint64_t *out_gpu_va);

#ifdef __cplusplus
}
#endif

#endif /* PHX_METAL_PLANNER_H */
