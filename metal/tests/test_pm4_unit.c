/*
 * test_pm4_unit.c — Offline unit tests for GFX11.0.3 PM4 emitter, Buffer SRD,
 *                   and verified RDNA3 wave32 compute shader ISA encoding.
 */

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ninpia_metal/gfx11_pm4.h"

static void expect_eq_u32(const char *label, uint32_t got, uint32_t exp)
{
    if (got != exp) {
        fprintf(stderr, "FAIL [%s]: got 0x%08X, expected 0x%08X\n",
                label, got, exp);
        exit(1);
    }
}

static void expect_eq_u64(const char *label, uint64_t got, uint64_t exp)
{
    if (got != exp) {
        fprintf(stderr, "FAIL [%s]: got 0x%016" PRIX64 ", expected 0x%016" PRIX64 "\n",
                label, got, exp);
        exit(1);
    }
}

static void expect_eq_i(const char *label, int got, int exp)
{
    if (got != exp) {
        fprintf(stderr, "FAIL [%s]: got %d, expected %d\n", label, got, exp);
        exit(1);
    }
}

static void test_canonical_va(void)
{
    expect_eq_u64("low VA",
                  gfx11_canonical_va(0x0000008002102000ULL),
                  0x0000008002102000ULL);
    expect_eq_u64("high VA bit47 set",
                  gfx11_canonical_va(0x0000800123456000ULL),
                  0xFFFF800123456000ULL);
    expect_eq_u64("already canonical high",
                  gfx11_canonical_va(0xFFFFF00010002000ULL),
                  0xFFFFF00010002000ULL);
    expect_eq_u64("garbage upper bits with bit47=0 cleared",
                  gfx11_canonical_va(0x1234000010002000ULL),
                  0x0000000010002000ULL);
    printf("PASS: test_canonical_va\n");
}

static void test_nop(void)
{
    uint32_t storage[8];
    memset(storage, 0xAA, sizeof(storage));
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 8u);

    expect_eq_i("nop(0)", pm4_emit_nop(&cb, 0u), 0);
    expect_eq_u32("nop(0) len", cb.len_dw, 1u);
    expect_eq_u32("nop(0) header-only", storage[0], 0xFFFF1000u);

    expect_eq_i("nop(1)", pm4_emit_nop(&cb, 1u), 0);
    expect_eq_u32("nop(1) hdr", storage[1], 0xC0001000u);
    expect_eq_u32("nop(1) pad0", storage[2], 0x00000000u);

    expect_eq_i("nop(2)", pm4_emit_nop(&cb, 2u), 0);
    expect_eq_u32("nop(2) hdr", storage[3], 0xC0011000u);
    expect_eq_u32("nop(2) pad0", storage[4], 0x00000000u);
    expect_eq_u32("nop(2) pad1", storage[5], 0x00000000u);
    expect_eq_u32("nop bytes", pm4_bytes(&cb), 24u);
    assert(pm4_ok(&cb));

    /* Reject oversized NOP (including 0x4000 which collides with 1-dw NOP_PAD 0xFFFF1000) */
    pm4_reset(&cb);
    expect_eq_i("nop(0x4000)", pm4_emit_nop(&cb, 0x4000u), -EINVAL);
    assert(!pm4_ok(&cb));
    expect_eq_u32("nop err len", cb.len_dw, 0u);
    pm4_reset(&cb);
    expect_eq_i("nop(0x4001)", pm4_emit_nop(&cb, 0x4001u), -EINVAL);
    assert(!pm4_ok(&cb));
    expect_eq_u32("nop err len", cb.len_dw, 0u);

    /* Max legal multi-dword NOP: 0x3FFF payload dwords -> header 0xFFFE1000 (NOT 0xFFFF1000) */
    static uint32_t big_nop[0x4000u];
    pm4_cmdbuf_t bcb;
    pm4_init(&bcb, big_nop, 0x4000u);
    expect_eq_i("nop(0x3FFF)", pm4_emit_nop(&bcb, 0x3FFFu), 0);
    expect_eq_u32("nop(0x3FFF) len", bcb.len_dw, 0x4000u);
    expect_eq_u32("nop(0x3FFF) hdr", big_nop[0], 0xFFFE1000u);
    printf("PASS: test_nop\n");
}

