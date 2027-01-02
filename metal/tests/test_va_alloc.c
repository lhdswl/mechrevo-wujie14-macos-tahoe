/*
 * test_va_alloc.c — ASan+UBSan unit and concurrency stress tests for ninpia_va_alloc
 * and ninpia_native_abi helpers.
 */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "ninpia_metal/ninpia_native_abi.h"
#include "ninpia_metal/ninpia_va_alloc.h"

#define PAGE 4096ull
#define K64  (64ull << 10)
#define M2   (2ull << 20)
#define M16  (16ull << 20)

static void check_stats(ninpia_va_alloc_t *a, uint64_t exp_used, uint64_t exp_free, size_t exp_ext) {
    uint64_t used = 0, free_b = 0;
    size_t ext = 0;
    assert(ninpia_va_stats(a, &used, &free_b, &ext) == 0);
    assert(used == exp_used);
    assert(free_b == exp_free);
    assert(ext == exp_ext);
}

static void test_abi_and_canonical(void) {
    assert(sizeof(struct phxn_gem_create_in) == 32);
    assert(sizeof(struct phxn_gem_va) == 64);
    assert(sizeof(struct phxn_ctx) == 16);
    assert(sizeof(struct phxn_cs_ib) == 32);
    assert(sizeof(struct phxn_cs_in) == 32);
    assert(sizeof(struct phxn_info) == 192);
    assert(sizeof(struct ninpia_topology) == 128);

    assert(ninpia_va_canonical(0x0000000000010000ull) == 0x0000000000010000ull);
    assert(ninpia_va_canonical(0x00007FFFFFFFFFFFull) == 0x00007FFFFFFFFFFFull);
    assert(ninpia_va_canonical(0x0000800000000000ull) == 0xFFFF800000000000ull);
    assert(ninpia_va_canonical(0x0000FFFFFFFFF000ull) == 0xFFFFFFFFFFFFF000ull);
    assert(ninpia_va_canonical(0xFFFF800000000000ull) == 0xFFFF800000000000ull);
    assert(ninpia_va_is_canonical(0x0000000000010000ull));
    assert(ninpia_va_is_canonical(0xFFFF800000000000ull));
    assert(!ninpia_va_is_canonical(0x0001000000000000ull));
    assert(!ninpia_va_is_canonical(0x0000800000000000ull));
    printf("[PASS] test_abi_and_canonical\n");
}

