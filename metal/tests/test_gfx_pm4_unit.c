/*
 * test_gfx_pm4_unit.c — Exhaustive ASan+UBSan unit tests for GFX11.0.3 graphics
 *                       PM4 builder, Image 2D SRD, and Sampler SRD builders.
 */

#include "ninpia_metal/gfx11_gfx.h"
#ifdef NINPIA_TEST_COLOR_LAYOUT
#include "ninpia_metal/ninpia_color_layout.h"
#include "ninpia_metal/ninpia_ds_layout.h"
#endif

#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "FAIL %s:%d: %s", __FILE__, __LINE__, #cond);       \
            fprintf(stderr, " " __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                              \
            g_failures++;                                                       \
        }                                                                       \
    } while (0)

typedef struct {
    bool     seen;
    uint32_t val;
} reg_entry_t;

typedef struct {
    reg_entry_t sh[0x400];       /* [0xB000..0xC000) */
    reg_entry_t ctx[0x2000];     /* [0x28000..0x30000) */
    reg_entry_t ucfg[0x4000];    /* [0x30000..0x40000) */
    uint32_t    n_context_ctrl;
    uint32_t    n_clear_state;
    uint32_t    n_event_write;
    uint32_t    n_release_mem;
    uint32_t    n_acquire_mem;
    uint32_t    n_num_instances;
    uint32_t    n_draw_auto;
    uint32_t    n_draw_indexed;
    uint32_t    n_draw_indirect;
    uint32_t    n_draw_idx_indirect;
    uint32_t    n_set_base;
    uint32_t    n_index_base;
    uint32_t    n_index_buf_size;
    uint32_t    n_ucfg_idx;
    uint32_t    n_pfp_sync_me;
    uint32_t    n_wait_reg_mem;
    uint32_t    n_dispatch_mesh_direct;
    uint32_t    n_dispatch_mesh_indirect;
    uint32_t    ucfg_idx_regs[8];
    uint32_t    ucfg_idx_vals[8];
    uint32_t    last_event_word;
    uint32_t    last_rel_op;
    uint32_t    last_rel_sel;
    uint32_t    last_wait_ctrl;
    uint32_t    last_wait_ref;
    uint32_t    last_acq_ctrl;
    uint32_t    last_acq_poll;
    uint32_t    last_acq_gcr;
    uint32_t    last_instances;
    uint32_t    last_verts;
    uint32_t    last_draw_init;
    uint32_t    last_idx_max;
    uint32_t    last_idx_lo;
    uint32_t    last_idx_hi;
    uint32_t    last_idx_count;
    uint32_t    last_idx_sel;
    uint32_t    last_base_idx;
    uint32_t    last_base_lo;
    uint32_t    last_base_hi;
    uint32_t    last_ind_off;
    uint32_t    last_ind_vtx;
    uint32_t    last_ind_inst;
    uint32_t    last_ind_sel;
    uint32_t    last_idx_buf_size;
    uint32_t    last_ucfg_idx_reg;
    uint32_t    last_ucfg_idx_val;
    uint32_t    last_ctx_load;
    uint32_t    last_ctx_shadow;
} pm4_sim_t;

static void sim_reset(pm4_sim_t *s)
{
    memset(s, 0, sizeof(*s));
}

/* Parses an emitted PM4 stream, checking structural validity of every packet. */
static bool sim_parse(pm4_sim_t *s, const uint32_t *buf, uint32_t len_dw)
{
    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = buf[i];
        const uint32_t pkt_type = hdr >> 30;
        if (pkt_type != 3u) {
            fprintf(stderr, "parse error at dw[%u]: type=%u hdr=0x%08X\n",
                    i, pkt_type, hdr);
            return false;
        }
        const uint32_t count = (hdr >> 16) & 0x3FFFu;
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t pkt_dw = (hdr == GFX11_PKT3_NOP_PAD) ? 1u : (count + 2u);
        if (pkt_dw > (len_dw - i)) {
            fprintf(stderr, "parse overrun at dw[%u]: pkt_dw=%u rem=%u hdr=0x%08X\n",
                    i, pkt_dw, len_dw - i, hdr);
            return false;
        }
        const uint32_t *w = &buf[i + 1u];
        switch (op) {
        case GFX11_PKT3_SET_SH_REG:
            if (count < 1u || w[0] >= 0x400u || count > (0x400u - w[0])) {
                return false;
            }
            for (uint32_t k = 0u; k < count; k++) {
                s->sh[w[0] + k].seen = true;
                s->sh[w[0] + k].val  = w[1u + k];
            }
            break;
        case GFX11_PKT3_SET_CONTEXT_REG:
            if (count < 1u || w[0] >= 0x2000u || count > (0x2000u - w[0])) {
                return false;
            }
            for (uint32_t k = 0u; k < count; k++) {
                s->ctx[w[0] + k].seen = true;
                s->ctx[w[0] + k].val  = w[1u + k];
            }
            break;
        case GFX11_PKT3_SET_UCONFIG_REG:
            if (count < 1u || w[0] >= 0x4000u || count > (0x4000u - w[0])) {
                return false;
            }
            for (uint32_t k = 0u; k < count; k++) {
                s->ucfg[w[0] + k].seen = true;
                s->ucfg[w[0] + k].val  = w[1u + k];
            }
            break;
        case GFX11_PKT3_CONTEXT_CONTROL:
            if (count != 1u) {
                return false;
            }
            s->n_context_ctrl++;
            s->last_ctx_load   = w[0];
            s->last_ctx_shadow = w[1];
            break;
        case GFX11_PKT3_CLEAR_STATE:
            if (count != 0u || w[0] != 0u) {
                return false;
            }
            s->n_clear_state++;
            break;
        case GFX11_PKT3_EVENT_WRITE:
            s->n_event_write++;
            s->last_event_word = w[0];
            break;
        case GFX11_PKT3_RELEASE_MEM:
            if (count != 6u) {
                return false;
            }
            s->n_release_mem++;
            s->last_rel_op  = w[0];
            s->last_rel_sel = w[1];
            break;
        case GFX11_PKT3_PFP_SYNC_ME:
            if (count != 0u || w[0] != 0u) {
                return false;
            }
            s->n_pfp_sync_me++;
            break;
        case GFX11_PKT3_WAIT_REG_MEM:
            if (count != 5u) {
                return false;
            }
            s->n_wait_reg_mem++;
            s->last_wait_ctrl = w[0];
            s->last_wait_ref  = w[3];
            break;
        case GFX11_PKT3_ACQUIRE_MEM:
            if (count != 6u) {
                return false;
            }
            s->n_acquire_mem++;
            s->last_acq_ctrl = w[0];
            s->last_acq_poll = w[5];
            s->last_acq_gcr  = w[6];
            break;
        case GFX11_PKT3_NUM_INSTANCES:
            if (count != 0u) {
                return false;
            }
            s->n_num_instances++;
            s->last_instances = w[0];
            break;
        case GFX11_PKT3_DRAW_INDEX_AUTO:
            if (count != 1u) {
                return false;
            }
            s->n_draw_auto++;
            s->last_verts     = w[0];
            s->last_draw_init = w[1];
            break;
        case GFX11_PKT3_SET_UCONFIG_REG_INDEX:
            if (count != 1u) {
                return false;
            }
            if (s->n_ucfg_idx < 8u) {
                s->ucfg_idx_regs[s->n_ucfg_idx] = w[0];
                s->ucfg_idx_vals[s->n_ucfg_idx] = w[1];
            }
            s->n_ucfg_idx++;
            s->last_ucfg_idx_reg = w[0];
            s->last_ucfg_idx_val = w[1];
            break;
        case GFX11_PKT3_DISPATCH_MESH_DIRECT:
            if (count != 3u) {
                return false;
            }
            s->n_dispatch_mesh_direct++;
            break;
        case GFX11_PKT3_DISPATCH_MESH_INDIRECT_MULTI:
            if (count != 7u) {
                return false;
            }
            s->n_dispatch_mesh_indirect++;
            break;
        case GFX11_PKT3_DRAW_INDEX_2:
            if (count != 4u) {
                return false;
            }
            s->n_draw_indexed++;
            s->last_idx_max   = w[0];
            s->last_idx_lo    = w[1];
            s->last_idx_hi    = w[2];
            s->last_idx_count = w[3];
            s->last_idx_sel   = w[4];
            break;
        case GFX11_PKT3_SET_BASE:
            if (count != 2u) {
                return false;
            }
            s->n_set_base++;
            s->last_base_idx = w[0];
            s->last_base_lo  = w[1];
            s->last_base_hi  = w[2];
            break;
        case GFX11_PKT3_INDEX_BASE:
            if (count != 1u) {
                return false;
            }
            s->n_index_base++;
            s->last_idx_lo = w[0];
            s->last_idx_hi = w[1];
            break;
        case GFX11_PKT3_INDEX_BUFFER_SIZE:
            if (count != 0u) {
                return false;
            }
            s->n_index_buf_size++;
            s->last_idx_buf_size = w[0];
            break;
        case GFX11_PKT3_DRAW_INDIRECT:
            if (count != 3u) {
                return false;
            }
            s->n_draw_indirect++;
            s->last_ind_off  = w[0];
            s->last_ind_vtx  = w[1];
            s->last_ind_inst = w[2];
            s->last_ind_sel  = w[3];
            break;
        case GFX11_PKT3_DRAW_INDEX_INDIRECT:
            if (count != 3u) {
                return false;
            }
            s->n_draw_idx_indirect++;
            s->last_ind_off  = w[0];
            s->last_ind_vtx  = w[1];
            s->last_ind_inst = w[2];
            s->last_ind_sel  = w[3];
            break;
        default:
            fprintf(stderr, "unexpected opcode 0x%02X at dw[%u]\n", op, i);
            return false;
        }
        i += pkt_dw;
    }
    return true;
}

