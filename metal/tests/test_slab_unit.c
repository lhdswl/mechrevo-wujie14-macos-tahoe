/*
 * test_slab_unit.c — Offline ASan+UBSan unit test for ninpia_slab_pool_t.
 */

#include "ninpia_metal/ninpia_slab.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mock_ctx {
    pthread_mutex_t mu;
    uint64_t next_va;
    uint32_t live_bos;
    uint32_t alloc_calls;
    uint32_t free_calls;
    bool force_high_va;
    bool force_null_cpu;
} mock_ctx_t;

static int mock_alloc_bo(void *vctx, uint64_t size, uint64_t align, ninpia_bo_t **out_bo)
{
    mock_ctx_t *m = (mock_ctx_t *)vctx;
    ninpia_bo_t *bo = (ninpia_bo_t *)calloc(1u, sizeof(ninpia_bo_t));
    if (!bo) return ENOMEM;
    void *mem = NULL;
    if (!m->force_null_cpu) {
        size_t palign = (align > sizeof(void *)) ? (size_t)align : sizeof(void *);
        if (posix_memalign(&mem, palign, (size_t)size) != 0) {
            free(bo);
            return ENOMEM;
        }
        memset(mem, 0, (size_t)size);
    }
    pthread_mutex_lock(&m->mu);
    uint64_t base = m->force_high_va ? 0x0000000200000000ull : m->next_va;
    if (!m->force_high_va) {
        base = (base + align - 1ull) & ~(align - 1ull);
        m->next_va = base + size;
    }
    m->live_bos++;
    m->alloc_calls++;
    pthread_mutex_unlock(&m->mu);

    bo->size = size;
    bo->gpu_va = base;
    bo->cpu_ptr = mem;
    *out_bo = bo;
    return 0;
}

static void mock_free_bo(void *vctx, ninpia_bo_t *bo)
{
    mock_ctx_t *m = (mock_ctx_t *)vctx;
    if (!bo) return;
    free(bo->cpu_ptr);
    free(bo);
    pthread_mutex_lock(&m->mu);
    assert(m->live_bos > 0u);
    m->live_bos--;
    m->free_calls++;
    pthread_mutex_unlock(&m->mu);
}

static void check_no_overlap(const ninpia_slab_alloc_t *arr, size_t n)
{
    for (size_t i = 0u; i < n; ++i) {
        if (!arr[i].pool) continue;
        uint64_t a0 = arr[i].gpu_va;
        uint64_t a1 = a0 + arr[i].size;
        for (size_t j = i + 1u; j < n; ++j) {
            if (!arr[j].pool) continue;
            uint64_t b0 = arr[j].gpu_va;
            uint64_t b1 = b0 + arr[j].size;
            assert(a1 <= b0 || b1 <= a0);
        }
    }
}

static void test_basic_align_and_coalesce(void)
{
    mock_ctx_t mc = { .mu = PTHREAD_MUTEX_INITIALIZER, .next_va = 0x10000000ull };
    ninpia_slab_pool_cfg_t cfg = {
        .slab_size = 4u * 1024u * 1024u,
        .max_alloc_size = 256u * 1024u,
        .min_align = 256u,
        .slab_align = 65536u,
        .max_slabs = 16u,
        .max_idle_slabs = 1u,
        .require_low_va = false,
        .require_cpu_map = true,
        .alloc_bo = mock_alloc_bo,
        .free_bo = mock_free_bo,
        .ctx = &mc,
    };
    ninpia_slab_pool_t pool;
    assert(ninpia_slab_pool_init(&pool, &cfg) == 0);

    const uint64_t aligns[] = { 256u, 4096u, 65536u, 262144u };
    ninpia_slab_alloc_t a[16];
    memset(a, 0, sizeof(a));
    for (size_t i = 0u; i < 16u; ++i) {
        uint64_t sz = (i % 4u == 0u) ? 16u : (i % 4u == 1u) ? 4096u : (i % 4u == 2u) ? 65536u : 262144u;
        uint64_t al = aligns[i % 4u];
        assert(ninpia_slab_alloc(&pool, sz, al, &a[i]) == 0);
        assert((a[i].gpu_va & (al - 1ull)) == 0ull);
        assert(a[i].cpu_ptr != NULL);
        memset(a[i].cpu_ptr, (int)(i + 1u), (size_t)sz);
    }
    assert(mc.live_bos == 1u); /* All 16 fit inside 1 slab! */
    check_no_overlap(a, 16u);
    /* Free in alternating order to exercise both merge_prev and merge_next + merge_both. */
    for (size_t i = 0u; i < 16u; i += 2u) ninpia_slab_free(&a[i], false);
    for (size_t i = 1u; i < 16u; i += 2u) ninpia_slab_free(&a[i], false);
    assert(pool.total_live_allocs == 0ull);
    assert(pool.total_live_bytes == 0ull);
    assert(pool.num_slabs == 1u);
    assert(ninpia_slab_pool_reclaim_idle(&pool) == 1u);
    assert(mc.live_bos == 0u);
    ninpia_slab_pool_destroy(&pool);
    printf("  [PASS] basic align & coalesce\n");
}

