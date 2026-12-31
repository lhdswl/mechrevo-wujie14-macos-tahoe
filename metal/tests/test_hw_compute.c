/*
 * test_hw_compute.c — Live AMD Radeon 780M (GFX11.0.3 / Phoenix) hardware
 *                     proof-of-life for NinpiaMetal Milestone 1.
 *
 * ZERO Vulkan. ZERO NinpiaMTL. ZERO Metal framework. ZERO legacy_translator.
 * Talks directly to NinpiaKMD.kext Build 68 ('N48N') using PM4 Type-3 IBs
 * and hand-verified RDNA3 wave32 machine code.
 *
 * Tests:
 *   1. PM4 WRITE_DATA: writes 4 magic dwords to GPU memory, reads back on CPU.
 *   2. PM4 DMA_DATA:   64 KiB copy (src -> dst) + 64 KiB constant fill (0x5A5AA5A5).
 *   3. RDNA3 Compute:  dispatches 2 wave32 workgroups (64 threads) executing
 *                      out[tid] = (in[tid] ^ 0x13370000u) + tid * 3u.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ninpia_metal/gfx11_pm4.h"
#include "ninpia_metal/ninpia_transport.h"

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int submit_and_wait(ninpia_dev_t *dev, const ninpia_bo_t *ib_bo, pm4_cmdbuf_t *cb,
                           uint64_t *out_elapsed_us) {
    /* Pad universal GFX-ring IB to 8-dword (32-byte) boundary with 1-dw NOP_PAD. */
    while ((cb->len_dw & 7u) != 0u) {
        int prc = pm4_emit_nop(cb, 0u);
        if (prc != 0) {
            fprintf(stderr, "pm4_emit_nop pad failed: %d\n", prc);
            return -prc;
        }
    }
    ninpia_ib_t ib = {
        .va_start = ib_bo->gpu_va,
        .ib_bytes = pm4_bytes(cb),
        .flags = 0u,
    };
    uint64_t seq = 0, retired = 0;
    const uint64_t t0 = now_ns();
    int rc = ninpia_submit_ibs(dev, NINPIA_AMDGPU_HW_IP_GFX, &ib, 1u, &seq);
    if (rc != 0) {
        fprintf(stderr, "ninpia_submit_ibs failed: rc=%d (%s)\n", rc, strerror(rc));
        return rc;
    }
    rc = ninpia_wait_seq(dev, seq, NINPIAN_WAIT_CAP_NS, &retired);
    const uint64_t t1 = now_ns();
    if (rc != 0) {
        fprintf(stderr, "ninpia_wait_seq(seq=%" PRIu64 ") failed: rc=%d (%s), retired=%" PRIu64 "\n",
                seq, rc, strerror(rc), retired);
        return rc;
    }
    if (out_elapsed_us) {
        *out_elapsed_us = (t1 - t0) / 1000ull;
    }
    return 0;
}

/* Test 1: PM4 WRITE_DATA */
static int test_hw_write_data(ninpia_dev_t *dev) {
    static const uint32_t magic[4] = {
        0xCAFEBABEu, 0xDEADBEEFu, 0x11223344u, 0x780A780Bu
    };
    ninpia_bo_t *ib_bo = NULL;
    ninpia_bo_t *dst_bo = NULL;
    int rc = 0;

    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &ib_bo);
    if (rc != 0) {
        fprintf(stderr, "[T1] ib alloc failed: %d\n", rc);
        goto out;
    }
    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP, 0u, &dst_bo);
    if (rc != 0) {
        fprintf(stderr, "[T1] dst alloc failed: %d\n", rc);
        goto out;
    }
    memset(dst_bo->cpu_ptr, 0, dst_bo->size);

    pm4_cmdbuf_t cb;
    pm4_init(&cb, (uint32_t *)ib_bo->cpu_ptr, (uint32_t)(ib_bo->size / 4u));
    rc = pm4_emit_write_data_mem(&cb, dst_bo->gpu_va, magic, 4u, true);
    if (rc != 0) {
        fprintf(stderr, "[T1] pm4_emit_write_data_mem failed: %d\n", rc);
        goto out;
    }
    uint64_t us = 0;
    rc = submit_and_wait(dev, ib_bo, &cb, &us);
    if (rc != 0) goto out;

    const volatile uint32_t *out = (const volatile uint32_t *)dst_bo->cpu_ptr;
    for (uint32_t i = 0; i < 4u; i++) {
        if (out[i] != magic[i]) {
            fprintf(stderr, "[T1] FAIL at [%u]: got 0x%08x, expected 0x%08x\n",
                    i, out[i], magic[i]);
            rc = EIO;
            goto out;
        }
    }
    printf("[PASS] HW Test 1: PM4 WRITE_DATA (4 magic dwords exact, %" PRIu64 " us)\n", us);

