/*
 * gfx11_pm4.c — Bounds-checked AMD GFX11.0.3 (RDNA3 / Phoenix) PM4 emitter
 *               and Buffer SRD builder.
 */

#include "ninpia_metal/gfx11_pm4.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>

static int pm4_fail(pm4_cmdbuf_t *cb, int err)
{
    if (cb != NULL && cb->err == 0) {
        cb->err = err;
    }
    return -err;
}

static bool pm4_has_space(const pm4_cmdbuf_t *cb, uint32_t need_dw)
{
    if (cb == NULL || cb->buf == NULL || cb->err != 0) {
        return false;
    }
    if (cb->len_dw > cb->cap_dw) {
        return false;
    }
    return (cb->cap_dw - cb->len_dw) >= need_dw;
}

static int pm4_reserve(pm4_cmdbuf_t *cb, uint32_t need_dw)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (!pm4_has_space(cb, need_dw)) {
        return pm4_fail(cb, ENOBUFS);
    }
    return 0;
}

static inline void pm4_put_unchecked(pm4_cmdbuf_t *cb, uint32_t dw)
{
    cb->buf[cb->len_dw++] = dw;
}

void pm4_init(pm4_cmdbuf_t *cb, uint32_t *buf, uint32_t cap_dw)
{
    if (cb == NULL) {
        return;
    }
    cb->buf    = buf;
    cb->cap_dw = (buf != NULL) ? cap_dw : 0u;
    cb->len_dw = 0u;
    cb->err    = (buf == NULL && cap_dw != 0u) ? EINVAL : 0;
}

void pm4_reset(pm4_cmdbuf_t *cb)
{
    if (cb == NULL) {
        return;
    }
    cb->len_dw = 0u;
    cb->err    = 0;
}

bool pm4_ok(const pm4_cmdbuf_t *cb)
{
    return cb != NULL && cb->buf != NULL && cb->err == 0;
}

uint32_t pm4_bytes(const pm4_cmdbuf_t *cb)
{
    if (cb == NULL) {
        return 0u;
    }
    return cb->len_dw * 4u;
}

int pm4_emit_raw(pm4_cmdbuf_t *cb, const uint32_t *dwords, uint32_t count)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (count == 0u) {
        return 0;
    }
    if (dwords == NULL) {
        return pm4_fail(cb, EINVAL);
    }
    if (!pm4_has_space(cb, count)) {
        return pm4_fail(cb, ENOBUFS);
    }
    memcpy(&cb->buf[cb->len_dw], dwords, (size_t)count * sizeof(uint32_t));
    cb->len_dw += count;
    return 0;
}

int pm4_emit_nop(pm4_cmdbuf_t *cb, uint32_t pad_dwords)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (pad_dwords == 0u) {
        int rc = pm4_reserve(cb, 1u);
        if (rc != 0) {
            return rc;
        }
        pm4_put_unchecked(cb, GFX11_PKT3_NOP_PAD);
        return 0;
    }
    if (pad_dwords > GFX11_PKT3_COUNT_MAX) {
        return pm4_fail(cb, EINVAL);
    }
    const uint32_t need_dw = 1u + pad_dwords;
    int rc = pm4_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_NOP, pad_dwords - 1u, 0u));
    memset(&cb->buf[cb->len_dw], 0, (size_t)pad_dwords * sizeof(uint32_t));
    cb->len_dw += pad_dwords;
    return 0;
}

int pm4_emit_set_sh_reg(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                        const uint32_t *vals, uint32_t count)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (vals == NULL || count == 0u || count > GFX11_PKT3_COUNT_MAX) {
        return pm4_fail(cb, EINVAL);
    }
    if (reg_byte_off < GFX11_SH_REG_OFFSET || reg_byte_off >= GFX11_SH_REG_END ||
        (reg_byte_off & 3u) != 0u) {
        return pm4_fail(cb, EINVAL);
    }
    /* Ensure reg range does not run past end of SH space */
    const uint32_t sh_dw_off = (reg_byte_off - GFX11_SH_REG_OFFSET) >> 2;
    const uint32_t sh_max_dw = (GFX11_SH_REG_END - GFX11_SH_REG_OFFSET) >> 2;
    if (count > (sh_max_dw - sh_dw_off)) {
        return pm4_fail(cb, EINVAL);
    }
    const uint32_t need_dw = 2u + count;
    int rc = pm4_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_SET_SH_REG, count, 0u));
    pm4_put_unchecked(cb, sh_dw_off);
    memcpy(&cb->buf[cb->len_dw], vals, (size_t)count * sizeof(uint32_t));
    cb->len_dw += count;
    return 0;
}