static uint32_t fui(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

#define CHECK_CTX(sim, reg, expected)                                           \
    do {                                                                        \
        uint32_t _idx = ((uint32_t)(reg) - GFX11_CONTEXT_REG_OFFSET) >> 2;      \
        CHECK((sim).ctx[_idx].seen, "ctx 0x%X not written", (uint32_t)(reg));   \
        CHECK((sim).ctx[_idx].val == (uint32_t)(expected),                      \
              "ctx 0x%X got 0x%08X expected 0x%08X", (uint32_t)(reg),           \
              (sim).ctx[_idx].val, (uint32_t)(expected));                       \
    } while (0)

#define CHECK_CTX_NOT_SEEN(sim, reg)                                            \
    do {                                                                        \
        uint32_t _idx = ((uint32_t)(reg) - GFX11_CONTEXT_REG_OFFSET) >> 2;      \
        CHECK(!(sim).ctx[_idx].seen, "removed GFX10 ctx 0x%X was written!",     \
              (uint32_t)(reg));                                                 \
    } while (0)

#define CHECK_SH(sim, reg, expected)                                            \
    do {                                                                        \
        uint32_t _idx = ((uint32_t)(reg) - GFX11_SH_REG_OFFSET) >> 2;           \
        CHECK((sim).sh[_idx].seen, "sh 0x%X not written", (uint32_t)(reg));     \
        CHECK((sim).sh[_idx].val == (uint32_t)(expected),                       \
              "sh 0x%X got 0x%08X expected 0x%08X", (uint32_t)(reg),            \
              (sim).sh[_idx].val, (uint32_t)(expected));                        \
    } while (0)

#define CHECK_SH_NOT_SEEN(sim, reg)                                             \
    do {                                                                        \
        uint32_t _idx = ((uint32_t)(reg) - GFX11_SH_REG_OFFSET) >> 2;           \
        CHECK(!(sim).sh[_idx].seen, "sh 0x%X should not be written!",           \
              (uint32_t)(reg));                                                 \
    } while (0)

#define CHECK_UCFG(sim, reg, expected)                                          \
    do {                                                                        \
        uint32_t _idx = ((uint32_t)(reg) - GFX11_UCONFIG_REG_OFFSET) >> 2;      \
        CHECK((sim).ucfg[_idx].seen, "ucfg 0x%X not written", (uint32_t)(reg)); \
        CHECK((sim).ucfg[_idx].val == (uint32_t)(expected),                     \
              "ucfg 0x%X got 0x%08X expected 0x%08X", (uint32_t)(reg),          \
              (sim).ucfg[_idx].val, (uint32_t)(expected));                      \
    } while (0)

static void test_low_level_emitters(void)
{
    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_init(&cb, buf, 32u);

    const uint32_t vals[2] = { 0x11112222u, 0x33334444u };
    CHECK(pm4_emit_set_context_reg(&cb, 0x28238u, vals, 2u) == 0);
    CHECK(buf[0] == GFX11_PKT3(0x69u, 2u, 0u));
    CHECK(buf[1] == ((0x28238u - 0x28000u) >> 2));
    CHECK(buf[2] == 0x11112222u && buf[3] == 0x33334444u);

    CHECK(pm4_emit_set_uconfig_reg_1(&cb, 0x30908u, GFX11_PRIM_TRILIST) == 0);
    CHECK(buf[4] == GFX11_PKT3(0x79u, 1u, 0u));
    CHECK(buf[5] == ((0x30908u - 0x30000u) >> 2));
    CHECK(buf[6] == 4u);

    CHECK(pm4_emit_context_control(&cb, true, false) == 0);
    CHECK(buf[7] == GFX11_PKT3(0x28u, 1u, 0u));
    CHECK(buf[8] == 0x80000000u && buf[9] == 0u);

    CHECK(pm4_emit_clear_state(&cb) == 0);
    CHECK(buf[10] == GFX11_PKT3(0x12u, 0u, 0u) && buf[11] == 0u);

    CHECK(pm4_emit_event_write(&cb, GFX11_EVENT_PS_PARTIAL_FLUSH, 4u) == 0);
    CHECK(buf[12] == GFX11_PKT3(0x46u, 0u, 0u));
    CHECK(buf[13] == (16u | (4u << 8)));

    /* Negative tests */
    pm4_reset(&cb);
    CHECK(pm4_emit_set_context_reg_1(&cb, 0x27FFCu, 0u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_set_context_reg_1(&cb, 0x28002u, 0u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_set_context_reg(&cb, 0x28000u, NULL, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_set_context_reg(&cb, 0x28000u, vals, 0u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_set_uconfig_reg_1(&cb, 0x2FFFCu, 0u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_set_uconfig_reg_1(&cb, 0x40000u, 0u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_set_uconfig_reg(&cb, 0x3FFFCu, vals, 2u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_event_write(&cb, 64u, 0u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_event_write(&cb, 0u, 16u) == -EINVAL);
    CHECK(pm4_emit_clear_state(NULL) == -EINVAL);
}

static void test_flush_cb_db(void)
{
    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db(&cb) == 0);
    CHECK(cb.len_dw == 20u);

    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_event_write == 1u);
    CHECK(buf[0] == GFX11_PKT3(GFX11_PKT3_EVENT_WRITE, 0u, 0u));
    CHECK(buf[1] == GFX11_EVENT_FLUSH_AND_INV_CB_META);
    CHECK(sim.n_release_mem == 1u);
    CHECK(sim.n_acquire_mem == 1u);
    CHECK(sim.n_pfp_sync_me == 1u);
    CHECK((buf[3] & GFX11_REL_PWS_ENABLE) != 0u);
    CHECK((buf[3] & 0x3Fu) == GFX11_EVENT_CACHE_FLUSH_AND_INV_TS);
    CHECK((buf[11] & GFX11_ACQ_PWS_ENA2) != 0u);
    CHECK((buf[16] & GFX11_ACQ_POLL_PWS_ENA) != 0u);
    CHECK(buf[18] == GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    CHECK(buf[19] == 0u);

    /* All-or-nothing ENOBUFS at 19 dwords */
    pm4_init(&cb, buf, 19u);
    CHECK(pm4_emit_gfx_flush_cb_db(&cb) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* Intra-IB Hot-GL2 CB/DB PWS flush variant (20 dwords, keeps GL2 hot) */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db_hot_gl2(&cb) == 0);
    CHECK(cb.len_dw == 20u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_event_write == 1u);
    CHECK(sim.n_release_mem == 1u);
    CHECK(sim.n_acquire_mem == 1u);
    CHECK(sim.n_pfp_sync_me == 1u);
    CHECK((buf[3] & GFX11_REL_PWS_ENABLE) != 0u);
    CHECK((buf[3] & 0x3Fu) == GFX11_EVENT_CACHE_FLUSH_AND_INV_TS);
    CHECK((buf[3] & (GFX11_REL_GCR_GLM_WB | GFX11_REL_GCR_GLM_INV |
                     GFX11_REL_GCR_GLV_INV | GFX11_REL_GCR_GL1_INV |
                     GFX11_REL_GCR_GLK_WB | GFX11_REL_GCR_GLK_INV)) ==
          (GFX11_REL_GCR_GLM_WB | GFX11_REL_GCR_GLM_INV |
           GFX11_REL_GCR_GLV_INV | GFX11_REL_GCR_GL1_INV |
           GFX11_REL_GCR_GLK_WB | GFX11_REL_GCR_GLK_INV));
    CHECK((buf[3] & (GFX11_REL_GCR_GL2_WB | GFX11_REL_GCR_GL2_INV)) == 0u);
    pm4_init(&cb, buf, 19u);
    CHECK(pm4_emit_gfx_flush_cb_db_hot_gl2(&cb) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* Non-PWS memory-fence flush variant (19 dwords) */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db_mem(&cb, 0x0000800100001000ULL, 0x12345678u) == 0);
    CHECK(cb.len_dw == 19u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_event_write == 1u);
    CHECK(sim.n_release_mem == 1u);
    CHECK((sim.last_rel_op & GFX11_REL_PWS_ENABLE) == 0u);
    CHECK(sim.last_rel_sel == 0x23000000u);
    CHECK(sim.n_wait_reg_mem == 1u);
    CHECK(sim.last_wait_ctrl == 0x00000113u);
    CHECK(sim.last_wait_ref == 0x12345678u);
    CHECK(sim.n_pfp_sync_me == 1u);
    pm4_init(&cb, buf, 18u);
    CHECK(pm4_emit_gfx_flush_cb_db_mem(&cb, 0x0000800100001000ULL, 1u) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db_mem(&cb, 0x0000800100001002ULL, 1u) == -EINVAL);

    /* Intra-IB Hot-GL2 non-PWS memory-fence flush variant (19 dwords, keeps GL2 hot) */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db_mem_hot_gl2(&cb, 0x0000800100001000ULL, 0x2468ACE0u) == 0);
    CHECK(cb.len_dw == 19u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_event_write == 1u);
    CHECK(sim.n_release_mem == 1u);
    CHECK((sim.last_rel_op & GFX11_REL_PWS_ENABLE) == 0u);
    CHECK((sim.last_rel_op & (GFX11_REL_GCR_GL2_WB | GFX11_REL_GCR_GL2_INV)) == 0u);
    CHECK((sim.last_rel_op & (GFX11_REL_GCR_GLM_WB | GFX11_REL_GCR_GLM_INV |
                              GFX11_REL_GCR_GLV_INV | GFX11_REL_GCR_GL1_INV |
                              GFX11_REL_GCR_GLK_WB | GFX11_REL_GCR_GLK_INV)) ==
          (GFX11_REL_GCR_GLM_WB | GFX11_REL_GCR_GLM_INV |
           GFX11_REL_GCR_GLV_INV | GFX11_REL_GCR_GL1_INV |
           GFX11_REL_GCR_GLK_WB | GFX11_REL_GCR_GLK_INV));
    CHECK(sim.last_rel_sel == 0x23000000u);
    CHECK(sim.n_wait_reg_mem == 1u);
    CHECK(sim.last_wait_ref == 0x2468ACE0u);
    CHECK(sim.n_pfp_sync_me == 1u);
    pm4_init(&cb, buf, 18u);
    CHECK(pm4_emit_gfx_flush_cb_db_mem_hot_gl2(&cb, 0x0000800100001000ULL, 1u) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db_mem_hot_gl2(&cb, 0x0000800100001002ULL, 1u) == -EINVAL);

    /* GFX11 attribute ring setup with mandatory BOTTOM_OF_PIPE_TS EOP wait (23 dwords) */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_attr_ring_eop(&cb, 0x00010000ULL, 0x00100000u,
                                       0x0000800100002000ULL, 0xCAFEBABEu) == 0);
    CHECK(cb.len_dw == 23u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_release_mem == 1u);
    CHECK((sim.last_rel_op & 0x3Fu) == GFX11_EVENT_BOTTOM_OF_PIPE_TS);
    CHECK(((sim.last_rel_op >> 8) & 0xFu) == 5u);
    CHECK((sim.last_rel_op & GFX11_REL_PWS_ENABLE) == 0u);
    CHECK(sim.last_rel_sel == 0x23000000u);
    CHECK(sim.n_wait_reg_mem == 1u);
    CHECK(sim.last_wait_ctrl == 0x00000113u);
    CHECK(sim.last_wait_ref == 0xCAFEBABEu);
    CHECK(sim.n_pfp_sync_me == 1u);
    CHECK(buf[15] == GFX11_PKT3(GFX11_PKT3_SET_UCONFIG_REG, 4u, 0u));
    CHECK(buf[16] == ((0x31110u - GFX11_UCONFIG_REG_OFFSET) >> 2));
    CHECK(buf[17] == 0x12355123u);
    CHECK(buf[18] == 0x0001544Du);
    CHECK(buf[19] == 0x00000001u);
    CHECK(buf[20] == (0x0000000Fu | (1u << 17)));
    pm4_init(&cb, buf, 22u);
    CHECK(pm4_emit_gfx11_attr_ring_eop(&cb, 0x00010000ULL, 0x00100000u,
                                       0x0000800100002000ULL, 1u) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_attr_ring_eop(&cb, 0x00010004ULL, 0x00100000u,
                                       0x0000800100002000ULL, 1u) == -EINVAL);
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_attr_ring_eop(&cb, 0x00010000ULL, 0x00100000u,
                                       0x0000800100002002ULL, 1u) == -EINVAL);

    /* pm4_pad_ib_8dw: pads 20 -> 24 dwords with PKT3_NOP_PAD, noop at 24 */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx_flush_cb_db(&cb) == 0);
    CHECK(pm4_pad_ib_8dw(&cb) == 0);
    CHECK(cb.len_dw == 24u);
    for (uint32_t i = 20u; i < 24u; ++i) {
        CHECK(buf[i] == GFX11_PKT3_NOP_PAD);
    }
    CHECK(pm4_pad_ib_8dw(&cb) == 0);
    CHECK(cb.len_dw == 24u);
    CHECK(pm4_pad_ib_8dw(NULL) == -EINVAL);
    pm4_init(&cb, buf, 23u);
    CHECK(pm4_emit_gfx_flush_cb_db(&cb) == 0);
    CHECK(pm4_pad_ib_8dw(&cb) == -ENOBUFS);
    CHECK(cb.len_dw == 20u);
}

static void test_preamble(void)
{
    uint32_t buf[512];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    pm4_init(&cb, buf, 512u);
    CHECK(pm4_emit_gfx11_preamble(&cb) == 0);
    CHECK(cb.len_dw > 0u && cb.len_dw <= 512u);

    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_context_ctrl == 1u);
    CHECK(sim.last_ctx_load == 0x80000000u && sim.last_ctx_shadow == 0x80000000u);
    CHECK(sim.n_clear_state == 0u);
    CHECK(sim.n_event_write == 1u);

    /* Mandatory smoke-test defaults */
    CHECK_CTX(sim, GFX11_REG_CB_TARGET_MASK, 0xFu);
    CHECK_CTX(sim, GFX11_REG_CB_SHADER_MASK, 0xFu);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR_CONTROL,
              GFX11_CB_CTRL_MODE(GFX11_CB_MODE_NORMAL) |
              GFX11_CB_CTRL_ROP3(GFX11_CB_ROP3_COPY));
    CHECK_CTX(sim, GFX11_REG_CB_BLEND0_CONTROL, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_RENDER_CONTROL, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_DEPTH_CONTROL, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_CONTROL, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_SHADER_CONTROL, 0u);
    CHECK_CTX(sim, GFX11_REG_PA_SU_SC_MODE_CNTL, GFX11_SU_SC_PROVOKING_VTX_LAST);
    CHECK_CTX(sim, GFX11_REG_PA_SU_LINE_CNTL, 8u);
    CHECK_CTX(sim, GFX11_REG_PA_SC_CLIPRECT_RULE, 0xFFFFu);
    CHECK_CTX(sim, GFX11_REG_PA_SC_EDGERULE, 0xAAAAAAAAu);
    CHECK_CTX(sim, GFX11_REG_PA_SC_LINE_STIPPLE, 0u);
    CHECK_CTX(sim, GFX11_REG_PA_SC_AA_MASK_X0Y0_X1Y0, 0xFFFFFFFFu);
    CHECK_CTX(sim, GFX11_REG_PA_SC_AA_MASK_X0Y1_X1Y1, 0xFFFFFFFFu);
    CHECK_CTX(sim, GFX11_REG_PA_CL_GB_VERT_CLIP_ADJ, 0x3F800000u);
    CHECK_CTX(sim, GFX11_REG_PA_CL_GB_HORZ_DISC_ADJ, 0x3F800000u);
    CHECK_CTX(sim, GFX11_REG_VGT_PRIMITIVEID_EN, 0u);
    CHECK_CTX(sim, GFX11_REG_CB_FDCC_CONTROL, GFX11_CB_FDCC_DISABLE_CONST_SINGLE);
    CHECK_UCFG(sim, GFX11_REG_GE_MULTI_PRIM_IB_RESET_EN,
               GFX11_GE_RESET_EN | GFX11_GE_RESET_DISABLE_FOR_AUTO_INDEX);
    CHECK_UCFG(sim, GFX11_REG_GE_STEREO_CNTL, 0u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_RSRC3_PS,
             GFX11_RSRC3_PS_CU_EN(0xFFFFu) | GFX11_RSRC3_PS_WAVE_LIMIT(0x3Fu) |
             GFX11_RSRC3_PS_LDS_GROUP_SIZE(1u));
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_HI_ES, 0u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_HI_LS, 0u);
    CHECK_CTX(sim, GFX11_REG_TA_BC_BASE_ADDR, 0u);
    CHECK_CTX(sim, GFX11_REG_TA_BC_BASE_ADDR_HI, 0u);
    CHECK_CTX_NOT_SEEN(sim, 0x286DCu); /* SPI_BARYC_SSAA_CNTL is GFX11.5-only */

    /* Verify removed GFX10 registers are NOT written */
    CHECK_CTX_NOT_SEEN(sim, 0x28A44u); /* VGT_GS_ONCHIP_CNTL */
    CHECK_CTX_NOT_SEEN(sim, 0x28A40u); /* VGT_GS_MODE */
    CHECK_CTX_NOT_SEEN(sim, 0x28C5Cu); /* VGT_OUT_DEALLOC_CNTL */
    CHECK_CTX_NOT_SEEN(sim, 0x28C7Cu); /* CB_COLOR0_CMASK */
    CHECK_CTX_NOT_SEEN(sim, 0x28C84u); /* CB_COLOR0_FMASK */
    CHECK_CTX_NOT_SEEN(sim, 0x28A6Cu); /* old VGT_GS_OUT_PRIM_TYPE */

    /* All-or-nothing ENOBUFS at exact (len_dw - 1) */
    const uint32_t need = cb.len_dw;
    printf("  preamble size: %u dwords (%u bytes)\n", need, need * 4u);
    pm4_init(&cb, buf, need - 1u);
    CHECK(pm4_emit_gfx11_preamble(&cb) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
    pm4_init(&cb, buf, need);
    CHECK(pm4_emit_gfx11_preamble(&cb) == 0);
    CHECK(cb.len_dw == need);
}

static void test_viewport_scissor(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_viewport_scissor(&cb, 1280u, 720u, true) == 0);
    CHECK(cb.len_dw == 28u);

    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_XSCALE, fui(640.0f));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_XOFFSET, fui(640.0f));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_YSCALE, fui(-360.0f));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_YOFFSET, fui(360.0f));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_ZSCALE, fui(1.0f));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_ZOFFSET, fui(0.0f));
    CHECK_CTX(sim, GFX11_REG_PA_SC_VPORT_ZMIN_0, fui(0.0f));
    CHECK_CTX(sim, GFX11_REG_PA_SC_VPORT_ZMAX_0, fui(1.0f));
    CHECK_CTX(sim, GFX11_REG_PA_SC_VPORT_SCISSOR_0_TL, 0x80000000u);
    CHECK_CTX(sim, GFX11_REG_PA_SC_VPORT_SCISSOR_0_BR, 1280u | (720u << 16));
    CHECK_CTX(sim, GFX11_REG_PA_SC_GENERIC_SCISSOR_TL, 0x80000000u);
    CHECK_CTX(sim, GFX11_REG_PA_SC_GENERIC_SCISSOR_BR, 1280u | (720u << 16));
    CHECK_CTX(sim, GFX11_REG_PA_SC_WINDOW_SCISSOR_TL, 0x80000000u);
    CHECK_CTX(sim, GFX11_REG_PA_SC_WINDOW_SCISSOR_BR, 1280u | (720u << 16));
    CHECK_CTX(sim, GFX11_REG_PA_SC_SCREEN_SCISSOR_TL, 0u);
    CHECK_CTX(sim, GFX11_REG_PA_SC_SCREEN_SCISSOR_BR, 1280u | (720u << 16));

    /* flip_y = false */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_viewport_scissor(&cb, 256u, 128u, false) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_PA_CL_VPORT_YSCALE, fui(64.0f));

    /* Invalid dimensions & ENOBUFS */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_viewport_scissor(&cb, 0u, 100u, false) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_viewport_scissor(&cb, 100u, 0u, false) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_viewport_scissor(&cb, 16385u, 100u, false) == -EINVAL);
    pm4_init(&cb, buf, 27u);
    CHECK(pm4_emit_gfx11_viewport_scissor(&cb, 64u, 64u, false) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_color_target0(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    gfx11_color_target_t ct = {
        .base_va      = 0x0000800123456700ULL,
        .width        = 100u,
        .height       = 64u,
        .pitch_pixels = 128u, /* 128 * 4 = 512 (multiple of 256) */
        .format       = GFX11_FMT_BGRA8_UNORM,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == 0);
    CHECK(cb.len_dw == 24u);

    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE, 0x01234567u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE_EXT, 0x80u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_VIEW, 0u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_8_8_8_8) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_UNORM) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_ALT) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_CLAMP);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB, 0u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_CONTROL,
              GFX11_CB_FDCC_CTRL_MAX_UNCOMP_256B |
              GFX11_CB_FDCC_CTRL_COMPRESS_DISABLE);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_BASE, 0u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_BASE_EXT, 0u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB2,
              GFX11_CB_ATTRIB2_MIP0_HEIGHT(63u) |
              GFX11_CB_ATTRIB2_MIP0_WIDTH(127u));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB3,
              GFX11_CB_ATTRIB3_COLOR_SW_MODE(GFX11_SW_LINEAR) |
              GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D));
    CHECK_CTX_NOT_SEEN(sim, 0x28C7Cu);
    CHECK_CTX_NOT_SEEN(sim, 0x28C84u);

    /* RGBA16_FLOAT with 32px pitch (32 * 8 = 256) */
    ct.format = GFX11_FMT_RGBA16_FLOAT;
    ct.width = 32u;
    ct.pitch_pixels = 32u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_16_16_16_16) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_FLOAT) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_STD) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_ROUND_MODE);

    /* High 48-bit VA sign-extension check */
    ct.base_va = 0x0000FFFF12345600ULL;
    ct.format = GFX11_FMT_RGBA8_UNORM;
    ct.width = 64u;
    ct.pitch_pixels = 64u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE, 0xFF123456u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE_EXT, 0xFFu);

    /* Negative tests */
    ct.base_va = 0u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == -EINVAL);
    ct.base_va = 0x10080u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == -EINVAL);
    ct.base_va = 0x10000u;
    ct.pitch_pixels = 16u; /* < width */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == -EINVAL);
    ct.format = GFX11_FMT_RGBA8_UNORM;
    ct.pitch_pixels = 65u; /* 65*4=260 not 256B aligned */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == -EINVAL);
    ct.pitch_pixels = 64u;
    pm4_init(&cb, buf, 23u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_ngg_and_ps_and_draw(void)
{
    uint32_t buf[128];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    gfx11_ngg_state_t gs = {
        .pgm_va                     = 0x0000800200001000ULL,
        .pgm_rsrc1                  = 0x00000001u,
        .pgm_rsrc2                  = 0x00000008u,
        .pgm_rsrc3                  = 0u,
        .pgm_rsrc4                  = 0x00100001u,
        .max_vert_out               = 128u,
        .ge_max_output_per_subgroup = 128u,
        .ge_ngg_subgrp_cntl         = GFX11_GE_NGG_PRIM_AMP_FACTOR(1u) |
                                      GFX11_GE_NGG_THDS_PER_SUBGRP(128u),
        .ge_cntl                    = GFX11_GE_CNTL_PRIMS_PER_SUBGRP(128u) |
                                      GFX11_GE_CNTL_VERTS_PER_SUBGRP(128u),
        .ge_pc_alloc                = 0u,
        .pa_cl_vs_out_cntl          = 0u,
        .spi_vs_out_config          = GFX11_VS_OUT_EXPORT_COUNT(0u),
        .spi_shader_pos_format      = 0u,
        .vgt_gs_out_prim_type       = GFX11_OUTPRIM_TRISTRIP,
        .vgt_primitiveid_en         = 0u,
        .wave32                     = true,
        .passthrough                = true,
        .passthrough_no_msg         = false,
        .user_data                  = { 0xAABBCCDDu, 0x11223344u },
        .num_user_data              = 2u,
    };

    pm4_init(&cb, buf, 128u);
    CHECK(pm4_emit_gfx11_ngg_state(&cb, &gs) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_LO_ES, 0x02000010u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_HI_ES, 0x80u);
    CHECK_SH_NOT_SEEN(sim, GFX11_REG_SPI_SHADER_PGM_LO_GS);
    CHECK_SH_NOT_SEEN(sim, GFX11_REG_SPI_SHADER_PGM_HI_GS);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_RSRC1_GS, 0x00000001u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_RSRC2_GS, 0x00000008u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_RSRC3_GS,
             GFX11_RSRC3_GS_CU_EN(0xFFFFu) | GFX11_RSRC3_GS_WAVE_LIMIT(0x3Fu));
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_RSRC4_GS, 0x00100001u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_USER_DATA_GS_0, 0xAABBCCDDu);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + 4u, 0x11223344u);
    CHECK_CTX(sim, GFX11_REG_VGT_SHADER_STAGES_EN,
              GFX11_VGT_STAGES_ES_EN(GFX11_VGT_ES_STAGE_REAL) |
              GFX11_VGT_STAGES_PRIMGEN_EN |
              GFX11_VGT_STAGES_MAX_PRIMGRP_IN_WAVE(2u) |
              GFX11_VGT_STAGES_GS_W32_EN |
              GFX11_VGT_STAGES_PRIMGEN_PASSTHRU_EN);
    CHECK_CTX(sim, GFX11_REG_SPI_SHADER_IDX_FORMAT, GFX11_SPI_IDX0_1COMP);
    CHECK_CTX(sim, GFX11_REG_SPI_SHADER_POS_FORMAT, GFX11_SPI_POS0_4COMP);
    CHECK_UCFG(sim, GFX11_REG_VGT_GS_OUT_PRIM_TYPE, GFX11_OUTPRIM_TRISTRIP);
    CHECK_UCFG(sim, GFX11_REG_GE_CNTL, gs.ge_cntl);

    /* ENOBUFS */
    const uint32_t gs_need = cb.len_dw;
    pm4_init(&cb, buf, gs_need - 1u);
    CHECK(pm4_emit_gfx11_ngg_state(&cb, &gs) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* PS state */
    gfx11_ps_state_t ps = {
        .pgm_va                = 0x0000800200002000ULL,
        .pgm_rsrc1             = 0x00000002u,
        .pgm_rsrc2             = 0x00000004u,
        .pgm_rsrc3             = 0u,
        .pgm_rsrc4             = 0x00010000u,
        .spi_ps_input_ena      = 0x02u,
        .spi_ps_input_addr     = 0x02u,
        .spi_ps_in_control     = GFX11_PS_IN_NUM_INTERP(1u) | GFX11_PS_IN_PS_W32_EN,
        .ps_input_cntl         = { 0u },
        .num_ps_inputs         = 1u,
        .spi_shader_z_format   = 2u, /* V_028710_SPI_SHADER_32_GR */
        .spi_shader_col_format = GFX11_SPI_COL0_32_ABGR,
        .cb_shader_mask        = 0xFu,
        .db_shader_control     = 0u,
        .pa_sc_shader_control  = 0u,
        .pa_sc_aa_config       = 0u,
        .user_data             = { 0xDEADBEEFu },
        .num_user_data         = 1u,
    };

    pm4_init(&cb, buf, 128u);
    CHECK(pm4_emit_gfx11_ps_state(&cb, &ps) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_LO_PS, 0x02000020u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_HI_PS, 0x80u);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_USER_DATA_PS_0, 0xDEADBEEFu);
    CHECK_CTX(sim, GFX11_REG_SPI_PS_INPUT_ENA, 0x02u);
    CHECK_CTX(sim, GFX11_REG_SPI_PS_INPUT_ADDR, 0x02u);
    CHECK_CTX(sim, GFX11_REG_SPI_PS_IN_CONTROL,
              GFX11_PS_IN_NUM_INTERP(1u) | GFX11_PS_IN_PS_W32_EN);
    CHECK_CTX(sim, GFX11_REG_SPI_PS_INPUT_CNTL_0, 0u);
    CHECK_CTX(sim, GFX11_REG_SPI_SHADER_Z_FORMAT, 2u);
    CHECK_CTX(sim, GFX11_REG_SPI_SHADER_COL_FORMAT, GFX11_SPI_COL0_32_ABGR);
    CHECK_CTX(sim, GFX11_REG_CB_SHADER_MASK, 0xFu);

    const uint32_t ps_need = cb.len_dw;
    pm4_init(&cb, buf, ps_need - 1u);
    CHECK(pm4_emit_gfx11_ps_state(&cb, &ps) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* M14C: Differential NGG & PS state emission (zero-DW identical, zero-context-roll SH switch) */
    pm4_init(&cb, buf, 128u);
    CHECK(pm4_emit_gfx11_ngg_state_diff(&cb, &gs, &gs) == 0);
    CHECK(cb.len_dw == 0u);

    gfx11_ngg_state_t gs2 = gs;
    gs2.pgm_va += 0x1000ULL;
    gs2.user_data[0] = 0x55AA1234u;
    pm4_init(&cb, buf, 128u);
    CHECK(pm4_emit_gfx11_ngg_state_diff(&cb, &gs2, &gs) == 0);
    CHECK(cb.len_dw == 4u + (2u + gs2.num_user_data));
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    for (uint32_t k = 0u; k < 0x2000u; ++k) CHECK(!sim.ctx[k].seen);
    for (uint32_t k = 0u; k < 0x4000u; ++k) CHECK(!sim.ucfg[k].seen);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_LO_ES, (uint32_t)(gs2.pgm_va >> 8));
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_USER_DATA_GS_0, 0x55AA1234u);

    pm4_init(&cb, buf, 128u);
    CHECK(pm4_emit_gfx11_ps_state_diff(&cb, &ps, &ps) == 0);
    CHECK(cb.len_dw == 0u);

    gfx11_ps_state_t ps2 = ps;
    ps2.pgm_va += 0x1000ULL;
    ps2.user_data[0] = 0xCAFEBABEu;
    pm4_init(&cb, buf, 128u);
    CHECK(pm4_emit_gfx11_ps_state_diff(&cb, &ps2, &ps) == 0);
    CHECK(cb.len_dw == 6u + (2u + ps2.num_user_data));
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    for (uint32_t k = 0u; k < 0x2000u; ++k) CHECK(!sim.ctx[k].seen);
    for (uint32_t k = 0u; k < 0x4000u; ++k) CHECK(!sim.ucfg[k].seen);
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_PGM_LO_PS, (uint32_t)(ps2.pgm_va >> 8));
    CHECK_SH(sim, GFX11_REG_SPI_SHADER_USER_DATA_PS_0, 0xCAFEBABEu);

    /* Draw: VGT_PRIMITIVE_TYPE MUST use PKT3_SET_UCONFIG_REG_INDEX (0x7A, idx=1), NEVER 0x79 */
    pm4_init(&cb, buf, 16u);
    CHECK(pm4_emit_gfx11_draw_index_auto(&cb, GFX11_PRIM_TRILIST, 3u, 1u) == 0);
    CHECK(cb.len_dw == 8u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(!sim.ucfg[(GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 1u);
    CHECK(sim.ucfg_idx_regs[0] ==
          (((GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2) | (1u << 28)));
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_TRILIST);
    CHECK(sim.n_num_instances == 1u && sim.last_instances == 1u);
    CHECK(sim.n_draw_auto == 1u && sim.last_verts == 3u &&
          sim.last_draw_init == GFX11_DI_SRC_SEL_AUTO_INDEX);

    /* Mesh direct & indirect must also use SET_UCONFIG_REG_INDEX (idx=1) for VGT_PRIMITIVE_TYPE */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_dispatch_mesh_direct(&cb, 4u, 2u, 1u) == 0);
    CHECK(cb.len_dw == 8u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(!sim.ucfg[(GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 1u);
    CHECK(sim.ucfg_idx_regs[0] ==
          (((GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2) | (1u << 28)));
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_POINTLIST);
    CHECK(sim.n_dispatch_mesh_direct == 1u);

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_dispatch_mesh_indirect(&cb, 0x0000800100100004ULL, 0u) == 0);
    CHECK(cb.len_dw == 16u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(!sim.ucfg[(GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 1u);
    CHECK(sim.ucfg_idx_regs[0] ==
          (((GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2) | (1u << 28)));
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_POINTLIST);
    CHECK(sim.n_dispatch_mesh_indirect == 1u);

    /* Negative tests */
    gs.num_user_data = 17u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_ngg_state(&cb, &gs) == -EINVAL);
    ps.num_ps_inputs = 33u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_ps_state(&cb, &ps) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_index_auto(&cb, GFX11_PRIM_TRISTRIP, 0u, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_index_auto(&cb, GFX11_PRIM_TRISTRIP, 4u, 0u) == -EINVAL);
    pm4_init(&cb, buf, 7u);
    CHECK(pm4_emit_gfx11_draw_index_auto(&cb, GFX11_PRIM_TRISTRIP, 4u, 1u) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_image_and_sampler_srd(void)
{
    uint32_t img[8];
    gfx11_image2d_desc_t idesc = {
        .base_va      = 0x0000800300004000ULL,
        .width        = 1920u,
        .height       = 1080u,
        .pitch_pixels = 1920u, /* 1920 * 4 = 7680 (divisible by 256) */
        .format       = GFX11_FMT_BGRA8_UNORM,
    };
    CHECK(gfx11_make_image2d_srd(img, &idesc) == 0);
    CHECK(img[0] == 0x03000040u);
    CHECK((img[1] & 0xFFu) == 0x80u);
    CHECK(((img[1] >> 20) & 0x1FFu) == GFX11_IMG_FORMAT_8_8_8_8_UNORM);
    CHECK((((img[1] >> 30) & 0x3u) | ((img[2] & 0x3FFFu) << 2)) == 1919u);
    CHECK(((img[2] >> 14) & 0xFFFFu) == 1079u);
    CHECK(((img[2] >> 31) & 0x1u) == 0u); /* has_desc_resource_level=0 on Phoenix */
    /* BGRA swizzle ZYXW */
    CHECK((img[3] & 0x7u) == GFX11_SQ_SEL_Z);
    CHECK(((img[3] >> 3) & 0x7u) == GFX11_SQ_SEL_Y);
    CHECK(((img[3] >> 6) & 0x7u) == GFX11_SQ_SEL_X);
    CHECK(((img[3] >> 9) & 0x7u) == GFX11_SQ_SEL_W);
    CHECK(((img[3] >> 20) & 0x1Fu) == GFX11_SW_LINEAR);
    CHECK(((img[3] >> 25) & 0x7u) == GFX11_BC_SWIZZLE_ZYXW);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D);
    CHECK((img[4] & 0x3FFFu) == 1919u); /* pitch - 1 in pixels */
    CHECK(((img[5] >> 20) & 0x7u) == 4u); /* PERF_MOD(4) */
    CHECK(img[6] == 0u && img[7] == 0u);

    /* Also verify RGBA8_UNORM SRD uses identity XYZW swizzle */
    idesc.base_va = 0x0000800300004000ULL;
    idesc.width = 64u;
    idesc.height = 64u;
    idesc.pitch_pixels = 64u;
    idesc.format = GFX11_FMT_RGBA8_UNORM;
    CHECK(gfx11_make_image2d_srd(img, &idesc) == 0);
    CHECK(((img[1] >> 20) & 0x1FFu) == GFX11_IMG_FORMAT_8_8_8_8_UNORM);
    CHECK((img[3] & 0x7u) == GFX11_SQ_SEL_X);
    CHECK(((img[3] >> 3) & 0x7u) == GFX11_SQ_SEL_Y);
    CHECK(((img[3] >> 6) & 0x7u) == GFX11_SQ_SEL_Z);
    CHECK(((img[3] >> 9) & 0x7u) == GFX11_SQ_SEL_W);
    CHECK(((img[3] >> 25) & 0x7u) == GFX11_BC_SWIZZLE_XYZW);

    /* Max width/pitch = 16384 exercises PITCH_MSB bit 13 */
    idesc.width = 16384u;
    idesc.pitch_pixels = 16384u;
    idesc.format = GFX11_FMT_RGBA16_FLOAT;
    CHECK(gfx11_make_image2d_srd(img, &idesc) == 0);
    CHECK(((img[1] >> 20) & 0x1FFu) == GFX11_IMG_FORMAT_16_16_16_16_FLOAT);
    CHECK((img[3] & 0x7u) == GFX11_SQ_SEL_X);
    CHECK((img[4] & 0x1FFFu) == 0x1FFFu);
    CHECK(((img[4] >> 13) & 0x1u) == 1u);

    /* Invalid image SRD cases */
    CHECK(gfx11_make_image2d_srd(NULL, &idesc) == -EINVAL);
    idesc.base_va = 0x10040u;
    CHECK(gfx11_make_image2d_srd(img, &idesc) == -EINVAL);
    idesc.base_va = 0x10000u;
    idesc.width = 100u;
    idesc.pitch_pixels = 100u; /* 100*8=800 not 256B aligned */
    CHECK(gfx11_make_image2d_srd(img, &idesc) == -EINVAL);
    idesc.width = 64u;
    idesc.pitch_pixels = 64u;
    idesc.format = GFX11_FMT_RGBA8_UNORM;
    idesc.is_array = false;
    idesc.array_layers = 2u; /* non-array must reject array_layers > 1 */
    CHECK(gfx11_make_image2d_srd(img, &idesc) == -EINVAL);

    /* 2D Array SRD (SW_LINEAR requires natural 256B pitch and Word 4 = layers - 1) */
    gfx11_image2d_desc_t adesc = {
        .base_va      = 0x0000800300008000ULL,
        .width        = 64u,
        .height       = 64u,
        .pitch_pixels = 64u, /* 64*4=256 natural pitch */
        .format       = GFX11_FMT_RGBA8_UNORM,
        .array_layers = 4u,
        .is_array     = true,
    };
    CHECK(gfx11_make_image2d_srd(img, &adesc) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D_ARRAY);
    CHECK((img[4] & 0x1FFFu) == 3u);        /* layers - 1 */
    CHECK(((img[4] >> 13) & 0x1u) == 0u);   /* PITCH_MSB must be 0 */
    CHECK(((img[4] >> 16) & 0x3FFFu) == 0u);/* BASE_ARRAY = 0 */

    /* Invalid 2D Array cases */
    adesc.array_layers = 0u;
    CHECK(gfx11_make_image2d_srd(img, &adesc) == -EINVAL);
    adesc.array_layers = 2049u;
    CHECK(gfx11_make_image2d_srd(img, &adesc) == -EINVAL);
    adesc.array_layers = 4u;
    adesc.pitch_pixels = 128u; /* custom pitch forbidden on linear 2D_ARRAY */
    CHECK(gfx11_make_image2d_srd(img, &adesc) == -EINVAL);

    /* Sampler SRD */
    uint32_t samp[4];
    gfx11_sampler_desc_t sdesc = {
        .min_filter = GFX11_FILTER_LINEAR,
        .mag_filter = GFX11_FILTER_NEAREST,
        .wrap_u     = GFX11_WRAP_CLAMP_TO_EDGE,
        .wrap_v     = GFX11_WRAP_REPEAT,
    };
    CHECK(gfx11_make_sampler_srd(samp, &sdesc) == 0);
    CHECK((samp[0] & 0x7u) == GFX11_TEX_CLAMP_LAST_TEXEL);
    CHECK(((samp[0] >> 3) & 0x7u) == GFX11_TEX_WRAP);
    CHECK(((samp[0] >> 6) & 0x7u) == GFX11_TEX_CLAMP_LAST_TEXEL);
    CHECK((samp[0] & GFX11_SAMP_W0_FORCE_UNNORMALIZED) == 0u);
    CHECK((samp[0] & GFX11_SAMP_W0_TRUNC_COORD) != 0u);
    CHECK(samp[1] == 0u);
    CHECK(((samp[2] >> 20) & 0x3u) == GFX11_TEX_XY_FILTER_POINT);
    CHECK(((samp[2] >> 22) & 0x3u) == GFX11_TEX_XY_FILTER_BILINEAR);
    CHECK(((samp[2] >> 26) & 0x3u) == GFX11_TEX_MIP_FILTER_NONE);
    CHECK((samp[2] & GFX11_SAMP_W2_ANISO_OVERRIDE) != 0u);
    CHECK(samp[3] == 0u);

    /* Unnormalized coordinates, mirror/border wrap modes, and border color types */
    gfx11_sampler_desc_t sdesc_u = {
        .min_filter          = GFX11_FILTER_LINEAR,
        .mag_filter          = GFX11_FILTER_LINEAR,
        .wrap_u              = GFX11_WRAP_MIRROR_REPEAT,
        .wrap_v              = GFX11_WRAP_CLAMP_TO_BORDER,
        .unnormalized_coords = true,
        .border_color        = GFX11_BORDER_OPAQUE_BLACK,
    };
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_u) == 0);
    CHECK((samp[0] & 0x7u) == GFX11_TEX_MIRROR);
    CHECK(((samp[0] >> 3) & 0x7u) == GFX11_TEX_CLAMP_BORDER);
    CHECK((samp[0] & GFX11_SAMP_W0_FORCE_UNNORMALIZED) != 0u);
    CHECK((samp[0] & GFX11_SAMP_W0_TRUNC_COORD) != 0u);
    CHECK(samp[3] == (1u << 30));

    sdesc_u.wrap_u = GFX11_WRAP_MIRROR_CLAMP_TO_EDGE;
    sdesc_u.border_color = GFX11_BORDER_OPAQUE_WHITE;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_u) == 0);
    CHECK((samp[0] & 0x7u) == GFX11_TEX_MIRROR_ONCE_LAST_TEXEL);
    CHECK(samp[3] == (2u << 30));

    CHECK(gfx11_make_sampler_srd(NULL, &sdesc) == -EINVAL);
    sdesc.min_filter = (gfx11_sampler_filter_t)99;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc) == -EINVAL);
    sdesc.min_filter = GFX11_FILTER_LINEAR;
    sdesc.wrap_u = (gfx11_sampler_wrap_t)99;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc) == -EINVAL);
    sdesc.wrap_u = GFX11_WRAP_CLAMP_TO_EDGE;
    sdesc.border_color = (gfx11_sampler_border_t)99;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc) == -EINVAL);

    /* Zero-initialized sampler descriptor keeps exact legacy 4-word output */
    gfx11_sampler_desc_t sdesc_zero;
    memset(&sdesc_zero, 0, sizeof(sdesc_zero));
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_zero) == 0);
    CHECK(samp[0] == (GFX11_SAMP_W0_CLAMP_X(GFX11_TEX_CLAMP_LAST_TEXEL) |
                      GFX11_SAMP_W0_CLAMP_Y(GFX11_TEX_CLAMP_LAST_TEXEL) |
                      GFX11_SAMP_W0_CLAMP_Z(GFX11_TEX_CLAMP_LAST_TEXEL) |
                      GFX11_SAMP_W0_TRUNC_COORD |
                      GFX11_SAMP_W0_DISABLE_CUBE_WRAP));
    CHECK(samp[1] == 0u);
    CHECK(samp[2] == GFX11_SAMP_W2_ANISO_OVERRIDE);
    CHECK(samp[3] == 0u);

    /* Mip filter, default max_lod, wrap_w, cube wrap */
    gfx11_sampler_desc_t sdesc_mip = {
        .min_filter       = GFX11_FILTER_LINEAR,
        .mag_filter       = GFX11_FILTER_LINEAR,
        .wrap_u           = GFX11_WRAP_REPEAT,
        .wrap_v           = GFX11_WRAP_REPEAT,
        .wrap_w           = GFX11_WRAP_CLAMP_TO_BORDER,
        .has_wrap_w       = true,
        .mip_filter       = GFX11_TEX_MIP_FILTER_LINEAR,
        .enable_cube_wrap = true,
    };
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == 0);
    CHECK(((samp[0] >> 6) & 0x7u) == GFX11_TEX_CLAMP_BORDER);
    CHECK((samp[0] & GFX11_SAMP_W0_DISABLE_CUBE_WRAP) == 0u);
    CHECK((samp[1] & 0xFFFu) == 0u);
    CHECK(((samp[1] >> 12) & 0xFFFu) == 0xF00u); /* 15.0f default when mip_filter != 0 */
    CHECK(((samp[2] >> 26) & 0x3u) == GFX11_TEX_MIP_FILTER_LINEAR);

    sdesc_mip.mip_filter = GFX11_TEX_MIP_FILTER_POINT;
    sdesc_mip.has_wrap_w = false;
    sdesc_mip.enable_cube_wrap = false;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == 0);
    CHECK(((samp[0] >> 6) & 0x7u) == GFX11_TEX_CLAMP_LAST_TEXEL);
    CHECK((samp[0] & GFX11_SAMP_W0_DISABLE_CUBE_WRAP) != 0u);
    CHECK(((samp[1] >> 12) & 0xFFFu) == 0xF00u);
    CHECK(((samp[2] >> 26) & 0x3u) == GFX11_TEX_MIP_FILTER_POINT);

    /* Explicit LOD clamp including fractional, negative, FLT_MAX, INFINITY, NaN */
    sdesc_mip.has_lod_clamp = true;
    sdesc_mip.min_lod = 1.5f;
    sdesc_mip.max_lod = 4.25f;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == 0);
    CHECK((samp[1] & 0xFFFu) == 0x180u);
    CHECK(((samp[1] >> 12) & 0xFFFu) == 0x440u);

    sdesc_mip.min_lod = -5.0f;
    sdesc_mip.max_lod = FLT_MAX;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == 0);
    CHECK((samp[1] & 0xFFFu) == 0u);
    CHECK(((samp[1] >> 12) & 0xFFFu) == 0xF00u);

    sdesc_mip.min_lod = (float)NAN;
    sdesc_mip.max_lod = (float)INFINITY;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == 0);
    CHECK((samp[1] & 0xFFFu) == 0u);
    CHECK(((samp[1] >> 12) & 0xFFFu) == 0xF00u);

    sdesc_mip.max_lod = (float)NAN;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == 0);
    CHECK(((samp[1] >> 12) & 0xFFFu) == 0u);

    /* Reject invalid mip_filter and wrap_w */
    sdesc_mip.mip_filter = 3u;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == -EINVAL);
    sdesc_mip.mip_filter = GFX11_TEX_MIP_FILTER_NONE;
    sdesc_mip.has_wrap_w = true;
    sdesc_mip.wrap_w = (gfx11_sampler_wrap_t)99;
    CHECK(gfx11_make_sampler_srd(samp, &sdesc_mip) == -EINVAL);

    /* Expanded image formats: 1ch (X,0,0,1), 2ch (X,Y,0,1), 4ch RGBA (X,Y,Z,W) */
    const struct {
        gfx11_color_format_t fmt;
        uint32_t             img_fmt;
        uint32_t             bpe;
        uint32_t             sel_x, sel_y, sel_z, sel_w;
    } cases[] = {
        { GFX11_FMT_R8_UNORM,     GFX11_IMG_FORMAT_8_UNORM,            1u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_RG8_UNORM,    GFX11_IMG_FORMAT_8_8_UNORM,          2u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_R16_UNORM,    GFX11_IMG_FORMAT_16_UNORM,           2u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_RG16_UNORM,   GFX11_IMG_FORMAT_16_16_UNORM,        4u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_R16_FLOAT,    GFX11_IMG_FORMAT_16_FLOAT,           2u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_RG16_FLOAT,   GFX11_IMG_FORMAT_16_16_FLOAT,        4u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_R32_FLOAT,    GFX11_IMG_FORMAT_32_FLOAT,           4u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_R32_UINT,     GFX11_IMG_FORMAT_32_UINT,            4u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_RG32_FLOAT,   GFX11_IMG_FORMAT_32_32_FLOAT,        8u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1 },
        { GFX11_FMT_RGBA16_UNORM,  GFX11_IMG_FORMAT_16_16_16_16_UNORM,  8u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W },
        { GFX11_FMT_RGBA32_FLOAT,  GFX11_IMG_FORMAT_32_32_32_32_FLOAT, 16u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W },
        { GFX11_FMT_RGB10A2_UNORM, GFX11_IMG_FORMAT_2_10_10_10_UNORM,   4u,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W },
        { GFX11_FMT_BGR10A2_UNORM, GFX11_IMG_FORMAT_2_10_10_10_UNORM,   4u,  GFX11_SQ_SEL_Z, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_X, GFX11_SQ_SEL_W },
        { GFX11_FMT_A8_UNORM,      GFX11_IMG_FORMAT_8_UNORM,            1u,  GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_X },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t pitch = 256u / cases[i].bpe;
        gfx11_image2d_desc_t d = {
            .base_va      = 0x0000800300004000ULL,
            .width        = 16u,
            .height       = 16u,
            .pitch_pixels = pitch,
            .format       = cases[i].fmt,
        };
        CHECK(gfx11_make_image2d_srd(img, &d) == 0);
        CHECK(((img[1] >> 20) & 0x1FFu) == cases[i].img_fmt);
        CHECK(((img[3] >> 0) & 0x7u) == cases[i].sel_x);
        CHECK(((img[3] >> 3) & 0x7u) == cases[i].sel_y);
        CHECK(((img[3] >> 6) & 0x7u) == cases[i].sel_z);
        CHECK(((img[3] >> 9) & 0x7u) == cases[i].sel_w);
        CHECK(((img[3] >> 25) & 0x7u) ==
              (cases[i].fmt == GFX11_FMT_BGR10A2_UNORM ? GFX11_BC_SWIZZLE_ZYXW
                                                       : GFX11_BC_SWIZZLE_XYZW));
        CHECK((img[4] & 0x3FFFu) == (pitch - 1u));
    }

    /* R32_UINT color target sets NUMBER_UINT=4 and BLEND_BYPASS */
    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;
    gfx11_color_target_t ct_u32 = {
        .base_va      = 0x0000800300005000ULL,
        .width        = 64u,
        .height       = 64u,
        .pitch_pixels = 64u,
        .format       = GFX11_FMT_R32_UINT,
    };
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_u32) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_32) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_UINT) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_STD) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_BYPASS);

    /* A8_UNORM renders natively via CB COLOR_8 + SWAP_ALT_REV (___X). */
    gfx11_color_target_t ct_a8 = {
        .base_va      = 0x0000800300005000ULL,
        .width        = 64u,
        .height       = 64u,
        .pitch_pixels = 256u,
        .format       = GFX11_FMT_A8_UNORM,
    };
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_a8) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_8) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_UNORM) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_ALT_REV) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_CLAMP);

    /* RGB9E5_FLOAT is sampleable-only and must be rejected as a color target. */
    gfx11_color_target_t ct_rgb9e5 = {
        .base_va      = 0x0000800300005000ULL,
        .width        = 64u,
        .height       = 64u,
        .pitch_pixels = 64u,
        .format       = GFX11_FMT_RGB9E5_FLOAT,
    };
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_rgb9e5) == -EINVAL);

    /* RGB10A2_UNORM and BGR10A2_UNORM emit CB_FMT_2_10_10_10 with STD / ALT swap. */
    gfx11_color_target_t ct_rgb10 = {
        .base_va      = 0x0000800300005000ULL,
        .width        = 64u,
        .height       = 64u,
        .pitch_pixels = 64u,
        .format       = GFX11_FMT_RGB10A2_UNORM,
    };
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_rgb10) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_2_10_10_10) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_UNORM) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_STD) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_CLAMP);

    gfx11_color_target_t ct_bgr10 = ct_rgb10;
    ct_bgr10.format = GFX11_FMT_BGR10A2_UNORM;
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bgr10) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_2_10_10_10) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_UNORM) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_ALT) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_CLAMP);

    /* Gate #7A P1-5: SINT render targets must set BLEND_BYPASS (not BLEND_CLAMP). */
    gfx11_color_target_t ct_sint = ct_bgr10;
    ct_sint.format = GFX11_FMT_RGBA8_SINT;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_sint) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_INFO,
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_8_8_8_8) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_SINT) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_STD) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_BYPASS);
}