out:
    ninpia_bo_free(dev, dst_bo);
    ninpia_bo_free(dev, ib_bo);
    return rc;
}

/* Test 2: PM4 DMA_DATA 64 KiB copy + 64 KiB fill */
static int test_hw_dma_data(ninpia_dev_t *dev) {
    enum { BYTES = 65536u, DWORDS = BYTES / 4u };
    const uint32_t fill_val = 0x5A5AA5A5u;
    ninpia_bo_t *ib_bo = NULL;
    ninpia_bo_t *src_bo = NULL;
    ninpia_bo_t *dst_bo = NULL;
    int rc = 0;

    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &ib_bo);
    if (rc != 0) goto out;
    rc = ninpia_bo_alloc(dev, BYTES, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP, 0u, &src_bo);
    if (rc != 0) goto out;
    rc = ninpia_bo_alloc(dev, BYTES, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP, 0u, &dst_bo);
    if (rc != 0) goto out;

    /* Fill src with deterministic PRNG pattern, clear dst */
    uint32_t *src = (uint32_t *)src_bo->cpu_ptr;
    uint32_t x = 0x2468ACE1u;
    for (uint32_t i = 0; i < DWORDS; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        src[i] = x;
    }
    memset(dst_bo->cpu_ptr, 0, BYTES);

    /* 2a: 64 KiB DMA_DATA copy (spans 3 GFX11 CP DMA chunks: 32736 + 32736 + 64!) */
    pm4_cmdbuf_t cb;
    pm4_init(&cb, (uint32_t *)ib_bo->cpu_ptr, (uint32_t)(ib_bo->size / 4u));
    rc = pm4_emit_dma_data_copy(&cb, dst_bo->gpu_va, src_bo->gpu_va, BYTES);
    if (rc != 0) {
        fprintf(stderr, "[T2a] pm4_emit_dma_data_copy failed: %d\n", rc);
        goto out;
    }
    rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
    if (rc != 0) goto out;

    uint64_t copy_us = 0;
    rc = submit_and_wait(dev, ib_bo, &cb, &copy_us);
    if (rc != 0) goto out;

    const volatile uint32_t *dst = (const volatile uint32_t *)dst_bo->cpu_ptr;
    for (uint32_t i = 0; i < DWORDS; i++) {
        if (dst[i] != src[i]) {
            fprintf(stderr, "[T2a] COPY FAIL at [%u]: got 0x%08x, expected 0x%08x\n",
                    i, dst[i], src[i]);
            rc = EIO;
            goto out;
        }
    }

    /* 2b: 64 KiB DMA_DATA constant fill */
    pm4_reset(&cb);
    rc = pm4_emit_dma_data_fill(&cb, dst_bo->gpu_va, fill_val, BYTES);
    if (rc != 0) {
        fprintf(stderr, "[T2b] pm4_emit_dma_data_fill failed: %d\n", rc);
        goto out;
    }
    rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
    if (rc != 0) goto out;

    uint64_t fill_us = 0;
    rc = submit_and_wait(dev, ib_bo, &cb, &fill_us);
    if (rc != 0) goto out;

    for (uint32_t i = 0; i < DWORDS; i++) {
        if (dst[i] != fill_val) {
            fprintf(stderr, "[T2b] FILL FAIL at [%u]: got 0x%08x, expected 0x%08x\n",
                    i, dst[i], fill_val);
            rc = EIO;
            goto out;
        }
    }
    printf("[PASS] HW Test 2: PM4 DMA_DATA 64 KiB copy (%" PRIu64 " us) + fill (%" PRIu64 " us) bit-exact\n",
           copy_us, fill_us);

out:
    ninpia_bo_free(dev, dst_bo);
    ninpia_bo_free(dev, src_bo);
    ninpia_bo_free(dev, ib_bo);
    return rc;
}