static void test_set_sh_reg(void)
{
    uint32_t storage[16];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 16u);

    const uint32_t vals[2] = { 0x11223344u, 0x000000FFu };
    expect_eq_i("set_sh_reg PGM_LO",
                pm4_emit_set_sh_reg(&cb, GFX11_REG_COMPUTE_PGM_LO, vals, 2u), 0);
    expect_eq_u32("sh hdr", storage[0], 0xC0027600u);
    expect_eq_u32("sh off", storage[1], (0xB830u - 0xB000u) >> 2); /* 0x020C */
    expect_eq_u32("sh v0", storage[2], 0x11223344u);
    expect_eq_u32("sh v1", storage[3], 0x000000FFu);

    expect_eq_i("set_sh_reg_1",
                pm4_emit_set_sh_reg_1(&cb, GFX11_REG_COMPUTE_PGM_RSRC3, 0x00000010u), 0);
    expect_eq_u32("sh1 hdr", storage[4], 0xC0017600u);
    expect_eq_u32("sh1 off", storage[5], (0xB8A0u - 0xB000u) >> 2); /* 0x0228 */
    expect_eq_u32("sh1 val", storage[6], 0x00000010u);

    /* Reject invalid SH register offsets */
    pm4_reset(&cb);
    expect_eq_i("below 0xB000", pm4_emit_set_sh_reg_1(&cb, 0xAFFCu, 0u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("at 0xC000", pm4_emit_set_sh_reg_1(&cb, 0xC000u, 0u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("unaligned", pm4_emit_set_sh_reg_1(&cb, 0xB832u, 0u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("count=0", pm4_emit_set_sh_reg(&cb, 0xB830u, vals, 0u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("run past end", pm4_emit_set_sh_reg(&cb, 0xBFFCu, vals, 2u), -EINVAL);
    printf("PASS: test_set_sh_reg\n");
}

static void test_write_data(void)
{
    /* Exact match against AMD GFX11 PM4 WRITE_DATA memory packet encoding:
     *   0xC0033700 0x00100500 0x02102000 0x00000080 0xFEEDF00D */
    uint32_t storage[16];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 16u);

    const uint32_t feed = 0xFEEDF00Du;
    expect_eq_i("write_data gfx_test",
                pm4_emit_write_data_mem(&cb, 0x0000008002102000ULL, &feed, 1u, true), 0);
    expect_eq_u32("wd len", cb.len_dw, 5u);
    expect_eq_u32("wd[0]", storage[0], 0xC0033700u);
    expect_eq_u32("wd[1]", storage[1], 0x00100500u);
    expect_eq_u32("wd[2]", storage[2], 0x02102000u);
    expect_eq_u32("wd[3]", storage[3], 0x00000080u);
    expect_eq_u32("wd[4]", storage[4], 0xFEEDF00Du);

    /* Canonical sign-extension + wr_confirm=false */
    pm4_reset(&cb);
    const uint32_t pair[2] = { 0x11111111u, 0x22222222u };
    expect_eq_i("write_data high VA",
                pm4_emit_write_data_mem(&cb, 0x0000800100004000ULL, pair, 2u, false), 0);
    expect_eq_u32("wd_hi[0]", storage[0], 0xC0043700u);
    expect_eq_u32("wd_hi[1]", storage[1], 0x00000500u);
    expect_eq_u32("wd_hi[2]", storage[2], 0x00004000u);
    expect_eq_u32("wd_hi[3]", storage[3], 0xFFFF8001u);
    expect_eq_u32("wd_hi[4]", storage[4], 0x11111111u);
    expect_eq_u32("wd_hi[5]", storage[5], 0x22222222u);

    /* Reject unaligned VA */
    pm4_reset(&cb);
    expect_eq_i("wd unaligned",
                pm4_emit_write_data_mem(&cb, 0x1002ULL, &feed, 1u, true), -EINVAL);
    printf("PASS: test_write_data\n");
}

static void test_dma_data(void)
{
    uint32_t storage[64];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 64u);

    /* 64 KiB = 65536 bytes -> 3 chunks on GFX11: 32736 + 32736 + 64 */
    expect_eq_u32("GFX11_CP_DMA_MAX_BYTES", GFX11_CP_DMA_MAX_BYTES, 32736u);
    expect_eq_i("dma copy 64KiB",
                pm4_emit_dma_data_copy(&cb,
                                       0x0000800100200000ULL,
                                       0x0000800100100000ULL,
                                       65536u),
                0);
    expect_eq_u32("dma copy 3 chunks len", cb.len_dw, 21u);

    /* Chunk 0: no CP_SYNC, SRC_SEL=0, DST_SEL=0, 32736 bytes */
    expect_eq_u32("c0 hdr", storage[0], 0xC0055000u);
    expect_eq_u32("c0 w1", storage[1], 0x00000000u);
    expect_eq_u32("c0 src_lo", storage[2], 0x00100000u);
    expect_eq_u32("c0 src_hi", storage[3], 0xFFFF8001u);
    expect_eq_u32("c0 dst_lo", storage[4], 0x00200000u);
    expect_eq_u32("c0 dst_hi", storage[5], 0xFFFF8001u);
    expect_eq_u32("c0 cmd", storage[6], 32736u);

    /* Chunk 1: offset +32736 (0x7FE0) */
    expect_eq_u32("c1 hdr", storage[7], 0xC0055000u);
    expect_eq_u32("c1 w1", storage[8], 0x00000000u);
    expect_eq_u32("c1 src_lo", storage[9], 0x00100000u + 32736u);
    expect_eq_u32("c1 dst_lo", storage[11], 0x00200000u + 32736u);
    expect_eq_u32("c1 cmd", storage[13], 32736u);

    /* Chunk 2 (last): CP_SYNC=1, offset +65472 (0xFFC0), 64 bytes */
    expect_eq_u32("c2 hdr", storage[14], 0xC0055000u);
    expect_eq_u32("c2 w1", storage[15], 0x80000000u);
    expect_eq_u32("c2 src_lo", storage[16], 0x00100000u + 65472u);
    expect_eq_u32("c2 dst_lo", storage[18], 0x00200000u + 65472u);
    expect_eq_u32("c2 cmd", storage[20], 64u);

    /* Multi-chunk fill: 40000 bytes -> 32736 + 7264, SRC_SEL=DATA(2) */
    pm4_reset(&cb);
    expect_eq_i("dma fill 40000B",
                pm4_emit_dma_data_fill(&cb, 0x0000800100300000ULL, 0xCAFEBABEu, 40000u),
                0);
    expect_eq_u32("dma fill 2 chunks len", cb.len_dw, 14u);
    expect_eq_u32("f0 hdr", storage[0], 0xC0055000u);
    expect_eq_u32("f0 w1", storage[1], 0x40000000u); /* SRC_SEL=2 << 29 */
    expect_eq_u32("f0 val", storage[2], 0xCAFEBABEu);
    expect_eq_u32("f0 src_hi", storage[3], 0x00000000u);
    expect_eq_u32("f0 dst_lo", storage[4], 0x00300000u);
    expect_eq_u32("f0 dst_hi", storage[5], 0xFFFF8001u);
    expect_eq_u32("f0 cmd", storage[6], 32736u);
    expect_eq_u32("f1 w1", storage[8], 0xC0000000u); /* CP_SYNC | (SRC_SEL=2 << 29) */
    expect_eq_u32("f1 val", storage[9], 0xCAFEBABEu);
    expect_eq_u32("f1 dst_lo", storage[11], 0x00300000u + 32736u);
    expect_eq_u32("f1 cmd", storage[13], 7264u);

    /* Fill rejects unaligned dst_va or byte_count */
    pm4_reset(&cb);
    expect_eq_i("fill unaligned va",
                pm4_emit_dma_data_fill(&cb, 0x1002ULL, 0u, 16u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("fill unaligned size",
                pm4_emit_dma_data_fill(&cb, 0x1000ULL, 0u, 6u), -EINVAL);

    /* Zero-byte copy/fill are clean no-ops */
    pm4_reset(&cb);
    expect_eq_i("copy 0", pm4_emit_dma_data_copy(&cb, 0x1000ULL, 0x2000ULL, 0u), 0);
    expect_eq_i("fill 0", pm4_emit_dma_data_fill(&cb, 0x1000ULL, 0x1234u, 0u), 0);
    expect_eq_u32("zero ops len", cb.len_dw, 0u);
    printf("PASS: test_dma_data\n");
}

static void test_acquire_mem(void)
{
    /* Exact GFX11 ACQUIRE_MEM compute flush encoding */
    static const uint32_t expected[8] = {
        0xC0065800u, 0x00000000u, 0xFFFFFFFFu, 0x00FFFFFFu,
        0x00000000u, 0x00000000u, 0x0000000Au, 0x0000C3B1u,
    };
    uint32_t storage[8];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 8u);

    expect_eq_u32("GCR_CNTL_COMPUTE_ALL", GFX11_GCR_CNTL_COMPUTE_ALL, 0x0000C3B1u);
    expect_eq_u32("GCR_CNTL_HOT_GL2_META", GFX11_GCR_CNTL_HOT_GL2_META, 0x000003B0u);
    expect_eq_i("acquire_mem", pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL), 0);
    expect_eq_u32("acq len", cb.len_dw, 8u);
    for (uint32_t i = 0; i < 8u; i++) {
        char lbl[32];
        snprintf(lbl, sizeof(lbl), "acq[%u]", i);
        expect_eq_u32(lbl, storage[i], expected[i]);
    }

    pm4_reset(&cb);
    expect_eq_i("acquire_mem hot_gl2_meta",
                pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_HOT_GL2_META), 0);
    expect_eq_u32("acq hot_gl2_meta gcr", storage[7], 0x000003B0u);

    pm4_reset(&cb);
    expect_eq_i("acq bad gcr", pm4_emit_acquire_mem_gfx11(&cb, 0x00080000u), -EINVAL);
    printf("PASS: test_acquire_mem\n");
}

static void test_compute_state_and_dispatch(void)
{
    uint32_t storage[64];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 64u);

    gfx11_compute_state_t st;
    memset(&st, 0, sizeof(st));
    st.pgm_va           = 0x0000800100400000ULL; /* 256B aligned, bit47=1 */
    st.pgm_rsrc1        = GFX11_TEST_KERNEL_PGM_RSRC1;
    st.pgm_rsrc2        = GFX11_TEST_KERNEL_PGM_RSRC2;
    st.pgm_rsrc3        = GFX11_TEST_KERNEL_PGM_RSRC3;
    st.num_thread_x     = 32u;
    st.num_thread_y     = 1u;
    st.num_thread_z     = 1u;
    st.resource_limits  = 0u;
    st.emit_static_mgmt = true;
    st.user_data[0]     = 0x00500000u;
    st.user_data[1]     = 0xFFFF8001u;
    st.user_data[2]     = 0x00600000u;
    st.user_data[3]     = 0xFFFF8001u;
    st.num_user_data    = 4u;

    expect_eq_i("compute_state", pm4_emit_compute_state(&cb, &st), 0);
    /* 4 + 4 + 3 + 5 + 5 + 3 + 8 + 6 = 38 dwords */
    expect_eq_u32("cs len", cb.len_dw, 38u);
    /* Verify PGM_LO/HI canonical >>8 / >>40 */
    expect_eq_u32("pgm hdr", storage[0], 0xC0027600u);
    expect_eq_u32("pgm off", storage[1], 0x020Cu);
    expect_eq_u32("pgm lo", storage[2], 0x01004000u);
    expect_eq_u32("pgm hi", storage[3], 0x00000080u); /* bits [47:40] of 0xFFFF800100400000 */
    /* Verify RSRC1/2 */
    expect_eq_u32("rsrc1", storage[6], GFX11_TEST_KERNEL_PGM_RSRC1);
    expect_eq_u32("rsrc2", storage[7], 0x00000088u); /* USER_SGPR=4 | TGID_X_EN=1 */
    /* Verify NUM_THREAD_X=32 */
    expect_eq_u32("num_thread off", storage[17], (0xB81Cu - 0xB000u) >> 2);
    expect_eq_u32("num_thread x", storage[18], 32u);
    /* Verify SE0 = 0xFFFFFFFF, SE1..SE3 = 0 */
    expect_eq_u32("se01 off", storage[25], (0xB858u - 0xB000u) >> 2);
    expect_eq_u32("se0", storage[26], 0xFFFFFFFFu);
    expect_eq_u32("se1", storage[27], 0u);
    expect_eq_u32("se23 off", storage[29], (0xB864u - 0xB000u) >> 2);
    /* Verify USER_DATA_0..3 */
    expect_eq_u32("ud off", storage[33], (0xB900u - 0xB000u) >> 2);
    expect_eq_u32("ud0", storage[34], 0x00500000u);
    expect_eq_u32("ud3", storage[37], 0xFFFF8001u);

    /* Dispatch direct */
    expect_eq_i("dispatch_direct",
                pm4_emit_dispatch_direct(&cb, 2u, 1u, 1u,
                                         GFX11_TEST_KERNEL_DISPATCH_INITIATOR),
                0);
    expect_eq_u32("dd hdr", storage[38], 0xC0031502u);
    expect_eq_u32("dd dim_x", storage[39], 2u);
    expect_eq_u32("dd dim_y", storage[40], 1u);
    expect_eq_u32("dd dim_z", storage[41], 1u);
    expect_eq_u32("dd init", storage[42], 0x00008045u);

    /* Scratch emission: adds 7 dwords (45 total) with 0xB840 LO/HI and 0xB860 TMPRING_SIZE */
    pm4_reset(&cb);
    st.scratch_va   = 0x0000800200800000ULL;
    st.tmpring_size = GFX11_TMPRING_WAVES(384u) | GFX11_TMPRING_WAVESIZE(16u);
    expect_eq_i("compute_state scratch", pm4_emit_compute_state(&cb, &st), 0);
    expect_eq_u32("cs scratch len", cb.len_dw, 45u);
    expect_eq_u32("scratch base hdr", storage[4], 0xC0027600u);
    expect_eq_u32("scratch base off", storage[5], (0xB840u - 0xB000u) >> 2); /* 0x0210 */
    expect_eq_u32("scratch base lo", storage[6], 0x02008000u);
    expect_eq_u32("scratch base hi", storage[7], 0x00000080u);
    expect_eq_u32("tmpring hdr", storage[8], 0xC0017600u);
    expect_eq_u32("tmpring off", storage[9], (0xB860u - 0xB000u) >> 2); /* 0x0218 */
    expect_eq_u32("tmpring val", storage[10], GFX11_TMPRING_WAVES(384u) | GFX11_TMPRING_WAVESIZE(16u));

    /* Reject unaligned scratch_va and mismatched scratch_va/tmpring_size */
    st.scratch_va = 0x0000800200800080ULL;
    pm4_reset(&cb);
    expect_eq_i("unaligned scratch_va", pm4_emit_compute_state(&cb, &st), -EINVAL);
    expect_eq_u32("unaligned scratch_va len", cb.len_dw, 0u);
    st.scratch_va = 0x0000800200800000ULL;
    st.tmpring_size = 0u;
    pm4_reset(&cb);
    expect_eq_i("scratch_va without tmpring", pm4_emit_compute_state(&cb, &st), -EINVAL);
    expect_eq_u32("scratch_va without tmpring len", cb.len_dw, 0u);
    st.scratch_va = 0u;
    st.tmpring_size = GFX11_TMPRING_WAVES(384u) | GFX11_TMPRING_WAVESIZE(16u);
    pm4_reset(&cb);
    expect_eq_i("tmpring without scratch_va", pm4_emit_compute_state(&cb, &st), -EINVAL);
    expect_eq_u32("tmpring without scratch_va len", cb.len_dw, 0u);
    st.scratch_va = 0u;
    st.tmpring_size = 0u;

    /* Reject unaligned pgm_va */
    st.pgm_va = 0x0000800100400080ULL;
    pm4_reset(&cb);
    expect_eq_i("unaligned pgm_va", pm4_emit_compute_state(&cb, &st), -EINVAL);
    expect_eq_u32("unaligned pgm_va len", cb.len_dw, 0u);

    /* Reject zero thread dim & num_user_data > 16 */
    st.pgm_va = 0x0000800100400000ULL;
    st.num_thread_x = 0u;
    pm4_reset(&cb);
    expect_eq_i("zero thread_x", pm4_emit_compute_state(&cb, &st), -EINVAL);
    st.num_thread_x = 32u;
    st.num_user_data = 17u;
    pm4_reset(&cb);
    expect_eq_i("too many user_data", pm4_emit_compute_state(&cb, &st), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("zero dim_x", pm4_emit_dispatch_direct(&cb, 0u, 1u, 1u, 0x8045u), -EINVAL);
    printf("PASS: test_compute_state_and_dispatch\n");
}

static void test_dispatch_indirect(void)
{
    uint32_t storage[16];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 16u);

    expect_eq_u32("PKT3_SET_BASE", GFX11_PKT3_SET_BASE, 0x11u);
    expect_eq_u32("PKT3_DISPATCH_INDIRECT", GFX11_PKT3_DISPATCH_INDIRECT, 0x16u);

    expect_eq_i("dispatch_indirect",
                pm4_emit_dispatch_indirect(&cb, 0x0000800100700004ULL,
                                           GFX11_TEST_KERNEL_DISPATCH_INITIATOR),
                0);
    expect_eq_u32("di len", cb.len_dw, 7u);
    /* SET_BASE(2, 0) | SHADER_TYPE(1) = 0xC0021102 */
    expect_eq_u32("di set_base hdr", storage[0], 0xC0021102u);
    expect_eq_u32("di set_base idx", storage[1], 1u);
    expect_eq_u32("di set_base lo",  storage[2], 0x00700004u);
    expect_eq_u32("di set_base hi",  storage[3], 0xFFFF8001u);
    /* DISPATCH_INDIRECT(1, 0) | SHADER_TYPE(1) = 0xC0011602 */
    expect_eq_u32("di pkt hdr",      storage[4], 0xC0011602u);
    expect_eq_u32("di pkt off",      storage[5], 0u);
    expect_eq_u32("di pkt init",     storage[6], GFX11_TEST_KERNEL_DISPATCH_INITIATOR);

    /* Reject invalid indirect_va & ENOBUFS rollback */
    pm4_reset(&cb);
    expect_eq_i("di zero va", pm4_emit_dispatch_indirect(&cb, 0u, 0x8045u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("di unaligned va", pm4_emit_dispatch_indirect(&cb, 0x1002ULL, 0x8045u), -EINVAL);
    pm4_init(&cb, storage, 6u);
    expect_eq_i("di enobufs", pm4_emit_dispatch_indirect(&cb, 0x1000ULL, 0x8045u), -ENOBUFS);
    expect_eq_u32("di enobufs len", cb.len_dw, 0u);
    printf("PASS: test_dispatch_indirect\n");
}

static void test_load_sh_reg_index(void)
{
    uint32_t storage[16];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 16u);

    expect_eq_u32("PKT3_LOAD_SH_REG_INDEX", GFX11_PKT3_LOAD_SH_REG_INDEX, 0x63u);

    expect_eq_i("load_sh_reg_index grid",
                pm4_emit_load_sh_reg_index(&cb, 0x0000800100700004ULL,
                                           GFX11_REG_COMPUTE_USER_DATA_0, 3u),
                0);
    expect_eq_u32("lsh len", cb.len_dw, 5u);
    expect_eq_u32("lsh hdr", storage[0], 0xC0036300u);
    expect_eq_u32("lsh lo",  storage[1], 0x00700004u);
    expect_eq_u32("lsh hi",  storage[2], 0xFFFF8001u);
    expect_eq_u32("lsh off", storage[3], (GFX11_REG_COMPUTE_USER_DATA_0 - 0xB000u) >> 2);
    expect_eq_u32("lsh cnt", storage[4], 3u);

    /* Exact SH space bounds: start 0xB000 count=1, end 0xBFC0 count=16 */
    pm4_reset(&cb);
    expect_eq_i("load_sh start",
                pm4_emit_load_sh_reg_index(&cb, 0x0000008000100000ULL, 0xB000u, 1u), 0);
    expect_eq_u32("lsh start off", storage[3], 0u);
    expect_eq_u32("lsh start cnt", storage[4], 1u);

    pm4_reset(&cb);
    expect_eq_i("load_sh end exact",
                pm4_emit_load_sh_reg_index(&cb, 0xFFFF800100100000ULL, 0xBFC0u, 16u), 0);
    expect_eq_u32("lsh end hi", storage[2], 0xFFFF8001u);
    expect_eq_u32("lsh end off", storage[3], (0xBFC0u - 0xB000u) >> 2);
    expect_eq_u32("lsh end cnt", storage[4], 16u);

    /* Invalid arguments */
    expect_eq_i("lsh null cb", pm4_emit_load_sh_reg_index(NULL, 0x1000ULL, 0xB000u, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh zero va", pm4_emit_load_sh_reg_index(&cb, 0u, 0xB000u, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh unaligned va", pm4_emit_load_sh_reg_index(&cb, 0x1002ULL, 0xB000u, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh non-canon va", pm4_emit_load_sh_reg_index(&cb, 0x1234000010002000ULL, 0xB000u, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh hole crossing", pm4_emit_load_sh_reg_index(&cb, 0x00007FFFFFFFFFFCULL, 0xB000u, 3u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh below sh", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xAFFCu, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh at end", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xC000u, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh unaligned reg", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xB002u, 1u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh overrun end 2", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xBFFCu, 2u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh overrun end 16", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xBFC4u, 16u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh count 0", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xB000u, 0u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("lsh count 17", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xB000u, 17u), -EINVAL);

    /* ENOBUFS rollback */
    pm4_init(&cb, storage, 4u);
    expect_eq_i("lsh enobufs", pm4_emit_load_sh_reg_index(&cb, 0x1000ULL, 0xB000u, 1u), -ENOBUFS);
    expect_eq_u32("lsh enobufs len", cb.len_dw, 0u);
    printf("PASS: test_load_sh_reg_index\n");
}

static void test_buffer_srd(void)
{
    uint32_t srd[4];
    gfx11_make_buffer_srd(srd, 0x0000800100200000ULL, 4096u, 0u);
    expect_eq_u32("raw srd[0]", srd[0], 0x00200000u);
    expect_eq_u32("raw srd[1]", srd[1], 0x00008001u);
    expect_eq_u32("raw srd[2]", srd[2], 4096u);
    expect_eq_u32("raw srd[3]", srd[3], 0x30016FACu);

    gfx11_make_buffer_srd(srd, 0x0000008004000000ULL, 256u, 16u);
    expect_eq_u32("struct srd[0]", srd[0], 0x04000000u);
    expect_eq_u32("struct srd[1]", srd[1], 0x00100080u); /* stride=16 << 16 | hi=0x80 */
    expect_eq_u32("struct srd[2]", srd[2], 256u);
    expect_eq_u32("struct srd[3]", srd[3], 0x10016FACu); /* OOB_SELECT_STRUCTURED=1 */
    printf("PASS: test_buffer_srd\n");
}

static void test_enobufs_no_oob(void)
{
    /* Heap-allocate exact buffer size so ASan catches even a 1-byte OOB write. */
    const uint32_t cap = 6u;
    uint32_t *buf = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
    assert(buf != NULL);
    for (uint32_t i = 0; i < cap; i++) {
        buf[i] = 0xDEADBEEFu;
    }

    pm4_cmdbuf_t cb;
    pm4_init(&cb, buf, cap);

    /* ACQUIRE_MEM needs 8 dwords -> must fail with zero writes */
    expect_eq_i("acq overflow", pm4_emit_acquire_mem_gfx11(&cb, GFX11_GCR_CNTL_COMPUTE_ALL), -ENOBUFS);
    expect_eq_u32("acq overflow len", cb.len_dw, 0u);
    expect_eq_i("cb->err", cb.err, ENOBUFS);
    for (uint32_t i = 0; i < cap; i++) {
        expect_eq_u32("sentinel untouched", buf[i], 0xDEADBEEFu);
    }

    /* Sticky error refuses subsequent emits */
    expect_eq_i("sticky err nop", pm4_emit_nop(&cb, 0u), -ENOBUFS);

    /* Reset and test multi-chunk DMA all-or-nothing overflow (2 chunks = 14 dwords > 6) */
    pm4_reset(&cb);
    expect_eq_i("dma overflow", pm4_emit_dma_data_copy(&cb, 0x2000ULL, 0x1000ULL, 40000u), -ENOBUFS);
    expect_eq_u32("dma overflow len", cb.len_dw, 0u);
    for (uint32_t i = 0; i < cap; i++) {
        expect_eq_u32("sentinel untouched after dma", buf[i], 0xDEADBEEFu);
    }

    /* Raw overflow with huge count (checks subtraction instead of len+count wrap) */
    pm4_reset(&cb);
    uint32_t one = 1u;
    expect_eq_i("raw wrap overflow", pm4_emit_raw(&cb, &one, 0xFFFFFFFFu), -ENOBUFS);
    expect_eq_u32("raw wrap len", cb.len_dw, 0u);

    free(buf);
    printf("PASS: test_enobufs_no_oob\n");
}

static void dump_wave32_shader(void)
{
    static const char *const mnem[GFX11_TEST_KERNEL_DWORDS] = {
        "s_lshl_b32 s5, s4, 5",
        "v_add_nc_u32_e32 v1, s5, v0",
        "v_lshlrev_b32_e32 v2, 2, v1",
        "global_load_b32 v3, v2, s[0:1] (dw0)",
        "global_load_b32 v3, v2, s[0:1] (dw1)",
        "s_waitcnt vmcnt(0)",
        "v_xor_b32_e32 v3, 0x13370000, v3 (dw0)",
        "  literal32 (0x13370000)",
        "v_lshlrev_b32_e32 v4, 1, v1",
        "v_add_nc_u32_e32 v4, v1, v4",
        "v_add_nc_u32_e32 v3, v4, v3",
        "global_store_b32 v2, v3, s[2:3] (dw0)",
        "global_store_b32 v2, v3, s[2:3] (dw1)",
        "s_waitcnt_vscnt null, 0",
        "s_endpgm",
    };

    printf("---- Verified GFX11.0.3 (RDNA3) Wave32 Compute Kernel (%u bytes) ----\n",
           GFX11_TEST_KERNEL_BYTES);
    printf("  COMPUTE_PGM_RSRC1          = 0x%08X\n", GFX11_TEST_KERNEL_PGM_RSRC1);
    printf("  COMPUTE_PGM_RSRC2          = 0x%08X\n", GFX11_TEST_KERNEL_PGM_RSRC2);
    printf("  COMPUTE_PGM_RSRC3          = 0x%08X\n", GFX11_TEST_KERNEL_PGM_RSRC3);
    printf("  COMPUTE_DISPATCH_INITIATOR = 0x%08X\n", GFX11_TEST_KERNEL_DISPATCH_INITIATOR);
    for (uint32_t i = 0; i < GFX11_TEST_KERNEL_DWORDS; i++) {
        printf("  [%2u] 0x%08X  %s\n", i, gfx11_compute_test_kernel_isa[i], mnem[i]);
    }

    /* Sanity-assert key opcode signatures */
    expect_eq_u32("isa s_lshl_b32",      gfx11_compute_test_kernel_isa[0],  0x84058504u);
    expect_eq_u32("isa global_load w0",  gfx11_compute_test_kernel_isa[3],  0xDC520000u);
    expect_eq_u32("isa s_waitcnt",       gfx11_compute_test_kernel_isa[5],  0xBF8903F7u);
    expect_eq_u32("isa global_store w0", gfx11_compute_test_kernel_isa[11], 0xDC6A0000u);
    expect_eq_u32("isa s_waitcnt_vscnt", gfx11_compute_test_kernel_isa[13], 0xBC7C0000u);
    expect_eq_u32("isa s_endpgm",        gfx11_compute_test_kernel_isa[14], 0xBFB00000u);
    printf("PASS: dump_wave32_shader\n");
}

static void test_timestamp_emitters(void)
{
    uint32_t storage[16];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, storage, 16u);

    const uint64_t dst_va = 0x0000800100300008ULL;
    expect_eq_i("ts_top ok", pm4_emit_timestamp_top(&cb, dst_va), 0);
    expect_eq_u32("ts_top len", cb.len_dw, 6u);
    expect_eq_u32("ts_top hdr", storage[0], GFX11_PKT3(GFX11_PKT3_COPY_DATA, 4u, 0u));
    expect_eq_u32("ts_top flags", storage[1],
                  GFX11_COPY_DATA_SRC_SEL(GFX11_COPY_DATA_SRC_TIMESTAMP) |
                  GFX11_COPY_DATA_DST_SEL(GFX11_COPY_DATA_DST_MEM) |
                  GFX11_COPY_DATA_COUNT_SEL |
                  GFX11_COPY_DATA_WR_CONFIRM);
    expect_eq_u32("ts_top dst_lo", storage[4], 0x00300008u);
    expect_eq_u32("ts_top dst_hi", storage[5], 0xFFFF8001u);

    pm4_reset(&cb);
    expect_eq_i("ts_eop ok", pm4_emit_timestamp_eop(&cb, dst_va), 0);
    expect_eq_u32("ts_eop len", cb.len_dw, 8u);
    expect_eq_u32("ts_eop hdr", storage[0], GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    expect_eq_u32("ts_eop evt", storage[1],
                  GFX11_REL_EVENT_TYPE(GFX11_REL_EVENT_BOP_TS) | GFX11_REL_EVENT_INDEX(5u));
    expect_eq_u32("ts_eop sel", storage[2],
                  GFX11_REL_DST_SEL(0u) | GFX11_REL_INT_SEL(0u) |
                  GFX11_REL_DATA_SEL(GFX11_REL_DATA_SEL_TIMESTAMP));
    expect_eq_u32("ts_eop dst_lo", storage[3], 0x00300008u);
    expect_eq_u32("ts_eop dst_hi", storage[4], 0xFFFF8001u);

    /* Reject unaligned / zero VA */
    pm4_reset(&cb);
    expect_eq_i("ts_top zero", pm4_emit_timestamp_top(&cb, 0u), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("ts_top unalign", pm4_emit_timestamp_top(&cb, 0x1004ULL), -EINVAL);
    pm4_reset(&cb);
    expect_eq_i("ts_eop unalign", pm4_emit_timestamp_eop(&cb, 0x1004ULL), -EINVAL);

    /* ENOBUFS rollback */
    pm4_init(&cb, storage, 5u);
    expect_eq_i("ts_top enobufs", pm4_emit_timestamp_top(&cb, dst_va), -ENOBUFS);
    expect_eq_u32("ts_top enobufs len", cb.len_dw, 0u);
    pm4_init(&cb, storage, 7u);
    expect_eq_i("ts_eop enobufs", pm4_emit_timestamp_eop(&cb, dst_va), -ENOBUFS);
    expect_eq_u32("ts_eop enobufs len", cb.len_dw, 0u);
    printf("PASS: test_timestamp_emitters\n");
}

int main(void)
{
    test_canonical_va();
    test_nop();
    test_set_sh_reg();
    test_write_data();
    test_dma_data();
    test_acquire_mem();
    test_compute_state_and_dispatch();
    test_dispatch_indirect();
    test_load_sh_reg_index();
    test_timestamp_emitters();
    test_buffer_srd();
    test_enobufs_no_oob();
    dump_wave32_shader();
    printf("ALL PM4 UNIT TESTS PASSED\n");
    return 0;
}
