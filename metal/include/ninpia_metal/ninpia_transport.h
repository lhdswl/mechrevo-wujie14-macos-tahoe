/*
 * ninpia_transport.h — Direct IOKit ('N48N') userspace transport to NinpiaKMD.kext.
 *
 * Return values follow POSIX errno conventions (0 on success, positive errno
 * on failure).
 */
#ifndef NINPIA_METAL_TRANSPORT_H
#define NINPIA_METAL_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ninpia_native_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Allocation flags for ninpia_bo_alloc / ninpia_bo_import_host */
#define NINPIA_BO_CPU_MAP (1u << 0)
#define NINPIA_BO_LOW_VA  (1u << 1)
#define NINPIA_BO_EXEC    (1u << 2)

typedef struct ninpia_dev ninpia_dev_t;

typedef struct ninpia_bo {
    uint32_t handle;
    uint32_t domain;
    uint32_t placed_bits;
    uint32_t va_flags;
    uint64_t size;
    uint64_t gpu_va;       /* canonical 64-bit GPU VA */
    void    *cpu_ptr;      /* mapped CPU pointer, or borrowed host_ptr if is_host_import */
    uint64_t cpu_len;      /* IOConnectMapMemory64 length (0 if not mapped by transport) */
    bool     is_high_va;
    bool     is_host_import;
    bool     is_cpu_mapped;
} ninpia_bo_t;

typedef struct ninpia_ib {
    uint64_t va_start;     /* canonical GPU VA, 4-byte aligned */
    uint32_t ib_bytes;     /* > 0, multiple of 4, <= NINPIA_AMDGPU_IB_MAX_DWORDS * 4 */
    uint32_t flags;        /* NINPIA_AMDGPU_IB_FLAG_* */
} ninpia_ib_t;

/* Open NinpiaKMD ('N48N'), handshake HELLO, query info/topology, allocate ctx & VA arenas. */
int ninpia_dev_open(ninpia_dev_t **out);

/* Free default context, destroy VA arenas, close IOKit connection, and free dev. */
void ninpia_dev_close(ninpia_dev_t *dev);

/* Cached info structure returned by NINPIAN_SEL_QUERYINFO at open time (NULL if !dev). */
const struct phxn_info *ninpia_dev_info(const ninpia_dev_t *dev);

/* Real-time sum of bytes held by live non-host-import BOs allocated on `dev`. */
uint64_t ninpia_dev_live_bo_bytes(const ninpia_dev_t *dev);

/* Cached ABI minor version returned by NINPIAN_SEL_HELLO (0 if !dev). */
uint32_t ninpia_dev_abi_minor(const ninpia_dev_t *dev);

/* Copy cached topology if available. Returns 0 on success, ENOENT if unavailable. */
int ninpia_dev_topology(const ninpia_dev_t *dev, struct ninpia_topology *out);

/*
 * Allocate a BO via NINPIAN_SEL_BOCREATE, reserve GPU VA, map via NINPIAN_SEL_GEMVA,
 * and optionally CPU-map via IOConnectMapMemory64 (if NINPIA_BO_CPU_MAP is set).
 * Full unwind on any partial failure.
 */
int ninpia_bo_alloc(ninpia_dev_t *dev, uint64_t size, uint64_t align, uint64_t domain,
                 uint64_t domain_flags, uint32_t alloc_flags, uint32_t va_flags,
                 ninpia_bo_t **out_bo);

/*
 * Import page-aligned caller memory via NINPIAN_SEL_BOIMPORTHOST, reserve GPU VA,
 * and map via NINPIAN_SEL_GEMVA. Does NOT call IOConnectMapMemory64/UnmapMemory64
 * on caller pages; bo->cpu_ptr stores host_ptr as a borrowed pointer.
 */
int ninpia_bo_import_host(ninpia_dev_t *dev, void *host_ptr, uint64_t size,
                       uint32_t alloc_flags, uint32_t va_flags, ninpia_bo_t **out_bo);

/*
 * Lazily map a non-CPU-mapped BO into the current task via IOConnectMapMemory64.
 * Thread-safe and idempotent: returns 0 immediately if already mapped or host-imported.
 */
int ninpia_bo_map_cpu(ninpia_dev_t *dev, ninpia_bo_t *bo);

/*
 * Unmap CPU mapping (if owned), free BO in kernel (which unmaps GPUVM and waits
 * for lastSeq), return GPU VA to its arena, and free `bo`.
 */
void ninpia_bo_free(ninpia_dev_t *dev, ninpia_bo_t *bo);

/*
 * Batch-free 1..N BOs via KMD Build 109+ NINPIAN_SEL_GEMVA_BATCH (14), coalescing
 * kernel boundary crossings, GPU fence drain, submit barrier, and TLB invalidation.
 * Automatically falls back to individual ninpia_bo_free() on older KMD builds or when
 * NINPIA_NO_BATCH_VM=1 / NINPIA_NO_BATCH_VM=1 is set.
 */
void ninpia_bo_free_batch(ninpia_dev_t *dev, ninpia_bo_t *const *bos, uint32_t count);

/*
 * Execute a batch of 1..N GPUVM MAP/UNMAP/CLEAR operations via NINPIAN_SEL_GEMVA_BATCH
 * with automatic per-op NINPIAN_SEL_GEMVA fallback on older KMD builds.
 */
int ninpia_va_batch(ninpia_dev_t *dev, const struct phxn_gem_va *ops, uint32_t count);

/*
 * M9B Sparse Textures: reserve/release contiguous GPUVM VA ranges and map/unmap
 * arbitrary 4 KiB-aligned sub-ranges of existing BOs at 64 KiB tile granularity.
 */
int  ninpia_va_reserve(ninpia_dev_t *dev, uint64_t size, uint64_t align, uint64_t *out_va);
void ninpia_va_release(ninpia_dev_t *dev, uint64_t va, uint64_t size);
int  ninpia_va_map_bo_range(ninpia_dev_t *dev, uint32_t bo_handle, uint64_t gpu_va,
                         uint64_t offset_in_bo, uint64_t map_size, uint32_t va_flags);
int  ninpia_va_unmap_bo_range(ninpia_dev_t *dev, uint32_t bo_handle, uint64_t gpu_va,
                           uint64_t offset_in_bo, uint64_t map_size);

/* Submit 1..NINPIAN_MAX_IBS indirect buffers on a single engine (`ip_type`). */
int ninpia_submit_ibs(ninpia_dev_t *dev, uint32_t ip_type, const ninpia_ib_t *ibs,
                   uint32_t num_ibs, uint64_t *out_seq);

/* Wait for submission fence `seq` up to `timeout_ns`. Returns ETIMEDOUT if still busy. */
int ninpia_wait_seq(ninpia_dev_t *dev, uint64_t seq, uint64_t timeout_ns, uint64_t *out_retired);

/* Forward IOSurface GPU composite mark (NINPIAN_SEL_SURF_GPU_MARK) to NinpiaAccelerator. */
int ninpia_surf_gpu_mark(ninpia_dev_t *dev, uint32_t surface_id, bool pending, uint32_t *out_status);

/* Compiled sizeof(ninpia_va_alloc_t) inside ninpia_transport.o for cross-TU ABI checks. */
size_t ninpia_transport_va_alloc_sizeof(void);

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_TRANSPORT_H */
