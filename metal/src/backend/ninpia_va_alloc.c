/*
 * ninpia_va_alloc.c — Thread-safe sorted-interval free-list GPUVM VA allocator.
 */
#include "ninpia_metal/ninpia_va_alloc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "ninpia_metal/ninpia_native_abi.h"

static bool is_valid_align(uint64_t align) {
    return align >= NINPIA_VA_MIN_ALIGN &&
           align <= NINPIA_VA_MAX_ALIGN &&
           (align & (align - 1ull)) == 0ull;
}

static bool is_page_aligned(uint64_t v) {
    return (v & (NINPIA_VA_PAGE_SIZE - 1ull)) == 0ull;
}

int ninpia_va_alloc_init(ninpia_va_alloc_t *alloc, uint64_t base, uint64_t size) {
    if (!alloc || size == 0ull || !is_page_aligned(base) || !is_page_aligned(size)) {
        return EINVAL;
    }
    if (size > UINT64_MAX - base) {
        return EINVAL;
    }

    memset(alloc, 0, sizeof(*alloc));

    ninpia_va_extent_t *ext = (ninpia_va_extent_t *)malloc(sizeof(*ext));
    if (!ext) {
        return ENOMEM;
    }

    int rc = pthread_mutex_init(&alloc->lock, NULL);
    if (rc != 0) {
        free(ext);
        return rc;
    }

    ext->start = base;
    ext->size = size;
    ext->next = NULL;

    alloc->base = base;
    alloc->size = size;
    alloc->end = base + size;
    alloc->free_bytes = size;
    alloc->num_extents = 1;
    alloc->head = ext;
    alloc->initialized = true;
    return 0;
}

static ninpia_va_extent_t *va_node_alloc_locked(ninpia_va_alloc_t *alloc) {
    if (alloc->node_pool) {
        ninpia_va_extent_t *n = alloc->node_pool;
        alloc->node_pool = n->next;
        if (alloc->node_pool_count > 0u) alloc->node_pool_count--;
        n->next = NULL;
        return n;
    }
    return (ninpia_va_extent_t *)malloc(sizeof(ninpia_va_extent_t));
}

static void va_node_free_locked(ninpia_va_alloc_t *alloc, ninpia_va_extent_t *n) {
    if (!n) return;
    if (alloc->node_pool_count < 256u) {
        n->next = alloc->node_pool;
        alloc->node_pool = n;
        alloc->node_pool_count++;
    } else {
        free(n);
    }
}

void ninpia_va_alloc_destroy(ninpia_va_alloc_t *alloc) {
    if (!alloc || !alloc->initialized) {
        return;
    }

    pthread_mutex_lock(&alloc->lock);
    ninpia_va_extent_t *cur = alloc->head;
    while (cur) {
        ninpia_va_extent_t *next = cur->next;
        free(cur);
        cur = next;
    }
    ninpia_va_extent_t *pn = alloc->node_pool;
    while (pn) {
        ninpia_va_extent_t *next = pn->next;
        free(pn);
        pn = next;
    }
    alloc->head = NULL;
    alloc->node_pool = NULL;
    alloc->node_pool_count = 0u;
    alloc->num_extents = 0;
    alloc->free_bytes = 0;
    alloc->initialized = false;
    pthread_mutex_unlock(&alloc->lock);

    pthread_mutex_destroy(&alloc->lock);
}

static int va_alloc_pass_locked(ninpia_va_alloc_t *alloc, uint64_t size, uint64_t align,
                                uint64_t min_va, uint64_t *out_va) {
    ninpia_va_extent_t *prev = NULL;
    ninpia_va_extent_t *cur = alloc->head;
    while (cur) {
        uint64_t ext_end = cur->start + cur->size;
        if (min_va < ext_end) {
            uint64_t search_start = (cur->start < min_va) ? min_va : cur->start;
            uint64_t rem = search_start & (align - 1ull);
            uint64_t align_pad = rem ? (align - rem) : 0ull;
            uint64_t avail = ext_end - search_start;

            if (align_pad <= avail && size <= avail - align_pad) {
                uint64_t aligned = search_start + align_pad;
                uint64_t prefix = aligned - cur->start;
                uint64_t suffix = ext_end - (aligned + size);

                if (prefix == 0ull && suffix == 0ull) {
                    if (prev) {
                        prev->next = cur->next;
                    } else {
                        alloc->head = cur->next;
                    }
                    va_node_free_locked(alloc, cur);
                    alloc->num_extents--;
                } else if (prefix == 0ull) {
                    cur->start = aligned + size;
                    cur->size = suffix;
                } else if (suffix == 0ull) {
                    cur->size = prefix;
                } else {
                    ninpia_va_extent_t *right = va_node_alloc_locked(alloc);
                    if (!right) {
                        return ENOMEM;
                    }
                    right->start = aligned + size;
                    right->size = suffix;
                    right->next = cur->next;
                    cur->size = prefix;
                    cur->next = right;
                    alloc->num_extents++;
                }

                alloc->free_bytes -= size;
                *out_va = aligned;
                return 0;
            }
        }

        prev = cur;
        cur = cur->next;
    }
    return ENOMEM;
}

