#ifndef NINPIA_VCN_AVC_ENC_H
#define NINPIA_VCN_AVC_ENC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOSurface/IOSurface.h>
#include "ninpia_vcn_client.h"

/*
 * Native AMD VCN 4.0.2 (Phoenix / Radeon 780M) H.264 Hardware Encoder
 * Unified Queue (SQ) engine_type = RADEON_VCN_ENGINE_TYPE_ENCODE (2)
 * Cross-verified against Mesa radeon_vcn_enc_{1_2,2_0,3_0,4_0}.c & Apple AMDRadeonVADriver2.
 */

/* Unified Queue header constants (ac_vcn.h) */
#define NINPIA_VCN_SQ_SIGNATURE_SIZE       0x00000010u
#define NINPIA_VCN_SQ_SIGNATURE            0x30000002u
#define NINPIA_VCN_SQ_ENGINE_INFO_SIZE     0x00000010u
#define NINPIA_VCN_SQ_ENGINE_INFO          0x30000001u
#define NINPIA_VCN_ENGINE_TYPE_ENCODE      0x00000002u

/* VCN 4.0.2 Firmware interface version (1.11) */
#define NINPIA_RENC_IF_VERSION             ((1u << 16) | 11u)

/* VCN 4.0.2 Encode IB opcodes (ac_vcn_enc.h) */
#define NINPIA_RENC_OP_INITIALIZE          0x01000001u
#define NINPIA_RENC_OP_CLOSE_SESSION       0x01000002u
#define NINPIA_RENC_OP_ENCODE              0x01000003u
#define NINPIA_RENC_OP_INIT_RC             0x01000004u
#define NINPIA_RENC_OP_INIT_RC_VBV         0x01000005u
#define NINPIA_RENC_OP_PRESET_SPEED        0x01000006u
#define NINPIA_RENC_OP_PRESET_BALANCE      0x01000007u
#define NINPIA_RENC_OP_PRESET_QUALITY      0x01000008u

/* VCN 2.0/3.0/4.0 Encode IB param IDs (radeon_vcn_enc_2_0.c / 4_0.c) */
#define NINPIA_RENC_PARAM_SESSION_INFO     0x00000001u
#define NINPIA_RENC_PARAM_TASK_INFO        0x00000002u
#define NINPIA_RENC_PARAM_SESSION_INIT     0x00000003u
#define NINPIA_RENC_PARAM_LAYER_CONTROL    0x00000004u
#define NINPIA_RENC_PARAM_LAYER_SELECT     0x00000005u
#define NINPIA_RENC_PARAM_RC_SESSION_INIT  0x00000006u
#define NINPIA_RENC_PARAM_RC_LAYER_INIT    0x00000007u
#define NINPIA_RENC_PARAM_QUALITY_PARAMS   0x00000009u
#define NINPIA_RENC_PARAM_SLICE_HEADER     0x0000000bu
#define NINPIA_RENC_PARAM_INPUT_FORMAT     0x0000000cu
#define NINPIA_RENC_PARAM_OUTPUT_FORMAT    0x0000000du
#define NINPIA_RENC_PARAM_ENCODE_PARAMS    0x0000000fu
#define NINPIA_RENC_PARAM_INTRA_REFRESH    0x00000010u
#define NINPIA_RENC_PARAM_CTX_BUFFER       0x00000011u
#define NINPIA_RENC_PARAM_BITSTREAM_BUF    0x00000012u
#define NINPIA_RENC_PARAM_FEEDBACK_BUF     0x00000015u
#define NINPIA_RENC_PARAM_ENCODE_LATENCY   0x00000018u
#define NINPIA_RENC_PARAM_RC_PER_PIC_EX    0x0000001du

#define NINPIA_RENC_H264_SLICE_CONTROL     0x00200001u
#define NINPIA_RENC_H264_SPEC_MISC         0x00200002u
#define NINPIA_RENC_H264_ENCODE_PARAMS     0x00200003u
#define NINPIA_RENC_H264_DEBLOCK_FILTER    0x00200004u

/* Slice header template instructions */
#define NINPIA_RENC_HDR_END                0x00000000u
#define NINPIA_RENC_HDR_COPY               0x00000001u
#define NINPIA_RENC_H264_HDR_FIRST_MB      0x00020000u
#define NINPIA_RENC_H264_HDR_QP_DELTA      0x00020001u

#define NINPIA_RENC_PIC_TYPE_B             0u
#define NINPIA_RENC_PIC_TYPE_P             1u
#define NINPIA_RENC_PIC_TYPE_I             2u

#define NINPIA_RENC_MAX_RECON_PICS         34u
#define NINPIA_ENC_WORK_BO_SIZE            (64u * 1024u)
#define NINPIA_ENC_IB_OFF                  0x0000u
#define NINPIA_ENC_FB_OFF                  0x8000u
#define NINPIA_ENC_BS_BO_SIZE              (4u * 1024u * 1024u)