static void test_init_and_invalid_args(void) {
    ninpia_va_alloc_t a;
    uint64_t va = 0;

    /* Invalid init parameters */
    assert(ninpia_va_alloc_init(NULL, 0x10000ull, M16) == EINVAL);
    assert(ninpia_va_alloc_init(&a, 0x10000ull, 0ull) == EINVAL);
    assert(ninpia_va_alloc_init(&a, 0x10001ull, PAGE) == EINVAL);
    assert(ninpia_va_alloc_init(&a, 0x10000ull, PAGE + 1ull) == EINVAL);
    assert(ninpia_va_alloc_init(&a, 0xFFFFFFFFFFFFF000ull, PAGE) == EINVAL); /* wraps to 0 */
    assert(ninpia_va_alloc_init(&a, 0xFFFFFFFFFFFFE000ull, 0x3000ull) == EINVAL);

    /* High end right up to UINT64_MAX - 0xFFF (0xFFFFFFFFFFFFF000) is valid */
    assert(ninpia_va_alloc_init(&a, 0xFFFF800000000000ull, 0x00007FFFFFFFF000ull) == 0);
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, &va) == 0);
    assert(va == 0xFFFF800000000000ull);
    assert(ninpia_va_free_range(&a, va, PAGE) == 0);
    /* Allocate near top of uint64 space without overflow */
    assert(ninpia_va_alloc_init(&a, 0xFFFFFFFFFFFFC000ull, 0x3000ull) == 0);
    assert(ninpia_va_alloc_range(&a, 0x3000ull, PAGE, &va) == 0);
    assert(va == 0xFFFFFFFFFFFFC000ull);
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, &va) == ENOMEM);
    assert(ninpia_va_free_range(&a, 0xFFFFFFFFFFFFC000ull, 0x3000ull) == 0);
    assert(ninpia_va_free_range(&a, 0xFFFFFFFFFFFFF000ull, PAGE) == EINVAL); /* OOB */
    ninpia_va_alloc_destroy(&a);

    /* Normal arena invalid ops */
    assert(ninpia_va_alloc_init(&a, 0x10000ull, M16) == 0);
    assert(ninpia_va_alloc_range(NULL, PAGE, PAGE, &va) == EINVAL);
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, NULL) == EINVAL);
    assert(ninpia_va_alloc_range(&a, 0ull, PAGE, &va) == EINVAL);
    assert(ninpia_va_alloc_range(&a, 100ull, PAGE, &va) == EINVAL);
    assert(ninpia_va_alloc_range(&a, PAGE, 0ull, &va) == EINVAL);
    assert(ninpia_va_alloc_range(&a, PAGE, 2048ull, &va) == EINVAL);
    assert(ninpia_va_alloc_range(&a, PAGE, 6144ull, &va) == EINVAL); /* non-pow2 */
    assert(ninpia_va_alloc_range(&a, PAGE, 4ull << 20, &va) == EINVAL); /* > 2 MiB */
    assert(ninpia_va_alloc_range(&a, M16 + PAGE, PAGE, &va) == ENOMEM);

    assert(ninpia_va_free_range(NULL, 0x10000ull, PAGE) == EINVAL);
    assert(ninpia_va_free_range(&a, 0x10000ull, 0ull) == EINVAL);
    assert(ninpia_va_free_range(&a, 0x10001ull, PAGE) == EINVAL);
    assert(ninpia_va_free_range(&a, 0x10000ull, PAGE + 1ull) == EINVAL);
    assert(ninpia_va_free_range(&a, 0x0F000ull, PAGE) == EINVAL); /* below base */
    assert(ninpia_va_free_range(&a, 0x10000ull + M16, PAGE) == EINVAL); /* at end */
    assert(ninpia_va_free_range(&a, 0x10000ull, M16 + PAGE) == EINVAL); /* past end */
    assert(ninpia_va_free_range(&a, 0x10000ull, PAGE) == EINVAL); /* already free */
    assert(ninpia_va_free_range(&a, UINT64_MAX - 0xFFFull, 0x2000ull) == EINVAL);

    ninpia_va_alloc_destroy(&a);
    ninpia_va_alloc_destroy(NULL);
    printf("[PASS] test_init_and_invalid_args\n");
}

static void test_alignment_and_splits(void) {
    ninpia_va_alloc_t a;
    uint64_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;

    /* Start at unaligned-to-2M address 0x10000 */
    assert(ninpia_va_alloc_init(&a, 0x10000ull, M16) == 0);
    check_stats(&a, 0, M16, 1);

    /* 4K alloc takes front slice */
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, &v0) == 0);
    assert(v0 == 0x10000ull);
    check_stats(&a, PAGE, M16 - PAGE, 1);

    /* 64K alloc skips padding up to 0x20000 -> middle split */
    assert(ninpia_va_alloc_range(&a, K64, K64, &v1) == 0);
    assert(v1 == 0x20000ull);
    assert((v1 & (K64 - 1ull)) == 0ull);
    check_stats(&a, PAGE + K64, M16 - PAGE - K64, 2);

    /* 2M alloc skips up to 0x200000 -> middle split */
    assert(ninpia_va_alloc_range(&a, M2, M2, &v2) == 0);
    assert(v2 == 0x200000ull);
    assert((v2 & (M2 - 1ull)) == 0ull);
    check_stats(&a, PAGE + K64 + M2, M16 - PAGE - K64 - M2, 3);

    /* Overlap / double-free checks */
    assert(ninpia_va_free_range(&a, v1, K64 * 2ull) == EINVAL); /* overlaps free suffix */
    assert(ninpia_va_free_range(&a, v1 - PAGE, K64) == EINVAL); /* overlaps free prefix */
    assert(ninpia_va_free_range(&a, v2, M2) == 0);
    assert(ninpia_va_free_range(&a, v2, M2) == EINVAL); /* double free */
    assert(ninpia_va_free_range(&a, v2 + PAGE, PAGE) == EINVAL); /* inside free extent */

    /* Re-free v0 and v1 in order -> single full extent */
    assert(ninpia_va_free_range(&a, v0, PAGE) == 0);
    assert(ninpia_va_free_range(&a, v1, K64) == 0);
    check_stats(&a, 0, M16, 1);

    /* Back-slice test */
    assert(ninpia_va_alloc_range(&a, 0x10000ull + M16 - 0x200000ull, M2, &v3) == 0);
    assert(v3 == 0x200000ull);
    check_stats(&a, M16 - (0x200000ull - 0x10000ull), 0x200000ull - 0x10000ull, 1);
    assert(ninpia_va_free_range(&a, v3, 0x10000ull + M16 - 0x200000ull) == 0);
    check_stats(&a, 0, M16, 1);

    ninpia_va_alloc_destroy(&a);
    printf("[PASS] test_alignment_and_splits\n");
}

