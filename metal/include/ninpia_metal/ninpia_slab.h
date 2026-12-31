/*
 * ninpia_slab.h — Thread-safe userspace slab sub-allocator for NinpiaMetal.
 *
 * Packs small MTLBuffers, small MTLTextures, and shader ISAs into 4 MiB
 * backing BOs so real apps (e.g. VideoFusion / Jianying) with >4,096 live
 * GPU objects never exhaust NinpiaKMD.kext's NINPIAN_MAX_BOS handle table.
 *
 * LOCK DISCIPLINE: alloc_bo and free_bo callbacks are NEVER invoked while
 * holding pool->lock, preventing deadlocks when alloc_bo triggers cache
 * reclamation (ENOSPC / ENOMEM retry).
 */

#ifndef NINPIA_SLAB_H
#define NINPIA_SLAB_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ninpia_metal/ninpia_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ninpia_slab_pool ninpia_slab_pool_t;
typedef struct ninpia_slab ninpia_slab_t;

typedef struct ninpia_slab_pool_cfg {
    uint64_t slab_size;        /* Backing BO size in bytes (e.g. 4 MiB) */
    uint64_t max_alloc_size;   /* Largest sub-allocation served (e.g. 256 KiB) */
    uint64_t min_align;        /* Minimum power-of-2 alignment (e.g. 256) */
    uint64_t slab_align;       /* Alignment requested for backing BOs (e.g. 65536) */
    uint32_t max_slabs;        /* Hard cap on live backing BOs per pool */
    uint32_t max_idle_slabs;   /* Empty slabs retained before auto-eviction */
    bool require_low_va;       /* Require entire [va, va+size-1] < 4 GiB */
    bool require_cpu_map;      /* Require backing BO cpu_ptr != NULL */
    int (*alloc_bo)(void *ctx, uint64_t size, uint64_t align, ninpia_bo_t **out_bo);
    void (*free_bo)(void *ctx, ninpia_bo_t *bo);
    void *ctx;
} ninpia_slab_pool_cfg_t;

struct ninpia_slab_pool {
    pthread_mutex_t lock;
    bool lock_init;
    ninpia_slab_pool_cfg_t cfg;
    ninpia_slab_t **slabs;
    uint32_t num_slabs;
    uint32_t cap_slabs;
    uint64_t next_slab_id;
    uint64_t total_live_allocs;
    uint64_t total_live_bytes;
    uint64_t total_quarantined_bytes;
};

typedef struct ninpia_slab_alloc {
    ninpia_slab_pool_t *pool; /* NULL if standalone or freed */
    ninpia_bo_t *bo;
    uint64_t offset;
    uint64_t size;         /* Rounded up to pool min_align */
    uint64_t gpu_va;       /* Canonical GPU VA (bo->gpu_va + offset) */
    void *cpu_ptr;         /* bo->cpu_ptr + offset, or NULL */
    uint64_t slab_id;      /* Unique monotonic slab identifier */
} ninpia_slab_alloc_t;

int ninpia_slab_pool_init(ninpia_slab_pool_t *pool, const ninpia_slab_pool_cfg_t *cfg);
void ninpia_slab_pool_destroy(ninpia_slab_pool_t *pool);

int ninpia_slab_alloc(ninpia_slab_pool_t *pool,
                   uint64_t size,
                   uint64_t align,
                   ninpia_slab_alloc_t *out);

void ninpia_slab_free(ninpia_slab_alloc_t *alloc, bool quarantine);

/* Frees all slabs with live_count == 0 && quarantined_bytes == 0.
 * Returns number of backing BOs released. */
uint32_t ninpia_slab_pool_reclaim_idle(ninpia_slab_pool_t *pool);

/* Releases quarantined slabs whose live_count == 0 once GPU timeout recovery has
 * confirmed the hardware is idle / past the timeout fence (prevents permanent leak). */
uint32_t ninpia_slab_pool_reclaim_quarantined(ninpia_slab_pool_t *pool);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_SLAB_H */