static void test_random_and_eviction(void)
{
    mock_ctx_t mc = { .mu = PTHREAD_MUTEX_INITIALIZER, .next_va = 0x20000000ull };
    ninpia_slab_pool_cfg_t cfg = {
        .slab_size = 1024u * 1024u,
        .max_alloc_size = 256u * 1024u,
        .min_align = 256u,
        .slab_align = 65536u,
        .max_slabs = 8u,
        .max_idle_slabs = 1u,
        .require_cpu_map = true,
        .alloc_bo = mock_alloc_bo,
        .free_bo = mock_free_bo,
        .ctx = &mc,
    };
    ninpia_slab_pool_t pool;
    assert(ninpia_slab_pool_init(&pool, &cfg) == 0);

    ninpia_slab_alloc_t slots[256];
    memset(slots, 0, sizeof(slots));
    uint32_t rng = 0xC0FFEE11u;
    for (uint32_t step = 0u; step < 20000u; ++step) {
        rng = rng * 1664525u + 1013904223u;
        uint32_t idx = (rng >> 8) & 255u;
        if (slots[idx].pool) {
            ninpia_slab_free(&slots[idx], false);
        } else {
            uint64_t sz = 16u + (uint64_t)((rng >> 16) % 16384u);
            uint64_t al = ((rng & 3u) == 0u) ? 4096u : 256u;
            int rc = ninpia_slab_alloc(&pool, sz, al, &slots[idx]);
            assert(rc == 0);
            assert((slots[idx].gpu_va & (al - 1ull)) == 0ull);
            *(uint32_t *)slots[idx].cpu_ptr = idx;
        }
        if ((step % 500u) == 0u) {
            check_no_overlap(slots, 256u);
        }
    }
    for (uint32_t i = 0u; i < 256u; ++i) {
        if (slots[i].pool) {
            assert(*(uint32_t *)slots[i].cpu_ptr == i);
            ninpia_slab_free(&slots[i], false);
        }
    }
    assert(mc.live_bos <= 1u);
    ninpia_slab_pool_destroy(&pool);
    assert(mc.live_bos == 0u);
    printf("  [PASS] 20000 randomized alloc/free + auto eviction\n");
}