static inline uint32_t ninpia_enc_align(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

/* ---------- Bitstream writer (supports both byte output for SPS/PPS & BE-DWORD output for VCN slice header) ---------- */
typedef struct NinpiaBitWriter {
    uint8_t  *byte_buf;
    uint32_t  byte_cap;
    uint32_t  byte_len;
    uint32_t *dw_buf;
    uint32_t  dw_cap;
    uint32_t  dw_idx;
    uint32_t  byte_in_dw;
    uint32_t  shifter;
    uint32_t  bits_in_shifter;
    uint32_t  bits_output;
    uint32_t  num_zeros;
    int       epb; /* emulation prevention enabled */
    int       dw_mode;
} NinpiaBitWriter;

static inline void ninpia_bw_init_bytes(NinpiaBitWriter *bw, uint8_t *buf, uint32_t cap) {
    memset(bw, 0, sizeof(*bw));
    bw->byte_buf = buf;
    bw->byte_cap = cap;
    bw->dw_mode = 0;
}

static inline void ninpia_bw_init_dwords(NinpiaBitWriter *bw, uint32_t *buf, uint32_t cap_dw) {
    memset(bw, 0, sizeof(*bw));
    bw->dw_buf = buf;
    bw->dw_cap = cap_dw;
    bw->dw_mode = 1;
}

static inline void ninpia_bw_set_epb(NinpiaBitWriter *bw, int en) {
    if (en != bw->epb) {
        bw->epb = en;
        bw->num_zeros = 0;
    }
}

static inline void ninpia_bw_emit_raw_byte(NinpiaBitWriter *bw, uint8_t b) {
    if (!bw->dw_mode) {
        if (bw->byte_len < bw->byte_cap) bw->byte_buf[bw->byte_len++] = b;
    } else {
        static const uint32_t shifts[4] = { 24u, 16u, 8u, 0u };
        if (bw->dw_idx < bw->dw_cap) {
            if (bw->byte_in_dw == 0) bw->dw_buf[bw->dw_idx] = 0;
            bw->dw_buf[bw->dw_idx] |= ((uint32_t)b) << shifts[bw->byte_in_dw];
        }
        bw->byte_in_dw++;
        if (bw->byte_in_dw >= 4) {
            bw->byte_in_dw = 0;
            bw->dw_idx++;
        }
    }
}

static inline void ninpia_bw_emit_byte(NinpiaBitWriter *bw, uint8_t b) {
    if (bw->epb) {
        if (bw->num_zeros >= 2 && b <= 0x03u) {
            ninpia_bw_emit_raw_byte(bw, 0x03u);
            bw->bits_output += 8u;
            bw->num_zeros = 0;
        }
        bw->num_zeros = (b == 0) ? (bw->num_zeros + 1u) : 0u;
    }
    ninpia_bw_emit_raw_byte(bw, b);
}

static inline void ninpia_bw_bits(NinpiaBitWriter *bw, uint32_t val, uint32_t nbits) {
    while (nbits > 0) {
        uint32_t mask = (nbits >= 32u) ? 0xFFFFFFFFu : ((1u << nbits) - 1u);
        uint32_t v = val & mask;
        uint32_t space = 32u - bw->bits_in_shifter;
        uint32_t take = (nbits > space) ? space : nbits;
        if (take < nbits) v >>= (nbits - take);
        bw->shifter |= v << (32u - bw->bits_in_shifter - take);
        nbits -= take;
        bw->bits_in_shifter += take;
        while (bw->bits_in_shifter >= 8u) {
            uint8_t b = (uint8_t)(bw->shifter >> 24);
            bw->shifter <<= 8;
            ninpia_bw_emit_byte(bw, b);
            bw->bits_in_shifter -= 8u;
            bw->bits_output += 8u;
        }
    }
}

static inline void ninpia_bw_ue(NinpiaBitWriter *bw, uint32_t val) {
    uint32_t code = val + 1u;
    uint32_t t = code;
    uint32_t leading = 0;
    while (t > 1u) { t >>= 1; leading++; }
    ninpia_bw_bits(bw, code, (leading << 1) + 1u);
}

static inline void ninpia_bw_se(NinpiaBitWriter *bw, int32_t val) {
    uint32_t mapped = (val <= 0) ? (uint32_t)(-val * 2) : (uint32_t)(val * 2 - 1);
    ninpia_bw_ue(bw, mapped);
}

static inline void ninpia_bw_rbsp_trailing(NinpiaBitWriter *bw) {
    ninpia_bw_bits(bw, 1u, 1u);
    uint32_t rem = (32u - bw->bits_in_shifter) & 7u;
    if (rem) ninpia_bw_bits(bw, 0u, rem);
}

/* Matches Mesa radeon_enc_flush_headers: finishes partial byte & advances to next 32-bit DWORD */
static inline void ninpia_bw_flush_dw_seg(NinpiaBitWriter *bw) {
    if (bw->bits_in_shifter != 0) {
        uint8_t b = (uint8_t)(bw->shifter >> 24);
        ninpia_bw_emit_byte(bw, b);
        bw->bits_output += bw->bits_in_shifter;
        bw->shifter = 0;
        bw->bits_in_shifter = 0;
        bw->num_zeros = 0;
    }
    if (bw->dw_mode && bw->byte_in_dw > 0) {
        bw->dw_idx++;
        bw->byte_in_dw = 0;
    }
}

/* ---------- VCN 4.0.2 Unified Queue Encode IB builder ---------- */
typedef struct NinpiaEncIb {
    uint32_t *buf;
    uint32_t  cdw;
    uint32_t *sq_checksum;
    uint32_t *sq_total_dw;
    uint32_t *sq_engine_bytes;
    uint32_t *pkt_begin;
    uint32_t *task_size_ptr;
    uint32_t  total_task_size;
} NinpiaEncIb;

static inline void ninpia_ib_init(NinpiaEncIb *ib, uint32_t *buf) {
    memset(ib, 0, sizeof(*ib));
    ib->buf = buf;
    /* SQ signature (4 DW) */
    ib->buf[ib->cdw++] = NINPIA_VCN_SQ_SIGNATURE_SIZE;
    ib->buf[ib->cdw++] = NINPIA_VCN_SQ_SIGNATURE;
    ib->sq_checksum    = &ib->buf[ib->cdw++];
    *ib->sq_checksum   = 0;
    ib->sq_total_dw    = &ib->buf[ib->cdw++];
    *ib->sq_total_dw   = 0;
    /* SQ engine info (4 DW) */
    ib->buf[ib->cdw++] = NINPIA_VCN_SQ_ENGINE_INFO_SIZE;
    ib->buf[ib->cdw++] = NINPIA_VCN_SQ_ENGINE_INFO;
    ib->buf[ib->cdw++] = NINPIA_VCN_ENGINE_TYPE_ENCODE;
    ib->sq_engine_bytes = &ib->buf[ib->cdw++];
    *ib->sq_engine_bytes = 0;
}

static inline void ninpia_ib_pkt_begin(NinpiaEncIb *ib, uint32_t cmd) {
    ib->pkt_begin = &ib->buf[ib->cdw++];
    ib->buf[ib->cdw++] = cmd;
}

static inline void ninpia_ib_u32(NinpiaEncIb *ib, uint32_t v) {
    ib->buf[ib->cdw++] = v;
}

static inline void ninpia_ib_addr(NinpiaEncIb *ib, uint64_t va) {
    ib->buf[ib->cdw++] = (uint32_t)(va >> 32);
    ib->buf[ib->cdw++] = (uint32_t)(va & 0xFFFFFFFFu);
}

static inline void ninpia_ib_pkt_end(NinpiaEncIb *ib, int count_in_task) {
    uint32_t bytes = (uint32_t)((&ib->buf[ib->cdw] - ib->pkt_begin) * 4u);
    *ib->pkt_begin = bytes;
    if (count_in_task) ib->total_task_size += bytes;
}

static inline uint32_t ninpia_ib_finish(NinpiaEncIb *ib) {
    if (ib->task_size_ptr) *ib->task_size_ptr = ib->total_task_size;
    uint32_t size_in_dw = (uint32_t)(&ib->buf[ib->cdw] - ib->sq_total_dw - 1);
    *ib->sq_total_dw = size_in_dw;
    *ib->sq_engine_bytes = size_in_dw * 4u;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < size_in_dw; i++) sum += ib->sq_checksum[2u + i];
    *ib->sq_checksum = sum;
    return ib->cdw * 4u;
}

/* ---------- Per-slot DPB metadata & encoder session ---------- */
typedef struct NinpiaEncSlotInfo {
    uint32_t valid;
    uint32_t pic_type;
    uint32_t is_long_term;
    int32_t  poc;
    uint32_t frame_num;
} NinpiaEncSlotInfo;

typedef struct NinpiaVcnAvcEncSession {
    int            initialized;
    uint32_t       width;
    uint32_t       height;
    uint32_t       aligned_w;
    uint32_t       aligned_h;
    uint32_t       in_pitch;
    uint32_t       in_chroma_off;
    uint32_t       rec_pitch;
    uint32_t       rec_h;
    uint32_t       num_recon;
    uint32_t       colloc_off;
    uint32_t       profile_idc;
    uint32_t       level_idc;
    uint32_t       cabac_enable;
    uint32_t       b_pic_enabled;
    uint32_t       rc_method;
    uint32_t       target_bitrate;
    uint32_t       peak_bitrate;
    uint32_t       fps_num;
    uint32_t       fps_den;
    uint32_t       vbv_size;
    uint32_t       preset_op;
    uint32_t       task_id;
    uint32_t       ext_ring_wptr;
    NinpiaEncSlotInfo slots[16];
    NinpiaVcnBo       session_bo;
    NinpiaVcnBo       dpb_bo;
    NinpiaVcnBo       input_bo;
    NinpiaVcnBo       bs_bo;
    NinpiaVcnBo       work_bo;
} NinpiaVcnAvcEncSession;