static void test_coalescing_and_fragmentation(void) {
    ninpia_va_alloc_t a;
    const size_t N = 16;
    uint64_t vs[16];

    assert(ninpia_va_alloc_init(&a, 0x200000ull, N * K64) == 0);
    for (size_t i = 0; i < N; i++) {
        assert(ninpia_va_alloc_range(&a, K64, K64, &vs[i]) == 0);
        assert(vs[i] == 0x200000ull + i * K64);
    }
    check_stats(&a, N * K64, 0, 0);
    uint64_t dummy = 0;
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, &dummy) == ENOMEM);

    /* Free evens -> 8 non-adjacent extents */
    for (size_t i = 0; i < N; i += 2) {
        assert(ninpia_va_free_range(&a, vs[i], K64) == 0);
    }
    check_stats(&a, (N / 2) * K64, (N / 2) * K64, N / 2);

    /* Fragmentation: cannot fit 128 KiB contiguous even though 512 KiB is free */
    assert(ninpia_va_alloc_range(&a, 2 * K64, K64, &dummy) == ENOMEM);

    /* Middle coalescing: free vs[3] merges vs[2], vs[3], vs[4] into 192 KiB */
    assert(ninpia_va_free_range(&a, vs[3], K64) == 0);
    check_stats(&a, (N / 2 - 1) * K64, (N / 2 + 1) * K64, N / 2 - 1);
    assert(ninpia_va_alloc_range(&a, 3 * K64, K64, &dummy) == 0);
    assert(dummy == vs[2]);
    assert(ninpia_va_free_range(&a, dummy, 3 * K64) == 0);

    /* Reverse coalescing for remaining odds */
    for (size_t k = N / 2; k > 0; k--) {
        size_t i = k * 2 - 1;
        if (i == 3) {
            continue;
        }
        assert(ninpia_va_free_range(&a, vs[i], K64) == 0);
    }
    check_stats(&a, 0, N * K64, 1);

    /* Exact full alloc/free */
    assert(ninpia_va_alloc_range(&a, N * K64, M2, &dummy) == 0);
    assert(dummy == 0x200000ull);
    check_stats(&a, N * K64, 0, 0);
    assert(ninpia_va_free_range(&a, dummy, N * K64) == 0);
    check_stats(&a, 0, N * K64, 1);

    ninpia_va_alloc_destroy(&a);
    printf("[PASS] test_coalescing_and_fragmentation\n");
}

typedef struct stress_ctx {
    ninpia_va_alloc_t *alloc;
    uint32_t seed;
} stress_ctx_t;

typedef struct slot {
    uint64_t va;
    uint64_t size;
} slot_t;

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void *stress_worker(void *arg) {
    stress_ctx_t *ctx = (stress_ctx_t *)arg;
    const uint64_t aligns[4] = { PAGE, 16ull << 10, K64, M2 };
    const uint64_t sizes[5] = { PAGE, 2 * PAGE, 16ull << 10, K64, 128ull << 10 };
    slot_t slots[64];
    size_t n = 0;

    for (int iter = 0; iter < 5000; iter++) {
        uint32_t r = xorshift32(&ctx->seed);
        bool do_alloc = (n == 0) || (n < 64 && (r & 1u) != 0u);
        if (do_alloc) {
            uint64_t sz = sizes[(r >> 1) % 5u];
            uint64_t al = aligns[(r >> 4) % 4u];
            uint64_t va = 0;
            int rc = ninpia_va_alloc_range(ctx->alloc, sz, al, &va);
            if (rc == 0) {
                assert((va & (al - 1ull)) == 0ull);
                slots[n].va = va;
                slots[n].size = sz;
                n++;
            } else {
                assert(rc == ENOMEM);
            }
        } else {
            size_t idx = (size_t)((r >> 1) % n);
            assert(ninpia_va_free_range(ctx->alloc, slots[idx].va, slots[idx].size) == 0);
            slots[idx] = slots[n - 1];
            n--;
        }
    }

    for (size_t i = 0; i < n; i++) {
        assert(ninpia_va_free_range(ctx->alloc, slots[i].va, slots[i].size) == 0);
    }
    return NULL;
}