int pm4_emit_set_sh_reg_1(pm4_cmdbuf_t *cb, uint32_t reg_byte_off, uint32_t val)
{
    return pm4_emit_set_sh_reg(cb, reg_byte_off, &val, 1u);
}

int pm4_emit_write_data_mem(pm4_cmdbuf_t *cb, uint64_t dst_gpu_va,
                            const uint32_t *dwords, uint32_t count,
                            bool wr_confirm)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    /* PKT3 count field = 2 + count must stay < 0x3FFF (0x3FFF is reserved header-only convention). */
    if (dwords == NULL || count == 0u || count > (GFX11_PKT3_COUNT_MAX - 3u) ||
        (dst_gpu_va & 3u) != 0u) {
        return pm4_fail(cb, EINVAL);
    }
    const uint64_t wr_bytes = (uint64_t)count * 4ull;
    if (wr_bytes > UINT64_MAX - dst_gpu_va) {
        return pm4_fail(cb, EINVAL);
    }
    const uint32_t need_dw = 4u + count;
    int rc = pm4_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(dst_gpu_va);
    uint32_t ctrl = GFX11_WRITE_DATA_DST_SEL(GFX11_WRITE_DATA_DST_MEM) |
                    GFX11_WRITE_DATA_ENGINE_SEL(GFX11_WRITE_DATA_ENGINE_ME);
    if (wr_confirm) {
        ctrl |= GFX11_WRITE_DATA_WR_CONFIRM;
    }
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_WRITE_DATA, 2u + count, 0u));
    pm4_put_unchecked(cb, ctrl);
    pm4_put_unchecked(cb, (uint32_t)cva);
    pm4_put_unchecked(cb, (uint32_t)(cva >> 32));
    memcpy(&cb->buf[cb->len_dw], dwords, (size_t)count * sizeof(uint32_t));
    cb->len_dw += count;
    return 0;
}

static uint64_t pm4_dma_chunk_count(uint32_t byte_count)
{
    if (byte_count == 0u) {
        return 0u;
    }
    return ((uint64_t)byte_count + GFX11_CP_DMA_MAX_BYTES - 1u) /
           GFX11_CP_DMA_MAX_BYTES;
}

static bool pm4_va_range_ok(uint64_t va, uint64_t len)
{
    if (len == 0u || len > (1ull << 48)) {
        return false;
    }
    const uint64_t cva = gfx11_canonical_va(va);
    if (len > UINT64_MAX - cva) {
        return false;
    }
    /* Reject crossing the 48-bit canonical hole (0x00007FFFFFFFFFFF -> 0xFFFF800000000000). */
    const uint64_t end = cva + len;
    const uint64_t lo_max = 0x0000800000000000ull;
    const uint64_t hi_min = 0xFFFF800000000000ull;
    if (cva < lo_max) {
        return end <= lo_max;
    }
    return cva >= hi_min;
}

int pm4_emit_dma_data_copy(pm4_cmdbuf_t *cb, uint64_t dst_va, uint64_t src_va,
                           uint32_t byte_count)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (byte_count == 0u) {
        return 0;
    }
    if (!pm4_va_range_ok(src_va, byte_count) || !pm4_va_range_ok(dst_va, byte_count)) {
        return pm4_fail(cb, EINVAL);
    }
    const uint64_t chunks = pm4_dma_chunk_count(byte_count);
    const uint64_t need_dw64 = chunks * 7u;
    if (need_dw64 > UINT32_MAX) {
        return pm4_fail(cb, ENOBUFS);
    }
    int rc = pm4_reserve(cb, (uint32_t)need_dw64);
    if (rc != 0) {
        return rc;
    }

    uint32_t rem = byte_count;
    uint64_t cur_src = src_va;
    uint64_t cur_dst = dst_va;
    while (rem > 0u) {
        const uint32_t chunk = (rem > GFX11_CP_DMA_MAX_BYTES)
                                   ? GFX11_CP_DMA_MAX_BYTES
                                   : rem;
        const bool is_last = (chunk == rem);
        const uint64_t scva = gfx11_canonical_va(cur_src);
        const uint64_t dcva = gfx11_canonical_va(cur_dst);

        uint32_t hdr = GFX11_DMA_DATA_ENGINE(0u) |
                       GFX11_DMA_DATA_SRC_SEL(GFX11_DMA_DATA_SRC_ADDR) |
                       GFX11_DMA_DATA_DST_SEL(GFX11_DMA_DATA_DST_ADDR);
        if (is_last) {
            hdr |= GFX11_DMA_DATA_CP_SYNC;
        }
        const uint32_t cmd = GFX11_DMA_DATA_BYTE_COUNT(chunk) |
                             GFX11_DMA_DATA_SAS_MEM |
                             GFX11_DMA_DATA_DAS_MEM;

        pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_DMA_DATA, 5u, 0u));
        pm4_put_unchecked(cb, hdr);
        pm4_put_unchecked(cb, (uint32_t)scva);
        pm4_put_unchecked(cb, (uint32_t)(scva >> 32));
        pm4_put_unchecked(cb, (uint32_t)dcva);
        pm4_put_unchecked(cb, (uint32_t)(dcva >> 32));
        pm4_put_unchecked(cb, cmd);

        cur_src += chunk;
        cur_dst += chunk;
        rem -= chunk;
    }
    return 0;
}

