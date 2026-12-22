#ifndef PHX_VCN_AV1_ENC_H
#define PHX_VCN_AV1_ENC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOSurface/IOSurface.h>
#include "phx_vcn_client.h"
#include "phx_vcn_avc_enc.h"
#include "phx_vcn_av1_enc_cdf.h"

/*
 * Native AMD VCN 4.0.2 (Phoenix / Radeon 780M) AV1 (8-bit NV12 & 10-bit P010)
 * Hardware Video Encoder — Unified Queue (SQ) engine_type = ENCODE (2).
 * Cross-verified against Mesa radeon_vcn_enc_4_0.c and ac_vcn_enc.h.
 */

#define RENCODE_ENCODE_STANDARD_AV1                                 2u
#define RENCODE_IB_PARAM_CDF_DEFAULT_TABLE_BUFFER                   0x00000019u
#define RENCODE_AV1_IB_PARAM_SPEC_MISC                              0x00300001u
#define RENCODE_AV1_IB_PARAM_BITSTREAM_INSTRUCTION                  0x00300002u

/* Alias shared VCN 4.0.2 encode IB helpers & IDs from phx_vcn_avc_enc.h */
#define phx_eib_begin_sq(ib, ptr)     phx_ib_init((ib), (ptr))
#define phx_eib_begin_pkg(ib, id)     phx_ib_pkt_begin((ib), (id))
#define phx_eib_u32(ib, v)            phx_ib_u32((ib), (v))
#define phx_eib_addr(ib, va)          phx_ib_addr((ib), (va))
#define phx_eib_end_pkg_notask(ib)    phx_ib_pkt_end((ib), 0)
#define phx_eib_end_pkg(ib)           phx_ib_pkt_end((ib), 1)
#define phx_eib_end_sq(ib)            phx_ib_finish((ib))

#define RENCODE_IB_PARAM_SESSION_INFO                 PHX_RENC_PARAM_SESSION_INFO
#define RENCODE_IB_PARAM_TASK_INFO                    PHX_RENC_PARAM_TASK_INFO
#define RENCODE_IB_PARAM_SESSION_INIT                 PHX_RENC_PARAM_SESSION_INIT
#define RENCODE_IB_PARAM_LAYER_CONTROL                PHX_RENC_PARAM_LAYER_CONTROL
#define RENCODE_IB_PARAM_LAYER_SELECT                 PHX_RENC_PARAM_LAYER_SELECT
#define RENCODE_IB_PARAM_RATE_CONTROL_SESSION_INIT    PHX_RENC_PARAM_RC_SESSION_INIT
#define RENCODE_IB_PARAM_RATE_CONTROL_LAYER_INIT      PHX_RENC_PARAM_RC_LAYER_INIT
#define RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE_EX  PHX_RENC_PARAM_RC_PER_PIC_EX
#define RENCODE_IB_PARAM_QUALITY_PARAMS               PHX_RENC_PARAM_QUALITY_PARAMS
#define RENCODE_IB_PARAM_INPUT_FORMAT                 PHX_RENC_PARAM_INPUT_FORMAT
#define RENCODE_IB_PARAM_OUTPUT_FORMAT                PHX_RENC_PARAM_OUTPUT_FORMAT
#define RENCODE_IB_PARAM_ENCODE_PARAMS                PHX_RENC_PARAM_ENCODE_PARAMS
#define RENCODE_IB_PARAM_ENCODE_CONTEXT_BUFFER        PHX_RENC_PARAM_CTX_BUFFER
#define RENCODE_IB_PARAM_VIDEO_BITSTREAM_BUFFER       PHX_RENC_PARAM_BITSTREAM_BUF
#define RENCODE_IB_PARAM_FEEDBACK_BUFFER              PHX_RENC_PARAM_FEEDBACK_BUF
#define RENCODE_IB_OP_INITIALIZE                      PHX_RENC_OP_INITIALIZE
#define RENCODE_IB_OP_CLOSE_SESSION                   PHX_RENC_OP_CLOSE_SESSION
#define RENCODE_IB_OP_ENCODE                          PHX_RENC_OP_ENCODE
#define RENCODE_IB_OP_INIT_RC                         PHX_RENC_OP_INIT_RC
#define RENCODE_IB_OP_INIT_RC_VBV_BUFFER_LEVEL        PHX_RENC_OP_INIT_RC_VBV
#define RENCODE_IB_OP_SET_SPEED_ENCODING_MODE         PHX_RENC_OP_PRESET_SPEED

/* AV1 Bitstream instructions (Mesa radeon_vcn_enc_4_0.c) */
#define RENCODE_AV1_BS_INST_END                                     0x00000000u
#define RENCODE_AV1_BS_INST_COPY                                    0x00000001u
#define RENCODE_AV1_BS_INST_OBU_START                               0x00000002u
#define RENCODE_AV1_BS_INST_OBU_SIZE                                0x00000003u
#define RENCODE_AV1_BS_INST_OBU_END                                 0x00000004u
#define RENCODE_AV1_BS_INST_ALLOW_HIGH_PRECISION_MV                 0x00000005u
#define RENCODE_AV1_BS_INST_DELTA_LF_PARAMS                         0x00000006u
#define RENCODE_AV1_BS_INST_READ_INTERPOLATION_FILTER               0x00000007u
#define RENCODE_AV1_BS_INST_LOOP_FILTER_PARAMS                      0x00000008u
#define RENCODE_AV1_BS_INST_TILE_INFO                               0x00000009u
#define RENCODE_AV1_BS_INST_QUANTIZATION_PARAMS                     0x0000000Au
#define RENCODE_AV1_BS_INST_DELTA_Q_PARAMS                          0x0000000Bu
#define RENCODE_AV1_BS_INST_CDEF_PARAMS                             0x0000000Cu
#define RENCODE_AV1_BS_INST_READ_TX_MODE                            0x0000000Du
#define RENCODE_AV1_BS_INST_TILE_GROUP_OBU                          0x0000000Eu