static void test_multithreaded_stress(void) {
    ninpia_va_alloc_t a;
    const uint64_t arena_sz = 64ull << 20;
    assert(ninpia_va_alloc_init(&a, 0xFFFF800000000000ull, arena_sz) == 0);

    pthread_t th[4];
    stress_ctx_t ctx[4];
    for (int i = 0; i < 4; i++) {
        ctx[i].alloc = &a;
        ctx[i].seed = 0x12345678u + (uint32_t)(i * 0x9E3779B9u);
        assert(pthread_create(&th[i], NULL, stress_worker, &ctx[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        assert(pthread_join(th[i], NULL) == 0);
    }

    check_stats(&a, 0, arena_sz, 1);
    ninpia_va_alloc_destroy(&a);
    printf("[PASS] test_multithreaded_stress (4 threads x 5000 ops)\n");
}

static void test_segregated_range_from(void) {
    ninpia_va_alloc_t a;
    const uint64_t base = 0xFFFF800000000000ull;
    const uint64_t split = base + (64ull << 20);
    const uint64_t arena_sz = 256ull << 20;
    assert(ninpia_va_alloc_init(&a, base, arena_sz) == 0);

    /* Small permanent BO packs at low end [base .. base+64M) */
    uint64_t s0 = 0, s1 = 0, slab0 = 0, big0 = 0, big1 = 0;
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, &s0) == 0);
    assert(s0 == base);

    /* Large transient BO (>512 KiB) allocates above split inside the SAME 1 GiB PDB0 */
    assert(ninpia_va_alloc_range_from(&a, 20ull << 20, K64, split, &big0) == 0);
    assert(big0 == split);
    assert((big0 >> 30) == (base >> 30)); /* Same 1 GiB PDB0 directory! */

    /* Another small permanent BO stays in low zone, NEVER wedging into big0's region */
    assert(ninpia_va_alloc_range(&a, K64, K64, &s1) == 0);
    assert(s1 == base + K64);
    assert(s1 + K64 <= split);

    /* 4 MiB slab with 2 MiB alignment lands on exact 2 MiB leaf boundary in low zone */
    assert(ninpia_va_alloc_range(&a, 4ull << 20, M2, &slab0) == 0);
    assert(slab0 == base + M2);
    assert((slab0 & (M2 - 1ull)) == 0ull);

    /* Free big0, allocate another small BO -> still does not touch >= split */
    assert(ninpia_va_free_range(&a, big0, 20ull << 20) == 0);
    uint64_t s2 = 0;
    assert(ninpia_va_alloc_range(&a, PAGE, PAGE, &s2) == 0);
    assert(s2 == base + PAGE);

    /* Fallback test: fill upper zone [split .. base+256M) completely, then request > split falls back to low zone */
    assert(ninpia_va_alloc_range_from(&a, 192ull << 20, M2, split, &big1) == 0);
    assert(big1 == split);
    uint64_t fb = 0;
    assert(ninpia_va_alloc_range_from(&a, 8ull << 20, M2, split, &fb) == 0);
    assert(fb < split);
    assert((fb & (M2 - 1ull)) == 0ull);

    assert(ninpia_va_free_range(&a, fb, 8ull << 20) == 0);
    assert(ninpia_va_free_range(&a, big1, 192ull << 20) == 0);
    assert(ninpia_va_free_range(&a, s2, PAGE) == 0);
    assert(ninpia_va_free_range(&a, slab0, 4ull << 20) == 0);
    assert(ninpia_va_free_range(&a, s1, K64) == 0);
    assert(ninpia_va_free_range(&a, s0, PAGE) == 0);
    check_stats(&a, 0, arena_sz, 1);

    ninpia_va_alloc_destroy(&a);
    printf("[PASS] test_segregated_range_from\n");
}

int main(void) {
    test_abi_and_canonical();
    test_init_and_invalid_args();
    test_alignment_and_splits();
    test_coalescing_and_fragmentation();
    test_segregated_range_from();
    test_multithreaded_stress();
    printf("ALL TESTS PASSED\n");
    return 0;
}
