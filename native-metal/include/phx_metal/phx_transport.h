/*
 * phx_transport.h — Direct IOKit ('N48N') userspace transport to PhxBringup.kext.
 *
 * Return values follow POSIX errno conventions (0 on success, positive errno
 * on failure).
 */
#ifndef PHX_METAL_TRANSPORT_H
#define PHX_METAL_TRANSPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "phx_native_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Allocation flags for phx_bo_alloc / phx_bo_import_host */
#define PHX_BO_CPU_MAP (1u << 0)
#define PHX_BO_LOW_VA  (1u << 1)
#define PHX_BO_EXEC    (1u << 2)

typedef struct phx_dev phx_dev_t;

typedef struct phx_bo {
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
} phx_bo_t;

typedef struct phx_ib {
    uint64_t va_start;     /* canonical GPU VA, 4-byte aligned */
    uint32_t ib_bytes;     /* > 0, multiple of 4, <= PHX_AMDGPU_IB_MAX_DWORDS * 4 */
    uint32_t flags;        /* PHX_AMDGPU_IB_FLAG_* */
} phx_ib_t;

/* Open PhxBringup ('N48N'), handshake HELLO, query info/topology, allocate ctx & VA arenas. */
int phx_dev_open(phx_dev_t **out);

/* Free default context, destroy VA arenas, close IOKit connection, and free dev. */
void phx_dev_close(phx_dev_t *dev);

/* Cached info structure returned by PHXN_SEL_QUERYINFO at open time (NULL if !dev). */
const struct phxn_info *phx_dev_info(const phx_dev_t *dev);

/* Real-time sum of bytes held by live non-host-import BOs allocated on `dev`. */
uint64_t phx_dev_live_bo_bytes(const phx_dev_t *dev);

/* Cached ABI minor version returned by PHXN_SEL_HELLO (0 if !dev). */
uint32_t phx_dev_abi_minor(const phx_dev_t *dev);

/* Copy cached topology if available. Returns 0 on success, ENOENT if unavailable. */
int phx_dev_topology(const phx_dev_t *dev, struct phx_topology *out);

/*
 * Allocate a BO via PHXN_SEL_BOCREATE, reserve GPU VA, map via PHXN_SEL_GEMVA,
 * and optionally CPU-map via IOConnectMapMemory64 (if PHX_BO_CPU_MAP is set).
 * Full unwind on any partial failure.
 */
int phx_bo_alloc(phx_dev_t *dev, uint64_t size, uint64_t align, uint64_t domain,
                 uint64_t domain_flags, uint32_t alloc_flags, uint32_t va_flags,
                 phx_bo_t **out_bo);

/*
 * Import page-aligned caller memory via PHXN_SEL_BOIMPORTHOST, reserve GPU VA,
 * and map via PHXN_SEL_GEMVA. Does NOT call IOConnectMapMemory64/UnmapMemory64
 * on caller pages; bo->cpu_ptr stores host_ptr as a borrowed pointer.
 */
int phx_bo_import_host(phx_dev_t *dev, void *host_ptr, uint64_t size,
                       uint32_t alloc_flags, uint32_t va_flags, phx_bo_t **out_bo);

/*
 * Unmap CPU mapping (if owned), free BO in kernel (which unmaps GPUVM and waits
 * for lastSeq), return GPU VA to its arena, and free `bo`.
 */
void phx_bo_free(phx_dev_t *dev, phx_bo_t *bo);

/*
 * M9B Sparse Textures: reserve/release contiguous GPUVM VA ranges and map/unmap
 * arbitrary 4 KiB-aligned sub-ranges of existing BOs at 64 KiB tile granularity.
 */
int  phx_va_reserve(phx_dev_t *dev, uint64_t size, uint64_t align, uint64_t *out_va);
void phx_va_release(phx_dev_t *dev, uint64_t va, uint64_t size);
int  phx_va_map_bo_range(phx_dev_t *dev, uint32_t bo_handle, uint64_t gpu_va,
                         uint64_t offset_in_bo, uint64_t map_size, uint32_t va_flags);
int  phx_va_unmap_bo_range(phx_dev_t *dev, uint32_t bo_handle, uint64_t gpu_va,
                           uint64_t offset_in_bo, uint64_t map_size);

/* Submit 1..PHXN_MAX_IBS indirect buffers on a single engine (`ip_type`). */
int phx_submit_ibs(phx_dev_t *dev, uint32_t ip_type, const phx_ib_t *ibs,
                   uint32_t num_ibs, uint64_t *out_seq);

/* Wait for submission fence `seq` up to `timeout_ns`. Returns ETIMEDOUT if still busy. */
int phx_wait_seq(phx_dev_t *dev, uint64_t seq, uint64_t timeout_ns, uint64_t *out_retired);

/* Forward IOSurface GPU composite mark (PHXN_SEL_SURF_GPU_MARK) to NMXAccel. */
int phx_surf_gpu_mark(phx_dev_t *dev, uint32_t surface_id, bool pending, uint32_t *out_status);

#ifdef __cplusplus
}
#endif

#endif /* PHX_METAL_TRANSPORT_H */