static inline void ninpia_vcn_avc_enc_destroy(NinpiaVcnClient *c, NinpiaVcnAvcEncSession *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        NinpiaEncIb ib;
        ninpia_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + NINPIA_ENC_IB_OFF));
        ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INFO);
        ninpia_ib_u32(&ib, NINPIA_RENC_IF_VERSION);
        ninpia_ib_addr(&ib, s->session_bo.gpu_va);
        ninpia_ib_u32(&ib, 0u);
        ninpia_ib_pkt_end(&ib, 0);

        ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_TASK_INFO);
        ib.task_size_ptr = &ib.buf[ib.cdw++];
        ninpia_ib_u32(&ib, ++s->task_id);
        ninpia_ib_u32(&ib, 0u);
        ninpia_ib_pkt_end(&ib, 1);

        ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_CLOSE_SESSION);
        ninpia_ib_pkt_end(&ib, 1);

        uint32_t ib_bytes = ninpia_ib_finish(&ib);
        __sync_synchronize();
        ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_ENC_IB_OFF, ib_bytes, NULL);
    }
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->bs_bo);
    ninpia_vcn_bo_free(c, &s->input_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
}

static inline int ninpia_vcn_avc_enc_init(
    NinpiaVcnClient *c, NinpiaVcnAvcEncSession *s,
    uint32_t w, uint32_t h, uint32_t profile_idc, uint32_t level_idc,
    uint32_t cabac_enable, uint32_t constrained_intra, uint32_t num_refs,
    uint32_t init_qp)
{
    if (!c || !c->conn || !(c->info_flags & NINPIAN_INFO_VCN)) return -1;
    if (profile_idc == 0) profile_idc = 100u; /* High */
    if (level_idc == 0) level_idc = 41u;
    if (num_refs < 2u) num_refs = 2u;
    if (num_refs > 15u) num_refs = 15u;
    if (init_qp < 10u || init_qp > 51u) init_qp = 26u;
    uint32_t want_recon = num_refs + 2u;
    if (want_recon > 16u) want_recon = 16u;
    if (s->initialized && s->width == w && s->height == h && s->num_recon >= want_recon) return 0;
    if (s->initialized) ninpia_vcn_avc_enc_destroy(c, s);
    memset(s, 0, sizeof(*s));

    s->width = w;
    s->height = h;
    s->aligned_w = ninpia_enc_align(w, 16u);
    s->aligned_h = ninpia_enc_align(h, 16u);
    s->in_pitch = ninpia_enc_align(w, 256u);
    s->in_chroma_off = s->in_pitch * s->aligned_h;
    s->rec_pitch = ninpia_enc_align(w, 256u);
    s->rec_h = ninpia_enc_align(h, 64u);
    s->num_recon = num_refs + 2u;
    if (s->num_recon > 16u) s->num_recon = 16u;
    s->profile_idc = profile_idc;
    s->level_idc = level_idc;
    s->cabac_enable = cabac_enable ? 1u : 0u;
    s->b_pic_enabled = (profile_idc >= 77u) ? 1u : 0u;
    s->rc_method = 0u; /* RENCODE_RATE_CONTROL_METHOD_NONE (CQP) — preserves AppleGVA per-frame QP */
    {
        const NinpiaVcnRcPlan rcp = ninpia_vcn_compute_rc_plan(w, h, 0u, 0u, 30u, true, /*is_av1=*/false);
        s->target_bitrate = rcp.target_bps;
        s->peak_bitrate   = rcp.peak_bps;
        s->fps_num        = 30u;
        s->fps_den        = 1u;
        s->vbv_size       = rcp.vbv_size;
        s->preset_op      = NINPIA_RENC_OP_PRESET_SPEED;
        const char *env_preset = getenv("NINPIA_VCN_ENC_PRESET");
        if (env_preset) {
            if (strcmp(env_preset, "balance") == 0)      s->preset_op = NINPIA_RENC_OP_PRESET_BALANCE;
            else if (strcmp(env_preset, "quality") == 0) s->preset_op = NINPIA_RENC_OP_PRESET_QUALITY;
        }
    }

    uint32_t rec_luma_sz = s->rec_pitch * s->rec_h;
    uint32_t rec_chroma_sz = s->rec_pitch * (s->rec_h / 2u);
    uint32_t rec_frame_sz = ninpia_enc_align(rec_luma_sz + rec_chroma_sz, 4096u);
    s->colloc_off = rec_frame_sz * s->num_recon;
    uint32_t colloc_sz = ninpia_enc_align(((s->aligned_w / 16u) * (s->aligned_h / 16u)) * 64u + 65536u, 4096u);
    uint32_t dpb_total = ninpia_enc_align(s->colloc_off + colloc_sz, 4096u);
    uint32_t input_total = ninpia_enc_align(s->in_chroma_off + (s->in_pitch * (s->aligned_h / 2u)), 4096u);

    if (ninpia_vcn_bo_alloc(c, 128u * 1024u, &s->session_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, dpb_total, &s->dpb_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, input_total, &s->input_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, NINPIA_ENC_BS_BO_SIZE, &s->bs_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, NINPIA_ENC_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->session_bo.cpu_ptr, 0, s->session_bo.size);
    memset(s->work_bo.cpu_ptr, 0, NINPIA_ENC_WORK_BO_SIZE);

    /* Emit VCN 4.0.2 session initialization IB (exact match to Mesa radeon_vcn_enc_4_0.c begin()) */
    NinpiaEncIb ib;
    ninpia_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + NINPIA_ENC_IB_OFF));

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INFO);
    ninpia_ib_u32(&ib, NINPIA_RENC_IF_VERSION);
    ninpia_ib_addr(&ib, s->session_bo.gpu_va);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 0);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    ninpia_ib_u32(&ib, ++s->task_id);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_INITIALIZE);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INIT);
    ninpia_ib_u32(&ib, 1u); /* RENCODE_ENCODE_STANDARD_H264 */
    ninpia_ib_u32(&ib, s->aligned_w);
    ninpia_ib_u32(&ib, s->aligned_h);
    ninpia_ib_u32(&ib, s->aligned_w - s->width);
    ninpia_ib_u32(&ib, s->aligned_h - s->height);
    ninpia_ib_u32(&ib, 0u); /* pre_encode_mode */
    ninpia_ib_u32(&ib, 0u); /* pre_encode_chroma_enabled */
    ninpia_ib_u32(&ib, 0u); /* slice_output_enabled */
    ninpia_ib_u32(&ib, 0u); /* display_remote */
    ninpia_ib_u32(&ib, 0u); /* VCN4 extra 0 */
    ninpia_ib_pkt_end(&ib, 1);

    uint32_t num_mbs = (s->aligned_w / 16u) * (s->aligned_h / 16u);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_H264_SLICE_CONTROL);
    ninpia_ib_u32(&ib, 0u); /* FIXED_MBS */
    ninpia_ib_u32(&ib, num_mbs);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_H264_SPEC_MISC);
    ninpia_ib_u32(&ib, constrained_intra ? 1u : 0u);
    ninpia_ib_u32(&ib, s->cabac_enable);
    ninpia_ib_u32(&ib, 0u); /* cabac_init_idc */
    ninpia_ib_u32(&ib, 1u); /* half_pel */
    ninpia_ib_u32(&ib, 1u); /* quarter_pel */
    ninpia_ib_u32(&ib, s->profile_idc);
    ninpia_ib_u32(&ib, s->level_idc);
    ninpia_ib_u32(&ib, s->b_pic_enabled);
    ninpia_ib_u32(&ib, 0u); /* weighted_bipred_idc */
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_H264_DEBLOCK_FILTER);
    ninpia_ib_u32(&ib, 0u); /* enable deblocking */
    ninpia_ib_u32(&ib, 0u); /* alpha */
    ninpia_ib_u32(&ib, 0u); /* beta */
    ninpia_ib_u32(&ib, 0u); /* cb_qp */
    ninpia_ib_u32(&ib, 0u); /* cr_qp */
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_CONTROL);
    ninpia_ib_u32(&ib, 1u);
    ninpia_ib_u32(&ib, 1u);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_SESSION_INIT);
    ninpia_ib_u32(&ib, s->rc_method);
    ninpia_ib_u32(&ib, 64u); /* vbv_buffer_level */
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_QUALITY_PARAMS);
    ninpia_ib_u32(&ib, 0u); /* vbaq_mode */
    ninpia_ib_u32(&ib, 0u); /* scene_change_sensitivity */
    ninpia_ib_u32(&ib, 0u); /* scene_change_min_idr_interval */
    ninpia_ib_u32(&ib, 0u); /* two_pass_search_center_map_mode */
    ninpia_ib_u32(&ib, 0u); /* vbaq_strength */
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_ENCODE_LATENCY);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_SELECT);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    uint32_t avg_bits = (uint32_t)(((uint64_t)s->target_bitrate * s->fps_den) / s->fps_num);
    uint32_t peak_bits = (uint32_t)(((uint64_t)s->peak_bitrate * s->fps_den) / s->fps_num);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_LAYER_INIT);
    ninpia_ib_u32(&ib, s->target_bitrate);
    ninpia_ib_u32(&ib, s->peak_bitrate);
    ninpia_ib_u32(&ib, s->fps_num);
    ninpia_ib_u32(&ib, s->fps_den);
    ninpia_ib_u32(&ib, s->vbv_size);
    ninpia_ib_u32(&ib, avg_bits);
    ninpia_ib_u32(&ib, peak_bits);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_SELECT);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_PER_PIC_EX);
    ninpia_ib_u32(&ib, init_qp); /* qp_i */
    ninpia_ib_u32(&ib, init_qp); /* qp_p */
    ninpia_ib_u32(&ib, init_qp); /* qp_b */
    ninpia_ib_u32(&ib, 0u);      /* min_qp_i */
    ninpia_ib_u32(&ib, 51u);     /* max_qp_i */
    ninpia_ib_u32(&ib, 0u);      /* min_qp_p */
    ninpia_ib_u32(&ib, 51u);     /* max_qp_p */
    ninpia_ib_u32(&ib, 0u);      /* min_qp_b */
    ninpia_ib_u32(&ib, 51u);     /* max_qp_b */
    ninpia_ib_u32(&ib, 0u);      /* max_au_size_i */
    ninpia_ib_u32(&ib, 0u);      /* max_au_size_p */
    ninpia_ib_u32(&ib, 0u);      /* max_au_size_b */
    ninpia_ib_u32(&ib, 0u);      /* enabled_filler_data */
    ninpia_ib_u32(&ib, 0u);      /* skip_frame_enable */
    ninpia_ib_u32(&ib, 0u);      /* enforce_hrd */
    ninpia_ib_u32(&ib, 0xFFFFFFFFu);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_INIT_RC);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_INIT_RC_VBV);
    ninpia_ib_pkt_end(&ib, 1);

    uint32_t ib_bytes = ninpia_ib_finish(&ib);
    __sync_synchronize();
    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_ENC_IB_OFF, ib_bytes, NULL);
    if (rc != 0) goto fail;

    s->initialized = 1;
    return 0;