static void test_blend_state(void)
{
    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    CHECK(GFX11_BLEND_CONSTANT_COLOR == 11u);
    CHECK(GFX11_BLEND_INV_CONSTANT_ALPHA == 18u);
    CHECK(GFX11_COMB_REVSUB == 4u);

    gfx11_blend_state_t bs = {
        .enable           = true,
        .write_mask       = 0xDu,
        .src_rgb          = GFX11_BLEND_CONSTANT_COLOR,
        .dst_rgb          = GFX11_BLEND_INV_CONSTANT_ALPHA,
        .op_rgb           = GFX11_COMB_REVSUB,
        .src_a            = GFX11_BLEND_SRC_ALPHA,
        .dst_a            = GFX11_BLEND_INV_SRC_ALPHA,
        .op_a             = GFX11_COMB_ADD,
        .const_color      = { 0.25f, 0.5f, 0.75f, 1.0f },
        .emit_const_color = true,
    };
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_blend_state(&cb, &bs) == 0);
    CHECK(cb.len_dw == 15u);

    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_TARGET_MASK, 0xDu);
    CHECK_CTX(sim, GFX11_REG_CB_BLEND0_CONTROL,
              (11u << 0) | (4u << 5) | (18u << 8) |
              (4u << 16) | (0u << 21) | (5u << 24) |
              (1u << 29) | (1u << 30) | (1u << 31));
    CHECK_CTX(sim, GFX11_REG_SX_MRT0_BLEND_OPT, GFX11_SX_MRT_BLEND_OPT_NONE);
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_RED, fui(0.25f));
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_GREEN, fui(0.5f));
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_BLUE, fui(0.75f));
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_ALPHA, fui(1.0f));

    /* Disabled blend emits 0 and OPT_COMB_BLEND_DISABLED */
    bs.enable = false;
    bs.emit_const_color = false;
    bs.write_mask = 0xFFu;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_blend_state(&cb, &bs) == 0);
    CHECK(cb.len_dw == 9u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_TARGET_MASK, 0xFu);
    CHECK_CTX(sim, GFX11_REG_CB_BLEND0_CONTROL, 0u);
    CHECK_CTX(sim, GFX11_REG_SX_MRT0_BLEND_OPT, 0x06000600u);

    /* Negative tests & ENOBUFS rollback */
    bs.enable = true;
    bs.src_rgb = 19u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_blend_state(&cb, &bs) == -EINVAL);
    bs.src_rgb = GFX11_BLEND_ONE;
    bs.op_a = 5u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_blend_state(&cb, &bs) == -EINVAL);
    bs.op_a = GFX11_COMB_ADD;
    bs.emit_const_color = true;
    pm4_init(&cb, buf, 14u);
    CHECK(pm4_emit_gfx11_blend_state(&cb, &bs) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_draw_indexed(void)
{
    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0x0000800123450004ULL, 120u, 36u, 3u) == 0);
    CHECK(cb.len_dw == 17u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX, 0xFFFFFFFFu);
    CHECK(!sim.ucfg[(GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 2u);
    CHECK(sim.ucfg_idx_regs[0] == (((0x30908u - 0x30000u) >> 2) | (1u << 28)));
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_TRILIST);
    CHECK(sim.ucfg_idx_regs[1] == (((0x3090Cu - 0x30000u) >> 2) | (2u << 28)));
    CHECK(sim.ucfg_idx_vals[1] == GFX11_VGT_INDEX_32);
    CHECK(sim.n_num_instances == 1u && sim.last_instances == 3u);
    CHECK(sim.n_draw_indexed == 1u);
    CHECK(sim.last_idx_max == 120u);
    CHECK(sim.last_idx_lo == 0x23450004u);
    CHECK(sim.last_idx_hi == 0xFFFF8001u); /* canonical 48-bit sign-ext of bit 47 */
    CHECK(sim.last_idx_count == 36u);
    CHECK(sim.last_idx_sel == GFX11_DI_SRC_SEL_DMA);

    /* U16 allows 2-byte alignment */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRISTRIP, false,
                                      0x0000800000001002ULL, 6u, 6u, 1u) == 0);
    CHECK(cb.len_dw == 17u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX, 0xFFFFu);
    CHECK(sim.n_ucfg_idx == 2u);
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_TRISTRIP);
    CHECK(sim.last_ucfg_idx_val == GFX11_VGT_INDEX_16);
    CHECK(buf[3] == GFX11_PKT3(0x7Au, 1u, 0u));
    CHECK(buf[6] == GFX11_PKT3(0x7Au, 1u, 0u));
    CHECK(buf[11] == GFX11_PKT3(0x27u, 4u, 0u));

    /* Negative tests: alignment, max < count, zero count, zero VA, ENOBUFS */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, false,
                                      0x1001ULL, 6u, 6u, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0x1002ULL, 6u, 6u, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0x1000ULL, 5u, 6u, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0u, 6u, 6u, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0x1000ULL, 6u, 0u, 1u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0x1000ULL, 6u, 6u, 0u) == -EINVAL);
    pm4_init(&cb, buf, 13u);
    CHECK(pm4_emit_gfx11_draw_indexed(&cb, GFX11_PRIM_TRILIST, true,
                                      0x1000ULL, 6u, 6u, 1u) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* M13D: Deduplicated draw_indexed_ex steady-state (6 dw, 0 context rolls, 0 uconfig, 0 NUM_INSTANCES) */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_draw_indexed_ex(&cb, GFX11_PRIM_TRILIST, true,
                                         0x0000800123450004ULL, 120u, 36u, 1u,
                                         false, false, false, false) == 0);
    CHECK(cb.len_dw == 6u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(!sim.ctx[(GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX - GFX11_CONTEXT_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 0u);
    CHECK(sim.n_num_instances == 0u);
    CHECK(sim.n_draw_indexed == 1u);
    CHECK(sim.last_idx_max == 120u);
    CHECK(sim.last_idx_count == 36u);
    CHECK(sim.last_idx_lo == 0x23450004u);
    CHECK(sim.last_idx_hi == 0xFFFF8001u);

    /* M13D: Partial draw_indexed_ex (prim_type + num_instances only = 3+2+6 = 11 dw) */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed_ex(&cb, GFX11_PRIM_TRISTRIP, false,
                                         0x1002ULL, 12u, 12u, 4u,
                                         false, true, false, true) == 0);
    CHECK(cb.len_dw == 11u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(!sim.ctx[(GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX - GFX11_CONTEXT_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 1u && sim.ucfg_idx_vals[0] == GFX11_PRIM_TRISTRIP);
    CHECK(sim.n_num_instances == 1u && sim.last_instances == 4u);
    CHECK(sim.n_draw_indexed == 1u);

    /* M13D: Deduplicated draw_index_auto_ex steady-state (3 dw vs 8 dw) */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_index_auto_ex(&cb, GFX11_PRIM_TRILIST, 9u, 1u,
                                            false, false) == 0);
    CHECK(cb.len_dw == 3u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_ucfg_idx == 0u);
    CHECK(sim.n_num_instances == 0u);
    CHECK(sim.n_draw_auto == 1u && sim.last_verts == 9u);

    /* M13D: Tight capacity check for steady-state draw_indexed_ex (6 dw fits, 5 dw fails) */
    pm4_init(&cb, buf, 5u);
    CHECK(pm4_emit_gfx11_draw_indexed_ex(&cb, GFX11_PRIM_TRILIST, true,
                                         0x1000ULL, 6u, 6u, 1u,
                                         false, false, false, false) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
    pm4_init(&cb, buf, 6u);
    CHECK(pm4_emit_gfx11_draw_indexed_ex(&cb, GFX11_PRIM_TRILIST, true,
                                         0x1000ULL, 6u, 6u, 1u,
                                         false, false, false, false) == 0);
    CHECK(cb.len_dw == 6u);
}

static void test_depth_target_and_state(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    gfx11_depth_target_t dt = {
        .z_va           = 0x0000810022334400ULL,
        .s_va           = 0x0000820055667700ULL,
        .width          = 1280u,
        .height         = 720u,
        .z_format       = GFX11_DB_Z_32_FLOAT,
        .z_swizzle_mode = 9u,
        .s_format       = GFX11_DB_STENCIL_8,
        .s_swizzle_mode = 9u,
        .z_read_only    = false,
        .s_read_only    = true,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt) == 0);
    CHECK(cb.len_dw == 30u);

    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_DB_RENDER_CONTROL,
              GFX11_DB_RC_STENCIL_COMPRESS_DISABLE | GFX11_DB_RC_DEPTH_COMPRESS_DISABLE);
    CHECK_CTX(sim, GFX11_REG_DB_DEPTH_VIEW, GFX11_DB_VIEW_STENCIL_READ_ONLY);
    CHECK_CTX(sim, GFX11_REG_DB_HTILE_DATA_BASE, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_HTILE_DATA_BASE_HI, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_HTILE_SURFACE, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_DEPTH_SIZE_XY, 1279u | (719u << 16));
    CHECK_CTX(sim, GFX11_REG_DB_Z_INFO,
              GFX11_DB_Z_INFO_FORMAT(GFX11_DB_Z_32_FLOAT) |
              GFX11_DB_Z_INFO_SW_MODE(9u) |
              GFX11_DB_Z_INFO_ITERATE_256(1u));
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_INFO,
              GFX11_DB_S_INFO_FORMAT(GFX11_DB_STENCIL_8) |
              GFX11_DB_S_INFO_SW_MODE(9u) |
              GFX11_DB_S_INFO_ITERATE_256(1u));
    CHECK_CTX(sim, GFX11_REG_DB_Z_READ_BASE, 0x00223344u);
    CHECK_CTX(sim, GFX11_REG_DB_Z_WRITE_BASE, 0x00223344u);
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_READ_BASE, 0x00556677u);
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_WRITE_BASE, 0x00556677u);
    CHECK_CTX(sim, GFX11_REG_DB_Z_READ_BASE_HI, 0x81u);
    CHECK_CTX(sim, GFX11_REG_DB_Z_WRITE_BASE_HI, 0x81u);
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_READ_BASE_HI, 0x82u);
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_WRITE_BASE_HI, 0x82u);

    /* Unbind clears DB_Z_INFO and DB_STENCIL_INFO */
    gfx11_depth_target_t dt_none;
    memset(&dt_none, 0, sizeof(dt_none));
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt_none) == 0);
    CHECK(cb.len_dw == 7u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_DB_RENDER_CONTROL,
              GFX11_DB_RC_STENCIL_COMPRESS_DISABLE | GFX11_DB_RC_DEPTH_COMPRESS_DISABLE);
    CHECK_CTX(sim, GFX11_REG_DB_Z_INFO, 0u);
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_INFO, 0u);

    /* Depth target negative tests & ENOBUFS */
    dt.z_va = 0x10080u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt) == -EINVAL);
    dt.z_va = 0x10000u;
    pm4_init(&cb, buf, 29u);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* GFX11 HTILE depth target (1x, 4x, 8x MSAA + decompress + error/ENOBUFS) */
    {
        const uint32_t sample_counts[3] = { 1u, 4u, 8u };
        const uint32_t exp_tiles[3] = { 0u, 15u, 7u };
        const uint32_t exp_ovr2[3] = { (1u << 27), (1u << 27) | (1u << 8), (1u << 27) | (1u << 8) };
        for (int si = 0; si < 3; ++si) {
            gfx11_depth_target_t hdt = {
                .z_va            = 0x0000810022334400ULL,
                .s_va            = 0x0000820055667700ULL,
                .htile_va        = 0x000083008899AA00ULL,
                .width           = 1920u,
                .height          = 1080u,
                .z_format        = GFX11_DB_Z_32_FLOAT,
                .z_swizzle_mode  = 27u,
                .s_format        = GFX11_DB_STENCIL_8,
                .s_swizzle_mode  = 27u,
                .num_samples     = sample_counts[si],
                .htile_enabled   = true,
                .htile_decompress = false,
                .clear_depth     = 1.0f,
                .clear_stencil   = 0x3Cu,
            };
            pm4_init(&cb, buf, 64u);
            CHECK(pm4_emit_gfx11_depth_target(&cb, &hdt) == 0);
            CHECK(cb.len_dw == 37u);
            sim_reset(&sim);
            CHECK(sim_parse(&sim, buf, cb.len_dw));
            CHECK_CTX(sim, GFX11_REG_DB_RENDER_CONTROL,
                      GFX11_DB_RC_STENCIL_COMPRESS_DISABLE |
                      GFX11_DB_RC_MAX_ALLOWED_TILES_IN_WAVE(exp_tiles[si]));
            CHECK_CTX(sim, GFX11_REG_DB_RENDER_OVERRIDE2, exp_ovr2[si]);
            CHECK_CTX(sim, GFX11_REG_DB_HTILE_DATA_BASE, 0x008899AAu);
            CHECK_CTX(sim, GFX11_REG_DB_HTILE_DATA_BASE_HI, 0x83u);
            CHECK_CTX(sim, GFX11_REG_DB_HTILE_SURFACE, GFX11_DB_HTILE_SURFACE_DEFAULT);
            CHECK_CTX(sim, GFX11_REG_DB_STENCIL_CLEAR, 0x3Cu);
            CHECK_CTX(sim, GFX11_REG_DB_DEPTH_CLEAR, fui(1.0f));
            CHECK_CTX(sim, GFX11_REG_DB_Z_INFO,
                      GFX11_DB_Z_INFO_FORMAT(GFX11_DB_Z_32_FLOAT) |
                      GFX11_DB_Z_INFO_NUM_SAMPLES((sample_counts[si] == 1u) ? 0u : (sample_counts[si] == 4u ? 2u : 3u)) |
                      GFX11_DB_Z_INFO_SW_MODE(27u) |
                      GFX11_DB_Z_INFO_ITERATE_256(1u) |
                      GFX11_DB_Z_INFO_TILE_SURFACE_ENABLE |
                      GFX11_DB_Z_INFO_ZRANGE_PRECISION |
                      GFX11_DB_Z_INFO_ALLOW_EXPCLEAR |
                      GFX11_DB_Z_INFO_DECOMPRESS_ON_N_ZPLANES(15u));
            CHECK_CTX(sim, GFX11_REG_DB_STENCIL_INFO,
                      GFX11_DB_S_INFO_FORMAT(GFX11_DB_STENCIL_8) |
                      GFX11_DB_S_INFO_SW_MODE(27u) |
                      GFX11_DB_S_INFO_ITERATE_256(1u) |
                      GFX11_DB_S_INFO_TILE_STENCIL_DISABLE);
        }

        /* HTILE decompress sets DEPTH_COMPRESS_DISABLE while keeping TILE_SURFACE_ENABLE */
        gfx11_depth_target_t hdec = {
            .z_va             = 0x0000810022334400ULL,
            .htile_va         = 0x000083008899AA00ULL,
            .width            = 1280u,
            .height           = 720u,
            .z_format         = GFX11_DB_Z_32_FLOAT,
            .z_swizzle_mode   = 27u,
            .num_samples      = 1u,
            .htile_enabled    = true,
            .htile_decompress = true,
            .clear_depth      = 0.5f,
        };
        pm4_init(&cb, buf, 64u);
        CHECK(pm4_emit_gfx11_depth_target(&cb, &hdec) == 0);
        CHECK(cb.len_dw == 37u);
        sim_reset(&sim);
        CHECK(sim_parse(&sim, buf, cb.len_dw));
        CHECK_CTX(sim, GFX11_REG_DB_RENDER_CONTROL,
                  GFX11_DB_RC_STENCIL_COMPRESS_DISABLE | GFX11_DB_RC_DEPTH_COMPRESS_DISABLE);
        CHECK_CTX(sim, GFX11_REG_DB_DEPTH_CLEAR, fui(0.5f));
        CHECK_CTX(sim, GFX11_REG_DB_HTILE_SURFACE, GFX11_DB_HTILE_SURFACE_DEFAULT);

        /* Negative & ENOBUFS tests for HTILE */
        pm4_init(&cb, buf, 36u);
        CHECK(pm4_emit_gfx11_depth_target(&cb, &hdec) == -ENOBUFS);
        CHECK(cb.len_dw == 0u);
        hdec.htile_va = 0x10080ULL;
        pm4_init(&cb, buf, 64u);
        CHECK(pm4_emit_gfx11_depth_target(&cb, &hdec) == -EINVAL);
        hdec.htile_va = 0x000083008899AA00ULL;
        hdec.z_format = GFX11_DB_Z_INVALID;
        hdec.s_format = GFX11_DB_STENCIL_8;
        hdec.s_va = 0x0000820055667700ULL;
        pm4_init(&cb, buf, 64u);
        CHECK(pm4_emit_gfx11_depth_target(&cb, &hdec) == -EINVAL);
    }

    /* Depth/stencil test state */
    gfx11_depth_stencil_state_t ds = {
        .z_test_enable   = true,
        .z_write_enable  = true,
        .z_func          = 1u, /* LESS */
        .stencil_enable  = true,
        .backface_enable = true,
        .s_func_f        = 2u, /* EQUAL */
        .s_fail_f        = 0u,
        .s_zpass_f       = 3u,
        .s_zfail_f       = 5u,
        .s_func_b        = 7u, /* ALWAYS */
        .s_fail_b        = 1u,
        .s_zpass_b       = 4u,
        .s_zfail_b       = 6u,
        .s_read_mask     = 0xF0u,
        .s_write_mask    = 0x0Fu,
        .s_ref_f         = 0x5Au,
        .s_ref_b         = 0xA5u,
    };
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_depth_stencil_state(&cb, &ds) == 0);
    CHECK(cb.len_dw == 10u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_DB_DEPTH_CONTROL,
              GFX11_DB_CTRL_STENCIL_ENABLE |
              GFX11_DB_CTRL_Z_ENABLE |
              GFX11_DB_CTRL_Z_WRITE_ENABLE |
              GFX11_DB_CTRL_ZFUNC(1u) |
              GFX11_DB_CTRL_BACKFACE_ENABLE |
              GFX11_DB_CTRL_STENCILFUNC(2u) |
              GFX11_DB_CTRL_STENCILFUNC_BF(7u));
    CHECK_CTX(sim, GFX11_REG_DB_STENCIL_CONTROL,
              GFX11_DB_STENCIL_FAIL(0u) |
              GFX11_DB_STENCIL_ZPASS(3u) |
              GFX11_DB_STENCIL_ZFAIL(5u) |
              GFX11_DB_STENCIL_FAIL_BF(1u) |
              GFX11_DB_STENCIL_ZPASS_BF(4u) |
              GFX11_DB_STENCIL_ZFAIL_BF(6u));
    CHECK_CTX(sim, GFX11_REG_DB_STENCILREFMASK,
              0x5Au | (0xF0u << 8) | (0x0Fu << 16) | (0x01u << 24));
    CHECK_CTX(sim, GFX11_REG_DB_STENCILREFMASK_BF,
              0xA5u | (0xF0u << 8) | (0x0Fu << 16) | (0x01u << 24));

    ds.z_func = 8u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_depth_stencil_state(&cb, &ds) == -EINVAL);
    ds.z_func = 1u;
    pm4_init(&cb, buf, 9u);
    CHECK(pm4_emit_gfx11_depth_stencil_state(&cb, &ds) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_tiled_color_and_image_srd(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    /* Linear target must reject non-zero tile_swizzle */
    gfx11_color_target_t ct_lin_bad = {
        .base_va      = 0x0000800123450000ULL,
        .width        = 64u,
        .height       = 64u,
        .pitch_pixels = 64u,
        .format       = GFX11_FMT_RGBA8_UNORM,
        .swizzle_mode = GFX11_SW_LINEAR,
        .tile_swizzle = 0x04u,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_lin_bad) == -EINVAL);

    /* Tiled CB color target: SW_64KB_R_X (27), non-256B width=100, pitch_pixels=0,
     * tile_swizzle=0x04 (pipeBankXor=1 << 2), epitch=511 (ignored on GFX11). */
    gfx11_color_target_t ct_r = {
        .base_va      = 0x0000800123450000ULL,
        .width        = 100u,
        .height       = 64u,
        .pitch_pixels = 0u,
        .format       = GFX11_FMT_BGRA8_UNORM,
        .swizzle_mode = 27u, /* ADDR_SW_64KB_R_X */
        .epitch       = 511u,
        .tile_swizzle = 0x04u,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_r) == 0);
    CHECK(cb.len_dw == 24u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE, 0x01234500u | 0x04u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE_EXT, 0x80u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB, GFX11_CB_ATTRIB_NUM_FRAGMENTS(0u));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB2,
              GFX11_CB_ATTRIB2_MIP0_HEIGHT(63u) |
              GFX11_CB_ATTRIB2_MIP0_WIDTH(99u));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB3,
              GFX11_CB_ATTRIB3_COLOR_SW_MODE(27u) |
              GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D));
    CHECK_CTX_NOT_SEEN(sim, 0x287A0u); /* GFX9-only CB_MRT0_EPITCH */

    /* Tiled CB color target: SW_64KB_S_X (25), tile_swizzle=0, pitch_pixels=128 (ignored in ATTRIB2) */
    gfx11_color_target_t ct_s = ct_r;
    ct_s.swizzle_mode = 25u; /* ADDR_SW_64KB_S_X */
    ct_s.tile_swizzle = 0u;
    ct_s.pitch_pixels = 128u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_s) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_BASE, 0x01234500u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB2,
              GFX11_CB_ATTRIB2_MIP0_HEIGHT(63u) |
              GFX11_CB_ATTRIB2_MIP0_WIDTH(99u));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB3,
              GFX11_CB_ATTRIB3_COLOR_SW_MODE(25u) |
              GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D));

    /* Negative tiled CB checks */
    gfx11_color_target_t ct_bad = ct_r;
    ct_bad.swizzle_mode = 32u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);
    ct_bad = ct_r;
    ct_bad.tile_swizzle = 0x01u; /* missing << 2 shift */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);
    ct_bad = ct_r;
    ct_bad.tile_swizzle = 0x10000u; /* exceeds uint16_t */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);
    ct_bad = ct_r;
    ct_bad.base_va = 0x0000800123450400ULL; /* collides with tile_swizzle 0x04 */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    /* Tiled Image 2D SRD: SW_64KB_R_X (27), tile_swizzle=0x08, pitch_pixels=0 */
    uint32_t img[8];
    gfx11_image2d_desc_t id_r = {
        .base_va      = 0x0000800300010000ULL,
        .width        = 100u,
        .height       = 77u,
        .pitch_pixels = 0u,
        .format       = GFX11_FMT_RGBA8_UNORM,
        .swizzle_mode = 27u,
        .epitch       = 255u,
        .tile_swizzle = 0x08u,
    };
    CHECK(gfx11_make_image2d_srd(img, &id_r) == 0);
    CHECK(img[0] == (0x03000100u | 0x08u));
    CHECK((img[1] & 0xFFu) == 0x80u);
    CHECK((((img[1] >> 30) & 0x3u) | ((img[2] & 0x3FFFu) << 2)) == 99u);
    CHECK(((img[2] >> 14) & 0xFFFFu) == 76u);
    CHECK(((img[3] >> 20) & 0x1Fu) == 27u);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D);
    CHECK(img[4] == 0u); /* No custom pitch for tiled 2D */
    CHECK(img[6] == 0u && img[7] == 0u);

    /* Tiled Image 2D Array SRD: SW_64KB_S_X (25), 4 layers, non-256B width=100 */
    gfx11_image2d_desc_t id_arr = {
        .base_va      = 0x0000800300020000ULL,
        .width        = 100u,
        .height       = 64u,
        .pitch_pixels = 128u, /* non-natural linear pitch allowed when tiled */
        .format       = GFX11_FMT_RGBA16_FLOAT,
        .array_layers = 4u,
        .is_array     = true,
        .swizzle_mode = 25u,
        .tile_swizzle = 0x0Cu,
    };
    CHECK(gfx11_make_image2d_srd(img, &id_arr) == 0);
    CHECK(img[0] == (0x03000200u | 0x0Cu));
    CHECK(((img[3] >> 20) & 0x1Fu) == 25u);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D_ARRAY);
    CHECK((img[4] & 0x1FFFu) == 3u);
    CHECK(((img[4] >> 13) & 0x1u) == 0u);
    CHECK(((img[4] >> 16) & 0x3FFFu) == 0u);

    /* Negative tiled image checks */
    gfx11_image2d_desc_t id_bad = id_r;
    id_bad.swizzle_mode = GFX11_SW_LINEAR;
    id_bad.pitch_pixels = 128u;
    id_bad.tile_swizzle = 0x04u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
    id_bad = id_r;
    id_bad.swizzle_mode = 32u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
    id_bad = id_r;
    id_bad.tile_swizzle = 0x10000u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
    id_bad = id_r;
    id_bad.base_va = 0x0000800300010100ULL;
    id_bad.tile_swizzle = 0x01u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
    id_bad = id_r;
    id_bad.base_va = 0x0000800300010080ULL;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
    id_bad = id_arr;
    id_bad.array_layers = 0u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
    id_bad = id_arr;
    id_bad.array_layers = 2049u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
}