#define RENCODE_AV1_OBU_START_TYPE_FRAME                            1u
#define RENCODE_AV1_OBU_START_TYPE_FRAME_HEADER                     2u
#define RENCODE_AV1_OBU_START_TYPE_TILE_GROUP                       3u

#define RENCODE_AV1_OBU_TYPE_SEQUENCE_HEADER                        1u
#define RENCODE_AV1_OBU_TYPE_TEMPORAL_DELIMITER                     2u
#define RENCODE_AV1_OBU_TYPE_FRAME_HEADER                           3u
#define RENCODE_AV1_OBU_TYPE_TILE_GROUP                             4u
#define RENCODE_AV1_OBU_TYPE_FRAME                                  6u

#define RENCODE_AV1_SDB_FRAME_CONTEXT_SIZE                          947200u
#define RENCODE_AV1_FRAME_CONTEXT_CDF_TABLE_SIZE                    22528u
#define RENCODE_AV1_CDEF_ALGORITHM_FRAME_CONTEXT_SIZE               (64u * 8u * 3u)

#define PHX_AV1_ENC_MAX_REC_SLOTS                                   4u

#define PHX_AV1_ENC_WORK_IB_OFF                                     0x000000u
#define PHX_AV1_ENC_WORK_FB_OFF                                     0x004000u
#define PHX_AV1_ENC_WORK_CDF_OFF                                    0x008000u /* 81920 B */
#define PHX_AV1_ENC_WORK_BS_OFF                                     0x020000u
#define PHX_AV1_ENC_WORK_BS_CAP                                     (4u * 1024u * 1024u)
#define PHX_AV1_ENC_WORK_BO_SIZE                                    (PHX_AV1_ENC_WORK_BS_OFF + PHX_AV1_ENC_WORK_BS_CAP)

typedef struct PhxVcnAv1EncSession {
    int       initialized;
    uint32_t  width;
    uint32_t  height;
    uint32_t  aligned_w;      /* align(width, 64) */
    uint32_t  aligned_h;      /* align(height, 16) (or +2 if %8==0 && %16!=0) */
    uint32_t  pad_w;
    uint32_t  pad_h;
    uint32_t  bit_depth;      /* 8 or 10 */
    uint32_t  qp;             /* 1..255 (default 60 = high quality) */
    uint32_t  bitrate;        /* 0 = CQP, >0 = VBR bps */
    uint32_t  fps;
    uint32_t  in_pitch_bytes;
    uint32_t  in_h_aligned;
    uint32_t  in_chroma_off;
    uint32_t  rec_pitch;      /* pixels/elements */
    uint32_t  rec_luma_sz;
    uint32_t  rec_chroma_sz;
    uint32_t  sdb_off;
    uint32_t  rec_luma_off[PHX_AV1_ENC_MAX_REC_SLOTS];
    uint32_t  rec_chroma_off[PHX_AV1_ENC_MAX_REC_SLOTS];
    uint32_t  rec_cdf_off[PHX_AV1_ENC_MAX_REC_SLOTS];
    uint32_t  rec_cdef_off[PHX_AV1_ENC_MAX_REC_SLOTS];
    uint32_t  frame_idx;
    uint32_t  last_ref_slot;
    uint32_t  last_ref_dpb_idx;
    PhxVcnBo  si_bo;
    PhxVcnBo  dpb_bo;
    PhxVcnBo  in_bo;
    PhxVcnBo  work_bo;
} PhxVcnAv1EncSession;

