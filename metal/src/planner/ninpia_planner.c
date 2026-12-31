/*
 * ninpia_planner.c — O(1) GPU resource hazard tracker and transient linear ring
 *                 sub-allocator for NinpiaMetal (GFX11.0.3 / Phoenix).
 */

#include "ninpia_metal/ninpia_planner.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "ninpia_metal/gfx11_regs.h"

/* --------------------------------------------------------------------------
 * Hash table helpers
 * -------------------------------------------------------------------------- */
static inline uint64_t ninpia_hash_res_id(uint64_t x)
{
    /* SplitMix64 finalizer */
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static size_t ninpia_next_pow2(size_t n)
{
    if (n <= NINPIA_PLANNER_DEFAULT_CAP) {
        return NINPIA_PLANNER_DEFAULT_CAP;
    }
    const size_t max_pow2 = ((size_t)1u) << (sizeof(size_t) * 8u - 1u);
    if (n > max_pow2) {
        return 0u;
    }
    size_t p = NINPIA_PLANNER_DEFAULT_CAP;
    while (p < n) {
        p <<= 1;
    }
    return p;
}

/* Overflow-safe floor(capacity * 0.65) = floor(capacity * 13 / 20). */
static size_t ninpia_max_load(size_t capacity)
{
    return (capacity / 20u) * 13u + ((capacity % 20u) * 13u) / 20u;
}

static ninpia_hazard_entry_t *ninpia_find_slot(ninpia_hazard_entry_t *entries,
                                         size_t capacity, uint64_t res_id)
{
    const size_t mask = capacity - 1u;
    size_t idx = (size_t)(ninpia_hash_res_id(res_id) & (uint64_t)mask);
    while (entries[idx].res_id != 0u && entries[idx].res_id != res_id) {
        idx = (idx + 1u) & mask;
    }
    return &entries[idx];
}

static int ninpia_planner_grow(ninpia_hazard_tracker_t *t)
{
    if (t->capacity > SIZE_MAX / 2u) {
        return ENOMEM;
    }
    const size_t new_cap = t->capacity * 2u;
    if (new_cap > SIZE_MAX / sizeof(ninpia_hazard_entry_t)) {
        return ENOMEM;
    }

    ninpia_hazard_entry_t *new_entries =
        (ninpia_hazard_entry_t *)calloc(new_cap, sizeof(ninpia_hazard_entry_t));
    if (new_entries == NULL) {
        return ENOMEM;
    }

    for (size_t i = 0u; i < t->capacity; i++) {
        if (t->entries[i].res_id != 0u) {
            ninpia_hazard_entry_t *dst =
                ninpia_find_slot(new_entries, new_cap, t->entries[i].res_id);
            *dst = t->entries[i];
        }
    }

    free(t->entries);
    t->entries  = new_entries;
    t->capacity = new_cap;
    return 0;
}

/* --------------------------------------------------------------------------
 * Hazard computation helpers
 * -------------------------------------------------------------------------- */
static uint32_t ninpia_producer_flush(uint32_t prev_writes)
{
    uint32_t b = NINPIA_BARRIER_NONE;
    if (prev_writes & NINPIA_USAGE_CS_WRITE) {
        b |= NINPIA_BARRIER_CS_PARTIAL_FLUSH;
    }
    if (prev_writes & NINPIA_USAGE_CB_WRITE) {
        b |= NINPIA_BARRIER_CB_FLUSH_INV;
    }
    if (prev_writes & NINPIA_USAGE_DB_WRITE) {
        b |= NINPIA_BARRIER_DB_FLUSH_INV;
    }
    if (prev_writes & NINPIA_USAGE_DMA_WRITE) {
        b |= NINPIA_BARRIER_DMA_SYNC;
    }
    return b;
}

static uint32_t ninpia_reader_drain(uint32_t prev_reads)
{
    uint32_t b = NINPIA_BARRIER_NONE;
    if (prev_reads & NINPIA_USAGE_CS_READ) {
        b |= NINPIA_BARRIER_CS_PARTIAL_FLUSH;
    }
    if (prev_reads & (NINPIA_USAGE_VS_READ | NINPIA_USAGE_PS_READ)) {
        b |= NINPIA_BARRIER_PS_PARTIAL_FLUSH;
    }
    if (prev_reads & NINPIA_USAGE_DMA_READ) {
        b |= NINPIA_BARRIER_DMA_SYNC;
    }
    return b;
}

static uint32_t ninpia_write_engine_mask(uint32_t writes)
{
    uint32_t m = 0u;
    if (writes & NINPIA_USAGE_CS_WRITE) {
        m |= (1u << 0);
    }
    if (writes & NINPIA_USAGE_CB_WRITE) {
        m |= (1u << 1);
    }
    if (writes & NINPIA_USAGE_DB_WRITE) {
        m |= (1u << 2);
    }
    if (writes & NINPIA_USAGE_DMA_WRITE) {
        m |= (1u << 3);
    }
    if (writes & NINPIA_USAGE_HOST_WRITE) {
        m |= (1u << 4);
    }
    return m;
}

static uint32_t ninpia_compute_barrier(uint32_t prev_writes, uint32_t prev_reads,
                                    uint32_t next_usage)
{
    const uint32_t next_reads    = next_usage & NINPIA_USAGE_ALL_READS;
    const uint32_t next_writes   = next_usage & NINPIA_USAGE_ALL_WRITES;
    const uint32_t gpu_writes    = NINPIA_USAGE_CS_WRITE | NINPIA_USAGE_CB_WRITE |
                                   NINPIA_USAGE_DB_WRITE | NINPIA_USAGE_DMA_WRITE;
    const uint32_t target_writes = NINPIA_USAGE_CB_WRITE | NINPIA_USAGE_DB_WRITE;

    /* RAR: no prior write and read-only next usage -> zero barriers. */
    if (prev_writes == 0u && next_writes == 0u) {
        return NINPIA_BARRIER_NONE;
    }

    uint32_t b = NINPIA_BARRIER_NONE;

    /* RAW: prior write -> next read. */
    if (prev_writes != 0u && next_reads != 0u) {
        b |= ninpia_producer_flush(prev_writes);
        b |= NINPIA_BARRIER_GCR_INV_L0_L1;
        if (prev_writes & NINPIA_USAGE_HOST_WRITE) {
            b |= NINPIA_BARRIER_GCR_INV_L2;
        }
    }

    /* WAW: prior write -> next write. */
    if (prev_writes != 0u && next_writes != 0u) {
        b |= ninpia_producer_flush(prev_writes);
        const uint32_t prev_gpu = prev_writes & gpu_writes;
        const uint32_t next_gpu = next_writes & gpu_writes;
        const bool engine_switch =
            ninpia_write_engine_mask(prev_writes) !=
            ninpia_write_engine_mask(next_writes);
        if (prev_gpu != 0u && engine_switch) {
            b |= NINPIA_BARRIER_GCR_WB_L2;
        }
        if ((prev_writes & NINPIA_USAGE_HOST_WRITE) && next_gpu != 0u) {
            b |= NINPIA_BARRIER_GCR_INV_L2 | NINPIA_BARRIER_GCR_INV_L0_L1;
        } else if (prev_gpu != 0u && (next_writes & target_writes) &&
                   engine_switch) {
            b |= NINPIA_BARRIER_GCR_INV_L0_L1;
        }
    }

    /* WAR: prior read -> next write. */
    if (prev_reads != 0u && next_writes != 0u) {
        b |= ninpia_reader_drain(prev_reads);
        if (next_writes & target_writes) {
            b |= NINPIA_BARRIER_GCR_INV_L0_L1;
        }
    }

    return b;
}

/* --------------------------------------------------------------------------
 * Hazard tracker public API
 * -------------------------------------------------------------------------- */
int ninpia_planner_init(ninpia_hazard_tracker_t *t, size_t initial_cap)
{
    if (t == NULL) {
        return EINVAL;
    }
    memset(t, 0, sizeof(*t));

    const size_t cap = ninpia_next_pow2(initial_cap);
    if (cap == 0u) {
        return EINVAL;
    }
    if (cap > SIZE_MAX / sizeof(ninpia_hazard_entry_t)) {
        return ENOMEM;
    }

    ninpia_hazard_entry_t *entries =
        (ninpia_hazard_entry_t *)calloc(cap, sizeof(ninpia_hazard_entry_t));
    if (entries == NULL) {
        return ENOMEM;
    }

    t->entries     = entries;
    t->capacity    = cap;
    t->count       = 0u;
    t->initialized = true;
    return 0;
}

void ninpia_planner_destroy(ninpia_hazard_tracker_t *t)
{
    if (t == NULL) {
        return;
    }
    free(t->entries);
    memset(t, 0, sizeof(*t));
}

void ninpia_planner_reset(ninpia_hazard_tracker_t *t)
{
    if (t == NULL || !t->initialized || t->entries == NULL) {
        return;
    }
    memset(t->entries, 0, t->capacity * sizeof(ninpia_hazard_entry_t));
    t->count = 0u;
}

int ninpia_planner_transition(ninpia_hazard_tracker_t *t, uint64_t res_id,
                           uint32_t next_usage, uint32_t *out_barrier)
{
    if (t == NULL || !t->initialized || t->entries == NULL ||
        out_barrier == NULL) {
        return EINVAL;
    }
    if (res_id == 0u || next_usage == 0u ||
        (next_usage & ~NINPIA_USAGE_ALL_MASK) != 0u) {
        return EINVAL;
    }

    ninpia_hazard_entry_t *entry = ninpia_find_slot(t->entries, t->capacity, res_id);
    if (entry->res_id == 0u) {
        if (t->count >= ninpia_max_load(t->capacity)) {
            int err = ninpia_planner_grow(t);
            if (err != 0) {
                return err;
            }
            entry = ninpia_find_slot(t->entries, t->capacity, res_id);
        }
        entry->res_id      = res_id;
        entry->last_writes = next_usage & NINPIA_USAGE_ALL_WRITES;
        entry->last_reads  = next_usage & NINPIA_USAGE_ALL_READS;
        t->count++;
        *out_barrier = NINPIA_BARRIER_NONE;
        return 0;
    }

    const uint32_t barrier =
        ninpia_compute_barrier(entry->last_writes, entry->last_reads, next_usage);
    const uint32_t next_reads  = next_usage & NINPIA_USAGE_ALL_READS;
    const uint32_t next_writes = next_usage & NINPIA_USAGE_ALL_WRITES;

    if (next_writes != 0u) {
        /* Write resets tracked prior reads/writes to the new usage. */
        entry->last_writes = next_writes;
        entry->last_reads  = next_reads;
    } else if (entry->last_writes != 0u) {
        /* Prior write was flushed by RAW; preserve any undrained prior readers
         * from earlier combined R+W transitions (e.g. CB_WRITE|PS_READ -> CS_READ). */
        entry->last_writes = 0u;
        entry->last_reads |= next_reads;
    } else {
        /* RAR: accumulate read mask. */
        entry->last_reads |= next_reads;
    }

    *out_barrier = barrier;
    return 0;
}

size_t ninpia_planner_entry_count(const ninpia_hazard_tracker_t *t)
{
    if (t == NULL || !t->initialized) {
        return 0u;
    }
    return t->count;
}

uint32_t ninpia_planner_barrier_to_gcr_cntl(uint32_t barrier)
{
    uint32_t gcr = 0u;
    if (barrier & NINPIA_BARRIER_GCR_INV_L0_L1) {
        gcr |= GFX11_GCR_GLK_INV | GFX11_GCR_GLV_INV | GFX11_GCR_GL1_INV;
    }
    if (barrier & NINPIA_BARRIER_GCR_WB_L2) {
        gcr |= GFX11_GCR_GL2_WB;
    }
    if (barrier & NINPIA_BARRIER_GCR_INV_L2) {
        gcr |= GFX11_GCR_GL2_INV;
    }
    return gcr & GFX11_GCR_CNTL_MASK;
}

/* --------------------------------------------------------------------------
 * Transient linear ring sub-allocator public API
 * -------------------------------------------------------------------------- */
int ninpia_ring_init(ninpia_ring_alloc_t *r, void *cpu_base, uint64_t gpu_va,
                  size_t size_bytes)
{
    if (r == NULL || cpu_base == NULL || size_bytes == 0u) {
        return EINVAL;
    }
    if ((uint64_t)size_bytes > UINT64_MAX - gpu_va) {
        return EINVAL;
    }
    if (size_bytes > UINTPTR_MAX - (uintptr_t)cpu_base) {
        return EINVAL;
    }

    r->cpu_base   = (uint8_t *)cpu_base;
    r->gpu_va     = gpu_va;
    r->size_bytes = size_bytes;
    r->offset     = 0u;
    return 0;
}

void ninpia_ring_reset(ninpia_ring_alloc_t *r)
{
    if (r == NULL) {
        return;
    }
    r->offset = 0u;
}

size_t ninpia_ring_used(const ninpia_ring_alloc_t *r)
{
    if (r == NULL) {
        return 0u;
    }
    return r->offset;
}

size_t ninpia_ring_remaining(const ninpia_ring_alloc_t *r)
{
    if (r == NULL || r->offset > r->size_bytes) {
        return 0u;
    }
    return r->size_bytes - r->offset;
}

int ninpia_ring_alloc(ninpia_ring_alloc_t *r, size_t bytes, size_t align,
                   void **out_cpu, uint64_t *out_gpu_va)
{
    if (r == NULL || r->cpu_base == NULL || out_cpu == NULL ||
        out_gpu_va == NULL) {
        return EINVAL;
    }
    if (r->offset > r->size_bytes || bytes == 0u) {
        return EINVAL;
    }
    if (align < 4u || align > 4096u || (align & (align - 1u)) != 0u) {
        return EINVAL;
    }

    /* Safe: init verified gpu_va + size_bytes <= UINT64_MAX and offset <= size_bytes. */
    const uint64_t cur_va = r->gpu_va + (uint64_t)r->offset;
    const size_t   rem    = (size_t)(cur_va & (uint64_t)(align - 1u));
    const size_t   pad    = (rem == 0u) ? 0u : (align - rem);

    const size_t avail = r->size_bytes - r->offset;
    if (pad > avail || bytes > (avail - pad)) {
        return ENOSPC;
    }

    const size_t aligned_off = r->offset + pad;
    *out_cpu    = r->cpu_base + aligned_off;
    *out_gpu_va = r->gpu_va + (uint64_t)aligned_off;
    r->offset   = aligned_off + bytes;
    return 0;
}