int ninpia_va_alloc_range_from(ninpia_va_alloc_t *alloc, uint64_t size, uint64_t align,
                               uint64_t min_va, uint64_t *out_va) {
    if (!alloc || !out_va || size == 0ull || !is_page_aligned(size) || !is_valid_align(align)) {
        return EINVAL;
    }

    pthread_mutex_lock(&alloc->lock);
    if (!alloc->initialized) {
        pthread_mutex_unlock(&alloc->lock);
        return EINVAL;
    }
    if (size > alloc->free_bytes) {
        pthread_mutex_unlock(&alloc->lock);
        return ENOMEM;
    }

    uint64_t eff_min = (min_va > alloc->base) ? min_va : alloc->base;
    int rc = va_alloc_pass_locked(alloc, size, align, eff_min, out_va);
    if (rc == ENOMEM && eff_min > alloc->base) {
        /* Fallback to lower zone if the preferred upper zone could not fit this request */
        rc = va_alloc_pass_locked(alloc, size, align, alloc->base, out_va);
    }

    pthread_mutex_unlock(&alloc->lock);
    return rc;
}

int ninpia_va_alloc_range(ninpia_va_alloc_t *alloc, uint64_t size, uint64_t align, uint64_t *out_va) {
    return ninpia_va_alloc_range_from(alloc, size, align, 0ull, out_va);
}

int ninpia_va_free_range(ninpia_va_alloc_t *alloc, uint64_t va, uint64_t size) {
    if (!alloc || size == 0ull || !is_page_aligned(va) || !is_page_aligned(size)) {
        return EINVAL;
    }

    pthread_mutex_lock(&alloc->lock);
    if (!alloc->initialized) {
        pthread_mutex_unlock(&alloc->lock);
        return EINVAL;
    }

    if (va < alloc->base || va > alloc->end || size > alloc->end - va) {
        pthread_mutex_unlock(&alloc->lock);
        return EINVAL;
    }

    uint64_t va_end = va + size;
    ninpia_va_extent_t *prev = NULL;
    ninpia_va_extent_t *cur = alloc->head;
    while (cur && cur->start < va) {
        prev = cur;
        cur = cur->next;
    }

    /* Check overlap / double-free against neighboring free extents */
    if (prev && prev->start + prev->size > va) {
        pthread_mutex_unlock(&alloc->lock);
        return EINVAL;
    }
    if (cur && va_end > cur->start) {
        pthread_mutex_unlock(&alloc->lock);
        return EINVAL;
    }

    bool merge_prev = (prev != NULL && prev->start + prev->size == va);
    bool merge_next = (cur != NULL && va_end == cur->start);

    if (merge_prev && merge_next) {
        prev->size += size + cur->size;
        prev->next = cur->next;
        va_node_free_locked(alloc, cur);
        alloc->num_extents--;
    } else if (merge_prev) {
        prev->size += size;
    } else if (merge_next) {
        cur->start = va;
        cur->size += size;
    } else {
        ninpia_va_extent_t *node = va_node_alloc_locked(alloc);
        if (!node) {
            pthread_mutex_unlock(&alloc->lock);
            return ENOMEM;
        }
        node->start = va;
        node->size = size;
        node->next = cur;
        if (prev) {
            prev->next = node;
        } else {
            alloc->head = node;
        }
        alloc->num_extents++;
    }

    alloc->free_bytes += size;
    pthread_mutex_unlock(&alloc->lock);
    return 0;
}

int ninpia_va_stats(ninpia_va_alloc_t *alloc, uint64_t *used_bytes, uint64_t *free_bytes,
                 size_t *num_extents) {
    if (!alloc) {
        return EINVAL;
    }

    pthread_mutex_lock(&alloc->lock);
    if (!alloc->initialized) {
        pthread_mutex_unlock(&alloc->lock);
        return EINVAL;
    }
    if (used_bytes) {
        *used_bytes = alloc->size - alloc->free_bytes;
    }
    if (free_bytes) {
        *free_bytes = alloc->free_bytes;
    }
    if (num_extents) {
        *num_extents = alloc->num_extents;
    }
    pthread_mutex_unlock(&alloc->lock);
    return 0;
}

size_t ninpia_va_alloc_struct_sizeof(void) {
    return sizeof(ninpia_va_alloc_t);
}