static inline uint32_t phx_av1e_align(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint32_t phx_av1e_value_bits(uint32_t v) {
    uint32_t i = 1u;
    while (v > 1u) { i++; v >>= 1; }
    return i;
}

typedef struct PhxAv1EncBS {
    uint8_t  buf[512];
    uint32_t bitpos;
} PhxAv1EncBS;

static inline void phx_av1e_put_bits(PhxAv1EncBS *bs, uint32_t val, int n) {
    for (int i = n - 1; i >= 0; i--) {
        uint32_t byte_i = bs->bitpos >> 3;
        uint32_t bit_i  = 7u - (bs->bitpos & 7u);
        if (byte_i < sizeof(bs->buf)) {
            if ((val >> i) & 1u) bs->buf[byte_i] |= (uint8_t)(1u << bit_i);
            else                 bs->buf[byte_i] &= (uint8_t)~(1u << bit_i);
        }
        bs->bitpos++;
    }
}

static inline void phx_av1e_byte_align(PhxAv1EncBS *bs) {
    while (bs->bitpos & 7u) phx_av1e_put_bits(bs, 0, 1);
}

/* Emit an AV1 bitstream instruction into IB (exact Mesa radeon_enc_av1_bs_instruction_type format) */
static inline void phx_av1e_emit_inst(PhxEncIb *ib, uint32_t inst) {
    phx_eib_u32(ib, 8u);
    phx_eib_u32(ib, inst);
}

static inline void phx_av1e_emit_obu_start(PhxEncIb *ib, uint32_t start_type) {
    phx_eib_u32(ib, 12u);
    phx_eib_u32(ib, RENCODE_AV1_BS_INST_OBU_START);
    phx_eib_u32(ib, start_type);
}

static inline void phx_av1e_emit_copy(PhxEncIb *ib, const PhxAv1EncBS *bs) {
    if (bs->bitpos == 0u) return;
    uint32_t ndw = (bs->bitpos + 31u) / 32u;
    phx_eib_u32(ib, ndw * 4u + 12u);
    phx_eib_u32(ib, RENCODE_AV1_BS_INST_COPY);
    phx_eib_u32(ib, bs->bitpos);
    for (uint32_t i = 0; i < ndw; i++) {
        uint32_t w = ((uint32_t)bs->buf[i * 4u + 0u] << 24)
                   | ((uint32_t)bs->buf[i * 4u + 1u] << 16)
                   | ((uint32_t)bs->buf[i * 4u + 2u] << 8)
                   | ((uint32_t)bs->buf[i * 4u + 3u]);
        phx_eib_u32(ib, w);
    }
}

static inline void phx_av1e_write_seq_hdr_obu(PhxAv1EncBS *bs, const PhxVcnAv1EncSession *s) {
    /* OBU Header: forbidden=0, type=SEQUENCE_HEADER(1), ext=0, has_size=1, res=0 -> 0x0A */
    phx_av1e_put_bits(bs, 0x0Au, 8);
    uint32_t size_byte_off = bs->bitpos >> 3;
    phx_av1e_put_bits(bs, 0, 16); /* 2-byte LEB128 placeholder */

    /* sequence_header_obu() — matches Mesa radeon_enc_av1_sequence_header() */
    phx_av1e_put_bits(bs, 0, 3);  /* seq_profile = 0 (Main, supports 8-bit & 10-bit 4:2:0) */
    phx_av1e_put_bits(bs, 0, 1);  /* still_picture = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* reduced_still_picture_header = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* timing_info_present_flag = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* initial_display_delay_present_flag = 0 */
    phx_av1e_put_bits(bs, 0, 5);  /* operating_points_cnt_minus_1 = 0 */
    phx_av1e_put_bits(bs, 0, 12); /* operating_point_idc[0] = 0 */
    uint32_t level_idc = (s->aligned_w > 1920u || s->aligned_h > 1080u) ? 13u : 8u; /* 5.1 or 4.0 */
    phx_av1e_put_bits(bs, level_idc, 5);
    if (level_idc > 7u) phx_av1e_put_bits(bs, 0, 1); /* tier = 0 */

    uint32_t w_bits = phx_av1e_value_bits(s->aligned_w - 1u);
    uint32_t h_bits = phx_av1e_value_bits(s->aligned_h - 1u);
    phx_av1e_put_bits(bs, w_bits - 1u, 4);
    phx_av1e_put_bits(bs, h_bits - 1u, 4);
    phx_av1e_put_bits(bs, s->aligned_w - 1u, (int)w_bits);
    phx_av1e_put_bits(bs, s->aligned_h - 1u, (int)h_bits);

    phx_av1e_put_bits(bs, 0, 1);  /* frame_id_numbers_present_flag = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* use_128x128_superblock = 0 (64x64 SB) */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_filter_intra = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_intra_edge_filter = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_interintra_compound = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_masked_compound = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_warped_motion = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_dual_filter = 0 */
    phx_av1e_put_bits(bs, 1, 1);  /* enable_order_hint = 1 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_jnt_comp = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_ref_frame_mvs = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* seq_choose_screen_content_tools = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* seq_force_screen_content_tools = 0 */
    phx_av1e_put_bits(bs, 7, 3);  /* order_hint_bits_minus_1 = 7 (8 bits) */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_superres = 0 */
    phx_av1e_put_bits(bs, 1, 1);  /* enable_cdef = 1 */
    phx_av1e_put_bits(bs, 0, 1);  /* enable_restoration = 0 */

    /* color_config() */
    phx_av1e_put_bits(bs, (s->bit_depth > 8u) ? 1u : 0u, 1); /* high_bitdepth */
    phx_av1e_put_bits(bs, 0, 1);  /* mono_chrome = 0 */
    phx_av1e_put_bits(bs, 1, 1);  /* color_description_present_flag = 1 */
    phx_av1e_put_bits(bs, 1, 8);  /* color_primaries = BT.709 */
    phx_av1e_put_bits(bs, 1, 8);  /* transfer_characteristics = BT.709 */
    phx_av1e_put_bits(bs, 1, 8);  /* matrix_coefficients = BT.709 */
    phx_av1e_put_bits(bs, 0, 1);  /* color_range = limited (video range) */
    phx_av1e_put_bits(bs, 0, 2);  /* chroma_sample_position = UNKNOWN */
    phx_av1e_put_bits(bs, 0, 1);  /* separate_uv_delta_q = 0 */
    phx_av1e_put_bits(bs, 0, 1);  /* film_grain_params_present = 0 */

    /* trailing_one_bit + byte align */
    phx_av1e_put_bits(bs, 1, 1);
    phx_av1e_byte_align(bs);

    uint32_t end_byte = bs->bitpos >> 3;
    uint32_t obu_sz = end_byte - size_byte_off - 2u;
    /* 2-byte fixed LEB128 encoding */
    bs->buf[size_byte_off + 0u] = (uint8_t)((obu_sz & 0x7Fu) | 0x80u);
    bs->buf[size_byte_off + 1u] = (uint8_t)((obu_sz >> 7) & 0x7Fu);
}

static inline void phx_vcn_av1_enc_destroy(PhxVcnClient *c, PhxVcnAv1EncSession *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        PhxEncIb ib;
        phx_eib_begin_sq(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_AV1_ENC_WORK_IB_OFF));
        phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_SESSION_INFO);
        phx_eib_u32(&ib, 0x0001000Bu); /* VCN 4.0 interface version 1.11 */
        phx_eib_addr(&ib, s->si_bo.gpu_va);
        phx_eib_u32(&ib, 0u);
        phx_eib_end_pkg_notask(&ib);

        phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_TASK_INFO);
        ib.task_size_ptr = &ib.buf[ib.cdw++];
        phx_eib_u32(&ib, s->frame_idx + 1000u);
        phx_eib_u32(&ib, 0u);
        phx_eib_end_pkg(&ib);

        phx_eib_begin_pkg(&ib, RENCODE_IB_OP_CLOSE_SESSION);
        phx_eib_end_pkg(&ib);
        uint32_t sz_bytes = phx_eib_end_sq(&ib);
        __sync_synchronize();
        (void)phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_AV1_ENC_WORK_IB_OFF, sz_bytes, NULL);
    }
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->in_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->si_bo);
    memset(s, 0, sizeof(*s));
}

