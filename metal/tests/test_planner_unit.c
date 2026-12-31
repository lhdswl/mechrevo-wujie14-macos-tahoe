/*
 * test_planner_unit.c — Unit tests for O(1) hazard planner and linear ring
 *                       sub-allocator (compiled with ASan + UBSan).
 */

#include "ninpia_metal/gfx11_regs.h"
#include "ninpia_metal/ninpia_planner.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_invalid_planner_args(void)
{
    ninpia_hazard_tracker_t t;
    memset(&t, 0, sizeof(t));
    uint32_t b = 0xDEADBEEFu;

    assert(ninpia_planner_init(NULL, 0) == EINVAL);
    assert(ninpia_planner_init(&t, SIZE_MAX) == EINVAL);
    assert(ninpia_planner_entry_count(NULL) == 0u);
    assert(ninpia_planner_entry_count(&t) == 0u);

    /* Uninitialized tracker */
    assert(ninpia_planner_transition(&t, 1u, NINPIA_USAGE_CS_READ, &b) == EINVAL);
    assert(b == 0xDEADBEEFu);
    ninpia_planner_reset(NULL);
    ninpia_planner_reset(&t);
    ninpia_planner_destroy(NULL);
    ninpia_planner_destroy(&t);

    assert(ninpia_planner_init(&t, 0) == 0);
    assert(t.capacity == 64u);
    assert(ninpia_planner_entry_count(&t) == 0u);

    assert(ninpia_planner_transition(NULL, 1u, NINPIA_USAGE_CS_READ, &b) == EINVAL);
    assert(ninpia_planner_transition(&t, 0u, NINPIA_USAGE_CS_READ, &b) == EINVAL);
    assert(ninpia_planner_transition(&t, 1u, NINPIA_USAGE_NONE, &b) == EINVAL);
    assert(ninpia_planner_transition(&t, 1u, 1u << 15, &b) == EINVAL);
    assert(ninpia_planner_transition(&t, 1u, NINPIA_USAGE_CS_READ | (1u << 20), &b) == EINVAL);
    assert(ninpia_planner_transition(&t, 1u, NINPIA_USAGE_CS_READ, NULL) == EINVAL);
    assert(ninpia_planner_entry_count(&t) == 0u);
    assert(b == 0xDEADBEEFu);

    ninpia_planner_destroy(&t);
    assert(ninpia_planner_entry_count(&t) == 0u);
}