static void test_dcc_cb_and_srd(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    gfx11_color_target_t ct = {
        .base_va              = 0x0000800123450000ULL,
        .width                = 1280u,
        .height               = 720u,
        .pitch_pixels         = 0u,
        .format               = GFX11_FMT_BGRA8_UNORM,
        .swizzle_mode         = 27u,
        .tile_swizzle         = 0x04u,
        .dcc_enabled          = true,
        .dcc_meta_va          = 0x0000800123460000ULL,
        .dcc_meta_alignment   = 65536ull,
        .dcc_pipe_aligned     = 1u,
        .dcc_independent_64b  = 0u,
        .dcc_independent_128b = 1u,
        .dcc_max_comp_block   = 1u,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == 0);
    CHECK(cb.len_dw == 24u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_CONTROL,
              GFX11_CB_DCC_CTRL_MAX_UNCOMP(2u) |
              GFX11_CB_DCC_CTRL_MIN_COMP(1u) |
              GFX11_CB_DCC_CTRL_MAX_COMP(1u) |
              GFX11_CB_DCC_CTRL_INDEP_128B_GFX11 |
              GFX11_CB_DCC_CTRL_DISABLE_CONST_ENC_REG |
              GFX11_CB_DCC_CTRL_FDCC_ENABLE);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_BASE, 0x01234600u | 0x04u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_BASE_EXT, 0x80u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB3,
              GFX11_CB_ATTRIB3_COLOR_SW_MODE(27u) |
              GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D) |
              GFX11_CB_ATTRIB3_DCC_PIPE_ALIGNED);

    /* dcc_meta_alignment == 256 masks dcc_tile_swizzle to 0 even when tile_swizzle != 0 */
    gfx11_color_target_t ct_256 = ct;
    ct_256.dcc_meta_alignment = 256ull;
    ct_256.dcc_pipe_aligned = 0u;
    ct_256.dcc_independent_64b = 1u;
    ct_256.dcc_independent_128b = 0u;
    ct_256.dcc_max_comp_block = 2u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_256) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_BASE, 0x01234600u);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_DCC_CONTROL,
              GFX11_CB_DCC_CTRL_MAX_UNCOMP(2u) |
              GFX11_CB_DCC_CTRL_MIN_COMP(1u) |
              GFX11_CB_DCC_CTRL_MAX_COMP(2u) |
              GFX11_CB_DCC_CTRL_INDEP_64B |
              GFX11_CB_DCC_CTRL_DISABLE_CONST_ENC_REG |
              GFX11_CB_DCC_CTRL_FDCC_ENABLE);
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB3,
              GFX11_CB_ATTRIB3_COLOR_SW_MODE(27u) |
              GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D));

    /* DCC CB validation failures */
    gfx11_color_target_t ct_bad = ct;
    ct_bad.swizzle_mode = GFX11_SW_LINEAR;
    ct_bad.pitch_pixels = 1280u;
    ct_bad.tile_swizzle = 0u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    ct_bad = ct;
    ct_bad.dcc_meta_va = 0x0000800123460080ULL; /* misaligned */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    ct_bad = ct;
    ct_bad.dcc_meta_alignment = 128ull; /* < 256 */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    ct_bad = ct;
    ct_bad.dcc_meta_alignment = 4096ull + 256ull; /* non-power-of-2 */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    ct_bad = ct;
    ct_bad.dcc_max_comp_block = 4u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    ct_bad = ct;
    ct_bad.dcc_meta_va = 0x0000800123460400ULL; /* collides with tile_swizzle 0x04 */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct_bad) == -EINVAL);

    /* DCC Image 2D SRD (read-only) */
    uint32_t img[8];
    gfx11_image2d_desc_t id = {
        .base_va                   = 0x0000800300010000ULL,
        .width                     = 1280u,
        .height                    = 720u,
        .pitch_pixels              = 0u,
        .format                    = GFX11_FMT_BGRA8_UNORM,
        .swizzle_mode              = 27u,
        .tile_swizzle              = 0x08u,
        .dcc_enabled               = true,
        .dcc_meta_va               = 0x0000800300080000ULL,
        .dcc_meta_alignment        = 65536ull,
        .dcc_pipe_aligned          = 1u,
        .dcc_independent_64b       = 0u,
        .dcc_independent_128b      = 1u,
        .dcc_max_comp_block        = 1u,
        .dcc_write_compress_enable = false,
    };
    const uint64_t meta_swz = id.dcc_meta_va | ((uint64_t)id.tile_swizzle << 8);
    CHECK(gfx11_make_image2d_srd(img, &id) == 0);
    CHECK(img[6] == (GFX11_IMG_W6_MAX_UNCOMP(2u) |
                     GFX11_IMG_W6_MAX_COMP(1u) |
                     GFX11_IMG_W6_META_PIPE_ALIGNED |
                     GFX11_IMG_W6_COMPRESSION_EN |
                     GFX11_IMG_W6_META_ADDR_LO((uint32_t)(meta_swz >> 8))));
    CHECK((img[6] & GFX11_IMG_W6_WRITE_COMPRESS_EN) == 0u);
    CHECK(img[7] == (uint32_t)(meta_swz >> 16));

    /* DCC Image 2D SRD (write_compress_enable = true) */
    id.dcc_write_compress_enable = true;
    id.dcc_pipe_aligned = 0u;
    id.dcc_max_comp_block = 2u;
    CHECK(gfx11_make_image2d_srd(img, &id) == 0);
    CHECK(img[6] == (GFX11_IMG_W6_MAX_UNCOMP(2u) |
                     GFX11_IMG_W6_MAX_COMP(2u) |
                     GFX11_IMG_W6_WRITE_COMPRESS_EN |
                     GFX11_IMG_W6_COMPRESSION_EN |
                     GFX11_IMG_W6_META_ADDR_LO((uint32_t)(meta_swz >> 8))));
    CHECK(img[7] == (uint32_t)(meta_swz >> 16));

    /* DCC Image 2D_ARRAY single-slice (base_array=0, array_layers=1, max_mip=0) MUST succeed
     * (used by Chrome Skia Graphite mipmap T2T/T2B/B2T ext blit and 2DArray views of DCC 2D RTs). */
    gfx11_image2d_desc_t id_2da = id;
    id_2da.dim = GFX11_IMG_DIM_2D_ARRAY;
    id_2da.base_array = 0u;
    id_2da.array_layers = 1u;
    id_2da.num_levels = 1u;
    id_2da.base_level = 0u;
    id_2da.last_level = 0u;
    CHECK(gfx11_make_image2d_srd(img, &id_2da) == 0);
    CHECK((img[6] & GFX11_IMG_W6_COMPRESSION_EN) != 0u);
    CHECK(img[7] == (uint32_t)(meta_swz >> 16));

    /* Multi-slice or non-zero base_array 2D_ARRAY with DCC MUST still reject -EINVAL */
    gfx11_image2d_desc_t id_2da_bad = id_2da;
    id_2da_bad.array_layers = 2u;
    CHECK(gfx11_make_image2d_srd(img, &id_2da_bad) == -EINVAL);

    id_2da_bad = id_2da;
    id_2da_bad.base_array = 1u;
    CHECK(gfx11_make_image2d_srd(img, &id_2da_bad) == -EINVAL);

    /* DCC Image 2D SRD validation failures */
    gfx11_image2d_desc_t id_bad = id;
    id_bad.swizzle_mode = GFX11_SW_LINEAR;
    id_bad.pitch_pixels = 1280u;
    id_bad.tile_swizzle = 0u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);

    id_bad = id;
    id_bad.dcc_meta_va = 0x0000800300080040ULL; /* misaligned */
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);

    id_bad = id;
    id_bad.dcc_meta_alignment = 1000ull; /* non-power-of-2 */
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);

    id_bad = id;
    id_bad.dcc_meta_va = 0x0000800300080800ULL; /* collides with tile_swizzle 0x08 */
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);

    id_bad = id;
    id_bad.dcc_max_comp_block = 4u;
    CHECK(gfx11_make_image2d_srd(img, &id_bad) == -EINVAL);
}