fail:
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->bs_bo);
    ninpia_vcn_bo_free(c, &s->input_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
    return -10;
}

/* ---------- Annex-B SPS & PPS encoders directly from AppleGVA's parsed SPS/PPS structs ---------- */
static inline uint32_t ninpia_avc_encode_sps_nalu(const uint8_t *sps, uint32_t w, uint32_t h,
                                               uint8_t *out, uint32_t cap) {
    NinpiaBitWriter bw;
    ninpia_bw_init_bytes(&bw, out, cap);
    ninpia_bw_set_epb(&bw, 0);
    ninpia_bw_bits(&bw, 0x00000001u, 32u);
    ninpia_bw_bits(&bw, 0x67u, 8u);
    ninpia_bw_set_epb(&bw, 1);

    uint32_t profile_idc = *(const uint32_t *)(sps + 0x04);
    uint32_t c0 = *(const uint32_t *)(sps + 0x08) & 1u;
    uint32_t c1 = *(const uint32_t *)(sps + 0x0c) & 1u;
    uint32_t c2 = *(const uint32_t *)(sps + 0x10) & 1u;
    uint32_t c3 = *(const uint32_t *)(sps + 0x14) & 1u;
    uint32_t res4 = *(const uint32_t *)(sps + 0x20) & 0xfu;
    uint32_t level_idc = *(const uint32_t *)(sps + 0x24);
    uint32_t sps_id = *(const uint32_t *)(sps + 0x28);

    ninpia_bw_bits(&bw, profile_idc, 8u);
    ninpia_bw_bits(&bw, c0, 1u);
    ninpia_bw_bits(&bw, c1, 1u);
    ninpia_bw_bits(&bw, c2, 1u);
    ninpia_bw_bits(&bw, c3, 1u);
    ninpia_bw_bits(&bw, res4, 4u);
    ninpia_bw_bits(&bw, level_idc, 8u);
    ninpia_bw_ue(&bw, sps_id);

    if (profile_idc == 100u || profile_idc == 110u || profile_idc == 122u || profile_idc == 244u ||
        profile_idc == 44u  || profile_idc == 83u  || profile_idc == 86u  || profile_idc == 118u ||
        profile_idc == 128u) {
        uint32_t chroma_fmt = *(const uint32_t *)(sps + 0x2c);
        if (chroma_fmt == 0) chroma_fmt = 1u;
        ninpia_bw_ue(&bw, chroma_fmt);
        if (chroma_fmt == 3u) ninpia_bw_bits(&bw, *(const uint32_t *)(sps + 0x30) & 1u, 1u);
        ninpia_bw_ue(&bw, *(const uint32_t *)(sps + 0x34)); /* bit_depth_luma_minus8 */
        ninpia_bw_ue(&bw, *(const uint32_t *)(sps + 0x38)); /* bit_depth_chroma_minus8 */
        ninpia_bw_bits(&bw, *(const uint32_t *)(sps + 0x3c) & 1u, 1u); /* qpprime_y_zero_transform_bypass */
        ninpia_bw_bits(&bw, 0u, 1u); /* seq_scaling_matrix_present_flag = 0 */
    }

    uint32_t log2_mfn = *(const uint32_t *)(sps + 0x404);
    uint32_t poc_type = *(const uint32_t *)(sps + 0x408);
    ninpia_bw_ue(&bw, log2_mfn);
    ninpia_bw_ue(&bw, poc_type);
    if (poc_type == 0u) {
        ninpia_bw_ue(&bw, *(const uint32_t *)(sps + 0x40c));
    } else if (poc_type == 1u) {
        ninpia_bw_bits(&bw, *(const uint32_t *)(sps + 0x410) & 1u, 1u);
        ninpia_bw_se(&bw, *(const int32_t *)(sps + 0x414));
        ninpia_bw_se(&bw, *(const int32_t *)(sps + 0x418));
        uint32_t n = *(const uint32_t *)(sps + 0x41c);
        ninpia_bw_ue(&bw, n);
        for (uint32_t i = 0; i < n && i < 256u; i++) {
            ninpia_bw_se(&bw, *(const int32_t *)(sps + 0x420 + i * 4u));
        }
    }

    ninpia_bw_ue(&bw, *(const uint32_t *)(sps + 0x820)); /* max_num_ref_frames */
    ninpia_bw_bits(&bw, *(const uint32_t *)(sps + 0x824) & 1u, 1u); /* gaps_in_frame_num_allowed */

    uint32_t mb_w_m1 = *(const uint32_t *)(sps + 0x828);
    uint32_t mb_h_m1 = *(const uint32_t *)(sps + 0x82c);
    if (mb_w_m1 == 0 && w >= 16u) mb_w_m1 = ninpia_enc_align(w, 16u) / 16u - 1u;
    if (mb_h_m1 == 0 && h >= 16u) mb_h_m1 = ninpia_enc_align(h, 16u) / 16u - 1u;
    ninpia_bw_ue(&bw, mb_w_m1);
    ninpia_bw_ue(&bw, mb_h_m1);
    ninpia_bw_bits(&bw, 1u, 1u); /* frame_mbs_only_flag = 1 */
    ninpia_bw_bits(&bw, *(const uint32_t *)(sps + 0x838) & 1u, 1u); /* direct_8x8_inference_flag */

    uint32_t crop_flag = *(const uint32_t *)(sps + 0x83c) & 1u;
    uint32_t crop_l = *(const uint32_t *)(sps + 0x840);
    uint32_t crop_r = *(const uint32_t *)(sps + 0x844);
    uint32_t crop_t = *(const uint32_t *)(sps + 0x848);
    uint32_t crop_b = *(const uint32_t *)(sps + 0x84c);
    if (!crop_flag && ((mb_w_m1 + 1u) * 16u != w || (mb_h_m1 + 1u) * 16u != h)) {
        crop_flag = 1u;
        crop_r = ((mb_w_m1 + 1u) * 16u - w) / 2u;
        crop_b = ((mb_h_m1 + 1u) * 16u - h) / 2u;
    }
    ninpia_bw_bits(&bw, crop_flag, 1u);
    if (crop_flag) {
        ninpia_bw_ue(&bw, crop_l);
        ninpia_bw_ue(&bw, crop_r);
        ninpia_bw_ue(&bw, crop_t);
        ninpia_bw_ue(&bw, crop_b);
    }
    ninpia_bw_bits(&bw, 0u, 1u); /* vui_parameters_present_flag = 0 (clean baseline) */
    ninpia_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

static inline uint32_t ninpia_avc_encode_pps_nalu(const uint8_t *pps, uint8_t *out, uint32_t cap) {
    NinpiaBitWriter bw;
    ninpia_bw_init_bytes(&bw, out, cap);
    ninpia_bw_set_epb(&bw, 0);
    ninpia_bw_bits(&bw, 0x00000001u, 32u);
    ninpia_bw_bits(&bw, 0x68u, 8u);
    ninpia_bw_set_epb(&bw, 1);

    ninpia_bw_ue(&bw, *(const uint32_t *)(pps + 0x04));             /* pps_id */
    ninpia_bw_ue(&bw, *(const uint32_t *)(pps + 0x08));             /* sps_id */
    ninpia_bw_bits(&bw, *(const uint32_t *)(pps + 0x0c) & 1u, 1u);  /* entropy_coding_mode_flag */
    ninpia_bw_bits(&bw, *(const uint32_t *)(pps + 0x10) & 1u, 1u);  /* bottom_field_pic_order */
    ninpia_bw_ue(&bw, 0u);                                          /* num_slice_groups_minus1 */
    ninpia_bw_ue(&bw, *(const uint32_t *)(pps + 0x90));             /* num_ref_idx_l0_default_active_minus1 */
    ninpia_bw_ue(&bw, *(const uint32_t *)(pps + 0x94));             /* num_ref_idx_l1_default_active_minus1 */
    ninpia_bw_bits(&bw, 0u, 1u);                                    /* weighted_pred_flag = 0 (matches VCN slice hdr) */
    ninpia_bw_bits(&bw, 0u, 2u);                                    /* weighted_bipred_idc = 0 (matches VCN spec_misc) */
    ninpia_bw_se(&bw, 0);                                           /* pic_init_qp_minus26 (matching AMDRadeonVADriver2!) */
    ninpia_bw_se(&bw, *(const int32_t *)(pps + 0xa4));              /* pic_init_qs_minus26 */
    ninpia_bw_se(&bw, *(const int32_t *)(pps + 0xa8));              /* chroma_qp_index_offset */
    ninpia_bw_bits(&bw, *(const uint32_t *)(pps + 0xac) & 1u, 1u);  /* deblocking_filter_control_present */
    ninpia_bw_bits(&bw, *(const uint32_t *)(pps + 0xb0) & 1u, 1u);  /* constrained_intra_pred */
    ninpia_bw_bits(&bw, *(const uint32_t *)(pps + 0xb4) & 1u, 1u);  /* redundant_pic_cnt_present */
    ninpia_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

static inline void ninpia_ext_ring_write(uint8_t *ring, uint32_t ring_sz, uint32_t *wptr,
                                      const uint8_t *src, uint32_t len) {
    if (!ring || ring_sz == 0 || !src || len == 0) return;
    uint32_t pos = *wptr % ring_sz;
    uint32_t tail = ring_sz - pos;
    if (len <= tail) {
        memcpy(ring + pos, src, len);
        pos += len;
        if (pos == ring_sz) pos = 0;
    } else {
        memcpy(ring + pos, src, tail);
        uint32_t rem = len - tail;
        if (rem > ring_sz) rem = ring_sz;
        memcpy(ring, src + tail, rem);
        pos = rem % ring_sz;
    }
    *wptr = pos;
}

static inline int ninpia_vcn_avc_enc_frame(
    NinpiaVcnClient *c, NinpiaVcnAvcEncSession *s,
    const void *cmd_params,
    uint8_t *ext_ring_buf, uint32_t ext_ring_size,
    uint32_t *enc_bytes_out, uint32_t *fb_status_out)
{
    if (!c || !s || !cmd_params || !ext_ring_buf || ext_ring_size == 0) return -1;
    uint8_t *cp = (uint8_t *)cmd_params;
    IOSurfaceRef src_surf = *(IOSurfaceRef *)(cp + 0x20);
    const uint8_t *sps = *(const uint8_t *const *)(cp + 0x2f0);
    const uint8_t *pps = *(const uint8_t *const *)(cp + 0x2f8);
    const uint8_t *nal_hdr = *(const uint8_t *const *)(cp + 0x310);
    const uint8_t *const *slices_arr = *(const uint8_t *const *const *)(cp + 0x318);
    const uint8_t *sh = slices_arr ? slices_arr[0] : NULL;
    const uint32_t *new_hdrs = *(const uint32_t *const *)(cp + 0x320);
    const uint32_t *rc_param = *(const uint32_t *const *)(cp + 0x328);
    uint32_t *stats = *(uint32_t **)(cp + 0x330);
    if (!src_surf || !sps || !pps || !sh) return -2;

    uint32_t width = (uint32_t)IOSurfaceGetWidth(src_surf);
    uint32_t height = (uint32_t)IOSurfaceGetHeight(src_surf);
    if (width < 64u || height < 64u || width > 8192u || height > 4320u) return -2;
    if (IOSurfaceGetPlaneCount(src_surf) < 2) return -2;
    uint32_t profile_idc = *(const uint32_t *)(sps + 0x04);
    uint32_t level_idc = *(const uint32_t *)(sps + 0x24);
    uint32_t cabac_enable = *(const uint32_t *)(pps + 0x0c) & 1u;
    uint32_t constrained_intra = *(const uint32_t *)(pps + 0xb0) & 1u;
    uint32_t num_refs = *(const uint32_t *)(sps + 0x820);
    uint32_t frame_qp = rc_param ? rc_param[4] : 26u; /* rc_param + 0x10 */
    if (frame_qp < 10u || frame_qp > 51u) frame_qp = 26u;

    if (ninpia_vcn_avc_enc_init(c, s, width, height, profile_idc, level_idc,
                             cabac_enable, constrained_intra, num_refs, frame_qp) != 0) {
        return -3;
    }

    /* Zero-copy IOSurface input when 256B-aligned, else AVX2 NT streaming upload into input_bo */
    NinpiaVcnZcSurf zc_in;
    memset(&zc_in, 0, sizeof(zc_in));
    if (!ninpia_vcn_zc_begin(c, src_surf, width, height, 1u, /*read_only=*/true, /*allow_sub256=*/false, &zc_in)) {
        if (IOSurfaceLock(src_surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return -4;
        uint8_t *dst_y = (uint8_t *)s->input_bo.cpu_ptr;
        uint8_t *dst_uv = dst_y + s->in_chroma_off;
        const uint8_t *src_y = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(src_surf, 0);
        size_t src_ys = IOSurfaceGetBytesPerRowOfPlane(src_surf, 0);
        size_t src_yh = IOSurfaceGetHeightOfPlane(src_surf, 0);
        const uint8_t *src_uv = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(src_surf, 1);
        size_t src_uvs = IOSurfaceGetBytesPerRowOfPlane(src_surf, 1);
        size_t src_uvh = IOSurfaceGetHeightOfPlane(src_surf, 1);
        uint32_t ch = height / 2u;
        if (!src_y || !src_uv || src_ys < width || src_uvs < width || src_yh < height || src_uvh < ch) {
            IOSurfaceUnlock(src_surf, kIOSurfaceLockReadOnly, NULL);
            return -5;
        }
        ninpia_vcn_copy_plane_nt(dst_y, s->in_pitch, src_y, src_ys, width, height);
        /* Replicate bottom edge if height is not multiple of 16 */
        for (uint32_t r = height; r < s->aligned_h; r++) {
            memcpy(dst_y + (size_t)r * s->in_pitch, dst_y + (size_t)(height - 1u) * s->in_pitch, width);
        }
        uint32_t ach = s->aligned_h / 2u;
        ninpia_vcn_copy_plane_nt(dst_uv, s->in_pitch, src_uv, src_uvs, width, ch);
        for (uint32_t r = ch; r < ach; r++) {
            memcpy(dst_uv + (size_t)r * s->in_pitch, dst_uv + (size_t)(ch - 1u) * s->in_pitch, width);
        }
        IOSurfaceUnlock(src_surf, kIOSurfaceLockReadOnly, NULL);
    }

    /* Determine picture type, IDR, POC, frame_num, DPB slots */
    uint32_t slice_type = *(const uint32_t *)(sh + 0x08);
    static const uint32_t st_map[7] = { 1u, 0u, 2u, 2u, 2u, 1u, 0u };
    uint32_t pic_type = (slice_type <= 6u) ? st_map[slice_type] : NINPIA_RENC_PIC_TYPE_I;
    uint32_t nal_ref_idc = nal_hdr ? *(const uint32_t *)(nal_hdr + 0x08) : ((pic_type == NINPIA_RENC_PIC_TYPE_B) ? 0u : 2u);
    uint32_t nal_unit_type = nal_hdr ? *(const uint32_t *)(nal_hdr + 0x0c) : ((pic_type == NINPIA_RENC_PIC_TYPE_I) ? 5u : 1u);
    int is_idr = (nal_unit_type == 5u);
    int is_ref = (nal_ref_idc != 0u) || is_idr;

    int32_t top_poc = *(const int32_t *)(cp + 0x18);
    int32_t bot_poc = *(const int32_t *)(cp + 0x1c);
    int32_t cur_poc = (top_poc < bot_poc) ? top_poc : bot_poc;
    uint32_t frame_num = *(const uint32_t *)(sh + 0x10);
    uint32_t cur_slot = *(const uint32_t *)(cp + 0x2c);
    if (cur_slot >= s->num_recon) cur_slot %= s->num_recon;

    if (is_idr) {
        memset(s->slots, 0, sizeof(s->slots));
    }

    /* Pick L0 (and L1 for B) reference slot from AppleGVA's DPB array @ cp + 0x30 (stride 0x2c, 16 entries) */
    uint32_t l0_slot = 0xFFFFFFFFu;
    uint32_t l1_slot = 0xFFFFFFFFu;
    if (pic_type == NINPIA_RENC_PIC_TYPE_P || pic_type == NINPIA_RENC_PIC_TYPE_B) {
        int32_t best_l0_score = -0x7fffffff;
        int32_t best_l1_poc = 0x7fffffff;
        uint32_t fallback_slot = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < 16u; i++) {
            const uint8_t *e = cp + 0x30u + i * 0x2cu;
            uint32_t used = *(const uint32_t *)(e + 0x0c);
            uint32_t valid = *(const uint32_t *)(e + 0x10);
            if (!used || !valid) continue;
            uint32_t dslot = *(const uint32_t *)(e + 0x00);
            if (dslot >= s->num_recon) continue;
            int32_t tp = *(const int32_t *)(e + 0x1c);
            int32_t bp = *(const int32_t *)(e + 0x20);
            int32_t epoc = (tp < bp) ? tp : bp;
            uint32_t efn = *(const uint32_t *)(e + 0x14);
            if (fallback_slot == 0xFFFFFFFFu) fallback_slot = dslot;
            if (pic_type == NINPIA_RENC_PIC_TYPE_P) {
                int32_t score = (int32_t)efn;
                if (score > best_l0_score) { best_l0_score = score; l0_slot = dslot; }
            } else {
                if (epoc < cur_poc && epoc > best_l0_score) { best_l0_score = epoc; l0_slot = dslot; }
                if (epoc > cur_poc && epoc < best_l1_poc) { best_l1_poc = epoc; l1_slot = dslot; }
            }
        }
        if (l0_slot == 0xFFFFFFFFu) l0_slot = fallback_slot;
        if (pic_type == NINPIA_RENC_PIC_TYPE_B && l1_slot == 0xFFFFFFFFu) l1_slot = l0_slot;
        /* If no valid ref slot was found at all, fall back to encoding as I frame to avoid GPU hang */
        if (l0_slot == 0xFFFFFFFFu) {
            pic_type = NINPIA_RENC_PIC_TYPE_I;
            l0_slot = 0xFFFFFFFFu;
            l1_slot = 0xFFFFFFFFu;
        }
    }

    /* Build VCN 4.0.2 Encode IB */
    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    uint32_t *fb_ptr = (uint32_t *)(wb + NINPIA_ENC_FB_OFF);
    memset(fb_ptr, 0, 256);

    NinpiaEncIb ib;
    ninpia_ib_init(&ib, (uint32_t *)(wb + NINPIA_ENC_IB_OFF));

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INFO);
    ninpia_ib_u32(&ib, NINPIA_RENC_IF_VERSION);
    ninpia_ib_addr(&ib, s->session_bo.gpu_va);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 0);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    ninpia_ib_u32(&ib, ++s->task_id);
    ninpia_ib_u32(&ib, 1u); /* allowed_max_num_feedbacks = 1 */
    ninpia_ib_pkt_end(&ib, 1);

    /* Per-picture QP */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_SELECT);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_PER_PIC_EX);
    ninpia_ib_u32(&ib, frame_qp);
    ninpia_ib_u32(&ib, frame_qp);
    ninpia_ib_u32(&ib, frame_qp);
    ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 51u);
    ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 51u);
    ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 51u);
    ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 0u);  ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0xFFFFFFFFu);
    ninpia_ib_pkt_end(&ib, 1);

    /* H.264 Slice Header Template (16 DW template + 16x2 DW instructions, exact match to VCN3/4) */
    uint32_t hdr_tpl[16];
    uint32_t inst[16];
    uint32_t inst_bits[16];
    memset(hdr_tpl, 0, sizeof(hdr_tpl));
    memset(inst, 0, sizeof(inst));
    memset(inst_bits, 0, sizeof(inst_bits));
    NinpiaBitWriter shbw;
    ninpia_bw_init_dwords(&shbw, hdr_tpl, 16u);
    ninpia_bw_set_epb(&shbw, 0);

    uint32_t ii = 0, copied = 0;
    /* Segment 0: NAL unit header byte (0x65 IDR / 0x41 ref / 0x01 non-ref) */
    uint8_t nal_byte = is_idr ? 0x65u : (is_ref ? 0x41u : 0x01u);
    ninpia_bw_bits(&shbw, nal_byte, 8u);
    ninpia_bw_flush_dw_seg(&shbw);
    inst[ii] = NINPIA_RENC_HDR_COPY;
    inst_bits[ii] = shbw.bits_output - copied;
    copied = shbw.bits_output;
    ii++;

    /* Instruction: hardware fills first_mb_in_slice */
    inst[ii++] = NINPIA_RENC_H264_HDR_FIRST_MB;

    /* Segment 1: slice_type .. cabac_init_idc */
    if (pic_type == NINPIA_RENC_PIC_TYPE_I)      ninpia_bw_ue(&shbw, 7u); /* I all */
    else if (pic_type == NINPIA_RENC_PIC_TYPE_P) ninpia_bw_ue(&shbw, 5u); /* P all */
    else                                      ninpia_bw_ue(&shbw, 6u); /* B all */

    ninpia_bw_ue(&shbw, *(const uint32_t *)(sh + 0x0c)); /* pic_parameter_set_id */
    uint32_t fn_bits = (*(const uint32_t *)(sps + 0x404)) + 4u;
    if (fn_bits < 4u || fn_bits > 16u) fn_bits = 5u;
    ninpia_bw_bits(&shbw, frame_num, fn_bits);
    if (is_idr) ninpia_bw_ue(&shbw, *(const uint32_t *)(sh + 0x1c)); /* idr_pic_id */
    if (*(const uint32_t *)(sps + 0x408) == 0u) {
        uint32_t poc_bits = (*(const uint32_t *)(sps + 0x40c)) + 4u;
        if (poc_bits < 4u || poc_bits > 16u) poc_bits = 5u;
        ninpia_bw_bits(&shbw, (uint32_t)cur_poc, poc_bits);
    }
    if (pic_type == NINPIA_RENC_PIC_TYPE_B) {
        ninpia_bw_bits(&shbw, *(const uint32_t *)(sh + 0x34) & 1u, 1u); /* direct_spatial_mv_pred */
    }
    if (pic_type == NINPIA_RENC_PIC_TYPE_P || pic_type == NINPIA_RENC_PIC_TYPE_B) {
        ninpia_bw_bits(&shbw, 0u, 1u); /* num_ref_idx_active_override_flag = 0 */
        ninpia_bw_bits(&shbw, 0u, 1u); /* ref_pic_list_modification_flag_l0 = 0 */
        if (pic_type == NINPIA_RENC_PIC_TYPE_B) {
            ninpia_bw_bits(&shbw, 0u, 1u); /* ref_pic_list_modification_flag_l1 = 0 */
        }
    }
    if (is_idr) {
        ninpia_bw_bits(&shbw, 0u, 1u); /* no_output_of_prior_pics */
        ninpia_bw_bits(&shbw, 0u, 1u); /* long_term_reference_flag */
    } else if (is_ref) {
        ninpia_bw_bits(&shbw, 0u, 1u); /* adaptive_ref_pic_marking_mode_flag */
    }
    if (s->cabac_enable && pic_type != NINPIA_RENC_PIC_TYPE_I) {
        ninpia_bw_ue(&shbw, 0u); /* cabac_init_idc = 0 (must match SPEC_MISC_H264!) */
    }
    ninpia_bw_flush_dw_seg(&shbw);
    inst[ii] = NINPIA_RENC_HDR_COPY;
    inst_bits[ii] = shbw.bits_output - copied;
    copied = shbw.bits_output;
    ii++;

    /* Instruction: hardware fills slice_qp_delta */
    inst[ii++] = NINPIA_RENC_H264_HDR_QP_DELTA;

    /* Segment 2: deblocking filter params */
    if (*(const uint32_t *)(pps + 0xac)) {
        uint32_t dblk_idc = *(const uint32_t *)(sh + 0xe00);
        ninpia_bw_ue(&shbw, dblk_idc);
        if (dblk_idc != 1u) {
            ninpia_bw_se(&shbw, *(const int32_t *)(sh + 0xe04));
            ninpia_bw_se(&shbw, *(const int32_t *)(sh + 0xe08));
        }
    }
    ninpia_bw_flush_dw_seg(&shbw);
    if (shbw.bits_output > copied) {
        inst[ii] = NINPIA_RENC_HDR_COPY;
        inst_bits[ii] = shbw.bits_output - copied;
        ii++;
    }
    inst[ii] = NINPIA_RENC_HDR_END;

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SLICE_HEADER);
    for (uint32_t i = 0; i < 16u; i++) ninpia_ib_u32(&ib, hdr_tpl[i]);
    for (uint32_t i = 0; i < 16u; i++) {
        ninpia_ib_u32(&ib, inst[i]);
        ninpia_ib_u32(&ib, inst_bits[i]);
    }
    ninpia_ib_pkt_end(&ib, 1);

    /* ENCODE_PARAMS */
    uint32_t eff_avc_pitch = zc_in.active ? zc_in.layout.pitch_bytes : s->in_pitch;
    uint64_t enc_luma_va   = zc_in.active ? (zc_in.gpu_va + zc_in.layout.luma_off) : s->input_bo.gpu_va;
    uint64_t enc_chroma_va = zc_in.active ? (zc_in.gpu_va + zc_in.layout.chroma_off) : (s->input_bo.gpu_va + s->in_chroma_off);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_ENCODE_PARAMS);
    ninpia_ib_u32(&ib, pic_type);
    ninpia_ib_u32(&ib, NINPIA_ENC_BS_BO_SIZE);
    ninpia_ib_addr(&ib, enc_luma_va);
    ninpia_ib_addr(&ib, enc_chroma_va);
    ninpia_ib_u32(&ib, eff_avc_pitch);
    ninpia_ib_u32(&ib, eff_avc_pitch / 2u); /* chroma pitch in 2-byte UV pairs! (matches Vcn3Encoder::setEncodeParams) */
    ninpia_ib_u32(&ib, 0u); /* LINEAR */
    ninpia_ib_u32(&ib, (pic_type == NINPIA_RENC_PIC_TYPE_I) ? 0xFFFFFFFFu : l0_slot);
    ninpia_ib_u32(&ib, cur_slot);
    ninpia_ib_pkt_end(&ib, 1);

    /* ENCODE_PARAMS_H264 (VCN 3/4 18-DW format) */
    NinpiaEncSlotInfo l0i = (l0_slot < 16u) ? s->slots[l0_slot] : (NinpiaEncSlotInfo){0};
    NinpiaEncSlotInfo l1i = (l1_slot < 16u) ? s->slots[l1_slot] : (NinpiaEncSlotInfo){0};
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_H264_ENCODE_PARAMS);
    ninpia_ib_u32(&ib, 0u); /* FRAME */
    ninpia_ib_u32(&ib, (uint32_t)cur_poc);
    ninpia_ib_u32(&ib, 0u); /* PROGRESSIVE */
    ninpia_ib_u32(&ib, l0i.pic_type);
    ninpia_ib_u32(&ib, l0i.is_long_term);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, (uint32_t)l0i.poc);
    ninpia_ib_u32(&ib, 0xFFFFFFFFu); /* l0_ref1_idx */
    ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, (pic_type == NINPIA_RENC_PIC_TYPE_B) ? l1_slot : 0xFFFFFFFFu);
    ninpia_ib_u32(&ib, l1i.pic_type);
    ninpia_ib_u32(&ib, l1i.is_long_term);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, (uint32_t)l1i.poc);
    ninpia_ib_u32(&ib, is_ref ? 1u : 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* ENCODE_CONTEXT_BUFFER (VCN 4.0 format: 4 DW per slot, LINEAR matching Vcn3Encoder::setContextBufParams) */
    uint32_t rec_luma_sz = s->rec_pitch * s->rec_h;
    uint32_t rec_chroma_sz = s->rec_pitch * (s->rec_h / 2u);
    uint32_t rec_frame_sz = ninpia_enc_align(rec_luma_sz + rec_chroma_sz, 4096u);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_CTX_BUFFER);
    ninpia_ib_addr(&ib, s->dpb_bo.gpu_va);
    ninpia_ib_u32(&ib, 0u); /* RENCODE_REC_SWIZZLE_MODE_LINEAR */
    ninpia_ib_u32(&ib, s->rec_pitch);
    ninpia_ib_u32(&ib, s->rec_pitch);
    ninpia_ib_u32(&ib, s->num_recon);
    for (uint32_t i = 0; i < NINPIA_RENC_MAX_RECON_PICS; i++) {
        if (i < s->num_recon) {
            uint32_t base = i * rec_frame_sz;
            ninpia_ib_u32(&ib, base);
            ninpia_ib_u32(&ib, base + rec_luma_sz);
        } else {
            ninpia_ib_u32(&ib, 0u);
            ninpia_ib_u32(&ib, 0u);
        }
        ninpia_ib_u32(&ib, 0u);
        ninpia_ib_u32(&ib, 0u);
    }
    ninpia_ib_u32(&ib, 0u); /* pre_encode_luma_pitch */
    ninpia_ib_u32(&ib, 0u); /* pre_encode_chroma_pitch */
    for (uint32_t i = 0; i < NINPIA_RENC_MAX_RECON_PICS; i++) {
        ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u);
    }
    ninpia_ib_u32(&ib, 0u); /* pre_enc rgb r/g/b */
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u); /* two_pass_search_center_map_offset */
    ninpia_ib_u32(&ib, s->colloc_off);
    ninpia_ib_pkt_end(&ib, 1);

    /* BITSTREAM_BUFFER */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_BITSTREAM_BUF);
    ninpia_ib_u32(&ib, 0u); /* LINEAR */
    ninpia_ib_addr(&ib, s->bs_bo.gpu_va);
    ninpia_ib_u32(&ib, NINPIA_ENC_BS_BO_SIZE);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* FEEDBACK_BUFFER */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_FEEDBACK_BUF);
    ninpia_ib_u32(&ib, 0u); /* LINEAR */
    ninpia_ib_addr(&ib, s->work_bo.gpu_va + NINPIA_ENC_FB_OFF);
    ninpia_ib_u32(&ib, 16u);
    ninpia_ib_u32(&ib, 40u);
    ninpia_ib_pkt_end(&ib, 1);

    /* INTRA_REFRESH */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_INTRA_REFRESH);
    ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u); ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* INPUT_FORMAT & OUTPUT_FORMAT */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_INPUT_FORMAT);
    ninpia_ib_u32(&ib, 0u); /* BT709 */
    ninpia_ib_u32(&ib, 0u); /* YUV */
    ninpia_ib_u32(&ib, 1u); /* STUDIO */
    ninpia_ib_u32(&ib, 0u); /* 4:2:0 */
    ninpia_ib_u32(&ib, 0u); /* interstitial */
    ninpia_ib_u32(&ib, 0u); /* 8-bit */
    ninpia_ib_u32(&ib, 0u); /* NV12 */
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_OUTPUT_FORMAT);
    ninpia_ib_u32(&ib, 0u); /* BT709 */
    ninpia_ib_u32(&ib, 1u); /* STUDIO */
    ninpia_ib_u32(&ib, 0u); /* interstitial */
    ninpia_ib_u32(&ib, 0u); /* 8-bit */
    ninpia_ib_pkt_end(&ib, 1);

    /* OP_PRESET + OP_ENCODE */
    ninpia_ib_pkt_begin(&ib, s->preset_op ? s->preset_op : NINPIA_RENC_OP_PRESET_SPEED);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_ENCODE);
    ninpia_ib_pkt_end(&ib, 1);

    uint32_t ib_bytes = ninpia_ib_finish(&ib);
    __sync_synchronize();
    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_ENC_IB_OFF, ib_bytes, NULL);
    __sync_synchronize();
    ninpia_vcn_zc_end(c, &zc_in);

    /* Record DPB slot metadata */
    if (is_ref && cur_slot < 16u) {
        s->slots[cur_slot].valid = 1u;
        s->slots[cur_slot].pic_type = pic_type;
        s->slots[cur_slot].is_long_term = 0u;
        s->slots[cur_slot].poc = cur_poc;
        s->slots[cur_slot].frame_num = frame_num;
    }

    uint32_t fb_st = fb_ptr[1];
    uint32_t vcn_bytes = (fb_st && fb_ptr[6] >= fb_ptr[8]) ? (fb_ptr[6] - fb_ptr[8]) : 0u;
    if (fb_status_out) *fb_status_out = fb_st;
    if (rc != 0 || vcn_bytes == 0 || vcn_bytes > NINPIA_ENC_BS_BO_SIZE) {
        if (enc_bytes_out) *enc_bytes_out = vcn_bytes;
        return rc != 0 ? rc : -20;
    }

    /* Assemble Annex-B [SPS][PPS][VCN slice bitstream] into AppleGVA external ring buffer */
    uint8_t sps_buf[256], pps_buf[128];
    uint32_t sps_len = (new_hdrs && new_hdrs[0]) ? ninpia_avc_encode_sps_nalu(sps, width, height, sps_buf, sizeof(sps_buf)) : 0u;
    uint32_t pps_len = (new_hdrs && new_hdrs[1]) ? ninpia_avc_encode_pps_nalu(pps, pps_buf, sizeof(pps_buf)) : 0u;
    if ((uint64_t)sps_len + (uint64_t)pps_len + (uint64_t)vcn_bytes > (uint64_t)ext_ring_size) {
        if (enc_bytes_out) *enc_bytes_out = vcn_bytes;
        return -21;
    }
    uint32_t total_written = 0;
    if (sps_len > 0u) {
        ninpia_ext_ring_write(ext_ring_buf, ext_ring_size, &s->ext_ring_wptr, sps_buf, sps_len);
        total_written += sps_len;
    }
    if (pps_len > 0u) {
        ninpia_ext_ring_write(ext_ring_buf, ext_ring_size, &s->ext_ring_wptr, pps_buf, pps_len);
        total_written += pps_len;
    }
    ninpia_ext_ring_write(ext_ring_buf, ext_ring_size, &s->ext_ring_wptr,
                       (const uint8_t *)s->bs_bo.cpu_ptr, vcn_bytes);
    total_written += vcn_bytes;

    /* Report new ring write pointer and total encoded bits back to AppleGVA (exact match to AVDVcn3AvcEncDataProcessor) */
    *(uint32_t *)(cp + 0x10) = s->ext_ring_wptr;
    if (stats) {
        *(uint32_t *)((uint8_t *)stats + 0x6c) = total_written * 8u;
    }
    if (enc_bytes_out) *enc_bytes_out = total_written;
    return 0;
}

#endif /* NINPIA_VCN_AVC_ENC_H */