static void test_hazards_exact(void)
{
    ninpia_hazard_tracker_t t;
    assert(ninpia_planner_init(&t, 16) == 0); /* raised to 64 */
    assert(t.capacity == 64u);

    uint32_t b = 0u;

    /* 1. RAR chain: zero barriers */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CS_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_VS_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_PS_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_DMA_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);

    /* 2. WAR after multi-reader RAR -> CB_WRITE */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CB_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_CS_PARTIAL_FLUSH | NINPIA_BARRIER_PS_PARTIAL_FLUSH |
                 NINPIA_BARRIER_DMA_SYNC | NINPIA_BARRIER_GCR_INV_L0_L1));

    /* 3. CB_WRITE -> PS_READ (RAW), followed by CS_READ (RAR!) */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_PS_READ, &b) == 0);
    assert(b == (NINPIA_BARRIER_CB_FLUSH_INV | NINPIA_BARRIER_GCR_INV_L0_L1));
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CS_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);

    /* 4. CS_READ|PS_READ -> CS_WRITE (WAR, non-CB/DB target) */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CS_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_CS_PARTIAL_FLUSH | NINPIA_BARRIER_PS_PARTIAL_FLUSH));

    /* 5. CS_WRITE -> CS_WRITE (same-engine WAW: flush only, no GCR_WB_L2) */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CS_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_CS_PARTIAL_FLUSH);

    /* 6. CS_WRITE -> CB_WRITE (cross-engine WAW) */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CB_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_CS_PARTIAL_FLUSH | NINPIA_BARRIER_GCR_WB_L2 |
                 NINPIA_BARRIER_GCR_INV_L0_L1));

    /* 7. CB_WRITE -> CS_WRITE (cross-engine WAW) */
    assert(ninpia_planner_transition(&t, 100u, NINPIA_USAGE_CS_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_CB_FLUSH_INV | NINPIA_BARRIER_GCR_WB_L2));

    /* 8. DMA_WRITE -> VS_READ (RAW) */
    assert(ninpia_planner_transition(&t, 200u, NINPIA_USAGE_DMA_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 200u, NINPIA_USAGE_VS_READ, &b) == 0);
    assert(b == (NINPIA_BARRIER_DMA_SYNC | NINPIA_BARRIER_GCR_INV_L0_L1));

    /* 9. DMA_WRITE -> CB_WRITE (cross-engine WAW) */
    assert(ninpia_planner_transition(&t, 201u, NINPIA_USAGE_DMA_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 201u, NINPIA_USAGE_CB_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_DMA_SYNC | NINPIA_BARRIER_GCR_WB_L2 |
                 NINPIA_BARRIER_GCR_INV_L0_L1));

    /* 10. HOST_WRITE -> CS_READ (RAW requires GCR_INV_L2 + GCR_INV_L0_L1) */
    assert(ninpia_planner_transition(&t, 300u, NINPIA_USAGE_HOST_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 300u, NINPIA_USAGE_CS_READ, &b) == 0);
    assert(b == (NINPIA_BARRIER_GCR_INV_L0_L1 | NINPIA_BARRIER_GCR_INV_L2));
    assert(ninpia_planner_transition(&t, 300u, NINPIA_USAGE_PS_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);

    /* 11. DB_WRITE -> CS_READ (RAW) */
    assert(ninpia_planner_transition(&t, 400u, NINPIA_USAGE_DB_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 400u, NINPIA_USAGE_CS_READ, &b) == 0);
    assert(b == (NINPIA_BARRIER_DB_FLUSH_INV | NINPIA_BARRIER_GCR_INV_L0_L1));

    /* 12. CS_WRITE -> HOST_WRITE (cross-domain WAW writes back L2) */
    assert(ninpia_planner_transition(&t, 500u, NINPIA_USAGE_CS_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 500u, NINPIA_USAGE_HOST_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_CS_PARTIAL_FLUSH | NINPIA_BARRIER_GCR_WB_L2));

    /* 13. HOST_WRITE -> CB_WRITE (invalidate stale L2/L0/L1, no WB) */
    assert(ninpia_planner_transition(&t, 500u, NINPIA_USAGE_CB_WRITE, &b) == 0);
    assert(b == (NINPIA_BARRIER_GCR_INV_L2 | NINPIA_BARRIER_GCR_INV_L0_L1));

    /* 14. GCR_CNTL mapping verification against gfx11_regs.h */
    assert(ninpia_planner_barrier_to_gcr_cntl(NINPIA_BARRIER_NONE) == 0u);
    assert(ninpia_planner_barrier_to_gcr_cntl(NINPIA_BARRIER_CS_PARTIAL_FLUSH |
                                           NINPIA_BARRIER_CB_FLUSH_INV |
                                           NINPIA_BARRIER_DB_FLUSH_INV |
                                           NINPIA_BARRIER_DMA_SYNC) == 0u);
    assert(ninpia_planner_barrier_to_gcr_cntl(NINPIA_BARRIER_GCR_INV_L0_L1) ==
           (GFX11_GCR_GLK_INV | GFX11_GCR_GLV_INV | GFX11_GCR_GL1_INV));
    assert(ninpia_planner_barrier_to_gcr_cntl(NINPIA_BARRIER_GCR_WB_L2) ==
           GFX11_GCR_GL2_WB);
    assert(ninpia_planner_barrier_to_gcr_cntl(NINPIA_BARRIER_GCR_INV_L2) ==
           GFX11_GCR_GL2_INV);
    assert(ninpia_planner_barrier_to_gcr_cntl(NINPIA_BARRIER_GCR_INV_L0_L1 |
                                           NINPIA_BARRIER_GCR_WB_L2 |
                                           NINPIA_BARRIER_GCR_INV_L2) ==
           (GFX11_GCR_GLK_INV | GFX11_GCR_GLV_INV | GFX11_GCR_GL1_INV |
            GFX11_GCR_GL2_WB | GFX11_GCR_GL2_INV));

    /* Regression (Gate #3 P1): RAW after combined R+W must retain prior reader */
    ninpia_planner_reset(&t);
    assert(ninpia_planner_transition(&t, 99u, NINPIA_USAGE_CB_WRITE | NINPIA_USAGE_PS_READ, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_transition(&t, 99u, NINPIA_USAGE_CS_READ, &b) == 0);
    assert((b & NINPIA_BARRIER_CB_FLUSH_INV) != 0u);
    assert(ninpia_planner_transition(&t, 99u, NINPIA_USAGE_CS_WRITE, &b) == 0);
    assert((b & NINPIA_BARRIER_PS_PARTIAL_FLUSH) != 0u);

    ninpia_planner_destroy(&t);
}

static void test_resize_and_reset(void)
{
    ninpia_hazard_tracker_t t;
    assert(ninpia_planner_init(&t, 0) == 0);
    assert(t.capacity == 64u);

    const uint64_t N = 2000u;
    uint32_t b = 0u;

    for (uint64_t i = 1u; i <= N; i++) {
        assert(ninpia_planner_transition(&t, i, NINPIA_USAGE_CS_WRITE, &b) == 0);
        assert(b == NINPIA_BARRIER_NONE);
        /* Verify load factor <= 0.65 at every step */
        assert(t.count * 20u <= t.capacity * 13u);
    }
    assert(ninpia_planner_entry_count(&t) == N);
    assert(t.capacity == 4096u);
    ninpia_hazard_entry_t *saved_backing = t.entries;
    size_t saved_cap = t.capacity;

    /* Trigger RAW on all 2000 entries */
    for (uint64_t i = 1u; i <= N; i++) {
        assert(ninpia_planner_transition(&t, i, NINPIA_USAGE_PS_READ, &b) == 0);
        assert(b == (NINPIA_BARRIER_CS_PARTIAL_FLUSH | NINPIA_BARRIER_GCR_INV_L0_L1));
    }
    /* Follow-up read is RAR on all 2000 entries */
    for (uint64_t i = 1u; i <= N; i++) {
        assert(ninpia_planner_transition(&t, i, NINPIA_USAGE_VS_READ, &b) == 0);
        assert(b == NINPIA_BARRIER_NONE);
    }

    /* Reset keeps backing array intact */
    ninpia_planner_reset(&t);
    assert(ninpia_planner_entry_count(&t) == 0u);
    assert(t.entries == saved_backing);
    assert(t.capacity == saved_cap);

    /* Reusing after reset emits no stale hazard */
    assert(ninpia_planner_transition(&t, 1u, NINPIA_USAGE_CB_WRITE, &b) == 0);
    assert(b == NINPIA_BARRIER_NONE);
    assert(ninpia_planner_entry_count(&t) == 1u);

    ninpia_planner_destroy(&t);
}

static void test_ring_alloc(void)
{
    uint8_t storage[4096];
    memset(storage, 0, sizeof(storage));
    ninpia_ring_alloc_t r;

    /* Invalid init */
    assert(ninpia_ring_init(NULL, storage, 0x100000ULL, sizeof(storage)) == EINVAL);
    assert(ninpia_ring_init(&r, NULL, 0x100000ULL, sizeof(storage)) == EINVAL);
    assert(ninpia_ring_init(&r, storage, 0x100000ULL, 0u) == EINVAL);
    assert(ninpia_ring_init(&r, storage, UINT64_MAX - 10u, 32u) == EINVAL);

    /* Exact overflow boundary: gpu_va + size_bytes == 2^64 wraps and is rejected */
    assert(ninpia_ring_init(&r, storage, UINT64_MAX - sizeof(storage) + 1u,
                         sizeof(storage)) == EINVAL);

    /* Safe maximum valid end (gpu_va + size_bytes == UINT64_MAX) */
    assert(ninpia_ring_init(&r, storage, UINT64_MAX - sizeof(storage),
                         sizeof(storage)) == 0);
    assert(ninpia_ring_remaining(&r) == sizeof(storage));
    assert(ninpia_ring_used(&r) == 0u);
    {
        void *hi_cpu = NULL;
        uint64_t hi_va = 0u;
        assert(ninpia_ring_alloc(&r, 16u, 16u, &hi_cpu, &hi_va) == 0);
        assert((hi_va & 15u) == 0u);
        assert(hi_va == (UINT64_MAX - sizeof(storage) + 1u));
        assert(hi_cpu == storage + 1u);
    }

    /* Normal 4K-aligned base */
    const uint64_t base_va = 0x8000000000ULL;
    assert(ninpia_ring_init(&r, storage, base_va, 512u) == 0);

    void *cpu = NULL;
    uint64_t va = 0u;

    /* Invalid alloc args */
    assert(ninpia_ring_alloc(NULL, 16u, 16u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 0u, 16u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 0u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 2u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 3u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 6u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 8192u, &cpu, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 16u, NULL, &va) == EINVAL);
    assert(ninpia_ring_alloc(&r, 16u, 16u, &cpu, NULL) == EINVAL);
    assert(ninpia_ring_used(&r) == 0u);

    /* Alignment progression */
    assert(ninpia_ring_alloc(&r, 5u, 4u, &cpu, &va) == 0);
    assert(cpu == storage + 0u);
    assert(va == base_va + 0u);
    assert(ninpia_ring_used(&r) == 5u);

    assert(ninpia_ring_alloc(&r, 12u, 256u, &cpu, &va) == 0);
    assert(cpu == storage + 256u);
    assert(va == base_va + 256u);
    assert((va & 255u) == 0u);
    assert(ninpia_ring_used(&r) == 268u);
    assert(ninpia_ring_remaining(&r) == 244u);

    /* Exhaustion and SIZE_MAX overflow do NOT advance offset */
    assert(ninpia_ring_alloc(&r, 245u, 4u, &cpu, &va) == ENOSPC);
    assert(ninpia_ring_used(&r) == 268u);
    assert(ninpia_ring_alloc(&r, SIZE_MAX, 4u, &cpu, &va) == ENOSPC);
    assert(ninpia_ring_used(&r) == 268u);
    assert(ninpia_ring_alloc(&r, 1u, 4096u, &cpu, &va) == ENOSPC);
    assert(ninpia_ring_used(&r) == 268u);

    /* Exact fit succeeds */
    assert(ninpia_ring_alloc(&r, 244u, 4u, &cpu, &va) == 0);
    assert(cpu == storage + 268u);
    assert(va == base_va + 268u);
    assert(ninpia_ring_remaining(&r) == 0u);
    assert(ninpia_ring_alloc(&r, 1u, 4u, &cpu, &va) == ENOSPC);

    /* Reset reuses ring */
    ninpia_ring_reset(&r);
    assert(ninpia_ring_used(&r) == 0u);
    assert(ninpia_ring_remaining(&r) == 512u);

    /* Unaligned gpu_va still produces aligned out_gpu_va */
    assert(ninpia_ring_init(&r, storage, base_va + 4u, 512u) == 0);
    assert(ninpia_ring_alloc(&r, 8u, 16u, &cpu, &va) == 0);
    assert((va & 15u) == 0u);
    assert(va == base_va + 16u);
    assert(cpu == storage + 12u);
    assert(ninpia_ring_used(&r) == 20u);

    /* Null-safe helpers */
    ninpia_ring_reset(NULL);
    assert(ninpia_ring_used(NULL) == 0u);
    assert(ninpia_ring_remaining(NULL) == 0u);
}

int main(void)
{
    test_invalid_planner_args();
    test_hazards_exact();
    test_resize_and_reset();
    test_ring_alloc();
    printf("test_planner_unit: ALL TESTS PASSED\n");
    return 0;
}