static inline int phx_vcn_av1_enc_init(PhxVcnClient *c, PhxVcnAv1EncSession *s,
                                       uint32_t width, uint32_t height,
                                       uint32_t bit_depth, uint32_t qp,
                                       uint32_t bitrate, uint32_t fps) {
    if (!c || !c->conn || !(c->info_flags & PHXN_INFO_VCN) || !s) return -1;
    if (width < 64u || height < 64u || width > 8192u || height > 4320u) return -1;
    if (bit_depth != 10u) bit_depth = 8u;
    if (qp < 1u) qp = 60u;
    if (qp > 255u) qp = 255u;
    if (fps == 0u) fps = 30u;
    if (s->initialized) phx_vcn_av1_enc_destroy(c, s);
    memset(s, 0, sizeof(*s));

    uint32_t bpp = (bit_depth > 8u) ? 2u : 1u;
    uint32_t aligned_w = phx_av1e_align(width, 64u);
    uint32_t aligned_h = phx_av1e_align(height, 16u);
    /* Mesa radeon_vcn_enc_4_0.c lines 110-111: 1080 (% 8 == 0 && % 16 != 0) uses 1082 if no render_size */
    uint32_t need_render_size = (aligned_w != width || aligned_h != height) ? 1u : 0u;

    /* Linear input BO (256B-aligned stride) */
    uint32_t in_pitch_b   = phx_av1e_align(aligned_w * bpp, 256u);
    uint32_t in_h_aligned = phx_av1e_align(aligned_h, 64u);
    uint32_t in_chroma    = in_pitch_b * in_h_aligned;
    uint32_t in_sz        = phx_av1e_align(in_chroma + in_pitch_b * (in_h_aligned / 2u), 65536u);

    /* DPB BO: SDB intermediate ctx + 4 slots × (luma + chroma + cdf_ctx + cdef_ctx) */
    uint32_t rec_pitch    = phx_av1e_align(aligned_w, 256u);
    uint32_t rec_h        = phx_av1e_align(aligned_h, 64u);
    if (rec_h < 256u) rec_h = 256u;
    uint32_t rec_luma_sz  = phx_av1e_align(rec_pitch * rec_h, 256u) * bpp;
    uint32_t rec_chr_sz   = phx_av1e_align(rec_luma_sz / 2u, 256u);

    uint32_t off = 0u;
    s->sdb_off = off;
    off += phx_av1e_align(RENCODE_AV1_SDB_FRAME_CONTEXT_SIZE, 256u);
    for (uint32_t i = 0; i < PHX_AV1_ENC_MAX_REC_SLOTS; i++) {
        s->rec_luma_off[i]   = off; off += rec_luma_sz;
        s->rec_chroma_off[i] = off; off += rec_chr_sz;
        s->rec_cdf_off[i]    = off; off += phx_av1e_align(RENCODE_AV1_FRAME_CONTEXT_CDF_TABLE_SIZE, 256u);
        s->rec_cdef_off[i]   = off; off += phx_av1e_align(RENCODE_AV1_CDEF_ALGORITHM_FRAME_CONTEXT_SIZE, 256u);
    }
    uint32_t dpb_sz = phx_av1e_align(off, 65536u);

    if (phx_vcn_bo_alloc(c, 128u * 1024u, &s->si_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, dpb_sz,       &s->dpb_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, in_sz,        &s->in_bo) != 0)  goto fail;
    if (phx_vcn_bo_alloc(c, PHX_AV1_ENC_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->si_bo.cpu_ptr, 0, s->si_bo.size);
    memset(s->dpb_bo.cpu_ptr, 0, s->dpb_bo.size);
    memset(s->in_bo.cpu_ptr, 0, s->in_bo.size);
    memset(s->work_bo.cpu_ptr, 0, PHX_AV1_ENC_WORK_BS_OFF);
    /* Upload Mesa VCN 4.0 default AV1 CDF table into work_bo */
    memcpy((uint8_t *)s->work_bo.cpu_ptr + PHX_AV1_ENC_WORK_CDF_OFF,
           rvcn_av1_cdf_default_table, VCN_ENC_AV1_DEFAULT_CDF_SIZE);

    s->width          = width;
    s->height         = height;
    s->aligned_w      = aligned_w;
    s->aligned_h      = aligned_h;
    s->pad_w          = aligned_w - width;
    s->pad_h          = aligned_h - height;
    s->bit_depth      = bit_depth;
    s->qp             = qp;
    s->bitrate        = bitrate;
    s->fps            = fps;
    s->in_pitch_bytes = in_pitch_b;
    s->in_h_aligned   = in_h_aligned;
    s->in_chroma_off  = in_chroma;
    s->rec_pitch      = rec_pitch;
    s->rec_luma_sz    = rec_luma_sz;
    s->rec_chroma_sz  = rec_chr_sz;
    s->frame_idx      = 0u;
    s->last_ref_slot  = 0u;
    s->last_ref_dpb_idx = 0u;
    (void)need_render_size;

    /* Submit BEGIN / INITIALIZE_SESSION IB (VCN 4.0.2 AV1 SQ encode) */
    uint32_t rc_method = (bitrate > 0u) ? 4u : 0u; /* 4=PEAK_CONSTRAINED_VBR, 0=NONE (CQP) */
    uint32_t tgt_bps   = (bitrate > 0u) ? bitrate : 10000000u;
    uint32_t peak_bps  = (bitrate > 0u) ? (bitrate * 3u / 2u) : 15000000u;
    uint32_t vbv_sz    = tgt_bps;

    PhxEncIb ib;
    phx_eib_begin_sq(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_AV1_ENC_WORK_IB_OFF));

    /* 1. SESSION_INFO */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_SESSION_INFO);
    phx_eib_u32(&ib, 0x0001000Bu); /* interface_version 1.11 */
    phx_eib_addr(&ib, s->si_bo.gpu_va);
    phx_eib_u32(&ib, 0u); /* engine_type = ENCODE */
    phx_eib_end_pkg_notask(&ib);

    /* 2. TASK_INFO */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    phx_eib_u32(&ib, 1u); /* task_id */
    phx_eib_u32(&ib, 0u); /* allowed_max_num_feedbacks */
    phx_eib_end_pkg(&ib);

    /* 3. OP_INITIALIZE */
    phx_eib_begin_pkg(&ib, RENCODE_IB_OP_INITIALIZE);
    phx_eib_end_pkg(&ib);

    /* 4. SESSION_INIT (AV1) */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_SESSION_INIT);
    phx_eib_u32(&ib, RENCODE_ENCODE_STANDARD_AV1);
    phx_eib_u32(&ib, s->aligned_w);
    phx_eib_u32(&ib, s->aligned_h);
    phx_eib_u32(&ib, s->pad_w);
    phx_eib_u32(&ib, s->pad_h);
    phx_eib_u32(&ib, 0u); /* pre_encode_mode */
    phx_eib_u32(&ib, 0u); /* pre_encode_chroma_enabled */
    phx_eib_u32(&ib, 0u); /* slice_output_enabled */
    phx_eib_u32(&ib, 0u); /* display_remote */
    phx_eib_u32(&ib, 0u); /* reserved */
    phx_eib_end_pkg(&ib);

    /* 5. AV1 SPEC_MISC */
    phx_eib_begin_pkg(&ib, RENCODE_AV1_IB_PARAM_SPEC_MISC);
    phx_eib_u32(&ib, 0u); /* palette_mode_enable */
    phx_eib_u32(&ib, 0u); /* mv_precision = ALLOW_HIGH_PRECISION */
    phx_eib_u32(&ib, 1u); /* cdef_mode = DEFAULT (1) */
    phx_eib_u32(&ib, 0u); /* disable_cdf_update */
    phx_eib_u32(&ib, 0u); /* disable_frame_end_update_cdf */
    phx_eib_u32(&ib, 1u); /* num_tiles = 1 */
    phx_eib_u32(&ib, 0xFFFFFFFFu);
    phx_eib_u32(&ib, 0xFFFFFFFFu);
    phx_eib_end_pkg(&ib);

    /* 6. LAYER_CONTROL */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_LAYER_CONTROL);
    phx_eib_u32(&ib, 1u);
    phx_eib_u32(&ib, 1u);
    phx_eib_end_pkg(&ib);

    /* 7. RATE_CONTROL_SESSION_INIT */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_RATE_CONTROL_SESSION_INIT);
    phx_eib_u32(&ib, rc_method);
    phx_eib_u32(&ib, 64u); /* vbv_buffer_level */
    phx_eib_end_pkg(&ib);

    /* 8. QUALITY_PARAMS */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_QUALITY_PARAMS);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    /* 9. ENCODE_LATENCY */
    phx_eib_begin_pkg(&ib, PHX_RENC_PARAM_ENCODE_LATENCY);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    /* 10. LAYER_SELECT + RATE_CONTROL_LAYER_INIT */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_LAYER_SELECT);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    uint32_t avg_bits = tgt_bps / fps;
    uint32_t pk_bits  = peak_bps / fps;
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_RATE_CONTROL_LAYER_INIT);
    phx_eib_u32(&ib, tgt_bps);
    phx_eib_u32(&ib, peak_bps);
    phx_eib_u32(&ib, fps);
    phx_eib_u32(&ib, 1u);
    phx_eib_u32(&ib, vbv_sz);
    phx_eib_u32(&ib, avg_bits);
    phx_eib_u32(&ib, pk_bits);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    /* 11. LAYER_SELECT + RATE_CONTROL_PER_PICTURE_EX (VCN 4.0) */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_LAYER_SELECT);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE_EX);
    phx_eib_u32(&ib, qp);  /* qp_i */
    phx_eib_u32(&ib, qp);  /* qp_p */
    phx_eib_u32(&ib, qp);  /* qp_b */
    phx_eib_u32(&ib, 1u);  /* min_qp_i */
    phx_eib_u32(&ib, 255u);/* max_qp_i */
    phx_eib_u32(&ib, 1u);  /* min_qp_p */
    phx_eib_u32(&ib, 255u);/* max_qp_p */
    phx_eib_u32(&ib, 1u);  /* min_qp_b */
    phx_eib_u32(&ib, 255u);/* max_qp_b */
    phx_eib_u32(&ib, 0u);  /* max_au_size_i */
    phx_eib_u32(&ib, 0u);  /* max_au_size_p */
    phx_eib_u32(&ib, 0u);  /* max_au_size_b */
    phx_eib_u32(&ib, 0u);  /* enabled_filler_data */
    phx_eib_u32(&ib, 0u);  /* skip_frame_enable */
    phx_eib_u32(&ib, 0u);  /* enforce_hrd */
    phx_eib_u32(&ib, 0u);  /* qvbr_quality_level */
    phx_eib_end_pkg(&ib);

    /* 12. OP_INIT_RC + OP_INIT_RC_VBV_BUFFER_LEVEL */
    phx_eib_begin_pkg(&ib, RENCODE_IB_OP_INIT_RC);
    phx_eib_end_pkg(&ib);

    phx_eib_begin_pkg(&ib, RENCODE_IB_OP_INIT_RC_VBV_BUFFER_LEVEL);
    phx_eib_end_pkg(&ib);

    uint32_t sz_bytes = phx_eib_end_sq(&ib);
    __sync_synchronize();

    if (phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_AV1_ENC_WORK_IB_OFF, sz_bytes, NULL) != 0) goto fail;
    s->initialized = 1;
    return 0;