int pm4_emit_dma_data_fill(pm4_cmdbuf_t *cb, uint64_t dst_va,
                           uint32_t fill_value, uint32_t byte_count)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (byte_count == 0u) {
        return 0;
    }
    /* Match radv_cp_dma.c:339: fill VA and size must be 4-byte aligned. */
    if ((dst_va & 3u) != 0u || (byte_count & 3u) != 0u ||
        !pm4_va_range_ok(dst_va, byte_count)) {
        return pm4_fail(cb, EINVAL);
    }
    const uint64_t chunks = pm4_dma_chunk_count(byte_count);
    const uint64_t need_dw64 = chunks * 7u;
    if (need_dw64 > UINT32_MAX) {
        return pm4_fail(cb, ENOBUFS);
    }
    int rc = pm4_reserve(cb, (uint32_t)need_dw64);
    if (rc != 0) {
        return rc;
    }

    uint32_t rem = byte_count;
    uint64_t cur_dst = dst_va;
    while (rem > 0u) {
        const uint32_t chunk = (rem > GFX11_CP_DMA_MAX_BYTES)
                                   ? GFX11_CP_DMA_MAX_BYTES
                                   : rem;
        const bool is_last = (chunk == rem);
        const uint64_t dcva = gfx11_canonical_va(cur_dst);

        uint32_t hdr = GFX11_DMA_DATA_ENGINE(0u) |
                       GFX11_DMA_DATA_SRC_SEL(GFX11_DMA_DATA_SRC_DATA) |
                       GFX11_DMA_DATA_DST_SEL(GFX11_DMA_DATA_DST_ADDR);
        if (is_last) {
            hdr |= GFX11_DMA_DATA_CP_SYNC;
        }
        const uint32_t cmd = GFX11_DMA_DATA_BYTE_COUNT(chunk) |
                             GFX11_DMA_DATA_SAS_MEM |
                             GFX11_DMA_DATA_DAS_MEM;

        pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_DMA_DATA, 5u, 0u));
        pm4_put_unchecked(cb, hdr);
        pm4_put_unchecked(cb, fill_value);
        pm4_put_unchecked(cb, 0u);
        pm4_put_unchecked(cb, (uint32_t)dcva);
        pm4_put_unchecked(cb, (uint32_t)(dcva >> 32));
        pm4_put_unchecked(cb, cmd);

        cur_dst += chunk;
        rem -= chunk;
    }
    return 0;
}

int pm4_emit_acquire_mem_gfx11(pm4_cmdbuf_t *cb, uint32_t gcr_cntl)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if ((gcr_cntl & ~GFX11_GCR_CNTL_MASK) != 0u) {
        return pm4_fail(cb, EINVAL);
    }
    int rc = pm4_reserve(cb, 8u);
    if (rc != 0) {
        return rc;
    }
    /* GFX11 ACQUIRE_MEM full-range coherent cache sync. */
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_ACQUIRE_MEM, 6u, 0u)); /* 0xC0065800 */
    pm4_put_unchecked(cb, 0x00000000u); /* engine_sel = ME (0 on MEC) */
    pm4_put_unchecked(cb, 0xFFFFFFFFu); /* CP_COHER_SIZE */
    pm4_put_unchecked(cb, 0x00FFFFFFu); /* CP_COHER_SIZE_HI */
    pm4_put_unchecked(cb, 0x00000000u); /* CP_COHER_BASE_LO */
    pm4_put_unchecked(cb, 0x00000000u); /* CP_COHER_BASE_HI */
    pm4_put_unchecked(cb, 0x0000000Au); /* POLL_INTERVAL */
    pm4_put_unchecked(cb, gcr_cntl);    /* GCR_CNTL */
    return 0;
}