/* Test 3: Real RDNA3 (GFX11.0.3) wave32 compute shader execution */
static int test_hw_rdna3_compute(ninpia_dev_t *dev) {
    enum { ELEMS = 64u, WG_SIZE = 32u, NUM_WGS = 2u };
    ninpia_bo_t *ib_bo = NULL;
    ninpia_bo_t *shader_bo = NULL;
    ninpia_bo_t *in_bo = NULL;
    ninpia_bo_t *out_bo = NULL;
    int rc = 0;

    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &ib_bo);
    if (rc != 0) goto out;
    /* Shader BO must be executable and >= 256-byte aligned (page aligned satisfies both). */
    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &shader_bo);
    if (rc != 0) goto out;
    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP, 0u, &in_bo);
    if (rc != 0) goto out;
    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP, 0u, &out_bo);
    if (rc != 0) goto out;

    /* Upload verified GFX11.0.3 wave32 compute kernel */
    memcpy(shader_bo->cpu_ptr, gfx11_compute_test_kernel_isa, GFX11_TEST_KERNEL_BYTES);

    uint32_t *in = (uint32_t *)in_bo->cpu_ptr;
    for (uint32_t i = 0; i < ELEMS; i++) {
        in[i] = 0xA0000000u ^ (i * 0x01010101u);
    }
    memset(out_bo->cpu_ptr, 0xCC, out_bo->size);

    const uint64_t in_va  = ninpia_va_canonical(in_bo->gpu_va);
    const uint64_t out_va = ninpia_va_canonical(out_bo->gpu_va);

    gfx11_compute_state_t st;
    memset(&st, 0, sizeof(st));
    st.pgm_va = shader_bo->gpu_va;
    st.pgm_rsrc1 = GFX11_TEST_KERNEL_PGM_RSRC1;
    st.pgm_rsrc2 = GFX11_TEST_KERNEL_PGM_RSRC2;
    st.pgm_rsrc3 = GFX11_TEST_KERNEL_PGM_RSRC3;
    st.num_thread_x = WG_SIZE;
    st.num_thread_y = 1u;
    st.num_thread_z = 1u;
    st.resource_limits = 0u;
    st.emit_static_mgmt = true;
    st.cu_en_se0 = 0xFFFFFFFFu;
    st.user_data[0] = (uint32_t)(in_va & 0xFFFFFFFFu);
    st.user_data[1] = (uint32_t)(in_va >> 32);
    st.user_data[2] = (uint32_t)(out_va & 0xFFFFFFFFu);
    st.user_data[3] = (uint32_t)(out_va >> 32);
    st.num_user_data = 4u;

    pm4_cmdbuf_t cb;
    pm4_init(&cb, (uint32_t *)ib_bo->cpu_ptr, (uint32_t)(ib_bo->size / 4u));
    rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
    if (rc != 0) goto out;
    rc = pm4_emit_compute_state(&cb, &st);
    if (rc != 0) {
        fprintf(stderr, "[T3] pm4_emit_compute_state failed: %d\n", rc);
        goto out;
    }
    rc = pm4_emit_dispatch_direct(&cb, NUM_WGS, 1u, 1u, GFX11_TEST_KERNEL_DISPATCH_INITIATOR);
    if (rc != 0) {
        fprintf(stderr, "[T3] pm4_emit_dispatch_direct failed: %d\n", rc);
        goto out;
    }
    rc = pm4_emit_cs_partial_flush(&cb);
    if (rc != 0) {
        fprintf(stderr, "[T3] pm4_emit_cs_partial_flush failed: %d\n", rc);
        goto out;
    }
    rc = pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL);
    if (rc != 0) {
        fprintf(stderr, "[T3] trailing pm4_emit_acquire_mem_gfx11 failed: %d\n", rc);
        goto out;
    }

    uint64_t us = 0;
    rc = submit_and_wait(dev, ib_bo, &cb, &us);
    if (rc != 0) goto out;

    const volatile uint32_t *out = (const volatile uint32_t *)out_bo->cpu_ptr;
    for (uint32_t i = 0; i < ELEMS; i++) {
        const uint32_t expected = (in[i] ^ GFX11_TEST_KERNEL_XOR_CONST) + i * 3u;
        if (out[i] != expected) {
            fprintf(stderr, "[T3] COMPUTE FAIL at [%u]: got 0x%08x, expected 0x%08x (in=0x%08x)\n",
                    i, out[i], expected, in[i]);
            rc = EIO;
            goto out;
        }
    }
    printf("[PASS] HW Test 3: RDNA3 wave32 compute shader (2x32=64 elems bit-exact, %" PRIu64 " us)\n", us);

out:
    ninpia_bo_free(dev, out_bo);
    ninpia_bo_free(dev, in_bo);
    ninpia_bo_free(dev, shader_bo);
    ninpia_bo_free(dev, ib_bo);
    return rc;
}