static void test_rbplus_state(void)
{
    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    /* Null RT */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, false, GFX11_FMT_BGRA8_UNORM, 0u, 0xFu) == 0);
    CHECK(cb.len_dw == 5u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_32_R);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, 0u);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, 0u);

    /* BGRA8_UNORM + FP16_ABGR (4u) */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_UNORM,
                                      GFX11_SPI_COL0_FP16_ABGR, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_8_8_8_8);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_8BIT_0_5);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, 0u);

    /* BGRA8_SRGB + FP16_ABGR: epsilon stays exact (0) */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_SRGB,
                                      GFX11_SPI_COL0_FP16_ABGR, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_8_8_8_8);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_EXACT);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, 0u);

    /* RGB10A2_UNORM + FP16_ABGR */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_RGB10A2_UNORM,
                                      GFX11_SPI_COL0_FP16_ABGR, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_2_10_10_10);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_10BIT_0_5);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, 0u);

    /* RG16_FLOAT + FP16_ABGR */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_RG16_FLOAT,
                                      GFX11_SPI_COL0_FP16_ABGR, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_16_16_GR);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_EXACT);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, 0u);

    /* RGBA16_FLOAT + FP16_ABGR (64bpp, no downconvert -> RB+ defaults 0 to 32_R) */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_RGBA16_FLOAT,
                                      GFX11_SPI_COL0_FP16_ABGR, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_32_R);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_EXACT);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, 0u);

    /* SINT16_ABGR (8u) must NOT trigger FP16_ABGR downconvert */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_UNORM,
                                      GFX11_SPI_COL0_SINT16_ABGR, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_32_R);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_EXACT);

    /* Write mask RGB-only, A-only, none, and SPI_SHADER_ZERO */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_UNORM,
                                      GFX11_SPI_COL0_FP16_ABGR, 0x7u) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, GFX11_SX_OPT_CTRL_MRT0_ALPHA_DISABLE);

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_UNORM,
                                      GFX11_SPI_COL0_FP16_ABGR, 0x8u) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, GFX11_SX_OPT_CTRL_MRT0_COLOR_DISABLE);

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_UNORM,
                                      GFX11_SPI_COL0_FP16_ABGR, 0x0u) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL,
              GFX11_SX_OPT_CTRL_MRT0_COLOR_DISABLE | GFX11_SX_OPT_CTRL_MRT0_ALPHA_DISABLE);

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_BGRA8_UNORM,
                                      GFX11_SPI_COL0_ZERO, 0xFu) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL,
              GFX11_SX_OPT_CTRL_MRT0_COLOR_DISABLE | GFX11_SX_OPT_CTRL_MRT0_ALPHA_DISABLE);

    /* A8_UNORM RB+ downconvert + RGB9E5_FLOAT non-renderable & ENOBUFS */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_A8_UNORM,
                                      GFX11_SPI_COL0_FP16_ABGR, 0x8u) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT, GFX11_SX_RT_EXPORT_8_8_8_8);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON, GFX11_SX_EPSILON_8BIT_0_5);
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL, GFX11_SX_OPT_CTRL_MRT0_COLOR_DISABLE);

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, true, GFX11_FMT_RGB9E5_FLOAT,
                                      GFX11_SPI_COL0_FP16_ABGR, 0xFu) == -EINVAL);
    pm4_init(&cb, buf, 4u);
    CHECK(pm4_emit_gfx11_rbplus_state(&cb, false, GFX11_FMT_BGRA8_UNORM, 0u, 0xFu) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_mrt_0_to_7(void)
{
    uint32_t buf[256];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    CHECK(GFX11_REG_CB_COLOR_BASE(1) == 0x28C9Cu);
    CHECK(GFX11_REG_CB_COLOR_BASE_EXT(1) == 0x28E44u);
    CHECK(GFX11_REG_CB_COLOR_DCC_BASE_EXT(1) == 0x28EA4u);
    CHECK(GFX11_REG_CB_COLOR_ATTRIB2(1) == 0x28EC4u);
    CHECK(GFX11_REG_CB_COLOR_ATTRIB3(1) == 0x28EE4u);
    CHECK(GFX11_REG_CB_BLEND_CONTROL(1) == 0x28784u);
    CHECK(GFX11_REG_SX_MRT_BLEND_OPT(1) == 0x28764u);

    pm4_init(&cb, buf, 256u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        gfx11_color_target_t ct = {
            .base_va      = 0x0000800100000000ULL + ((uint64_t)i * 0x100000ULL),
            .width        = 256u,
            .height       = 128u,
            .pitch_pixels = 0u,
            .format       = (i == 3u) ? GFX11_FMT_RGBA8_SINT :
                            (i == 5u) ? GFX11_FMT_RGBA16_FLOAT :
                                        GFX11_FMT_RGBA8_UNORM,
            .swizzle_mode = 27u,
            .num_samples  = (i == 7u) ? 4u : 1u,
            .mip_level    = (i == 2u) ? 1u : 0u,
            .max_mip      = (i == 2u) ? 4u : 0u,
            .slice_start  = (i == 4u) ? 2u : 0u,
            .slice_max    = (i == 4u) ? 5u : 0u,
        };
        CHECK(pm4_emit_gfx11_color_target_mrt(&cb, i, &ct) == 0);
    }
    CHECK(cb.len_dw == 8u * 24u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));

    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint64_t va = 0x0000800100000000ULL + ((uint64_t)i * 0x100000ULL);
        CHECK_CTX(sim, GFX11_REG_CB_COLOR_BASE(i), (uint32_t)(va >> 8));
        CHECK_CTX(sim, GFX11_REG_CB_COLOR_BASE_EXT(i), 0x80u);
    }
    /* SINT on MRT3 must set BLEND_BYPASS */
    CHECK_CTX(sim, GFX11_REG_CB_COLOR_INFO(3),
              GFX11_CB_INFO_FORMAT(GFX11_CB_FMT_8_8_8_8) |
              GFX11_CB_INFO_NUMBER_TYPE(GFX11_CB_NUM_SINT) |
              GFX11_CB_INFO_COMP_SWAP(GFX11_CB_SWAP_STD) |
              GFX11_CB_INFO_SIMPLE_FLOAT |
              GFX11_CB_INFO_BLEND_BYPASS);
    /* Mip view on MRT2 */
    CHECK_CTX(sim, GFX11_REG_CB_COLOR_VIEW(2), GFX11_CB_VIEW_MIP_LEVEL(1u));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR_ATTRIB2(2),
              GFX11_CB_ATTRIB2_MIP0_HEIGHT(127u) |
              GFX11_CB_ATTRIB2_MIP0_WIDTH(255u) |
              GFX11_CB_ATTRIB2_MAX_MIP(4u));
    /* Slice view on MRT4 */
    CHECK_CTX(sim, GFX11_REG_CB_COLOR_VIEW(4),
              GFX11_CB_VIEW_SLICE_START(2u) | GFX11_CB_VIEW_SLICE_MAX(5u));
    /* 4x MSAA on MRT7 -> NUM_FRAGMENTS = 2 */
    CHECK_CTX(sim, GFX11_REG_CB_COLOR_ATTRIB(7), GFX11_CB_ATTRIB_NUM_FRAGMENTS(2u));

    /* MRT >= 8 rejected */
    gfx11_color_target_t ct0 = {
        .base_va = 0x100000ULL, .width = 64u, .height = 64u,
        .pitch_pixels = 64u, .format = GFX11_FMT_RGBA8_UNORM,
    };
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target_mrt(&cb, 8u, &ct0) == -EINVAL);
    ct0.num_samples = 3u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_color_target_mrt(&cb, 0u, &ct0) == -EINVAL);

    /* Blend MRT 0..3 */
    gfx11_blend_state_t bms[4];
    memset(bms, 0, sizeof(bms));
    bms[0].enable = true;
    bms[0].write_mask = 0xFu;
    bms[0].src_rgb = GFX11_BLEND_SRC_ALPHA;
    bms[0].dst_rgb = GFX11_BLEND_INV_SRC_ALPHA;
    bms[0].op_rgb = GFX11_COMB_ADD;
    bms[0].src_a = GFX11_BLEND_ONE;
    bms[0].dst_a = GFX11_BLEND_ZERO;
    bms[0].op_a = GFX11_COMB_ADD;
    bms[1].enable = false;
    bms[1].write_mask = 0x7u;
    bms[2].enable = true;
    bms[2].write_mask = 0x3u;
    bms[2].src_rgb = GFX11_BLEND_CONSTANT_COLOR;
    bms[2].dst_rgb = GFX11_BLEND_ONE;
    bms[2].op_rgb = GFX11_COMB_SUB;
    bms[2].src_a = GFX11_BLEND_ONE;
    bms[2].dst_a = GFX11_BLEND_ONE;
    bms[2].op_a = GFX11_COMB_MAX;
    bms[2].emit_const_color = true;
    bms[2].const_color[0] = 0.5f;
    bms[2].const_color[3] = 1.0f;
    bms[3].enable = false;
    bms[3].write_mask = 0x0u;

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_blend_state_mrt(&cb, bms, 4u) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_TARGET_MASK, 0x037Fu);
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_CONTROL(1), 0u);
    CHECK_CTX(sim, GFX11_REG_SX_MRT_BLEND_OPT(0), GFX11_SX_MRT_BLEND_OPT_NONE);
    CHECK_CTX(sim, GFX11_REG_SX_MRT_BLEND_OPT(1), GFX11_SX_MRT_BLEND_OPT_DISABLED);
    CHECK_CTX(sim, GFX11_REG_SX_MRT_BLEND_OPT(2), GFX11_SX_MRT_BLEND_OPT_NONE);
    CHECK_CTX(sim, GFX11_REG_SX_MRT_BLEND_OPT(3), GFX11_SX_MRT_BLEND_OPT_DISABLED);
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_RED, fui(0.5f));
    CHECK_CTX(sim, GFX11_REG_CB_BLEND_ALPHA, fui(1.0f));
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_blend_state_mrt(&cb, bms, 9u) == -EINVAL);

    /* RB+ MRT 0..3 */
    const gfx11_rbplus_mrt_t rbs[4] = {
        { .has_rt = true,  .format = GFX11_FMT_BGRA8_UNORM,   .write_mask = 0xFu },
        { .has_rt = true,  .format = GFX11_FMT_RGB10A2_UNORM, .write_mask = 0x7u },
        { .has_rt = false, .format = GFX11_FMT_RGBA8_UNORM,   .write_mask = 0xFu },
        { .has_rt = true,  .format = GFX11_FMT_RGBA8_SINT,    .write_mask = 0xFu },
    };
    const uint32_t spi_col =
        (GFX11_SPI_COL0_FP16_ABGR << 0) |
        (GFX11_SPI_COL0_FP16_ABGR << 4) |
        (GFX11_SPI_COL0_32_R      << 8) |
        (GFX11_SPI_COL0_SINT16_ABGR << 12);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state_mrt(&cb, rbs, 4u, spi_col) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_SX_PS_DOWNCONVERT,
              GFX11_SX_RT_EXPORT_MRT(0, GFX11_SX_RT_EXPORT_8_8_8_8) |
              GFX11_SX_RT_EXPORT_MRT(1, GFX11_SX_RT_EXPORT_2_10_10_10) |
              GFX11_SX_RT_EXPORT_MRT(2, GFX11_SX_RT_EXPORT_32_R) |
              GFX11_SX_RT_EXPORT_MRT(3, GFX11_SX_RT_EXPORT_NO_CONVERSION));
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_EPSILON,
              GFX11_SX_EPSILON_MRT(0, GFX11_SX_EPSILON_8BIT_0_5) |
              GFX11_SX_EPSILON_MRT(1, GFX11_SX_EPSILON_10BIT_0_5));
    CHECK_CTX(sim, GFX11_REG_SX_BLEND_OPT_CONTROL,
              GFX11_SX_OPT_CTRL_MRT_ALPHA_DISABLE(1));
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_rbplus_state_mrt(&cb, rbs, 0u, spi_col) == -EINVAL);
}