int pm4_emit_compute_state(pm4_cmdbuf_t *cb, const gfx11_compute_state_t *st)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (st == NULL) {
        return pm4_fail(cb, EINVAL);
    }
    if (st->pgm_va == 0u || (st->pgm_va & 0xFFu) != 0u) {
        return pm4_fail(cb, EINVAL);
    }
    if (st->num_thread_x == 0u || st->num_thread_x > 0xFFFFu ||
        st->num_thread_y == 0u || st->num_thread_y > 0xFFFFu ||
        st->num_thread_z == 0u || st->num_thread_z > 0xFFFFu ||
        st->partial_thread_x > 0xFFFFu ||
        st->partial_thread_y > 0xFFFFu ||
        st->partial_thread_z > 0xFFFFu) {
        return pm4_fail(cb, EINVAL);
    }
    if (st->num_user_data > 16u) {
        return pm4_fail(cb, EINVAL);
    }
    if ((st->scratch_va != 0u) != (st->tmpring_size != 0u)) {
        return pm4_fail(cb, EINVAL);
    }
    if (st->scratch_va != 0u && (st->scratch_va & 0xFFu) != 0u) {
        return pm4_fail(cb, EINVAL);
    }

    /* Calculate total dwords upfront for all-or-nothing ENOBUFS guarantee:
     *   PGM_LO/HI:        2 + 2 = 4
     *   (optional) SCRATCH_BASE_LO/HI: 2 + 2 = 4, TMPRING_SIZE: 2 + 1 = 3 (total +7)
     *   PGM_RSRC1/2:      2 + 2 = 4
     *   PGM_RSRC3:        2 + 1 = 3
     *   START_X/Y/Z:      2 + 3 = 5
     *   NUM_THREAD_X/Y/Z: 2 + 3 = 5
     *   RESOURCE_LIMITS:  2 + 1 = 3
     *   (optional) SE0..1: 2 + 2 = 4, SE2..3: 2 + 2 = 4  (total +8)
     *   (optional) USER_DATA_0..N-1: 2 + N
     */
    uint32_t need_dw = 4u + 4u + 3u + 5u + 5u + 3u;
    if (st->tmpring_size != 0u) {
        need_dw += 7u;
    }
    if (st->emit_static_mgmt) {
        need_dw += 8u;
    }
    if (st->num_user_data > 0u) {
        need_dw += 2u + st->num_user_data;
    }

    int rc = pm4_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    const uint64_t pgm_cva = gfx11_canonical_va(st->pgm_va);
    const uint32_t pgm_regs[2] = {
        (uint32_t)(pgm_cva >> 8),
        (uint32_t)((pgm_cva >> 40) & 0xFFu),
    };
    const uint32_t rsrc12[2] = { st->pgm_rsrc1, st->pgm_rsrc2 };
    const uint32_t start_xyz[3] = { st->start_x, st->start_y, st->start_z };
    const uint32_t num_threads[3] = {
        st->num_thread_x | (st->partial_thread_x << 16),
        st->num_thread_y | (st->partial_thread_y << 16),
        st->num_thread_z | (st->partial_thread_z << 16),
    };

    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_PGM_LO, pgm_regs, 2u);
    if (st->tmpring_size != 0u) {
        const uint64_t scva = gfx11_canonical_va(st->scratch_va);
        const uint32_t scratch_regs[2] = {
            (uint32_t)(scva >> 8),
            (uint32_t)((scva >> 40) & 0xFFu),
        };
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_DISPATCH_SCRATCH_BASE_LO,
                                  scratch_regs, 2u);
        (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_COMPUTE_TMPRING_SIZE,
                                    st->tmpring_size);
    }
    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_PGM_RSRC1, rsrc12, 2u);
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_COMPUTE_PGM_RSRC3, st->pgm_rsrc3);
    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_START_X, start_xyz, 3u);
    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_NUM_THREAD_X, num_threads, 3u);
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_COMPUTE_RESOURCE_LIMITS,
                                st->resource_limits);

    if (st->emit_static_mgmt) {
        const uint32_t se01[2] = {
            (st->cu_en_se0 != 0u) ? st->cu_en_se0 : 0xFFFFFFFFu,
            0u,
        };
        const uint32_t se23[2] = { 0u, 0u };
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_STATIC_THREAD_MGMT_SE0,
                                  se01, 2u);
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_STATIC_THREAD_MGMT_SE2,
                                  se23, 2u);
    }

    if (st->num_user_data > 0u) {
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_USER_DATA_0,
                                  st->user_data, st->num_user_data);
    }
    return 0;
}