/* Test 4: Zero-copy host page import (NINPIAN_SEL_BOIMPORTHOST) */
static int test_hw_host_import(ninpia_dev_t *dev) {
    static const uint32_t magic[4] = {
        0x10203040u, 0x55667788u, 0x99AABBCCu, 0xF0E1D2C3u
    };
    void *host_page = NULL;
    if (posix_memalign(&host_page, 4096u, 4096u) != 0 || !host_page) {
        fprintf(stderr, "[T4] posix_memalign failed\n");
        return ENOMEM;
    }
    memset(host_page, 0, 4096u);

    ninpia_bo_t *ib_bo = NULL;
    ninpia_bo_t *host_bo = NULL;
    int rc = 0;

    rc = ninpia_bo_alloc(dev, 4096u, 4096u, NINPIA_AMDGPU_GEM_DOMAIN_GTT,
                      NINPIA_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED,
                      NINPIA_BO_CPU_MAP | NINPIA_BO_EXEC, 0u, &ib_bo);
    if (rc != 0) goto out;
    rc = ninpia_bo_import_host(dev, host_page, 4096u, 0u, 0u, &host_bo);
    if (rc != 0) {
        fprintf(stderr, "[T4] ninpia_bo_import_host failed: %d (%s)\n", rc, strerror(rc));
        goto out;
    }

    pm4_cmdbuf_t cb;
    pm4_init(&cb, (uint32_t *)ib_bo->cpu_ptr, (uint32_t)(ib_bo->size / 4u));
    rc = pm4_emit_write_data_mem(&cb, host_bo->gpu_va, magic, 4u, true);
    if (rc != 0) goto out;
    uint64_t us = 0;
    rc = submit_and_wait(dev, ib_bo, &cb, &us);
    if (rc != 0) goto out;

    const volatile uint32_t *out = (const volatile uint32_t *)host_page;
    for (uint32_t i = 0; i < 4u; i++) {
        if (out[i] != magic[i]) {
            fprintf(stderr, "[T4] HOST IMPORT FAIL at [%u]: got 0x%08x, expected 0x%08x\n",
                    i, out[i], magic[i]);
            rc = EIO;
            goto out;
        }
    }
    printf("[PASS] HW Test 4: Zero-copy host import (NINPIAN_SEL_BOIMPORTHOST, 4 dwords exact, %" PRIu64 " us)\n", us);

out:
    ninpia_bo_free(dev, host_bo);
    ninpia_bo_free(dev, ib_bo);
    free(host_page);
    return rc;
}

int main(void) {
    ninpia_dev_t *dev = NULL;
    int rc = ninpia_dev_open(&dev);
    if (rc != 0) {
        fprintf(stderr, "ninpia_dev_open failed: rc=%d (%s)\n", rc, strerror(rc));
        return 1;
    }

    const struct phxn_info *info = ninpia_dev_info(dev);
    printf("=== NinpiaMetal M1 Live Radeon 780M Hardware Test ===\n");
    printf("ABI v%u.%u | NinpiaKMD Build %u | GC=0x%08x | VMID=%u | flags=0x%x\n",
           info->abi_version, ninpia_dev_abi_minor(dev), info->kext_build,
           info->gc_version, info->vmid, info->flags);
    printf("VA low:  0x%016" PRIx64 "..0x%016" PRIx64 "\n", info->va_low_first, info->va_low_last);
    printf("VA high: 0x%016" PRIx64 "..0x%016" PRIx64 "\n", info->va_high_first, info->va_high_last);
    struct ninpia_topology topo;
    if (ninpia_dev_topology(dev, &topo) == 0) {
        printf("Topology: %u SE x %u SA x %u CU/SH = %u active CUs, %u RBs (mask 0x%x)\n",
               topo.num_shader_engines, topo.num_shader_arrays_per_engine,
               topo.num_cu_per_sh, topo.cu_active_number,
               topo.num_rb_pipes, topo.enabled_rb_pipes_mask);
    }

    if (test_hw_write_data(dev) != 0)    { ninpia_dev_close(dev); return 2; }
    if (test_hw_dma_data(dev) != 0)      { ninpia_dev_close(dev); return 3; }
    if (test_hw_rdna3_compute(dev) != 0) { ninpia_dev_close(dev); return 4; }
    if (test_hw_host_import(dev) != 0)   { ninpia_dev_close(dev); return 5; }

    ninpia_dev_close(dev);
    printf("ALL 4 LIVE RADEON 780M HARDWARE TESTS PASSED (ZERO VULKAN / ZERO NinpiaMTL)\n");
    return 0;
}