static void test_msaa_state_and_depth(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    const struct {
        uint32_t samples;
        uint32_t log_s;
        uint32_t max_dist;
        uint32_t locs;
        uint64_t prio;
    } cases[3] = {
        { 1u, 0u, 0u, GFX11_SAMPLE_LOCS_1X, GFX11_CENTROID_PRIORITY_1X },
        { 2u, 1u, 4u, GFX11_SAMPLE_LOCS_2X, GFX11_CENTROID_PRIORITY_2X },
        { 4u, 2u, 6u, GFX11_SAMPLE_LOCS_4X, GFX11_CENTROID_PRIORITY_4X },
    };

    CHECK(GFX11_SAMPLE_LOCS_2X == 0x0000CC44u);
    CHECK(GFX11_SAMPLE_LOCS_4X == 0x622AE6AEu);

    for (size_t i = 0; i < 3; ++i) {
        pm4_init(&cb, buf, 64u);
        CHECK(pm4_emit_gfx11_msaa_state(&cb, cases[i].samples) == 0);
        CHECK(cb.len_dw == 28u);
        sim_reset(&sim);
        CHECK(sim_parse(&sim, buf, cb.len_dw));
        const bool msaa = cases[i].samples > 1u;
        CHECK_CTX(sim, GFX11_REG_PA_SC_MODE_CNTL_0,
                  GFX11_SC_MODE0_ALTERNATE_RBS_PER_TILE |
                  GFX11_SC_MODE0_VPORT_SCISSOR_ENABLE |
                  (msaa ? GFX11_SC_MODE0_MSAA_ENABLE : 0u));
        const uint32_t exp_aa =
            msaa ? (GFX11_PA_SC_AA_MSAA_NUM_SAMPLES(cases[i].log_s) |
                    GFX11_PA_SC_AA_MSAA_EXPOSED_SAMPLES(cases[i].log_s) |
                    GFX11_PA_SC_AA_MAX_SAMPLE_DIST(cases[i].max_dist) |
                    GFX11_PA_SC_AA_COVERED_CENTROID_IS_CENTER) : 0u;
        CHECK(gfx11_pa_sc_aa_config_for_samples(cases[i].samples) == exp_aa);
        CHECK_CTX(sim, GFX11_REG_PA_SC_AA_CONFIG, exp_aa);
        CHECK_CTX(sim, GFX11_REG_DB_EQAA,
                  msaa ? (GFX11_DB_EQAA_MAX_ANCHOR_SAMPLES(cases[i].log_s) |
                          GFX11_DB_EQAA_MASK_EXPORT_NUM_SAMPLES(cases[i].log_s) |
                          GFX11_DB_EQAA_ALPHA_TO_MASK_NUM_SAMPLES(cases[i].log_s)) : 0u);
        CHECK_CTX(sim, GFX11_REG_PA_SU_PRIM_FILTER_CNTL,
                  GFX11_PRIM_FILTER_XMAX_RIGHT_EXCLUSION |
                  GFX11_PRIM_FILTER_YMAX_BOTTOM_EXCLUSION);
        CHECK_CTX(sim, GFX11_REG_PA_SC_CENTROID_PRIORITY_0, (uint32_t)cases[i].prio);
        CHECK_CTX(sim, GFX11_REG_PA_SC_CENTROID_PRIORITY_1, (uint32_t)(cases[i].prio >> 32));
        CHECK_CTX(sim, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0_0, cases[i].locs);
        CHECK_CTX(sim, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y0_0, cases[i].locs);
        CHECK_CTX(sim, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y1_0, cases[i].locs);
        CHECK_CTX(sim, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y1_0, cases[i].locs);
    }

    CHECK(gfx11_pa_sc_aa_config_for_samples(0u) == 0u);
    CHECK(gfx11_pa_sc_aa_config_for_samples(3u) == 0u);
    CHECK(gfx11_pa_sc_aa_config_for_samples(8u) ==
          (GFX11_PA_SC_AA_MSAA_NUM_SAMPLES(3u) |
           GFX11_PA_SC_AA_MSAA_EXPOSED_SAMPLES(3u) |
           GFX11_PA_SC_AA_MAX_SAMPLE_DIST(7u) |
           GFX11_PA_SC_AA_COVERED_CENTROID_IS_CENTER));
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_msaa_state(&cb, 8u) == 0);
    CHECK(cb.len_dw == 32u);
    CHECK(gfx11_pa_sc_aa_config_for_samples(16u) == 0u);

    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_msaa_state(&cb, 3u) == -EINVAL);
    pm4_init(&cb, buf, 27u);
    CHECK(pm4_emit_gfx11_msaa_state(&cb, 4u) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);

    /* Depth target with num_samples=4 sets DB_Z_INFO.NUM_SAMPLES=2 */
    gfx11_depth_target_t dt = {
        .z_va           = 0x0000810022334400ULL,
        .width          = 256u,
        .height         = 256u,
        .z_format       = GFX11_DB_Z_32_FLOAT,
        .z_swizzle_mode = 9u,
        .num_samples    = 4u,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_DB_Z_INFO,
              GFX11_DB_Z_INFO_FORMAT(GFX11_DB_Z_32_FLOAT) |
              GFX11_DB_Z_INFO_NUM_SAMPLES(2u) |
              GFX11_DB_Z_INFO_SW_MODE(9u) |
              GFX11_DB_Z_INFO_ITERATE_256(1u));
    dt.num_samples = 8u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt) == 0);
    dt.num_samples = 16u;
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_depth_target(&cb, &dt) == -EINVAL);
}