fail:
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->in_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->si_bo);
    memset(s, 0, sizeof(*s));
    return -2;
}

static inline int phx_vcn_av1_enc_encode(PhxVcnClient *c, PhxVcnAv1EncSession *s,
                                         const uint8_t *src_y, size_t src_y_stride,
                                         const uint8_t *src_uv, size_t src_uv_stride,
                                         int force_key,
                                         uint8_t *out_bs, uint32_t out_cap,
                                         uint32_t *out_bytes, uint32_t *fb_status_out) {
    if (!c || !s || !s->initialized || !src_y || !src_uv || !out_bs) return -1;

    uint32_t bpp = (s->bit_depth > 8u) ? 2u : 1u;
    uint32_t copy_w = s->width * bpp;
    if (src_y_stride < copy_w || src_uv_stride < copy_w) return -1;
    uint8_t *dst_y  = (uint8_t *)s->in_bo.cpu_ptr;
    uint8_t *dst_uv = dst_y + s->in_chroma_off;
    for (uint32_t r = 0; r < s->height; r++) {
        memcpy(dst_y + (size_t)r * s->in_pitch_bytes, src_y + (size_t)r * src_y_stride, copy_w);
    }
    /* Edge-pad height if height < aligned_h */
    for (uint32_t r = s->height; r < s->aligned_h; r++) {
        memcpy(dst_y + (size_t)r * s->in_pitch_bytes, dst_y + (size_t)(s->height - 1u) * s->in_pitch_bytes, copy_w);
    }
    uint32_t uv_h = (s->height + 1u) / 2u;
    uint32_t uv_al_h = (s->aligned_h + 1u) / 2u;
    for (uint32_t r = 0; r < uv_h; r++) {
        memcpy(dst_uv + (size_t)r * s->in_pitch_bytes, src_uv + (size_t)r * src_uv_stride, copy_w);
    }
    for (uint32_t r = uv_h; r < uv_al_h; r++) {
        memcpy(dst_uv + (size_t)r * s->in_pitch_bytes, dst_uv + (size_t)(uv_h - 1u) * s->in_pitch_bytes, copy_w);
    }

    int is_key = (s->frame_idx == 0u || force_key) ? 1 : 0;
    uint32_t cur_slot = is_key ? 0u : (s->last_ref_slot ^ 1u);
    uint32_t ref_slot = is_key ? 0u : s->last_ref_slot;
    uint32_t order_hint = s->frame_idx & 0xFFu;
    uint32_t refresh_flags = is_key ? 0xFFu : (1u << cur_slot);
    uint32_t ref_frame_idx = s->last_ref_slot; /* virtual slot holding last reconstructed frame */

    uint32_t *fb = (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_AV1_ENC_WORK_FB_OFF);
    memset(fb, 0, 256);

    PhxEncIb ib;
    phx_eib_begin_sq(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_AV1_ENC_WORK_IB_OFF));

    /* 1. SESSION_INFO */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_SESSION_INFO);
    phx_eib_u32(&ib, 0x0001000Bu);
    phx_eib_addr(&ib, s->si_bo.gpu_va);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg_notask(&ib);

    /* 2. TASK_INFO */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    phx_eib_u32(&ib, s->frame_idx + 2u);
    phx_eib_u32(&ib, 1u);
    phx_eib_end_pkg(&ib);

    /* 3. LAYER_SELECT + RATE_CONTROL_PER_PICTURE_EX */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_LAYER_SELECT);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_RATE_CONTROL_PER_PICTURE_EX);
    phx_eib_u32(&ib, s->qp); phx_eib_u32(&ib, s->qp); phx_eib_u32(&ib, s->qp);
    phx_eib_u32(&ib, 1u); phx_eib_u32(&ib, 255u);
    phx_eib_u32(&ib, 1u); phx_eib_u32(&ib, 255u);
    phx_eib_u32(&ib, 1u); phx_eib_u32(&ib, 255u);
    phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    /* 4. AV1 BITSTREAM_INSTRUCTION (TD + [SEQ] + OBU_FRAME{Header + TileGroup}) */
    phx_eib_begin_pkg(&ib, RENCODE_AV1_IB_PARAM_BITSTREAM_INSTRUCTION);
    {
        PhxAv1EncBS bs;
        memset(&bs, 0, sizeof(bs));
        /* Temporal delimiter OBU: 0x12 0x00 */
        phx_av1e_put_bits(&bs, 0x12u, 8);
        phx_av1e_put_bits(&bs, 0x00u, 8);
        if (is_key) phx_av1e_write_seq_hdr_obu(&bs, s);
        phx_av1e_emit_copy(&ib, &bs);

        /* OBU_START(OBU_FRAME) */
        phx_av1e_emit_obu_start(&ib, RENCODE_AV1_OBU_START_TYPE_FRAME);

        /* OBU_FRAME header byte: 0x32 (type=6, ext=0, has_size=1) */
        memset(&bs, 0, sizeof(bs));
        phx_av1e_put_bits(&bs, 0x32u, 8);
        phx_av1e_emit_copy(&ib, &bs);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_OBU_SIZE);

        /* uncompressed_header() part 1 */
        memset(&bs, 0, sizeof(bs));
        phx_av1e_put_bits(&bs, 0, 1); /* show_existing_frame = 0 */
        phx_av1e_put_bits(&bs, is_key ? 0u : 1u, 2); /* frame_type: 0=KEY, 1=INTER */
        phx_av1e_put_bits(&bs, 1, 1); /* show_frame = 1 */
        if (!is_key) phx_av1e_put_bits(&bs, 0, 1); /* error_resilient_mode = 0 */
        phx_av1e_put_bits(&bs, 0, 1); /* disable_cdf_update = 0 */
        phx_av1e_put_bits(&bs, 0, 1); /* frame_size_override_flag = 0 */
        phx_av1e_put_bits(&bs, order_hint, 8); /* order_hint (8 bits) */
        if (!is_key) {
            phx_av1e_put_bits(&bs, 0, 3); /* primary_ref_frame = 0 (LAST_FRAME) */
            phx_av1e_put_bits(&bs, refresh_flags, 8); /* refresh_frame_flags */
            phx_av1e_put_bits(&bs, 0, 1); /* frame_refs_short_signaling = 0 */
            for (int r = 0; r < 7; r++) phx_av1e_put_bits(&bs, ref_frame_idx, 3);
        }
        uint32_t render_diff = (s->aligned_w != s->width || s->aligned_h != s->height) ? 1u : 0u;
        phx_av1e_put_bits(&bs, render_diff, 1);
        if (render_diff) {
            phx_av1e_put_bits(&bs, s->width - 1u, 16);
            phx_av1e_put_bits(&bs, s->height - 1u, 16);
        }
        phx_av1e_emit_copy(&ib, &bs);

        if (!is_key) {
            phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_ALLOW_HIGH_PRECISION_MV);
            phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_READ_INTERPOLATION_FILTER);
            memset(&bs, 0, sizeof(bs));
            phx_av1e_put_bits(&bs, 0, 1); /* is_motion_mode_switchable = 0 */
            phx_av1e_put_bits(&bs, 0, 1); /* disable_frame_end_update_cdf = 0 */
            phx_av1e_emit_copy(&ib, &bs);
        } else {
            memset(&bs, 0, sizeof(bs));
            phx_av1e_put_bits(&bs, 0, 1); /* disable_frame_end_update_cdf = 0 */
            phx_av1e_emit_copy(&ib, &bs);
        }

        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_TILE_INFO);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_QUANTIZATION_PARAMS);

        memset(&bs, 0, sizeof(bs));
        phx_av1e_put_bits(&bs, 0, 1); /* segmentation_enabled = 0 */
        phx_av1e_emit_copy(&ib, &bs);

        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_DELTA_Q_PARAMS);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_DELTA_LF_PARAMS);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_LOOP_FILTER_PARAMS);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_CDEF_PARAMS);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_READ_TX_MODE);

        memset(&bs, 0, sizeof(bs));
        if (!is_key) phx_av1e_put_bits(&bs, 0, 1); /* reference_select = 0 */
        phx_av1e_put_bits(&bs, 0, 1); /* reduced_tx_set = 0 */
        if (!is_key) {
            for (int r = 0; r < 7; r++) phx_av1e_put_bits(&bs, 0, 1); /* global_motion is_global = 0 */
        }
        phx_av1e_emit_copy(&ib, &bs);

        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_TILE_GROUP_OBU);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_OBU_END);
        phx_av1e_emit_inst(&ib, RENCODE_AV1_BS_INST_END);
    }
    phx_eib_end_pkg(&ib);

    /* 5. ENCODE_PARAMS */
    uint32_t luma_pitch_u   = s->in_pitch_bytes / bpp;
    uint32_t chroma_pitch_u = s->in_pitch_bytes / (2u * bpp);
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_ENCODE_PARAMS);
    phx_eib_u32(&ib, is_key ? PHX_RENC_PIC_TYPE_I : PHX_RENC_PIC_TYPE_P);
    phx_eib_u32(&ib, PHX_AV1_ENC_WORK_BS_CAP - 4096u);
    phx_eib_addr(&ib, s->in_bo.gpu_va);
    phx_eib_addr(&ib, s->in_bo.gpu_va + s->in_chroma_off);
    phx_eib_u32(&ib, luma_pitch_u);
    phx_eib_u32(&ib, chroma_pitch_u);
    phx_eib_u32(&ib, 0u); /* LINEAR input */
    phx_eib_u32(&ib, ref_slot);
    phx_eib_u32(&ib, cur_slot);
    phx_eib_end_pkg(&ib);

    /* 6. CDF_DEFAULT_TABLE_BUFFER (lo, hi swapped per Mesa RADEON_ENC_ADDR_SWAP!) */
    uint64_t cdf_va = s->work_bo.gpu_va + PHX_AV1_ENC_WORK_CDF_OFF;
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_CDF_DEFAULT_TABLE_BUFFER);
    phx_eib_u32(&ib, is_key ? 1u : 0u);
    phx_eib_u32(&ib, (uint32_t)(cdf_va & 0xFFFFFFFFu)); /* LO */
    phx_eib_u32(&ib, (uint32_t)(cdf_va >> 32));          /* HI */
    phx_eib_end_pkg(&ib);

    /* 7. ENCODE_CONTEXT_BUFFER (LINEAR swizzle_mode = 0) */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_ENCODE_CONTEXT_BUFFER);
    phx_eib_addr(&ib, s->dpb_bo.gpu_va);
    phx_eib_u32(&ib, 0u); /* LINEAR */
    phx_eib_u32(&ib, s->rec_pitch);
    phx_eib_u32(&ib, s->rec_pitch);
    phx_eib_u32(&ib, PHX_AV1_ENC_MAX_REC_SLOTS);
    for (uint32_t i = 0; i < 34u; i++) {
        if (i < PHX_AV1_ENC_MAX_REC_SLOTS) {
            phx_eib_u32(&ib, s->rec_luma_off[i]);
            phx_eib_u32(&ib, s->rec_chroma_off[i]);
            phx_eib_u32(&ib, s->rec_cdf_off[i]);
            phx_eib_u32(&ib, s->rec_cdef_off[i]);
        } else {
            phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u);
        }
    }
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    for (uint32_t i = 0; i < 34u; i++) {
        phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u);
    }
    phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u); phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, s->sdb_off);
    phx_eib_end_pkg(&ib);

    /* 8. VIDEO_BITSTREAM_BUFFER */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_VIDEO_BITSTREAM_BUFFER);
    phx_eib_u32(&ib, 0u);
    phx_eib_addr(&ib, s->work_bo.gpu_va + PHX_AV1_ENC_WORK_BS_OFF);
    phx_eib_u32(&ib, PHX_AV1_ENC_WORK_BS_CAP);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    /* 9. FEEDBACK_BUFFER */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_FEEDBACK_BUFFER);
    phx_eib_u32(&ib, 0u);
    phx_eib_addr(&ib, s->work_bo.gpu_va + PHX_AV1_ENC_WORK_FB_OFF);
    phx_eib_u32(&ib, 4096u);
    phx_eib_u32(&ib, 40u);
    phx_eib_end_pkg(&ib);

    /* 10. INTRA_REFRESH */
    phx_eib_begin_pkg(&ib, PHX_RENC_PARAM_INTRA_REFRESH);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_end_pkg(&ib);

    /* 11. INPUT_FORMAT (7 dwords!) */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_INPUT_FORMAT);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u); /* STUDIO */
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, (s->bit_depth > 8u) ? 1u : 0u);
    phx_eib_u32(&ib, (s->bit_depth > 8u) ? 1u : 0u);
    phx_eib_end_pkg(&ib);

    /* 12. OUTPUT_FORMAT */
    phx_eib_begin_pkg(&ib, RENCODE_IB_PARAM_OUTPUT_FORMAT);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, 0u);
    phx_eib_u32(&ib, (s->bit_depth > 8u) ? 1u : 0u);
    phx_eib_end_pkg(&ib);

    /* 13. OP_SET_SPEED_ENCODING_MODE + OP_ENCODE */
    phx_eib_begin_pkg(&ib, RENCODE_IB_OP_SET_SPEED_ENCODING_MODE);
    phx_eib_end_pkg(&ib);

    phx_eib_begin_pkg(&ib, RENCODE_IB_OP_ENCODE);
    phx_eib_end_pkg(&ib);

    uint32_t sz_bytes = phx_eib_end_sq(&ib);
    __sync_synchronize();

    int rc = phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_AV1_ENC_WORK_IB_OFF, sz_bytes, NULL);
    __sync_synchronize();
    if (rc != 0) return rc;

    /* VCN 4.0.2 feedback: fb[1]=status, fb[6]-fb[8]=bitstream bytes */
    uint32_t fbst = fb[1];
    uint32_t bsz  = (fbst != 0u && fb[6] >= fb[8]) ? (fb[6] - fb[8]) : 0u;
    if (fb_status_out) *fb_status_out = fbst;
    if (bsz == 0u || bsz > PHX_AV1_ENC_WORK_BS_CAP || bsz > out_cap) {
        if (out_bytes) *out_bytes = bsz;
        return -3;
    }
    memcpy(out_bs, (const uint8_t *)s->work_bo.cpu_ptr + PHX_AV1_ENC_WORK_BS_OFF, bsz);
    if (out_bytes) *out_bytes = bsz;
    phx_vcn_telemetry_ping("ENC", "AV1", s->width, s->height, s->bit_depth);

    s->last_ref_slot = cur_slot;
    s->frame_idx++;
    return 0;
}

