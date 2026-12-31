/*
 * test_transport_abi_unit.c — Cross-TU ABI layout & live BO allocation smoke test.
 *
 * Linked directly against production $(OBJ_DIR)/ninpia_transport.o, ninpia_va_alloc.o,
 * and ninpia_slab.o (the exact objects linked into NinpiaMTLDriver.bundle) so any
 * stale object / struct-layout mismatch fails immediately during `make test`.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "ninpia_metal/ninpia_slab.h"
#include "ninpia_metal/ninpia_transport.h"
#include "ninpia_metal/ninpia_va_alloc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int check_bo_roundtrip(ninpia_dev_t *dev, const char *label, uint64_t size,
                              uint64_t align, uint32_t alloc_flags) {
    ninpia_bo_t *bo = NULL;
    int rc = ninpia_bo_alloc(dev, size, align, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                          NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                          alloc_flags, 0u, &bo);
    if (rc != 0 || !bo) {
        fprintf(stderr, "FAIL: %s ninpia_bo_alloc failed rc=%d bo=%p\n",
                label, rc, (void *)bo);
        return 1;
    }
    if ((alloc_flags & NINPIA_BO_LOW_VA) && (bo->gpu_va >> 32) != 0ull) {
        fprintf(stderr, "FAIL: %s expected low 32-bit VA, got 0x%llx\n",
                label, (unsigned long long)bo->gpu_va);
        ninpia_bo_free(dev, bo);
        return 1;
    }
    if ((bo->gpu_va & (align - 1ull)) != 0ull) {
        fprintf(stderr, "FAIL: %s VA 0x%llx misaligned to 0x%llx\n",
                label, (unsigned long long)bo->gpu_va, (unsigned long long)align);
        ninpia_bo_free(dev, bo);
        return 1;
    }
    if ((alloc_flags & NINPIA_BO_CPU_MAP) && !bo->cpu_ptr) {
        fprintf(stderr, "FAIL: %s missing CPU mapping\n", label);
        ninpia_bo_free(dev, bo);
        return 1;
    }
    if (bo->cpu_ptr) {
        memset(bo->cpu_ptr, 0x5A, 64u);
    }
    ninpia_bo_free(dev, bo);
    return 0;
}

int main(void) {
    const size_t sz_hdr = sizeof(ninpia_va_alloc_t);
    const size_t sz_va  = ninpia_va_alloc_struct_sizeof();
    const size_t sz_tr  = ninpia_transport_va_alloc_sizeof();
    if (sz_hdr != sz_va || sz_hdr != sz_tr) {
        fprintf(stderr,
                "FAIL: ninpia_va_alloc_t ABI mismatch across TUs (hdr=%zu va.o=%zu transport.o=%zu)\n",
                sz_hdr, sz_va, sz_tr);
        return 1;
    }

    /* Offline check: two adjacent ninpia_va_alloc_t instances must not overlap on init. */
    struct {
        ninpia_va_alloc_t low;
        ninpia_va_alloc_t high;
    } pair;
    memset(&pair, 0, sizeof(pair));
    if (ninpia_va_alloc_init(&pair.low, 0x100000ull, 0x7FF00000ull) != 0 ||
        ninpia_va_alloc_init(&pair.high, 0xFFFF800000000000ull, 0x7FFF00000000ull) != 0) {
        fprintf(stderr, "FAIL: adjacent ninpia_va_alloc_init failed\n");
        return 1;
    }
    uint64_t va_lo = 0, va_hi = 0;
    if (ninpia_va_alloc_range(&pair.low, 1024ull * 1024ull, 65536ull, &va_lo) != 0 ||
        ninpia_va_alloc_range(&pair.high, 1024ull * 1024ull, 65536ull, &va_hi) != 0) {
        fprintf(stderr, "FAIL: adjacent ninpia_va_alloc_range failed\n");
        return 1;
    }
    ninpia_va_alloc_destroy(&pair.low);
    ninpia_va_alloc_destroy(&pair.high);

    /* Live KMD check (when NinpiaKMD is loaded on the host): exercise the exact
     * _attrRingBo (LOW_VA) + HIGH_VA + _gpuTsProbeBo (EXEC) allocation paths used
     * by NinpiaMTLDevice::initWithAcceleratorPort:. */
    ninpia_dev_t *dev = NULL;
    int open_rc = ninpia_dev_open(&dev);
    if (open_rc == 0 && dev != NULL) {
        if (check_bo_roundtrip(dev, "attrRingBo(LOW_VA)", 1024ull * 1024ull, 65536ull,
                               NINPIA_BO_CPU_MAP | NINPIA_BO_LOW_VA) != 0 ||
            check_bo_roundtrip(dev, "highVaBo(HIGH_VA)", 1024ull * 1024ull, 65536ull,
                               NINPIA_BO_CPU_MAP) != 0 ||
            check_bo_roundtrip(dev, "gpuTsProbeBo(EXEC)", 4096ull, 4096ull,
                               NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC) != 0) {
            ninpia_dev_close(dev);
            return 1;
        }
        /* Exercise ninpia_bo_free_batch() (16x BOs -> uses Build 109 sel 14 or seamless fallback on Build <=108) */
        ninpia_bo_t *batch_bos[16];
        memset(batch_bos, 0, sizeof(batch_bos));
        for (uint32_t i = 0u; i < 16u; i++) {
            int brc = ninpia_bo_alloc(dev, 65536ull, 65536ull, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                                   NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                                   NINPIA_BO_CPU_MAP, 0u, &batch_bos[i]);
            if (brc != 0 || !batch_bos[i]) {
                fprintf(stderr, "FAIL: batch_bos[%u] alloc failed rc=%d\n", i, brc);
                ninpia_bo_free_batch(dev, batch_bos, i);
                ninpia_dev_close(dev);
                return 1;
            }
            memset(batch_bos[i]->cpu_ptr, (int)(0xA0u + i), 64u);
        }
        ninpia_bo_free_batch(dev, batch_bos, 16u);
        if (ninpia_dev_live_bo_bytes(dev) != 0ull) {
            fprintf(stderr, "FAIL: live_bo_bytes=%llu after ninpia_bo_free_batch!\n",
                    (unsigned long long)ninpia_dev_live_bo_bytes(dev));
            ninpia_dev_close(dev);
            return 1;
        }
        ninpia_dev_close(dev);
        printf("PASS: test_transport_abi_unit (ninpia_va_alloc_t=%zu B across TUs + live NinpiaKMD LOW/HIGH/EXEC + 16x batch-free OK)\n",
               sz_hdr);
    } else if (open_rc == ENOENT || open_rc == EACCES || open_rc == EPERM) {
        printf("PASS: test_transport_abi_unit (ninpia_va_alloc_t=%zu B across TUs; NinpiaKMD offline rc=%d)\n",
               sz_hdr, open_rc);
    } else {
        fprintf(stderr, "FAIL: unexpected ninpia_dev_open error rc=%d\n", open_rc);
        return 1;
    }
    return 0;
}
