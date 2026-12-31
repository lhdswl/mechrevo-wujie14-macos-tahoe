/*
 * ninpia_planner.h — O(1) GPU resource hazard tracker and transient linear ring
 *                 sub-allocator for NinpiaMetal (GFX11.0.3 / Phoenix).
 *
 * Return values follow POSIX errno conventions (0 on success, positive errno
 * on failure).
 */
#ifndef NINPIA_METAL_PLANNER_H
#define NINPIA_METAL_PLANNER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Resource usage bitmask
 * -------------------------------------------------------------------------- */
typedef enum ninpia_usage {
    NINPIA_USAGE_NONE       = 0u,
    NINPIA_USAGE_CS_READ    = 1u << 0,
    NINPIA_USAGE_CS_WRITE   = 1u << 1,
    NINPIA_USAGE_VS_READ    = 1u << 2,
    NINPIA_USAGE_PS_READ    = 1u << 3,
    NINPIA_USAGE_CB_WRITE   = 1u << 4,
    NINPIA_USAGE_DB_WRITE   = 1u << 5,
    NINPIA_USAGE_DMA_READ   = 1u << 6,
    NINPIA_USAGE_DMA_WRITE  = 1u << 7,
    NINPIA_USAGE_HOST_WRITE = 1u << 8,
} ninpia_usage_t;

#define NINPIA_USAGE_ALL_READS                                                     \
    (NINPIA_USAGE_CS_READ | NINPIA_USAGE_VS_READ | NINPIA_USAGE_PS_READ |                \
     NINPIA_USAGE_DMA_READ)

#define NINPIA_USAGE_ALL_WRITES                                                    \
    (NINPIA_USAGE_CS_WRITE | NINPIA_USAGE_CB_WRITE | NINPIA_USAGE_DB_WRITE |             \
     NINPIA_USAGE_DMA_WRITE | NINPIA_USAGE_HOST_WRITE)

#define NINPIA_USAGE_ALL_MASK (NINPIA_USAGE_ALL_READS | NINPIA_USAGE_ALL_WRITES)

/* --------------------------------------------------------------------------
 * Emitted pipeline / cache barrier bitmask
 * -------------------------------------------------------------------------- */
typedef enum ninpia_barrier {
    NINPIA_BARRIER_NONE             = 0u,
    NINPIA_BARRIER_CS_PARTIAL_FLUSH = 1u << 0,
    NINPIA_BARRIER_PS_PARTIAL_FLUSH = 1u << 1,
    NINPIA_BARRIER_CB_FLUSH_INV     = 1u << 2,
    NINPIA_BARRIER_DB_FLUSH_INV     = 1u << 3,
    NINPIA_BARRIER_GCR_INV_L0_L1    = 1u << 4,
    NINPIA_BARRIER_GCR_WB_L2        = 1u << 5,
    NINPIA_BARRIER_GCR_INV_L2       = 1u << 6,
    NINPIA_BARRIER_DMA_SYNC         = 1u << 7,
} ninpia_barrier_t;

/* --------------------------------------------------------------------------
 * O(1) open-addressed hazard tracker (linear probing, power-of-two table,
 * load factor <= 0.65).
 * -------------------------------------------------------------------------- */
#define NINPIA_PLANNER_DEFAULT_CAP 64u

typedef struct ninpia_hazard_entry {
    uint64_t res_id;      /* 0 indicates an empty slot */
    uint32_t last_writes; /* active un-flushed write usages */
    uint32_t last_reads;  /* accumulated read usages since last write */
} ninpia_hazard_entry_t;

typedef struct ninpia_hazard_tracker {
    ninpia_hazard_entry_t *entries;
    size_t capacity;
    size_t count;
    bool   initialized;
} ninpia_hazard_tracker_t;

/*
 * Initialize the hazard tracker. `initial_cap == 0` selects the default (64);
 * smaller non-zero values are raised to 64 and rounded up to a power of two.
 * Returns 0 on success, EINVAL on NULL/overflow, ENOMEM on allocation failure.
 */
int ninpia_planner_init(ninpia_hazard_tracker_t *t, size_t initial_cap);

/* Free backing storage and zero the tracker. Safe on NULL/uninitialized. */
void ninpia_planner_destroy(ninpia_hazard_tracker_t *t);

/* Clear all tracked entries for the next command buffer without freeing. */
void ninpia_planner_reset(ninpia_hazard_tracker_t *t);

/*
 * Record a transition of `res_id` to `next_usage` and output the minimal
 * required `ninpia_barrier_t` bitmask in `*out_barrier`.
 * Rejects NULL args, uninitialized tracker, `res_id == 0`, `next_usage == 0`,
 * or unknown usage bits with EINVAL. Returns ENOMEM if table growth fails.
 */
int ninpia_planner_transition(ninpia_hazard_tracker_t *t, uint64_t res_id,
                           uint32_t next_usage, uint32_t *out_barrier);

/* Return number of tracked resources (0 if NULL or uninitialized). */
size_t ninpia_planner_entry_count(const ninpia_hazard_tracker_t *t);

/* Map NINPIA_BARRIER_GCR_* flags to verified GFX11 GCR_CNTL bits (gfx11_regs.h). */
uint32_t ninpia_planner_barrier_to_gcr_cntl(uint32_t barrier);

/* --------------------------------------------------------------------------
 * Transient linear sub-allocator over a GPU-visible BO
 * -------------------------------------------------------------------------- */
typedef struct ninpia_ring_alloc {
    uint8_t *cpu_base;
    uint64_t gpu_va;
    size_t   size_bytes;
    size_t   offset;
} ninpia_ring_alloc_t;

/*
 * Initialize a linear ring sub-allocator covering [gpu_va, gpu_va+size_bytes).
 * Rejects NULL `r`/`cpu_base`, `size_bytes == 0`, or address overflow (EINVAL).
 */
int ninpia_ring_init(ninpia_ring_alloc_t *r, void *cpu_base, uint64_t gpu_va,
                  size_t size_bytes);

/* Reset allocation cursor back to 0 without touching the backing buffer. */
void ninpia_ring_reset(ninpia_ring_alloc_t *r);

size_t ninpia_ring_used(const ninpia_ring_alloc_t *r);
size_t ninpia_ring_remaining(const ninpia_ring_alloc_t *r);

/*
 * Sub-allocate `bytes` (> 0) aligned to `align` (power of two in [4, 4096]).
 * Alignment is guaranteed for `*out_gpu_va`. Returns 0 on success, EINVAL on
 * bad arguments, ENOSPC on exhaustion without advancing `r->offset`.
 */
int ninpia_ring_alloc(ninpia_ring_alloc_t *r, size_t bytes, size_t align,
                   void **out_cpu, uint64_t *out_gpu_va);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_PLANNER_H */