static inline int phx_vcn_av1_enc_encode_surf(PhxVcnClient *c, PhxVcnAv1EncSession *s,
                                              IOSurfaceRef surf, int force_key,
                                              uint8_t *out_bs, uint32_t out_cap,
                                              uint32_t *out_bytes, uint32_t *fb_status_out) {
    if (!c || !s || !s->initialized || !surf) return -1;
    if (IOSurfaceGetPlaneCount(surf) < 2) return -1;
    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return -2;
    const uint8_t *yp  = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 0);
    const uint8_t *uvp = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, 1);
    size_t ys  = IOSurfaceGetBytesPerRowOfPlane(surf, 0);
    size_t uvs = IOSurfaceGetBytesPerRowOfPlane(surf, 1);
    size_t yh  = IOSurfaceGetHeightOfPlane(surf, 0);
    size_t uvh = IOSurfaceGetHeightOfPlane(surf, 1);
    uint32_t copy_w = s->width * ((s->bit_depth > 8u) ? 2u : 1u);
    uint32_t need_uvh = (s->height + 1u) / 2u;
    int rc = -2;
    if (yp && uvp && ys >= copy_w && uvs >= copy_w && yh >= s->height && uvh >= need_uvh) {
        rc = phx_vcn_av1_enc_encode(c, s, yp, ys, uvp, uvs, force_key, out_bs, out_cap, out_bytes, fb_status_out);
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    return rc;
}

#endif /* PHX_VCN_AV1_ENC_H */