static void test_draw_indirect(void)
{
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;

    CHECK(GFX11_PKT3_SET_BASE == 0x11u);
    CHECK(GFX11_PKT3_INDEX_BUFFER_SIZE == 0x13u);
    CHECK(GFX11_PKT3_DRAW_INDIRECT == 0x24u);
    CHECK(GFX11_PKT3_DRAW_INDEX_INDIRECT == 0x25u);
    CHECK(GFX11_PKT3_INDEX_BASE == 0x26u);

    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_draw_indirect(&cb, GFX11_PRIM_TRILIST,
                                       0x0000800100100004ULL,
                                       GFX11_REG_SPI_SHADER_USER_DATA_GS_0,
                                       true) == 0);
    CHECK(cb.len_dw == 12u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(!sim.ucfg[(GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 1u);
    CHECK(sim.ucfg_idx_regs[0] == (((0x30908u - 0x30000u) >> 2) | (1u << 28)));
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_TRILIST);
    CHECK(sim.n_set_base == 1u && sim.last_base_idx == 1u);
    CHECK(sim.last_base_lo == 0x00100004u && sim.last_base_hi == 0xFFFF8001u);
    CHECK(sim.n_draw_indirect == 1u);
    CHECK(sim.last_ind_off == 0u);
    CHECK(sim.last_ind_vtx == ((0xB230u - 0xB000u) >> 2));
    CHECK(sim.last_ind_inst == ((0xB234u - 0xB000u) >> 2));
    CHECK(sim.last_ind_sel == GFX11_DI_SRC_SEL_AUTO_INDEX);

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed_indirect(&cb, GFX11_PRIM_TRISTRIP, true,
                                               0x0000800100200004ULL, 512u,
                                               0x0000800100300008ULL, 0u, false) == 0);
    CHECK(cb.len_dw == 23u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX, 0xFFFFFFFFu);
    CHECK(!sim.ucfg[(GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2].seen);
    CHECK(sim.n_ucfg_idx == 2u);
    CHECK(sim.ucfg_idx_regs[0] == (((0x30908u - 0x30000u) >> 2) | (1u << 28)));
    CHECK(sim.ucfg_idx_vals[0] == GFX11_PRIM_TRISTRIP);
    CHECK(sim.ucfg_idx_regs[1] == (((0x3090Cu - 0x30000u) >> 2) | (2u << 28)));
    CHECK(sim.last_ucfg_idx_val == GFX11_VGT_INDEX_32);
    CHECK(sim.n_index_base == 1u && sim.last_idx_lo == 0x00200004u && sim.last_idx_hi == 0xFFFF8001u);
    CHECK(sim.n_index_buf_size == 1u && sim.last_idx_buf_size == 512u);
    CHECK(sim.n_set_base == 1u && sim.last_base_lo == 0x00300008u && sim.last_base_hi == 0xFFFF8001u);
    CHECK(sim.n_draw_idx_indirect == 1u && sim.last_ind_sel == GFX11_DI_SRC_SEL_DMA);
    CHECK(sim.last_ind_vtx == 0u && sim.last_ind_inst == 0u);

    /* Independent vtx_base_sgpr_reg and inst_base_sgpr_reg via _ex */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect_ex(&cb, GFX11_PRIM_TRILIST,
                                          0x0000800100100004ULL,
                                          0u,
                                          GFX11_REG_SPI_SHADER_USER_DATA_GS_0 + 4u) == 0);
    CHECK(cb.len_dw == 12u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_draw_indirect == 1u);
    CHECK(sim.last_ind_vtx == 0u);
    CHECK(sim.last_ind_inst == ((0xB234u - 0xB000u) >> 2));

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect_ex(&cb, GFX11_PRIM_TRILIST,
                                          0x0000800100100004ULL,
                                          0xBFFCu, 0xB000u) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.last_ind_vtx == ((0xBFFCu - 0xB000u) >> 2));
    CHECK(sim.last_ind_inst == 0u);

    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed_indirect_ex(&cb, GFX11_PRIM_TRISTRIP, true,
                                                  0x0000800100200004ULL, 512u,
                                                  0x0000800100300008ULL,
                                                  0u, 0xB23Cu) == 0);
    CHECK(cb.len_dw == 23u);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK(sim.n_draw_idx_indirect == 1u);
    CHECK(sim.last_ind_vtx == 0u);
    CHECK(sim.last_ind_inst == ((0xB23Cu - 0xB000u) >> 2));

    /* Reject bad alignments, bad SGPR reg, ENOBUFS */
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect(&cb, GFX11_PRIM_TRILIST, 0x1002ULL, 0u, false) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect(&cb, GFX11_PRIM_TRILIST, 0x1000ULL, 0xAFFCu, false) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect(&cb, GFX11_PRIM_TRILIST, 0x1000ULL, 0xBFFCu, true) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect_ex(&cb, GFX11_PRIM_TRILIST, 0x1000ULL, 0u, 0xC000u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indirect_ex(&cb, GFX11_PRIM_TRILIST, 0x1000ULL, 0u, 0xB232u) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed_indirect(&cb, GFX11_PRIM_TRILIST, true,
                                               0x1002ULL, 64u, 0x2000ULL, 0u, false) == -EINVAL);
    pm4_reset(&cb);
    CHECK(pm4_emit_gfx11_draw_indexed_indirect_ex(&cb, GFX11_PRIM_TRILIST, false,
                                                  0x1002ULL, 64u, 0x2000ULL, 0u, 0xAFFCu) == -EINVAL);
    pm4_init(&cb, buf, 11u);
    CHECK(pm4_emit_gfx11_draw_indirect(&cb, GFX11_PRIM_TRILIST, 0x1000ULL, 0u, false) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
    pm4_init(&cb, buf, 19u);
    CHECK(pm4_emit_gfx11_draw_indexed_indirect(&cb, GFX11_PRIM_TRILIST, false,
                                               0x1002ULL, 64u, 0x2000ULL, 0u, false) == -ENOBUFS);
    CHECK(cb.len_dw == 0u);
}

static void test_image_srd_extended_dims(void)
{
    uint32_t img[8];

    /* 1D linear */
    gfx11_image2d_desc_t d1 = {
        .base_va = 0x0000800300010000ULL, .width = 64u, .height = 1u,
        .pitch_pixels = 64u, .format = GFX11_FMT_RGBA8_UNORM, .dim = GFX11_IMG_DIM_1D,
    };
    CHECK(gfx11_make_image2d_srd(img, &d1) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_1D);

    /* 1DArray linear with base_array */
    gfx11_image2d_desc_t d1a = d1;
    d1a.dim = GFX11_IMG_DIM_1D_ARRAY;
    d1a.array_layers = 4u;
    d1a.base_array = 2u;
    CHECK(gfx11_make_image2d_srd(img, &d1a) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_1D_ARRAY);
    CHECK((img[4] & 0x1FFFu) == 5u);         /* base_array(2) + layers(4) - 1 */
    CHECK(((img[4] >> 16) & 0x3FFFu) == 2u); /* BASE_ARRAY = 2 */

    /* 2D tiled with mipmaps (base_level=1, last_level=3, num_levels=5) */
    gfx11_image2d_desc_t d2m = {
        .base_va = 0x0000800300020000ULL, .width = 256u, .height = 256u,
        .format = GFX11_FMT_RGBA8_UNORM, .swizzle_mode = 27u,
        .dim = GFX11_IMG_DIM_2D, .base_level = 1u, .last_level = 3u, .num_levels = 5u,
    };
    CHECK(gfx11_make_image2d_srd(img, &d2m) == 0);
    CHECK(((img[1] >> 16) & 0xFu) == 4u);  /* MAX_MIP = 5 - 1 */
    CHECK(((img[3] >> 12) & 0xFu) == 1u);  /* BASE_LEVEL = 1 */
    CHECK(((img[3] >> 16) & 0xFu) == 3u);  /* LAST_LEVEL = 3 */

    /* 3D SRV vs UAV3D */
    gfx11_image2d_desc_t d3 = {
        .base_va = 0x0000800300030000ULL, .width = 32u, .height = 32u, .depth = 16u,
        .format = GFX11_FMT_RGBA8_UNORM, .swizzle_mode = 25u,
        .dim = GFX11_IMG_DIM_3D, .base_array = 3u, .uav3d = false,
    };
    CHECK(gfx11_make_image2d_srd(img, &d3) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_3D);
    CHECK((img[4] & 0x1FFFu) == 15u);        /* SRV ignores base_array, DEPTH=depth-1 */
    CHECK(((img[4] >> 16) & 0x3FFFu) == 0u);
    CHECK((img[5] & 0xFu) == 0u);            /* ARRAY_PITCH = 0 (SRV) */

    d3.uav3d = true;
    d3.depth = 4u;
    CHECK(gfx11_make_image2d_srd(img, &d3) == 0);
    CHECK((img[4] & 0x1FFFu) == 6u);         /* UAV3D: base_array(3) + depth(4) - 1 */
    CHECK(((img[4] >> 16) & 0x3FFFu) == 3u); /* BASE_ARRAY = 3 */
    CHECK((img[5] & 0xFu) == 1u);            /* ARRAY_PITCH = 1 (UAV3D) */

    /* Cube SRV & Cube storage (2D_ARRAY) */
    gfx11_image2d_desc_t dc = {
        .base_va = 0x0000800300040000ULL, .width = 128u, .height = 128u,
        .format = GFX11_FMT_RGBA16_FLOAT, .swizzle_mode = 27u,
        .dim = GFX11_IMG_DIM_CUBE, .array_layers = 6u,
    };
    CHECK(gfx11_make_image2d_srd(img, &dc) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_CUBE);
    CHECK((img[4] & 0x1FFFu) == 5u);
    dc.is_storage = true;
    CHECK(gfx11_make_image2d_srd(img, &dc) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D_ARRAY);
    CHECK((img[4] & 0x1FFFu) == 5u);

    /* CubeArray (12 faces = 2 cubes) */
    dc.is_storage = false;
    dc.dim = GFX11_IMG_DIM_CUBE_ARRAY;
    dc.array_layers = 12u;
    CHECK(gfx11_make_image2d_srd(img, &dc) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_CUBE);
    CHECK((img[4] & 0x1FFFu) == 11u);

    /* 2D_MSAA (4x -> LAST_LEVEL = MAX_MIP = 2) and 2D_MSAA_ARRAY */
    gfx11_image2d_desc_t dm = {
        .base_va = 0x0000800300050000ULL, .width = 256u, .height = 256u,
        .format = GFX11_FMT_RGBA8_UNORM, .swizzle_mode = 27u,
        .dim = GFX11_IMG_DIM_2D_MSAA, .num_samples = 4u,
    };
    CHECK(gfx11_make_image2d_srd(img, &dm) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D_MSAA);
    CHECK(((img[1] >> 16) & 0xFu) == 2u); /* MAX_MIP = log2(4) */
    CHECK(((img[3] >> 16) & 0xFu) == 2u); /* LAST_LEVEL = log2(4) */
    dm.array_layers = 3u;
    dm.num_samples = 2u;
    CHECK(gfx11_make_image2d_srd(img, &dm) == 0);
    CHECK(((img[3] >> 28) & 0xFu) == GFX11_SQ_RSRC_IMG_2D_MSAA_ARRAY);
    CHECK(((img[1] >> 16) & 0xFu) == 1u);
    CHECK(((img[3] >> 16) & 0xFu) == 1u);
    CHECK((img[4] & 0x1FFFu) == 2u);

    /* Reject invalid combinations */
    d3.uav3d = false;
    d3.swizzle_mode = 0u; /* linear 3D forbidden */
    CHECK(gfx11_make_image2d_srd(img, &d3) == -EINVAL);
    dm.swizzle_mode = 0u; /* linear MSAA forbidden */
    CHECK(gfx11_make_image2d_srd(img, &dm) == -EINVAL);
    d1.uav3d = true; /* uav3d only valid on 3D */
    CHECK(gfx11_make_image2d_srd(img, &d1) == -EINVAL);
}

