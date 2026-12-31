/*
 * ninpia_slab.c — Thread-safe userspace slab sub-allocator for NinpiaMetal.
 */

#include "ninpia_metal/ninpia_slab.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct ninpia_slab_range {
    uint64_t off;
    uint64_t len;
} ninpia_slab_range_t;

struct ninpia_slab {
    uint64_t slab_id;
    ninpia_bo_t *bo;
    uint64_t base_va;
    void *cpu_base;
    uint64_t size;
    uint64_t live_bytes;
    uint64_t quarantined_bytes;
    uint32_t live_count;
    ninpia_slab_range_t *free_ranges;
    uint32_t num_free;
    uint32_t cap_free;
};

static inline bool is_pow2_u64(uint64_t v)
{
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

static inline uint64_t round_up_u64(uint64_t v, uint64_t align)
{
    return (v + align - 1ull) & ~(align - 1ull);
}

static inline uint64_t canonical_va(uint64_t va)
{
    if (va & (1ull << 47)) {
        return va | 0xFFFF000000000000ull;
    }
    return va & 0x0000FFFFFFFFFFFFull;
}

static bool slab_bo_valid(const ninpia_slab_pool_cfg_t *cfg, const ninpia_bo_t *bo)
{
    if (!bo || bo->size < cfg->slab_size) {
        return false;
    }
    if (cfg->require_cpu_map && !bo->cpu_ptr) {
        return false;
    }
    if (cfg->slab_size == 0ull || bo->gpu_va > UINT64_MAX - bo->size) {
        return false;
    }
    if (cfg->require_low_va) {
        if ((bo->gpu_va >> 32) != 0ull) {
            return false;
        }
        if (((bo->gpu_va + cfg->slab_size - 1ull) >> 32) != 0ull) {
            return false;
        }
    }
    if (cfg->min_align > 1ull && (bo->gpu_va & (cfg->min_align - 1ull)) != 0ull) {
        return false;
    }
    return true;
}

static bool ensure_range_cap(ninpia_slab_t *s, uint32_t need)
{
    if (s->cap_free >= need) {
        return true;
    }
    uint32_t new_cap = s->cap_free ? s->cap_free * 2u : 16u;
    while (new_cap < need) {
        if (new_cap > UINT32_MAX / 2u) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    ninpia_slab_range_t *grown = (ninpia_slab_range_t *)realloc(
        s->free_ranges, (size_t)new_cap * sizeof(ninpia_slab_range_t));
    if (!grown) {
        return false;
    }
    s->free_ranges = grown;
    s->cap_free = new_cap;
    return true;
}

static bool try_carve_from_slab(ninpia_slab_pool_t *pool,
                                ninpia_slab_t *s,
                                uint64_t need,
                                uint64_t align,
                                ninpia_slab_alloc_t *out)
{
    /* O(1) fast-reject slabs without enough remaining free bytes */
    if (s->num_free == 0u ||
        (s->live_bytes + s->quarantined_bytes) > s->size ||
        (s->size - s->live_bytes - s->quarantined_bytes) < need) {
        return false;
    }
    for (uint32_t i = 0u; i < s->num_free; ++i) {
        ninpia_slab_range_t r = s->free_ranges[i];
        if (r.len < need) {
            continue;
        }
        const uint64_t start_va = s->base_va + r.off;
        if (start_va > UINT64_MAX - (align - 1ull)) {
            continue;
        }
        const uint64_t aligned_va = round_up_u64(start_va, align);
        const uint64_t pad = aligned_va - start_va;
        if (pad >= r.len || (r.len - pad) < need) {
            continue;
        }
        const uint64_t tail = r.len - pad - need;

        if (pad > 0ull && tail > 0ull) {
            if (!ensure_range_cap(s, s->num_free + 1u)) {
                return false;
            }
            memmove(&s->free_ranges[i + 2u],
                    &s->free_ranges[i + 1u],
                    (size_t)(s->num_free - (i + 1u)) * sizeof(ninpia_slab_range_t));
            s->free_ranges[i].off = r.off;
            s->free_ranges[i].len = pad;
            s->free_ranges[i + 1u].off = r.off + pad + need;
            s->free_ranges[i + 1u].len = tail;
            s->num_free++;
        } else if (pad > 0ull) {
            s->free_ranges[i].len = pad;
        } else if (tail > 0ull) {
            s->free_ranges[i].off = r.off + need;
            s->free_ranges[i].len = tail;
        } else {
            if (i + 1u < s->num_free) {
                memmove(&s->free_ranges[i],
                        &s->free_ranges[i + 1u],
                        (size_t)(s->num_free - (i + 1u)) * sizeof(ninpia_slab_range_t));
            }
            s->num_free--;
        }

        const uint64_t alloc_off = r.off + pad;
        s->live_count++;
        s->live_bytes += need;
        pool->total_live_allocs++;
        pool->total_live_bytes += need;

        memset(out, 0, sizeof(*out));
        out->pool = pool;
        out->bo = s->bo;
        out->offset = alloc_off;
        out->size = need;
        out->gpu_va = canonical_va(s->base_va + alloc_off);
        out->cpu_ptr = s->cpu_base ? ((uint8_t *)s->cpu_base + alloc_off) : NULL;
        out->slab_id = s->slab_id;
        return true;
    }
    return false;
}

static bool insert_free_range(ninpia_slab_t *s, uint64_t off, uint64_t len)
{
    /* O(log N) binary search for insertion offset */
    uint32_t lo = 0u, hi = s->num_free;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (s->free_ranges[mid].off < off) lo = mid + 1u;
        else hi = mid;
    }
    const uint32_t pos = lo;
    const bool merge_prev = (pos > 0u &&
                             (s->free_ranges[pos - 1u].off + s->free_ranges[pos - 1u].len) == off);
    const bool merge_next = (pos < s->num_free &&
                             (off + len) == s->free_ranges[pos].off);

    if (merge_prev && merge_next) {
        s->free_ranges[pos - 1u].len += len + s->free_ranges[pos].len;
        if (pos + 1u < s->num_free) {
            memmove(&s->free_ranges[pos],
                    &s->free_ranges[pos + 1u],
                    (size_t)(s->num_free - (pos + 1u)) * sizeof(ninpia_slab_range_t));
        }
        s->num_free--;
        return true;
    }
    if (merge_prev) {
        s->free_ranges[pos - 1u].len += len;
        return true;
    }
    if (merge_next) {
        s->free_ranges[pos].off = off;
        s->free_ranges[pos].len += len;
        return true;
    }
    if (!ensure_range_cap(s, s->num_free + 1u)) {
        return false;
    }
    if (pos < s->num_free) {
        memmove(&s->free_ranges[pos + 1u],
                &s->free_ranges[pos],
                (size_t)(s->num_free - pos) * sizeof(ninpia_slab_range_t));
    }
    s->free_ranges[pos].off = off;
    s->free_ranges[pos].len = len;
    s->num_free++;
    return true;
}

static bool ensure_slab_array_cap(ninpia_slab_pool_t *pool, uint32_t need)
{
    if (pool->cap_slabs >= need) {
        return true;
    }
    uint32_t new_cap = pool->cap_slabs ? pool->cap_slabs * 2u : 16u;
    while (new_cap < need) {
        if (new_cap > UINT32_MAX / 2u) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > pool->cfg.max_slabs) {
        new_cap = pool->cfg.max_slabs;
    }
    ninpia_slab_t **grown = (ninpia_slab_t **)realloc(
        pool->slabs, (size_t)new_cap * sizeof(ninpia_slab_t *));
    if (!grown) {
        return false;
    }
    pool->slabs = grown;
    pool->cap_slabs = new_cap;
    return true;
}

static uint32_t count_idle_slabs_locked(const ninpia_slab_pool_t *pool)
{
    uint32_t idle = 0u;
    for (uint32_t i = 0u; i < pool->num_slabs; ++i) {
        const ninpia_slab_t *s = pool->slabs[i];
        if (s->live_count == 0u && s->quarantined_bytes == 0ull) {
            idle++;
        }
    }
    return idle;
}

static void detach_slab_at_locked(ninpia_slab_pool_t *pool, uint32_t idx)
{
    if (idx + 1u < pool->num_slabs) {
        memmove(&pool->slabs[idx],
                &pool->slabs[idx + 1u],
                (size_t)(pool->num_slabs - (idx + 1u)) * sizeof(ninpia_slab_t *));
    }
    pool->num_slabs--;
}

int ninpia_slab_pool_init(ninpia_slab_pool_t *pool, const ninpia_slab_pool_cfg_t *cfg)
{
    if (!pool || !cfg || !cfg->alloc_bo || !cfg->free_bo) {
        return EINVAL;
    }
    if (cfg->slab_size == 0ull || cfg->max_alloc_size == 0ull ||
        cfg->max_alloc_size > cfg->slab_size ||
        !is_pow2_u64(cfg->min_align) ||
        !is_pow2_u64(cfg->slab_align) ||
        cfg->max_slabs == 0u) {
        return EINVAL;
    }
    memset(pool, 0, sizeof(*pool));
    if (pthread_mutex_init(&pool->lock, NULL) != 0) {
        return errno ? errno : ENOMEM;
    }
    pool->lock_init = true;
    pool->cfg = *cfg;
    pool->next_slab_id = 1ull;
    return 0;
}

void ninpia_slab_pool_destroy(ninpia_slab_pool_t *pool)
{
    if (!pool || !pool->lock_init) {
        return;
    }
    pthread_mutex_lock(&pool->lock);
    ninpia_slab_t **slabs = pool->slabs;
    uint32_t count = pool->num_slabs;
    pool->slabs = NULL;
    pool->num_slabs = 0u;
    pool->cap_slabs = 0u;
    pool->total_live_allocs = 0ull;
    pool->total_live_bytes = 0ull;
    pool->total_quarantined_bytes = 0ull;
    void (*free_cb)(void *, ninpia_bo_t *) = pool->cfg.free_bo;
    void *ctx = pool->cfg.ctx;
    pthread_mutex_unlock(&pool->lock);

    for (uint32_t i = 0u; i < count; ++i) {
        ninpia_slab_t *s = slabs[i];
        if (!s) {
            continue;
        }
        if (s->bo && free_cb) {
            free_cb(ctx, s->bo);
        }
        free(s->free_ranges);
        free(s);
    }
    free(slabs);

    pthread_mutex_destroy(&pool->lock);
    pool->lock_init = false;
}

int ninpia_slab_alloc(ninpia_slab_pool_t *pool,
                   uint64_t size,
                   uint64_t align,
                   ninpia_slab_alloc_t *out)
{
    if (!pool || !pool->lock_init || !out || size == 0ull) {
        return EINVAL;
    }
    memset(out, 0, sizeof(*out));

    const uint64_t eff_align = (align == 0ull) ? pool->cfg.min_align
                                               : ((align < pool->cfg.min_align) ? pool->cfg.min_align : align);
    if (!is_pow2_u64(eff_align) || eff_align > pool->cfg.max_alloc_size) {
        return EINVAL;
    }
    if (size > UINT64_MAX - (pool->cfg.min_align - 1ull)) {
        return EINVAL;
    }
    const uint64_t need = round_up_u64(size, pool->cfg.min_align);
    if (need > pool->cfg.max_alloc_size) {
        return E2BIG;
    }

    /* Fast path: scan existing slabs under lock. */
    pthread_mutex_lock(&pool->lock);
    for (uint32_t i = 0u; i < pool->num_slabs; ++i) {
        if (try_carve_from_slab(pool, pool->slabs[i], need, eff_align, out)) {
            pthread_mutex_unlock(&pool->lock);
            return 0;
        }
    }
    const bool at_cap = (pool->num_slabs >= pool->cfg.max_slabs);
    pthread_mutex_unlock(&pool->lock);
    if (at_cap) {
        return ENOMEM;
    }

    /* Slow path: allocate a fresh backing BO with pool->lock NOT held. */
    ninpia_bo_t *new_bo = NULL;
    int rc = pool->cfg.alloc_bo(pool->cfg.ctx, pool->cfg.slab_size,
                                pool->cfg.slab_align, &new_bo);
    if (rc != 0 || !new_bo) {
        if (new_bo) {
            pool->cfg.free_bo(pool->cfg.ctx, new_bo);
        }
        return rc ? rc : ENOMEM;
    }
    if (!slab_bo_valid(&pool->cfg, new_bo)) {
        pool->cfg.free_bo(pool->cfg.ctx, new_bo);
        return ENOMEM;
    }

    ninpia_slab_t *s = (ninpia_slab_t *)calloc(1u, sizeof(ninpia_slab_t));
    if (!s || !ensure_range_cap(s, 4u)) {
        if (s) {
            free(s->free_ranges);
            free(s);
        }
        pool->cfg.free_bo(pool->cfg.ctx, new_bo);
        return ENOMEM;
    }
    s->bo = new_bo;
    s->base_va = new_bo->gpu_va;
    s->cpu_base = new_bo->cpu_ptr;
    s->size = pool->cfg.slab_size;
    s->free_ranges[0].off = 0ull;
    s->free_ranges[0].len = pool->cfg.slab_size;
    s->num_free = 1u;

    ninpia_bo_t *redundant_bo = NULL;
    pthread_mutex_lock(&pool->lock);
    /* Retry existing slabs first in case another thread added space while unlocked. */
    for (uint32_t i = 0u; i < pool->num_slabs; ++i) {
        if (try_carve_from_slab(pool, pool->slabs[i], need, eff_align, out)) {
            redundant_bo = new_bo;
            pthread_mutex_unlock(&pool->lock);
            free(s->free_ranges);
            free(s);
            pool->cfg.free_bo(pool->cfg.ctx, redundant_bo);
            return 0;
        }
    }
    if (pool->num_slabs >= pool->cfg.max_slabs ||
        !ensure_slab_array_cap(pool, pool->num_slabs + 1u)) {
        pthread_mutex_unlock(&pool->lock);
        free(s->free_ranges);
        free(s);
        pool->cfg.free_bo(pool->cfg.ctx, new_bo);
        return ENOMEM;
    }
    s->slab_id = pool->next_slab_id++;
    if (s->slab_id == 0ull) {
        s->slab_id = pool->next_slab_id++;
    }
    pool->slabs[pool->num_slabs++] = s;
    const bool carved = try_carve_from_slab(pool, s, need, eff_align, out);
    if (!carved) {
        detach_slab_at_locked(pool, pool->num_slabs - 1u);
        pthread_mutex_unlock(&pool->lock);
        free(s->free_ranges);
        free(s);
        pool->cfg.free_bo(pool->cfg.ctx, new_bo);
        return ENOMEM;
    }
    pthread_mutex_unlock(&pool->lock);
    return 0;
}

void ninpia_slab_free(ninpia_slab_alloc_t *alloc, bool quarantine)
{
    if (!alloc || !alloc->pool || !alloc->pool->lock_init) {
        if (alloc) {
            memset(alloc, 0, sizeof(*alloc));
        }
        return;
    }
    ninpia_slab_pool_t *pool = alloc->pool;
    const uint64_t sid = alloc->slab_id;
    const uint64_t off = alloc->offset;
    const uint64_t sz = alloc->size;
    memset(alloc, 0, sizeof(*alloc));

    ninpia_slab_t *evict = NULL;
    pthread_mutex_lock(&pool->lock);
    uint32_t found = pool->num_slabs;
    for (uint32_t i = 0u; i < pool->num_slabs; ++i) {
        if (pool->slabs[i]->slab_id == sid) {
            found = i;
            break;
        }
    }
    if (found < pool->num_slabs) {
        ninpia_slab_t *s = pool->slabs[found];
        if (s->live_count > 0u) {
            s->live_count--;
        }
        if (s->live_bytes >= sz) {
            s->live_bytes -= sz;
        } else {
            s->live_bytes = 0ull;
        }
        if (pool->total_live_allocs > 0ull) {
            pool->total_live_allocs--;
        }
        if (pool->total_live_bytes >= sz) {
            pool->total_live_bytes -= sz;
        } else {
            pool->total_live_bytes = 0ull;
        }

        if (quarantine) {
            s->quarantined_bytes += sz;
            pool->total_quarantined_bytes += sz;
        } else {
            if (!insert_free_range(s, off, sz)) {
                /* OOM growing free list: quarantine slice rather than corrupting state. */
                s->quarantined_bytes += sz;
                pool->total_quarantined_bytes += sz;
            }
        }

        if (s->live_count == 0u && s->quarantined_bytes == 0ull &&
            count_idle_slabs_locked(pool) > pool->cfg.max_idle_slabs) {
            evict = s;
            detach_slab_at_locked(pool, found);
        }
    }
    pthread_mutex_unlock(&pool->lock);

    if (evict) {
        if (evict->bo) {
            pool->cfg.free_bo(pool->cfg.ctx, evict->bo);
        }
        free(evict->free_ranges);
        free(evict);
    }
}

uint32_t ninpia_slab_pool_reclaim_idle(ninpia_slab_pool_t *pool)
{
    if (!pool || !pool->lock_init) {
        return 0u;
    }
    ninpia_slab_t **to_free = NULL;
    uint32_t free_count = 0u;

    pthread_mutex_lock(&pool->lock);
    uint32_t idle = count_idle_slabs_locked(pool);
    if (idle > 0u) {
        to_free = (ninpia_slab_t **)malloc((size_t)idle * sizeof(ninpia_slab_t *));
        if (to_free) {
            uint32_t i = 0u;
            while (i < pool->num_slabs) {
                ninpia_slab_t *s = pool->slabs[i];
                if (s->live_count == 0u && s->quarantined_bytes == 0ull) {
                    to_free[free_count++] = s;
                    detach_slab_at_locked(pool, i);
                } else {
                    i++;
                }
            }
        }
    }
    pthread_mutex_unlock(&pool->lock);

    for (uint32_t i = 0u; i < free_count; ++i) {
        if (to_free[i]->bo) {
            pool->cfg.free_bo(pool->cfg.ctx, to_free[i]->bo);
        }
        free(to_free[i]->free_ranges);
        free(to_free[i]);
    }
    free(to_free);
    return free_count;
}

uint32_t ninpia_slab_pool_reclaim_quarantined(ninpia_slab_pool_t *pool)
{
    if (!pool || !pool->lock_init) {
        return 0u;
    }
    ninpia_slab_t **to_free = NULL;
    uint32_t free_count = 0u;

    pthread_mutex_lock(&pool->lock);
    if (pool->total_quarantined_bytes > 0ull && pool->num_slabs > 0u) {
        to_free = (ninpia_slab_t **)malloc((size_t)pool->num_slabs * sizeof(ninpia_slab_t *));
        if (to_free) {
            uint32_t i = 0u;
            while (i < pool->num_slabs) {
                ninpia_slab_t *s = pool->slabs[i];
                if (s->live_count == 0u && s->quarantined_bytes > 0ull) {
                    if (pool->total_quarantined_bytes >= s->quarantined_bytes) {
                        pool->total_quarantined_bytes -= s->quarantined_bytes;
                    } else {
                        pool->total_quarantined_bytes = 0ull;
                    }
                    to_free[free_count++] = s;
                    detach_slab_at_locked(pool, i);
                } else {
                    i++;
                }
            }
        }
    }
    pthread_mutex_unlock(&pool->lock);

    for (uint32_t i = 0u; i < free_count; ++i) {
        if (to_free[i]->bo) {
            pool->cfg.free_bo(pool->cfg.ctx, to_free[i]->bo);
        }
        free(to_free[i]->free_ranges);
        free(to_free[i]);
    }
    free(to_free);
    return free_count;
}