int pm4_emit_compute_user_data(pm4_cmdbuf_t *cb, const uint32_t *user_data,
                               uint32_t num_user_data)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (num_user_data == 0u) {
        return 0;
    }
    if (user_data == NULL || num_user_data > 16u) {
        return pm4_fail(cb, EINVAL);
    }
    return pm4_emit_set_sh_reg(cb, GFX11_REG_COMPUTE_USER_DATA_0,
                               user_data, num_user_data);
}

int pm4_emit_cs_partial_flush(pm4_cmdbuf_t *cb)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    int rc = pm4_reserve(cb, 2u);
    if (rc != 0) {
        return rc;
    }
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_EVENT_WRITE, 0u, 0u));
    pm4_put_unchecked(cb, (4u << 8) | 7u); /* EVENT_INDEX(4) | V_028A90_CS_PARTIAL_FLUSH(7) */
    return 0;
}

int pm4_emit_dispatch_direct(pm4_cmdbuf_t *cb, uint32_t dim_x, uint32_t dim_y,
                             uint32_t dim_z, uint32_t initiator)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (dim_x == 0u || dim_y == 0u || dim_z == 0u) {
        return pm4_fail(cb, EINVAL);
    }
    int rc = pm4_reserve(cb, 5u);
    if (rc != 0) {
        return rc;
    }
    /* Set PKT3_SHADER_TYPE_COMPUTE so dispatch works on the universal GFX ring
     * as well as MEC compute rings (Mesa radv_cmd_buffer.c:14367). */
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_DISPATCH_DIRECT, 3u, 0u) |
                          GFX11_PKT3_SHADER_TYPE_COMPUTE);
    pm4_put_unchecked(cb, dim_x);
    pm4_put_unchecked(cb, dim_y);
    pm4_put_unchecked(cb, dim_z);
    pm4_put_unchecked(cb, initiator);
    return 0;
}

int pm4_emit_load_sh_reg_index(pm4_cmdbuf_t *cb, uint64_t src_va,
                               uint32_t sh_reg_byte_off, uint32_t count)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (src_va == 0u || (src_va & 3u) != 0u || count == 0u || count > 16u) {
        return pm4_fail(cb, EINVAL);
    }
    const uint64_t cva = gfx11_canonical_va(src_va);
    if ((cva != src_va && (src_va >> 48) != 0u) ||
        !pm4_va_range_ok(src_va, (uint64_t)count * 4ull)) {
        return pm4_fail(cb, EINVAL);
    }
    if (sh_reg_byte_off < GFX11_SH_REG_OFFSET ||
        sh_reg_byte_off >= GFX11_SH_REG_END ||
        (sh_reg_byte_off & 3u) != 0u) {
        return pm4_fail(cb, EINVAL);
    }
    const uint32_t sh_dw_off = (sh_reg_byte_off - GFX11_SH_REG_OFFSET) >> 2;
    const uint32_t sh_max_dw = (GFX11_SH_REG_END - GFX11_SH_REG_OFFSET) >> 2;
    if (count > (sh_max_dw - sh_dw_off)) {
        return pm4_fail(cb, EINVAL);
    }
    int rc = pm4_reserve(cb, 5u);
    if (rc != 0) {
        return rc;
    }
    /* Verified against Mesa sid.h:210 & radv_cmd_buffer.c:14207-14211. */
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_LOAD_SH_REG_INDEX, 3u, 0u));
    pm4_put_unchecked(cb, (uint32_t)cva);
    pm4_put_unchecked(cb, (uint32_t)(cva >> 32));
    pm4_put_unchecked(cb, sh_dw_off);
    pm4_put_unchecked(cb, count);
    return 0;
}