#ifdef NINPIA_TEST_COLOR_LAYOUT
static void test_ninpia_color_layout_addrlib(void)
{
    ninpia_color_layout_t lay;

    /* Invalid inputs */
    CHECK(ninpia_compute_gfx11_color_layout(4u, 64u, 64u, 1u, true, 0u, NULL) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout(3u, 64u, 64u, 1u, true, 0u, &lay) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout(32u, 64u, 64u, 1u, true, 0u, &lay) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout(4u, 0u, 64u, 1u, true, 0u, &lay) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout(4u, 64u, 16385u, 1u, true, 0u, &lay) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout(4u, 64u, 64u, 0u, true, 0u, &lay) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout(4u, 64u, 64u, 2049u, true, 0u, &lay) == -EINVAL);

    const uint32_t bpes[] = { 1u, 2u, 4u, 8u, 16u };
    for (size_t i = 0; i < sizeof(bpes) / sizeof(bpes[0]); ++i) {
        CHECK(ninpia_compute_gfx11_color_layout(bpes[i], 1920u, 1080u, 1u, true, 0x00000242u, &lay) == 0);
        CHECK(lay.swizzle_mode > 0u && lay.swizzle_mode <= 31u);
        CHECK(lay.surf_size >= (uint64_t)1920u * 1080u * bpes[i]);
        CHECK(lay.surf_alignment >= 256u);
        CHECK(lay.slice_size == lay.surf_size);
        CHECK(lay.array_layers == 1u);
        CHECK((lay.tile_swizzle & 0x3u) == 0u);
        CHECK(!lay.dcc_enabled);
        CHECK(lay.dcc_offset == 0u && lay.dcc_size == 0u && lay.dcc_alignment == 0u);
        printf("  addrlib RT    bpe=%2u 1920x1080x1: sw=%u size=%llu align=%llu pitch=%u epitch=%u tswz=0x%x\n",
               bpes[i], lay.swizzle_mode, (unsigned long long)lay.surf_size,
               (unsigned long long)lay.surf_alignment, lay.pitch_pixels, lay.epitch, lay.tile_swizzle);

        CHECK(ninpia_compute_gfx11_color_layout(bpes[i], 1920u, 1080u, 1u, false, 0x00000242u, &lay) == 0);
        CHECK(lay.swizzle_mode > 0u && lay.swizzle_mode <= 31u);
        CHECK(lay.surf_size >= (uint64_t)1920u * 1080u * bpes[i]);
        CHECK(lay.surf_alignment >= 256u);
        CHECK((lay.tile_swizzle & 0x3u) == 0u);
        CHECK(!lay.dcc_enabled);
        printf("  addrlib nonRT bpe=%2u 1920x1080x1: sw=%u size=%llu align=%llu pitch=%u epitch=%u tswz=0x%x\n",
               bpes[i], lay.swizzle_mode, (unsigned long long)lay.surf_size,
               (unsigned long long)lay.surf_alignment, lay.pitch_pixels, lay.epitch, lay.tile_swizzle);
    }

    /* Array layers + integration with CB & Image SRD emitters */
    CHECK(ninpia_compute_gfx11_color_layout(4u, 256u, 256u, 4u, false, 0u, &lay) == 0);
    CHECK(lay.array_layers == 4u);
    CHECK(lay.surf_size >= 4ull * lay.slice_size);
    uint32_t img[8];
    gfx11_image2d_desc_t id = {
        .base_va      = 0x0000800300000000ULL,
        .width        = 256u,
        .height       = 256u,
        .pitch_pixels = lay.pitch_pixels,
        .format       = GFX11_FMT_RGBA8_UNORM,
        .array_layers = lay.array_layers,
        .is_array     = true,
        .swizzle_mode = lay.swizzle_mode,
        .epitch       = lay.epitch,
        .tile_swizzle = lay.tile_swizzle,
    };
    CHECK(gfx11_make_image2d_srd(img, &id) == 0);
    CHECK(((img[3] >> 20) & 0x1Fu) == lay.swizzle_mode);
    CHECK((img[4] & 0x1FFFu) == 3u);

    /* Render target integration with CB emitter */
    CHECK(ninpia_compute_gfx11_color_layout(4u, 2880u, 1800u, 1u, true, 0u, &lay) == 0);
    uint32_t buf[64];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;
    gfx11_color_target_t ct = {
        .base_va      = 0x0000800400000000ULL,
        .width        = 2880u,
        .height       = 1800u,
        .pitch_pixels = lay.pitch_pixels,
        .format       = GFX11_FMT_BGRA8_UNORM,
        .swizzle_mode = lay.swizzle_mode,
        .epitch       = lay.epitch,
        .tile_swizzle = lay.tile_swizzle,
    };
    pm4_init(&cb, buf, 64u);
    CHECK(pm4_emit_gfx11_color_target0(&cb, &ct) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_CB_COLOR0_ATTRIB3,
              GFX11_CB_ATTRIB3_COLOR_SW_MODE(lay.swizzle_mode) |
              GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D));
    printf("  addrlib RT    bpe= 4 2880x1800x1: sw=%u size=%llu align=%llu pitch=%u epitch=%u tswz=0x%x\n",
           lay.swizzle_mode, (unsigned long long)lay.surf_size,
           (unsigned long long)lay.surf_alignment, lay.pitch_pixels, lay.epitch, lay.tile_swizzle);

    /* DCC layout via ninpia_compute_gfx11_color_layout_ex (cache must distinguish allow_dcc) */
    ninpia_color_layout_t lay_nodcc, lay_dcc;
    CHECK(ninpia_compute_gfx11_color_layout_ex(4u, 1920u, 1080u, 1u, true, false, 0u, &lay_nodcc) == 0);
    CHECK(!lay_nodcc.dcc_enabled);
    CHECK(ninpia_compute_gfx11_color_layout_ex(4u, 1920u, 1080u, 1u, true, true, 0u, &lay_dcc) == 0);
    if (lay_dcc.dcc_enabled) {
        CHECK(lay_dcc.dcc_offset > 0u);
        CHECK(lay_dcc.dcc_size > 0u);
        CHECK(lay_dcc.dcc_offset <= lay_dcc.surf_size);
        CHECK(lay_dcc.dcc_size <= lay_dcc.surf_size - lay_dcc.dcc_offset);
        CHECK(lay_dcc.dcc_alignment >= 256u);
        CHECK((lay_dcc.dcc_alignment & (lay_dcc.dcc_alignment - 1u)) == 0u);
        CHECK(lay_dcc.dcc_max_comp_block <= 3u);
    }
    /* Non-eligible cases must never enable DCC */
    CHECK(ninpia_compute_gfx11_color_layout_ex(4u, 1920u, 1080u, 2u, true, true, 0u, &lay) == 0);
    CHECK(!lay.dcc_enabled);
    CHECK(ninpia_compute_gfx11_color_layout_ex(4u, 1920u, 1080u, 1u, false, true, 0u, &lay) == 0);
    CHECK(!lay.dcc_enabled);
    CHECK(ninpia_compute_gfx11_color_layout_ex(16u, 1920u, 1080u, 1u, true, true, 0u, &lay) == 0);
    CHECK(!lay.dcc_enabled);
    CHECK(ninpia_compute_gfx11_color_layout_ex(8u, 1920u, 1080u, 1u, true, true, 0u, &lay) == 0);
    if (lay.dcc_enabled) {
        CHECK(lay.dcc_offset <= lay.surf_size);
        CHECK(lay.dcc_size <= lay.surf_size - lay.dcc_offset);
    }

    /* Extended v2 color layout: mipmaps, all dims, MSAA, DCC forced-OFF invariant */
    ninpia_color_layout_v2_t v2;
    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D, 256u, 256u, 1u, 1u, 9u, 1u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.num_levels == 9u);
    CHECK(v2.mips[0].width == 256u && v2.mips[0].height == 256u);
    CHECK(v2.mips[8].width == 1u && v2.mips[8].height == 1u);
    CHECK(!v2.dcc_enabled); /* num_levels > 1 MUST disable DCC */

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_1D, 1024u, 1u, 1u, 1u, 1u, 1u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.surf_size >= 4096u && !v2.dcc_enabled);

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_1D_ARRAY, 256u, 1u, 1u, 8u, 1u, 1u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.array_layers == 8u && v2.surf_size >= 8u * v2.slice_size && !v2.dcc_enabled);

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D_ARRAY, 128u, 128u, 1u, 4u, 4u, 1u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.array_layers == 4u && v2.num_levels == 4u && !v2.dcc_enabled);

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_3D, 64u, 64u, 32u, 1u, 1u, 1u,
                                            false, true, 0u, &v2) == 0);
    CHECK(v2.depth == 32u && v2.surf_size >= 64ull * 64ull * 32ull * 4ull && !v2.dcc_enabled);

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_CUBE, 128u, 128u, 1u, 6u, 1u, 1u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.array_layers == 6u && v2.surf_size >= 6u * v2.slice_size && !v2.dcc_enabled);

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_CUBE_ARRAY, 128u, 128u, 1u, 12u, 1u, 1u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.array_layers == 12u && v2.surf_size >= 12u * v2.slice_size && !v2.dcc_enabled);

    /* VideoFusion regression: tiny 1x1 Cube, 1x1x1 3D, 1x1 CubeArray, 1x1 MSAA4
     * MUST force a valid tiled swizzle mode (64KB_R_X=27) across bpe=1..16
     * and both RT/non-RT so GFX11 SRDs and 3D RT/slice-UAV views succeed. */
    {
        const struct {
            ninpia_tex_dim_t dim;
            gfx11_img_dim_t srd_dim;
            uint32_t w, h, d, layers, samples;
        } tiny[] = {
            { NINPIA_TEX_DIM_CUBE,       GFX11_IMG_DIM_CUBE,       1u, 1u, 1u,  6u, 1u },
            { NINPIA_TEX_DIM_3D,         GFX11_IMG_DIM_3D,         1u, 1u, 1u,  1u, 1u },
            { NINPIA_TEX_DIM_CUBE_ARRAY, GFX11_IMG_DIM_CUBE_ARRAY, 1u, 1u, 1u, 12u, 1u },
            { NINPIA_TEX_DIM_2D_MSAA,    GFX11_IMG_DIM_2D_MSAA,    1u, 1u, 1u,  1u, 4u },
        };
        const uint32_t bpes[] = { 1u, 2u, 4u, 8u, 16u };
        for (size_t i = 0u; i < sizeof(tiny) / sizeof(tiny[0]); ++i) {
            for (size_t bi = 0u; bi < sizeof(bpes) / sizeof(bpes[0]); ++bi) {
                for (int rt = 0; rt <= 1; ++rt) {
                    CHECK(ninpia_compute_gfx11_color_layout_v2(
                              bpes[bi], tiny[i].dim, tiny[i].w, tiny[i].h, tiny[i].d,
                              tiny[i].layers, 1u, tiny[i].samples, rt != 0, false, 0x242u, &v2) == 0);
                    CHECK(v2.swizzle_mode == 27u);
                    CHECK(!v2.is_linear);
                    CHECK(v2.surf_size > 0u);
                    CHECK(v2.surf_alignment >= 4096u);
                    CHECK(v2.slice_size > 0u);
                    if (bpes[bi] == 4u) {
                        uint32_t srd[8];
                        gfx11_image2d_desc_t idesc;
                        memset(&idesc, 0, sizeof(idesc));
                        idesc.base_va = 0x10000000ull;
                        idesc.width = tiny[i].w;
                        idesc.height = tiny[i].h;
                        idesc.depth = tiny[i].d;
                        idesc.array_layers = tiny[i].layers;
                        idesc.num_levels = 1u;
                        idesc.num_samples = tiny[i].samples;
                        idesc.format = GFX11_FMT_RGBA8_UNORM;
                        idesc.dim = tiny[i].srd_dim;
                        idesc.swizzle_mode = v2.swizzle_mode;
                        idesc.pitch_pixels = v2.pitch_pixels;
                        idesc.epitch = v2.epitch;
                        idesc.tile_swizzle = v2.tile_swizzle;
                        CHECK(gfx11_make_image2d_srd(srd, &idesc) == 0);
                    }
                }
            }
        }
    }

    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D_MSAA, 256u, 256u, 1u, 1u, 1u, 2u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.samples == 2u && !v2.dcc_enabled);
    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D_MSAA, 256u, 256u, 1u, 1u, 1u, 4u,
                                            true, true, 0u, &v2) == 0);
    CHECK(v2.samples == 4u && !v2.dcc_enabled);
    CHECK(v2.surf_size >= 256ull * 256ull * 4ull * 4ull);

    /* Reject invalid v2 args */
    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D, 64u, 64u, 1u, 1u, 16u, 1u,
                                            true, false, 0u, &v2) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D_MSAA, 64u, 64u, 1u, 1u, 1u, 8u,
                                            true, false, 0u, &v2) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_CUBE_ARRAY, 64u, 64u, 1u, 7u, 1u, 1u,
                                            true, false, 0u, &v2) == -EINVAL);
    CHECK(ninpia_compute_gfx11_color_layout_v2(4u, NINPIA_TEX_DIM_2D_MSAA, 64u, 64u, 1u, 1u, 2u, 4u,
                                            true, false, 0u, &v2) == -EINVAL);

    /* Extended depth/stencil layout (1x, 2x, 4x) + v3 HTILE non-overlap checks */
    ninpia_ds_layout_t ds1, ds2, ds4, dsh_d32, dsh_d32s8, dsh_d16;
    CHECK(ninpia_compute_gfx11_ds_layout_ex(NINPIA_DS_FMT_D32_FLOAT_S8_UINT, 256u, 256u, 1u, 0u, &ds1) == 0);
    CHECK(ninpia_compute_gfx11_ds_layout_ex(NINPIA_DS_FMT_D32_FLOAT_S8_UINT, 256u, 256u, 2u, 0u, &ds2) == 0);
    CHECK(ninpia_compute_gfx11_ds_layout_ex(NINPIA_DS_FMT_D32_FLOAT_S8_UINT, 256u, 256u, 4u, 0u, &ds4) == 0);
    CHECK(ds2.total_size >= ds1.total_size);
    CHECK(ds4.total_size >= ds2.total_size);
    CHECK(ds4.z_size >= 256ull * 256ull * 4ull * 4ull);
    CHECK(ds4.s_size >= 256ull * 256ull * 1ull * 4ull);
    CHECK(ninpia_compute_gfx11_ds_layout_ex(NINPIA_DS_FMT_D32_FLOAT, 256u, 256u, 8u, 0u, &ds4) == -EINVAL);
    CHECK(ninpia_compute_gfx11_ds_layout_v3(NINPIA_DS_FMT_D32_FLOAT, 1920u, 1080u, 1u, 1u, 1u, false, true, 0x242u, &dsh_d32) == 0);
    CHECK(dsh_d32.htile_enabled && dsh_d32.htile_size > 0u);
    CHECK((dsh_d32.htile_offset & 255ull) == 0ull);
    CHECK(dsh_d32.z_offset + dsh_d32.z_size <= dsh_d32.htile_offset);
    CHECK(dsh_d32.htile_offset + dsh_d32.htile_size <= dsh_d32.total_size);
    CHECK(ninpia_compute_gfx11_ds_layout_v3(NINPIA_DS_FMT_D32_FLOAT_S8_UINT, 1920u, 1080u, 1u, 1u, 4u, false, true, 0x242u, &dsh_d32s8) == 0);
    CHECK(dsh_d32s8.htile_enabled && dsh_d32s8.htile_size > 0u);
    CHECK(dsh_d32s8.z_offset + dsh_d32s8.z_size <= dsh_d32s8.s_offset);
    CHECK(dsh_d32s8.s_offset + dsh_d32s8.s_size <= dsh_d32s8.htile_offset);
    CHECK(dsh_d32s8.htile_offset + dsh_d32s8.htile_size <= dsh_d32s8.total_size);
    CHECK(ninpia_compute_gfx11_ds_layout_v3(NINPIA_DS_FMT_D16_UNORM, 512u, 512u, 1u, 1u, 1u, false, true, 0x242u, &dsh_d16) == 0);
    CHECK(dsh_d16.htile_enabled && dsh_d16.z_offset + dsh_d16.z_size <= dsh_d16.htile_offset);
}
#endif

static void test_m15a_custom_border_color(void)
{
    uint32_t srd[4] = { 0 };
    gfx11_sampler_desc_t sd = {
        .min_filter = GFX11_FILTER_NEAREST,
        .mag_filter = GFX11_FILTER_NEAREST,
        .wrap_u = GFX11_WRAP_CLAMP_TO_BORDER,
        .wrap_v = GFX11_WRAP_CLAMP_TO_BORDER,
        .wrap_w = GFX11_WRAP_CLAMP_TO_BORDER,
        .has_wrap_w = true,
        .border_color = GFX11_BORDER_CUSTOM,
        .border_color_ptr = 0x5A3u,
    };
    CHECK(gfx11_make_sampler_srd(srd, &sd) == 0);
    CHECK((srd[3] & (3u << 30)) == GFX11_SAMP_W3_BORDER_COLOR_TYPE(GFX11_TEX_BORDER_REGISTER));
    CHECK(((srd[3] >> 18) & 0xFFFu) == 0x5A3u);

    uint32_t buf[32];
    pm4_cmdbuf_t cb;
    pm4_sim_t sim;
    const uint64_t bc_va = 0x0000800100400000ULL;

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_border_color_base(&cb, bc_va) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_CTX(sim, GFX11_REG_TA_BC_BASE_ADDR, (uint32_t)(bc_va >> 8));
    CHECK_CTX(sim, GFX11_REG_TA_BC_BASE_ADDR_HI, (uint32_t)((bc_va >> 40) & 0xFFu));

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_compute_border_color_base(&cb, bc_va) == 0);
    sim_reset(&sim);
    CHECK(sim_parse(&sim, buf, cb.len_dw));
    CHECK_UCFG(sim, GFX11_REG_TA_CS_BC_BASE_ADDR, (uint32_t)(bc_va >> 8));
    CHECK_UCFG(sim, GFX11_REG_TA_CS_BC_BASE_ADDR_HI, (uint32_t)((bc_va >> 40) & 0xFFu));

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_border_color_base(&cb, 0x1080ULL) == -EINVAL);
    CHECK(cb.err == EINVAL && cb.len_dw == 0u);
    /* Sticky error must not be clobbered or cleared by subsequent valid/invalid calls */
    CHECK(pm4_emit_gfx11_border_color_base(&cb, 0u) == -EINVAL);
    CHECK(cb.err == EINVAL && cb.len_dw == 0u);

    /* Non-canonical 48-bit VA must fail and set sticky EINVAL */
    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_gfx11_border_color_base(&cb, 0x00007FFFFFFFFFFCULL) == -EINVAL);
    CHECK(cb.err == EINVAL && cb.len_dw == 0u);

    /* Pre-existing sticky ENOBUFS must be preserved over EINVAL */
    pm4_init(&cb, buf, 2u);
    CHECK(pm4_emit_gfx11_border_color_base(&cb, 0u) == -ENOBUFS);
    CHECK(cb.err == ENOBUFS);
    CHECK(pm4_emit_gfx11_border_color_base(&cb, 0x1080ULL) == -ENOBUFS);
    CHECK(cb.err == ENOBUFS);

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_compute_border_color_base(&cb, 0x1080ULL) == -EINVAL);
    CHECK(cb.err == EINVAL && cb.len_dw == 0u);
    CHECK(pm4_emit_compute_border_color_base(&cb, 0u) == -EINVAL);
    CHECK(cb.err == EINVAL && cb.len_dw == 0u);

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_compute_border_color_base(&cb, 0x00007FFFFFFFFFFCULL) == -EINVAL);
    CHECK(cb.err == EINVAL && cb.len_dw == 0u);

    pm4_init(&cb, buf, 2u);
    CHECK(pm4_emit_compute_border_color_base(&cb, 0u) == -ENOBUFS);
    CHECK(cb.err == ENOBUFS);
    CHECK(pm4_emit_compute_border_color_base(&cb, 0x1080ULL) == -ENOBUFS);
    CHECK(cb.err == ENOBUFS);

    pm4_init(&cb, buf, 32u);
    CHECK(pm4_emit_compute_border_color_base(&cb, 0u) == 0 && cb.len_dw == 4u);
}

int main(void)
{
    test_low_level_emitters();
    test_flush_cb_db();
    test_preamble();
    test_viewport_scissor();
    test_color_target0();
    test_ngg_and_ps_and_draw();
    test_image_and_sampler_srd();
    test_m15a_custom_border_color();
    test_blend_state();
    test_draw_indexed();
    test_depth_target_and_state();
    test_tiled_color_and_image_srd();
    test_dcc_cb_and_srd();
    test_rbplus_state();
    test_mrt_0_to_7();
    test_msaa_state_and_depth();
    test_draw_indirect();
    test_image_srd_extended_dims();
#ifdef NINPIA_TEST_COLOR_LAYOUT
    test_ninpia_color_layout_addrlib();
#endif

    if (g_failures != 0) {
        fprintf(stderr, "FAILED with %d errors\n", g_failures);
        return 1;
    }
    printf("PASS: test_gfx_pm4_unit (all checks passed, ASan+UBSan clean)\n");
    return 0;
}
