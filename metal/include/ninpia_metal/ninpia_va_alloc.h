/*
 * ninpia_va_alloc.h — Thread-safe sorted-interval free-list GPUVM VA allocator.
 *
 * All sizes and addresses are 4 KiB page-aligned. Return values follow POSIX
 * errno conventions (0 on success, positive errno on failure).
 */
#ifndef NINPIA_METAL_VA_ALLOC_H
#define NINPIA_METAL_VA_ALLOC_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ninpia_va_extent {
    uint64_t start;
    uint64_t size;
    struct ninpia_va_extent *next;
} ninpia_va_extent_t;

typedef struct ninpia_va_alloc {
    pthread_mutex_t lock;
    uint64_t base;
    uint64_t size;
    uint64_t end;          /* base + size (guaranteed <= UINT64_MAX) */
    uint64_t free_bytes;
    size_t num_extents;
    ninpia_va_extent_t *head; /* sorted ascending, non-overlapping, non-adjacent */
    ninpia_va_extent_t *node_pool; /* recycled extent nodes (avoids malloc/free under lock) */
    uint32_t node_pool_count;
    bool initialized;
} ninpia_va_alloc_t;

/*
 * Initialize an arena covering [base, base + size).
 * Rejects NULL alloc, size == 0, unaligned base/size, or base + size overflow.
 * Allows base up to UINT64_MAX - size safely.
 */
int ninpia_va_alloc_init(ninpia_va_alloc_t *alloc, uint64_t base, uint64_t size);

/* Release all free-list nodes and destroy the mutex. Safe on NULL/uninit. */
void ninpia_va_alloc_destroy(ninpia_va_alloc_t *alloc);

/*
 * Allocate a first-fit range of `size` bytes aligned to `align`.
 * `size` must be > 0 and page-aligned (4096).
 * `align` must be a power of two in [4096, 2 MiB].
 * Returns 0 on success, EINVAL on bad args, ENOMEM if insufficient space.
 */
int ninpia_va_alloc_range(ninpia_va_alloc_t *alloc, uint64_t size, uint64_t align, uint64_t *out_va);

/*
 * Size-segregated first-fit allocation preferring addresses >= `min_va` (falls back
 * to full-arena first-fit from `alloc->base` if no extent >= `min_va` satisfies
 * the request). Keeps small long-lived allocations densely packed at the bottom
 * of the arena while large/transient buffers & IOSurfaces live above `min_va`
 * inside the same 1 GiB PDB0 directory.
 */
int ninpia_va_alloc_range_from(ninpia_va_alloc_t *alloc, uint64_t size, uint64_t align,
                               uint64_t min_va, uint64_t *out_va);

/*
 * Return [va, va + size) to the free list, coalescing with adjacent extents.
 * Strictly rejects 0 size, unaligned va/size, out-of-bounds, and any
 * overlap/double-free with EINVAL. Returns ENOMEM if a split node cannot be
 * allocated (leaving the arena unmodified).
 */
int ninpia_va_free_range(ninpia_va_alloc_t *alloc, uint64_t va, uint64_t size);

/* Query current used bytes, free bytes, and free-extent count atomically. */
int ninpia_va_stats(ninpia_va_alloc_t *alloc, uint64_t *used_bytes, uint64_t *free_bytes,
                 size_t *num_extents);

/* Compiled sizeof(ninpia_va_alloc_t) inside ninpia_va_alloc.o for cross-TU ABI checks. */
size_t ninpia_va_alloc_struct_sizeof(void);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_VA_ALLOC_H */
