/*
 * phx_va_alloc.h — Thread-safe sorted-interval free-list GPUVM VA allocator.
 *
 * All sizes and addresses are 4 KiB page-aligned. Return values follow POSIX
 * errno conventions (0 on success, positive errno on failure).
 */
#ifndef PHX_METAL_VA_ALLOC_H
#define PHX_METAL_VA_ALLOC_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct phx_va_extent {
    uint64_t start;
    uint64_t size;
    struct phx_va_extent *next;
} phx_va_extent_t;

typedef struct phx_va_alloc {
    pthread_mutex_t lock;
    uint64_t base;
    uint64_t size;
    uint64_t end;          /* base + size (guaranteed <= UINT64_MAX) */
    uint64_t free_bytes;
    size_t num_extents;
    phx_va_extent_t *head; /* sorted ascending, non-overlapping, non-adjacent */
    bool initialized;
} phx_va_alloc_t;

/*
 * Initialize an arena covering [base, base + size).
 * Rejects NULL alloc, size == 0, unaligned base/size, or base + size overflow.
 * Allows base up to UINT64_MAX - size safely.
 */
int phx_va_alloc_init(phx_va_alloc_t *alloc, uint64_t base, uint64_t size);

/* Release all free-list nodes and destroy the mutex. Safe on NULL/uninit. */
void phx_va_alloc_destroy(phx_va_alloc_t *alloc);

/*
 * Allocate a first-fit range of `size` bytes aligned to `align`.
 * `size` must be > 0 and page-aligned (4096).
 * `align` must be a power of two in [4096, 2 MiB].
 * Returns 0 on success, EINVAL on bad args, ENOMEM if insufficient space.
 */
int phx_va_alloc_range(phx_va_alloc_t *alloc, uint64_t size, uint64_t align, uint64_t *out_va);

/*
 * Return [va, va + size) to the free list, coalescing with adjacent extents.
 * Strictly rejects 0 size, unaligned va/size, out-of-bounds, and any
 * overlap/double-free with EINVAL. Returns ENOMEM if a split node cannot be
 * allocated (leaving the arena unmodified).
 */
int phx_va_free_range(phx_va_alloc_t *alloc, uint64_t va, uint64_t size);

/* Query current used bytes, free bytes, and free-extent count atomically. */
int phx_va_stats(phx_va_alloc_t *alloc, uint64_t *used_bytes, uint64_t *free_bytes,
                 size_t *num_extents);

#ifdef __cplusplus
}
#endif

#endif /* PHX_METAL_VA_ALLOC_H */