static void test_quarantine_low_va_and_cap(void)
{
    /* Quarantine pins slab until destroy. */
    mock_ctx_t mc = { .mu = PTHREAD_MUTEX_INITIALIZER, .next_va = 0x01000000ull };
    ninpia_slab_pool_cfg_t cfg = {
        .slab_size = 64u * 1024u,
        .max_alloc_size = 16u * 1024u,
        .min_align = 256u,
        .slab_align = 4096u,
        .max_slabs = 2u,
        .max_idle_slabs = 0u,
        .require_low_va = true,
        .require_cpu_map = true,
        .alloc_bo = mock_alloc_bo,
        .free_bo = mock_free_bo,
        .ctx = &mc,
    };
    ninpia_slab_pool_t pool;
    assert(ninpia_slab_pool_init(&pool, &cfg) == 0);
    ninpia_slab_alloc_t x;
    assert(ninpia_slab_alloc(&pool, 1024u, 256u, &x) == 0);
    assert((x.gpu_va >> 32) == 0ull);
    ninpia_slab_free(&x, true);
    assert(ninpia_slab_pool_reclaim_idle(&pool) == 0u); /* Pinned by quarantine! */
    assert(mc.live_bos == 1u);
    /* Once GPU reaches idle, ninpia_slab_pool_reclaim_quarantined() frees quarantined slabs cleanly! */
    assert(ninpia_slab_pool_reclaim_quarantined(&pool) == 1u);
    assert(mc.live_bos == 0u);
    assert(ninpia_slab_pool_reclaim_quarantined(&pool) == 0u);
    ninpia_slab_pool_destroy(&pool);
    assert(mc.live_bos == 0u);

    /* Reject high VA when require_low_va=true. */
    mock_ctx_t mhi = { .mu = PTHREAD_MUTEX_INITIALIZER, .force_high_va = true };
    cfg.ctx = &mhi;
    assert(ninpia_slab_pool_init(&pool, &cfg) == 0);
    assert(ninpia_slab_alloc(&pool, 256u, 256u, &x) == ENOMEM);
    assert(mhi.live_bos == 0u);
    ninpia_slab_pool_destroy(&pool);

    /* max_slabs cap. */
    mock_ctx_t mcap = { .mu = PTHREAD_MUTEX_INITIALIZER, .next_va = 0x02000000ull };
    cfg.ctx = &mcap;
    cfg.max_slabs = 1u;
    assert(ninpia_slab_pool_init(&pool, &cfg) == 0);
    ninpia_slab_alloc_t b[4];
    for (int i = 0; i < 4; ++i) assert(ninpia_slab_alloc(&pool, 16384u, 256u, &b[i]) == 0);
    assert(ninpia_slab_alloc(&pool, 256u, 256u, &x) == ENOMEM);
    for (int i = 0; i < 4; ++i) ninpia_slab_free(&b[i], false);
    ninpia_slab_pool_destroy(&pool);
    assert(mcap.live_bos == 0u);
    printf("  [PASS] quarantine, low-VA check, max_slabs cap\n");
}

typedef struct thread_arg {
    ninpia_slab_pool_t *pool;
    uint32_t seed;
} thread_arg_t;

static void *thread_worker(void *varg)
{
    thread_arg_t *ta = (thread_arg_t *)varg;
    ninpia_slab_alloc_t local[32];
    memset(local, 0, sizeof(local));
    uint32_t r = ta->seed;
    for (uint32_t i = 0u; i < 5000u; ++i) {
        r = r * 1664525u + 1013904223u;
        uint32_t k = (r >> 8) & 31u;
        if (local[k].pool) {
            uint8_t expect = (uint8_t)(ta->seed ^ k);
            assert(*(uint8_t *)local[k].cpu_ptr == expect);
            ninpia_slab_free(&local[k], false);
        } else {
            uint64_t sz = 32u + (uint64_t)((r >> 16) % 4096u);
            assert(ninpia_slab_alloc(ta->pool, sz, 256u, &local[k]) == 0);
            *(uint8_t *)local[k].cpu_ptr = (uint8_t)(ta->seed ^ k);
        }
    }
    for (uint32_t k = 0u; k < 32u; ++k) {
        if (local[k].pool) ninpia_slab_free(&local[k], false);
    }
    return NULL;
}

static void test_multithread(void)
{
    mock_ctx_t mc = { .mu = PTHREAD_MUTEX_INITIALIZER, .next_va = 0x30000000ull };
    ninpia_slab_pool_cfg_t cfg = {
        .slab_size = 2u * 1024u * 1024u,
        .max_alloc_size = 256u * 1024u,
        .min_align = 256u,
        .slab_align = 65536u,
        .max_slabs = 16u,
        .max_idle_slabs = 2u,
        .require_cpu_map = true,
        .alloc_bo = mock_alloc_bo,
        .free_bo = mock_free_bo,
        .ctx = &mc,
    };
    ninpia_slab_pool_t pool;
    assert(ninpia_slab_pool_init(&pool, &cfg) == 0);
    pthread_t th[4];
    thread_arg_t args[4];
    for (int i = 0; i < 4; ++i) {
        args[i].pool = &pool;
        args[i].seed = 0x11u + (uint32_t)i * 0x27u;
        assert(pthread_create(&th[i], NULL, thread_worker, &args[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    ninpia_slab_pool_destroy(&pool);
    assert(mc.live_bos == 0u);
    printf("  [PASS] 4-thread x 5000 concurrent alloc/free\n");
}

int main(void)
{
    printf("=== test_slab_unit ===\n");
    test_basic_align_and_coalesce();
    test_random_and_eviction();
    test_quarantine_low_va_and_cap();
    test_multithread();
    printf("PASS: test_slab_unit (all checks passed, ASan+UBSan clean)\n");
    return 0;
}