int pm4_emit_dispatch_indirect(pm4_cmdbuf_t *cb, uint64_t indirect_va,
                               uint32_t initiator)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (indirect_va == 0u || (indirect_va & 3u) != 0u ||
        !pm4_va_range_ok(indirect_va, 12u)) {
        return pm4_fail(cb, EINVAL);
    }
    /* PKT3_SET_BASE(4) + PKT3_DISPATCH_INDIRECT(3) = 7 dwords (all-or-nothing). */
    int rc = pm4_reserve(cb, 7u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(indirect_va);
    /* Verified against Mesa radv_cmd_buffer.c:11470-11478 & 14266-14269. */
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_SET_BASE, 2u, 0u) |
                          GFX11_PKT3_SHADER_TYPE_COMPUTE);
    pm4_put_unchecked(cb, 1u); /* base_index = 1 (indirect buffer base) */
    pm4_put_unchecked(cb, (uint32_t)cva);
    pm4_put_unchecked(cb, (uint32_t)(cva >> 32));
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_DISPATCH_INDIRECT, 1u, 0u) |
                          GFX11_PKT3_SHADER_TYPE_COMPUTE);
    pm4_put_unchecked(cb, 0u); /* data_offset = 0 */
    pm4_put_unchecked(cb, initiator);
    return 0;
}

int pm4_emit_timestamp_top(pm4_cmdbuf_t *cb, uint64_t dst_va)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (dst_va == 0ull || (dst_va & 7ull) != 0ull) {
        return pm4_fail(cb, EINVAL);
    }
    int rc = pm4_reserve(cb, 6u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(dst_va);
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_COPY_DATA, 4u, 0u));
    pm4_put_unchecked(cb, GFX11_COPY_DATA_SRC_SEL(GFX11_COPY_DATA_SRC_TIMESTAMP) |
                          GFX11_COPY_DATA_DST_SEL(GFX11_COPY_DATA_DST_MEM) |
                          GFX11_COPY_DATA_COUNT_SEL |
                          GFX11_COPY_DATA_WR_CONFIRM);
    pm4_put_unchecked(cb, 0u);
    pm4_put_unchecked(cb, 0u);
    pm4_put_unchecked(cb, (uint32_t)cva);
    pm4_put_unchecked(cb, (uint32_t)(cva >> 32));
    return 0;
}

int pm4_emit_timestamp_eop(pm4_cmdbuf_t *cb, uint64_t dst_va)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (dst_va == 0ull || (dst_va & 7ull) != 0ull) {
        return pm4_fail(cb, EINVAL);
    }
    int rc = pm4_reserve(cb, 8u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(dst_va);
    pm4_put_unchecked(cb, GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    pm4_put_unchecked(cb, GFX11_REL_EVENT_TYPE(GFX11_REL_EVENT_BOP_TS) |
                          GFX11_REL_EVENT_INDEX(5u));
    pm4_put_unchecked(cb, GFX11_REL_DST_SEL(0u) |
                          GFX11_REL_INT_SEL(2u) |
                          GFX11_REL_DATA_SEL(GFX11_REL_DATA_SEL_TIMESTAMP));
    pm4_put_unchecked(cb, (uint32_t)cva);
    pm4_put_unchecked(cb, (uint32_t)(cva >> 32));
    pm4_put_unchecked(cb, 0u);
    pm4_put_unchecked(cb, 0u);
    pm4_put_unchecked(cb, 0u);
    return 0;
}

void gfx11_make_buffer_srd(uint32_t srd[4], uint64_t gpu_va,
                           uint32_t num_records, uint32_t stride)
{
    if (srd == NULL) {
        return;
    }
    const uint64_t cva = gfx11_canonical_va(gpu_va);
    const uint32_t oob = (stride != 0u) ? GFX11_BUF_OOB_STRUCTURED
                                        : GFX11_BUF_OOB_RAW;

    srd[0] = (uint32_t)cva;
    srd[1] = GFX11_BUF_WORD1_BASE_HI((uint32_t)(cva >> 32)) |
             GFX11_BUF_WORD1_STRIDE(stride) |
             GFX11_BUF_WORD1_SWIZZLE_EN(0u);
    srd[2] = num_records;
    srd[3] = GFX11_BUF_WORD3_DST_SEL_X(GFX11_SQ_SEL_X) |
             GFX11_BUF_WORD3_DST_SEL_Y(GFX11_SQ_SEL_Y) |
             GFX11_BUF_WORD3_DST_SEL_Z(GFX11_SQ_SEL_Z) |
             GFX11_BUF_WORD3_DST_SEL_W(GFX11_SQ_SEL_W) |
             GFX11_BUF_WORD3_FORMAT(GFX11_FORMAT_32_FLOAT) |
             GFX11_BUF_WORD3_INDEX_STRIDE(0u) |
             GFX11_BUF_WORD3_ADD_TID_EN(0u) |
             GFX11_BUF_WORD3_OOB_SELECT(oob) |
             GFX11_BUF_WORD3_TYPE(0u);
}
