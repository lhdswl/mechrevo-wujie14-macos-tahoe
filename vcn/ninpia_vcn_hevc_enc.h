#ifndef NINPIA_VCN_HEVC_ENC_H
#define NINPIA_VCN_HEVC_ENC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOSurface/IOSurface.h>
#include "ninpia_vcn_client.h"
#include "ninpia_vcn_avc_enc.h"

/*
 * Native AMD VCN 4.0.2 (Phoenix / Radeon 780M) HEVC (H.265) Hardware Encoder
 * Unified Queue (SQ) engine_type = RADEON_VCN_ENGINE_TYPE_ENCODE (2)
 * Cross-verified against Mesa radeon_vcn_enc_{1_2,2_0,3_0,4_0}.c,
 * Apple AppleGVAHEVCEncoder.bundle, and AMDRadeonVADriver2.bundle.
 */

#define NINPIA_RENC_STD_HEVC                   0u

/* VCN 2.0/3.0/4.0 HEVC IB param IDs */
#define NINPIA_RENC_HEVC_SLICE_CONTROL         0x00100001u
#define NINPIA_RENC_HEVC_SPEC_MISC             0x00100002u
#define NINPIA_RENC_HEVC_LOOP_FILTER           0x00100003u

/* HEVC slice header template instructions (ac_vcn_enc.h) */
#define NINPIA_RENC_HEVC_HDR_DEP_SLICE_END     0x00010000u
#define NINPIA_RENC_HEVC_HDR_FIRST_SLICE       0x00010001u
#define NINPIA_RENC_HEVC_HDR_SLICE_SEG         0x00010002u
#define NINPIA_RENC_HEVC_HDR_QP_DELTA          0x00010003u
#define NINPIA_RENC_HEVC_HDR_SAO_ENABLE        0x00010004u
#define NINPIA_RENC_HEVC_HDR_LF_ACROSS         0x00010005u

#define NINPIA_HEVC_MAX_SLOTS                  16u

typedef struct NinpiaHevcEncSlotInfo {
    uint32_t valid;
    int32_t  poc;
} NinpiaHevcEncSlotInfo;

typedef struct NinpiaVcnHevcEncSession {
    int                 initialized;
    uint32_t            width;
    uint32_t            height;
    uint32_t            aligned_w;
    uint32_t            aligned_h;
    uint32_t            in_pitch;
    uint32_t            in_chroma_off;
    uint32_t            rec_pitch;
    uint32_t            rec_h;
    uint32_t            num_recon;
    uint32_t            colloc_off;
    uint32_t            bit_depth_minus8; /* 0 = 8-bit Main, 2 = 10-bit Main10 */
    uint32_t            profile_idc;      /* 1 = Main, 2 = Main 10 */
    uint32_t            level_idc;        /* e.g. 120 (4.0), 123 (4.1), 150 (5.0), 153 (5.1) */
    uint32_t            log2_max_poc;     /* 4..16, default 8 */
    uint32_t            target_bitrate;
    uint32_t            peak_bitrate;
    uint32_t            fps_num;
    uint32_t            fps_den;
    uint32_t            vbv_size;
    uint32_t            preset_op;
    uint32_t            task_id;
    uint32_t            ext_ring_wptr;
    uint32_t            stats_compact_flag; /* SetContextParam id=8 val[0] */
    uint32_t            emit_aud_flag;      /* SetContextParam id=8 val[1] */
    uint32_t            last_rec_slot;
    int32_t             last_poc;
    uint32_t            frame_counter;
    NinpiaHevcEncSlotInfo  slots[NINPIA_HEVC_MAX_SLOTS];
    NinpiaVcnBo            session_bo;
    NinpiaVcnBo            dpb_bo;
    NinpiaVcnBo            input_bo;
    NinpiaVcnBo            bs_bo;
    NinpiaVcnBo            work_bo;
} NinpiaVcnHevcEncSession;

static inline void ninpia_vcn_hevc_enc_destroy(NinpiaVcnClient *c, NinpiaVcnHevcEncSession *s) {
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
        (void)ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_ENC_IB_OFF, ib_bytes, NULL);
    }
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->bs_bo);
    ninpia_vcn_bo_free(c, &s->input_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    uint32_t keep_compact = s->stats_compact_flag;
    uint32_t keep_aud     = s->emit_aud_flag;
    memset(s, 0, sizeof(*s));
    s->stats_compact_flag = keep_compact;
    s->emit_aud_flag      = keep_aud;
}

static inline uint32_t ninpia_hevc_pick_level_idc(uint32_t w, uint32_t h) {
    uint64_t px = (uint64_t)w * (uint64_t)h;
    if (px <= 1280ull * 720ull)  return 93u;   /* Level 3.1 */
    if (px <= 1920ull * 1080ull) return 123u;  /* Level 4.1 */
    if (px <= 3840ull * 2160ull) return 153u;  /* Level 5.1 */
    return 180u;                               /* Level 6.0 */
}

static inline int ninpia_vcn_hevc_enc_init(NinpiaVcnClient *c, NinpiaVcnHevcEncSession *s,
                                        uint32_t width, uint32_t height,
                                        uint32_t bit_depth_minus8,
                                        uint32_t log2_max_poc) {
    if (!c || !c->conn || !(c->info_flags & NINPIAN_INFO_VCN) || !s) return -1;
    if (width < 64u || height < 64u || width > 8192u || height > 4320u) return -1;
    if (log2_max_poc < 4u || log2_max_poc > 16u) log2_max_poc = 8u;
    if (bit_depth_minus8 != 0u && bit_depth_minus8 != 2u) bit_depth_minus8 = 0u;

    if (s->initialized && s->width == width && s->height == height &&
        s->bit_depth_minus8 == bit_depth_minus8 && s->log2_max_poc == log2_max_poc) {
        return 0;
    }
    if (s->initialized) ninpia_vcn_hevc_enc_destroy(c, s);

    uint32_t bpp       = (bit_depth_minus8 > 0u) ? 2u : 1u;
    uint32_t aligned_w = ninpia_enc_align(width, 64u);
    uint32_t aligned_h = ninpia_enc_align(height, 16u);
    uint32_t in_pitch  = ninpia_enc_align(width * bpp, 256u);
    /* Mesa radeon_vcn_enc.c: rec_luma_pitch is in pixels (aligned to 256), while luma_size *= 2 for 10-bit */
    uint32_t rec_pitch = ninpia_enc_align(aligned_w, 256u);
    uint32_t rec_h     = ninpia_enc_align(aligned_h, 64u);
    uint32_t num_recon = 8u;

    uint32_t rec_luma_sz   = rec_pitch * rec_h * bpp;
    uint32_t rec_chroma_sz = rec_pitch * (rec_h / 2u) * bpp;
    uint32_t rec_slot_sz   = ninpia_enc_align(rec_luma_sz + rec_chroma_sz, 4096u);
    uint32_t colloc_off    = rec_slot_sz * num_recon;
    uint32_t colloc_sz     = 2u * 1024u * 1024u;
    uint32_t dpb_sz        = ninpia_enc_align(colloc_off + colloc_sz, 65536u);

    uint32_t in_luma_sz    = in_pitch * aligned_h;
    uint32_t in_chroma_sz  = in_pitch * (aligned_h / 2u);
    uint32_t input_sz      = ninpia_enc_align(in_luma_sz + in_chroma_sz, 65536u);

    if (ninpia_vcn_bo_alloc(c, 128u * 1024u, &s->session_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, dpb_sz, &s->dpb_bo) != 0)           goto fail;
    if (ninpia_vcn_bo_alloc(c, input_sz, &s->input_bo) != 0)       goto fail;
    if (ninpia_vcn_bo_alloc(c, NINPIA_ENC_BS_BO_SIZE, &s->bs_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, NINPIA_ENC_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->session_bo.cpu_ptr, 0, s->session_bo.size);
    memset(s->work_bo.cpu_ptr, 0, s->work_bo.size);

    s->width            = width;
    s->height           = height;
    s->aligned_w        = aligned_w;
    s->aligned_h        = aligned_h;
    s->in_pitch         = in_pitch;
    s->in_chroma_off    = in_luma_sz;
    s->rec_pitch        = rec_pitch;
    s->rec_h            = rec_h;
    s->num_recon        = num_recon;
    s->colloc_off       = colloc_off;
    s->bit_depth_minus8 = bit_depth_minus8;
    s->profile_idc      = (bit_depth_minus8 > 0u) ? 2u : 1u;
    s->level_idc        = ninpia_hevc_pick_level_idc(width, height);
    s->log2_max_poc     = log2_max_poc;
    {
        const NinpiaVcnRcPlan rcp = ninpia_vcn_compute_rc_plan(width, height, 0u, 0u, 30u, true, /*is_av1=*/false);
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
    s->task_id          = 0u;
    s->ext_ring_wptr    = 0u;
    s->last_rec_slot    = 0u;
    s->last_poc         = 0;
    s->frame_counter    = 0u;
    memset(s->slots, 0, sizeof(s->slots));

    /* Build VCN 4.0.2 HEVC session init IB (matches Mesa radeon_vcn_enc_{1_2,2_0,3_0,4_0}.c) */
    uint32_t width_in_ctb  = (width  + 63u) / 64u;
    uint32_t height_in_ctb = (height + 63u) / 64u;
    uint32_t num_ctbs      = width_in_ctb * height_in_ctb;

    NinpiaEncIb ib;
    ninpia_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + NINPIA_ENC_IB_OFF));

    /* 1. SESSION_INFO */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INFO);
    ninpia_ib_u32(&ib, NINPIA_RENC_IF_VERSION);
    ninpia_ib_addr(&ib, s->session_bo.gpu_va);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 0);

    /* 2. TASK_INFO */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    ninpia_ib_u32(&ib, ++s->task_id);
    ninpia_ib_u32(&ib, 0u); /* allowed_max_num_feedbacks = 0 for init */
    ninpia_ib_pkt_end(&ib, 1);

    /* 3. OP_INITIALIZE */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_INITIALIZE);
    ninpia_ib_pkt_end(&ib, 1);

    /* 4. SESSION_INIT (HEVC) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INIT);
    ninpia_ib_u32(&ib, NINPIA_RENC_STD_HEVC);
    ninpia_ib_u32(&ib, s->aligned_w);
    ninpia_ib_u32(&ib, s->aligned_h);
    ninpia_ib_u32(&ib, s->aligned_w - s->width);
    ninpia_ib_u32(&ib, s->aligned_h - s->height);
    ninpia_ib_u32(&ib, 0u); /* pre_encode_mode */
    ninpia_ib_u32(&ib, 0u); /* pre_encode_chroma_enabled */
    ninpia_ib_u32(&ib, 0u); /* slice_output_enabled */
    ninpia_ib_u32(&ib, 0u); /* display_remote */
    ninpia_ib_u32(&ib, 0u); /* VCN 4.0 trailing 0 */
    ninpia_ib_pkt_end(&ib, 1);

    /* 5. LAYER_CONTROL */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_CONTROL);
    ninpia_ib_u32(&ib, 1u);
    ninpia_ib_u32(&ib, 1u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 6. SLICE_CONTROL_HEVC (FIXED_CTBS) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_HEVC_SLICE_CONTROL);
    ninpia_ib_u32(&ib, 0u);       /* RENCODE_HEVC_SLICE_CONTROL_MODE_FIXED_CTBS */
    ninpia_ib_u32(&ib, num_ctbs);
    ninpia_ib_u32(&ib, num_ctbs);
    ninpia_ib_pkt_end(&ib, 1);

    /* 7. SPEC_MISC_HEVC (9 dwords for VCN 3.0/4.0) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_HEVC_SPEC_MISC);
    ninpia_ib_u32(&ib, 0u); /* log2_min_luma_coding_block_size_minus3 = 0 (8x8) */
    ninpia_ib_u32(&ib, 1u); /* amp_disabled = 1 */
    ninpia_ib_u32(&ib, 1u); /* strong_intra_smoothing_enabled = 1 */
    ninpia_ib_u32(&ib, 0u); /* constrained_intra_pred_flag = 0 */
    ninpia_ib_u32(&ib, 0u); /* cabac_init_flag = 0 */
    ninpia_ib_u32(&ib, 1u); /* half_pel_enabled = 1 */
    ninpia_ib_u32(&ib, 1u); /* quarter_pel_enabled = 1 */
    ninpia_ib_u32(&ib, 1u); /* transform_skip_discarded = 1 (speed-mode HEVC, matches PPS flag=0) */
    ninpia_ib_u32(&ib, 0u); /* cu_qp_delta_enabled_flag = 0 (VCN 3.0/4.0) */
    ninpia_ib_pkt_end(&ib, 1);

    /* 8. RC_SESSION_INIT (CQP / per-pic QP from caller) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_SESSION_INIT);
    ninpia_ib_u32(&ib, 0u);  /* RENCODE_RATE_CONTROL_METHOD_NONE */
    ninpia_ib_u32(&ib, 64u); /* vbv_buffer_level */
    ninpia_ib_pkt_end(&ib, 1);

    /* 9. LOOP_FILTER_HEVC (7 dwords for VCN 2.0/3.0/4.0) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_HEVC_LOOP_FILTER);
    ninpia_ib_u32(&ib, 1u); /* loop_filter_across_slices_enabled = 1 */
    ninpia_ib_u32(&ib, 0u); /* deblocking_filter_disabled = 0 */
    ninpia_ib_u32(&ib, 0u); /* beta_offset_div2 = 0 */
    ninpia_ib_u32(&ib, 0u); /* tc_offset_div2 = 0 */
    ninpia_ib_u32(&ib, 0u); /* cb_qp_offset = 0 */
    ninpia_ib_u32(&ib, 0u); /* cr_qp_offset = 0 */
    ninpia_ib_u32(&ib, 1u); /* disable_sao = 1 (!sample_adaptive_offset_enabled_flag) */
    ninpia_ib_pkt_end(&ib, 1);

    /* 10. QUALITY_PARAMS */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_QUALITY_PARAMS);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 11. LAYER_SELECT */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_SELECT);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 12. RC_LAYER_INIT */
    uint32_t avg_bits = (uint32_t)(((uint64_t)s->target_bitrate * s->fps_den) / s->fps_num);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_LAYER_INIT);
    ninpia_ib_u32(&ib, s->target_bitrate);
    ninpia_ib_u32(&ib, s->peak_bitrate);
    ninpia_ib_u32(&ib, s->fps_num);
    ninpia_ib_u32(&ib, s->fps_den);
    ninpia_ib_u32(&ib, s->vbv_size);
    ninpia_ib_u32(&ib, avg_bits);
    ninpia_ib_u32(&ib, 0u);          /* max_au_size */
    ninpia_ib_u32(&ib, 0x01010000u); /* qp_delta */
    ninpia_ib_pkt_end(&ib, 1);

    /* 13. RC_PER_PIC_EX (default QP=26) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_PER_PIC_EX);
    ninpia_ib_u32(&ib, 26u); /* qp_i */
    ninpia_ib_u32(&ib, 26u); /* qp_p */
    ninpia_ib_u32(&ib, 26u); /* qp_b */
    ninpia_ib_u32(&ib, 0u);  /* min_qp_i */
    ninpia_ib_u32(&ib, 51u); /* max_qp_i */
    ninpia_ib_u32(&ib, 0u);  /* min_qp_p */
    ninpia_ib_u32(&ib, 51u); /* max_qp_p */
    ninpia_ib_u32(&ib, 0u);  /* min_qp_b */
    ninpia_ib_u32(&ib, 51u); /* max_qp_b */
    ninpia_ib_u32(&ib, 0u);  /* max_au_size_i */
    ninpia_ib_u32(&ib, 0u);  /* max_au_size_p */
    ninpia_ib_u32(&ib, 0u);  /* max_au_size_b */
    ninpia_ib_u32(&ib, 0u);  /* enabled_filler_data */
    ninpia_ib_u32(&ib, 0u);  /* skip_frame_enable */
    ninpia_ib_u32(&ib, 0u);  /* enforce_hrd */
    ninpia_ib_u32(&ib, 0u);  /* qvbr_quality_level */
    ninpia_ib_pkt_end(&ib, 1);

    /* 14. OP_INIT_RC + OP_INIT_RC_VBV + OP_PRESET_SPEED */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_INIT_RC);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_INIT_RC_VBV);
    ninpia_ib_pkt_end(&ib, 1);

    ninpia_ib_pkt_begin(&ib, s->preset_op ? s->preset_op : NINPIA_RENC_OP_PRESET_SPEED);
    ninpia_ib_pkt_end(&ib, 1);

    uint32_t ib_bytes = ninpia_ib_finish(&ib);
    __sync_synchronize();
    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_ENC_IB_OFF, ib_bytes, NULL);
    __sync_synchronize();
    if (rc != 0) goto fail;

    s->initialized = 1;
    return 0;

fail:
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->bs_bo);
    ninpia_vcn_bo_free(c, &s->input_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    return -1;
}

/* ---------- HEVC Annex-B AUD / VPS / SPS / PPS builders (matches Mesa VCN 4.0) ---------- */
static inline uint32_t ninpia_hevc_emit_aud(uint8_t *out, uint32_t cap, uint32_t pic_type) {
    if (cap < 7u) return 0u;
    /* pic_type in HEVC AUD: 0=I, 1=P/I, 2=B/P/I */
    uint8_t pt = (pic_type == NINPIA_RENC_PIC_TYPE_I) ? 0u : ((pic_type == NINPIA_RENC_PIC_TYPE_P) ? 1u : 2u);
    out[0] = 0x00u; out[1] = 0x00u; out[2] = 0x00u; out[3] = 0x01u;
    out[4] = 0x46u; /* nal_unit_type = 35 (AUD_NUT) */
    out[5] = 0x01u; /* nuh_temporal_id_plus1 = 1 */
    out[6] = (uint8_t)((pt << 5) | 0x10u); /* pic_type(3) + rbsp_stop_one_bit(1) + 0000 */
    return 7u;
}

static inline uint32_t ninpia_hevc_emit_vps(const NinpiaVcnHevcEncSession *s, uint8_t *out, uint32_t cap) {
    NinpiaBitWriter bw;
    ninpia_bw_init_bytes(&bw, out, cap);
    ninpia_bw_set_epb(&bw, 0);
    ninpia_bw_bits(&bw, 0x00000001u, 32u);
    ninpia_bw_bits(&bw, 0x4001u, 16u); /* NALU type 32 (VPS_NUT), temporal_id_plus1=1 */
    ninpia_bw_set_epb(&bw, 1);

    ninpia_bw_bits(&bw, 0u, 4u);       /* vps_video_parameter_set_id = 0 */
    ninpia_bw_bits(&bw, 3u, 2u);       /* vps_base_layer_internal_flag=1, available_flag=1 */
    ninpia_bw_bits(&bw, 0u, 6u);       /* vps_max_layers_minus1 = 0 */
    ninpia_bw_bits(&bw, 0u, 3u);       /* vps_max_sub_layers_minus1 = 0 */
    ninpia_bw_bits(&bw, 1u, 1u);       /* vps_temporal_id_nesting_flag = 1 */
    ninpia_bw_bits(&bw, 0xFFFFu, 16u); /* vps_reserved_0xffff_16bits */

    /* profile_tier_level(1, 0) */
    ninpia_bw_bits(&bw, 0u, 2u);              /* general_profile_space = 0 */
    ninpia_bw_bits(&bw, 0u, 1u);              /* general_tier_flag = 0 (Main tier) */
    ninpia_bw_bits(&bw, s->profile_idc, 5u);  /* 1 = Main, 2 = Main 10 */
    ninpia_bw_bits(&bw, (s->profile_idc == 2u) ? 0x20000000u : 0x60000000u, 32u);
    ninpia_bw_bits(&bw, 0xB0000000u, 32u);    /* progressive, non-interlaced, non-packed, frame_only */
    ninpia_bw_bits(&bw, 0u, 16u);
    ninpia_bw_bits(&bw, s->level_idc, 8u);

    ninpia_bw_bits(&bw, 0u, 1u); /* vps_sub_layer_ordering_info_present_flag = 0 */
    ninpia_bw_ue(&bw, 4u);       /* vps_max_dec_pic_buffering_minus1[0] = 4 */
    ninpia_bw_ue(&bw, 0u);       /* vps_max_num_reorder_pics[0] = 0 */
    ninpia_bw_ue(&bw, 0u);       /* vps_max_latency_increase_plus1[0] = 0 */

    ninpia_bw_bits(&bw, 0u, 6u); /* vps_max_layer_id = 0 */
    ninpia_bw_ue(&bw, 0u);       /* vps_num_layer_sets_minus1 = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* vps_timing_info_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* vps_extension_flag = 0 */

    ninpia_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

static inline uint32_t ninpia_hevc_emit_sps(const NinpiaVcnHevcEncSession *s, uint8_t *out, uint32_t cap) {
    NinpiaBitWriter bw;
    ninpia_bw_init_bytes(&bw, out, cap);
    ninpia_bw_set_epb(&bw, 0);
    ninpia_bw_bits(&bw, 0x00000001u, 32u);
    ninpia_bw_bits(&bw, 0x4201u, 16u); /* NALU type 33 (SPS_NUT), temporal_id_plus1=1 */
    ninpia_bw_set_epb(&bw, 1);

    ninpia_bw_bits(&bw, 0u, 4u); /* sps_video_parameter_set_id = 0 */
    ninpia_bw_bits(&bw, 0u, 3u); /* sps_max_sub_layers_minus1 = 0 */
    ninpia_bw_bits(&bw, 1u, 1u); /* sps_temporal_id_nesting_flag = 1 */

    /* profile_tier_level(1, 0) */
    ninpia_bw_bits(&bw, 0u, 2u);
    ninpia_bw_bits(&bw, 0u, 1u);
    ninpia_bw_bits(&bw, s->profile_idc, 5u);
    ninpia_bw_bits(&bw, (s->profile_idc == 2u) ? 0x20000000u : 0x60000000u, 32u);
    ninpia_bw_bits(&bw, 0xB0000000u, 32u);
    ninpia_bw_bits(&bw, 0u, 16u);
    ninpia_bw_bits(&bw, s->level_idc, 8u);

    ninpia_bw_ue(&bw, 0u);          /* sps_seq_parameter_set_id = 0 */
    ninpia_bw_ue(&bw, 1u);          /* chroma_format_idc = 1 (4:2:0) */
    ninpia_bw_ue(&bw, s->aligned_w);
    ninpia_bw_ue(&bw, s->aligned_h);

    uint32_t pad_w = s->aligned_w - s->width;
    uint32_t pad_h = s->aligned_h - s->height;
    if (pad_w != 0u || pad_h != 0u) {
        ninpia_bw_bits(&bw, 1u, 1u);
        ninpia_bw_ue(&bw, 0u);
        ninpia_bw_ue(&bw, pad_w / 2u);
        ninpia_bw_ue(&bw, 0u);
        ninpia_bw_ue(&bw, pad_h / 2u);
    } else {
        ninpia_bw_bits(&bw, 0u, 1u);
    }

    ninpia_bw_ue(&bw, s->bit_depth_minus8);
    ninpia_bw_ue(&bw, s->bit_depth_minus8);
    ninpia_bw_ue(&bw, s->log2_max_poc - 4u);

    ninpia_bw_bits(&bw, 0u, 1u); /* sps_sub_layer_ordering_info_present_flag = 0 */
    ninpia_bw_ue(&bw, 4u);       /* sps_max_dec_pic_buffering_minus1[0] = 4 */
    ninpia_bw_ue(&bw, 0u);       /* sps_max_num_reorder_pics[0] = 0 */
    ninpia_bw_ue(&bw, 0u);       /* sps_max_latency_increase_plus1[0] = 0 */

    ninpia_bw_ue(&bw, 0u); /* log2_min_luma_coding_block_size_minus3 = 0 (8x8) */
    ninpia_bw_ue(&bw, 3u); /* log2_diff_max_min_luma_coding_block_size = 3 (64x64 CTB) */
    ninpia_bw_ue(&bw, 0u); /* log2_min_luma_transform_block_size_minus2 = 0 (4x4) */
    ninpia_bw_ue(&bw, 3u); /* log2_diff_max_min_transform_block_size = 3 (32x32) */
    ninpia_bw_ue(&bw, 4u); /* max_transform_hierarchy_depth_inter = 4 (Mesa VCN 4.0) */
    ninpia_bw_ue(&bw, 4u); /* max_transform_hierarchy_depth_intra = 4 (Mesa VCN 4.0) */

    ninpia_bw_bits(&bw, 0u, 1u); /* scaling_list_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* amp_enabled_flag = 0 (matches spec_misc.amp_disabled=1) */
    ninpia_bw_bits(&bw, 0u, 1u); /* sample_adaptive_offset_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* pcm_enabled_flag = 0 */

    /* num_short_term_ref_pic_sets = 1: st_rps[0] = 1 negative ref at delta_poc = -1 */
    ninpia_bw_ue(&bw, 1u);
    ninpia_bw_ue(&bw, 1u); /* num_negative_pics = 1 */
    ninpia_bw_ue(&bw, 0u); /* num_positive_pics = 0 */
    ninpia_bw_ue(&bw, 0u); /* delta_poc_s0_minus1[0] = 0 -> delta = -1 */
    ninpia_bw_bits(&bw, 1u, 1u); /* used_by_curr_pic_s0_flag[0] = 1 */

    ninpia_bw_bits(&bw, 0u, 1u); /* long_term_ref_pics_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* sps_temporal_mvp_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 1u, 1u); /* strong_intra_smoothing_enabled_flag = 1 */
    ninpia_bw_bits(&bw, 0u, 1u); /* vui_parameters_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* sps_extension_present_flag = 0 */

    ninpia_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

static inline uint32_t ninpia_hevc_emit_pps(const NinpiaVcnHevcEncSession *s, uint8_t *out, uint32_t cap) {
    (void)s;
    NinpiaBitWriter bw;
    ninpia_bw_init_bytes(&bw, out, cap);
    ninpia_bw_set_epb(&bw, 0);
    ninpia_bw_bits(&bw, 0x00000001u, 32u);
    ninpia_bw_bits(&bw, 0x4401u, 16u); /* NALU type 34 (PPS_NUT), temporal_id_plus1=1 */
    ninpia_bw_set_epb(&bw, 1);

    ninpia_bw_ue(&bw, 0u);       /* pps_pic_parameter_set_id = 0 */
    ninpia_bw_ue(&bw, 0u);       /* pps_seq_parameter_set_id = 0 */
    ninpia_bw_bits(&bw, 1u, 1u); /* dependent_slice_segments_enabled_flag = 1 (Mesa VCN 3/4) */
    ninpia_bw_bits(&bw, 0u, 1u); /* output_flag_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 3u); /* num_extra_slice_header_bits = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* sign_data_hiding_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 1u, 1u); /* cabac_init_present_flag = 1 */
    ninpia_bw_ue(&bw, 0u);       /* num_ref_idx_l0_default_active_minus1 = 0 */
    ninpia_bw_ue(&bw, 0u);       /* num_ref_idx_l1_default_active_minus1 = 0 */
    ninpia_bw_se(&bw, 0);        /* init_qp_minus26 = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* constrained_intra_pred_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* transform_skip_enabled_flag = 0 (matches transform_skip_discarded=1) */
    ninpia_bw_bits(&bw, 0u, 1u); /* cu_qp_delta_enabled_flag = 0 (matches spec_misc.cu_qp_delta_enabled=0) */
    ninpia_bw_se(&bw, 0);        /* pps_cb_qp_offset = 0 */
    ninpia_bw_se(&bw, 0);        /* pps_cr_qp_offset = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* pps_slice_chroma_qp_offsets_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* weighted_pred_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* weighted_bipred_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* transquant_bypass_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* tiles_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* entropy_coding_sync_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 1u, 1u); /* pps_loop_filter_across_slices_enabled_flag = 1 */
    ninpia_bw_bits(&bw, 1u, 1u); /* deblocking_filter_control_present_flag = 1 */
    ninpia_bw_bits(&bw, 0u, 1u); /* deblocking_filter_override_enabled_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* pps_deblocking_filter_disabled_flag = 0 */
    ninpia_bw_se(&bw, 0);        /* pps_beta_offset_div2 = 0 */
    ninpia_bw_se(&bw, 0);        /* pps_tc_offset_div2 = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* pps_scaling_list_data_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* lists_modification_present_flag = 0 */
    ninpia_bw_ue(&bw, 0u);       /* log2_parallel_merge_level_minus2 = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* slice_segment_header_extension_present_flag = 0 */
    ninpia_bw_bits(&bw, 0u, 1u); /* pps_extension_present_flag = 0 */

    ninpia_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

/* ---------- Core VCN 4.0.2 HEVC Hardware Frame Encode (usable both by AVD stub & direct selftest) ---------- */
typedef struct NinpiaHevcEncFrameReq {
    const uint8_t *luma_ptr;      /* CPU NV12/P010 Y plane (if input_surf == NULL) */
    uint32_t       luma_stride;
    const uint8_t *chroma_ptr;    /* CPU NV12/P010 UV plane (if input_surf == NULL) */
    uint32_t       chroma_stride;
    IOSurfaceRef   input_surf;    /* macOS IOSurface (if non-NULL, locked & copied) */
    uint32_t       width;
    uint32_t       height;
    uint32_t       bit_depth_minus8; /* 0 = 8-bit, 2 = 10-bit */
    uint32_t       log2_max_poc;     /* default 8 */
    uint32_t       pic_type;         /* NINPIA_RENC_PIC_TYPE_I (2) or _P (1) */
    uint32_t       nal_unit_type;    /* 19=IDR_W_RADL, 20=IDR_N_LP, 1=TRAIL_R, 0=TRAIL_N */
    uint32_t       temporal_id_plus1;/* >= 1, default 1 */
    uint32_t       poc_lsb;
    uint32_t       qp;
    uint32_t       rec_slot;         /* 0..num_recon-1 */
    uint32_t       ref_slot;         /* 0..num_recon-1 or 0xFFFFFFFF for I */
    int            emit_vps;
    int            emit_sps;
    int            emit_pps;
    int            emit_aud;
} NinpiaHevcEncFrameReq;

static inline int ninpia_hevc_ring_append(uint8_t *ring, uint32_t ring_sz, uint32_t *wptr,
                                       const uint8_t *src, uint32_t len) {
    if (!ring || ring_sz == 0 || !wptr || !src || len == 0) return 0;
    if (len > ring_sz) return -1;
    uint32_t wp = *wptr % ring_sz;
    uint32_t first = ring_sz - wp;
    if (first >= len) {
        memcpy(ring + wp, src, len);
    } else {
        memcpy(ring + wp, src, first);
        memcpy(ring, src + first, len - first);
    }
    *wptr = (wp + len) % ring_sz;
    return 0;
}

static inline int ninpia_vcn_hevc_enc_submit_req(NinpiaVcnClient *c, NinpiaVcnHevcEncSession *s,
                                              const NinpiaHevcEncFrameReq *req,
                                              uint8_t *out_ring, uint32_t out_ring_sz,
                                              uint32_t *out_total_bytes, uint32_t *out_fb_status) {
    if (!c || !c->conn || !(c->info_flags & NINPIAN_INFO_VCN) || !s || !req || !out_ring || out_ring_sz < 4096u) return -1;
    if (out_total_bytes) *out_total_bytes = 0u;
    if (out_fb_status)   *out_fb_status   = 0u;

    uint32_t w = req->width;
    uint32_t h = req->height;
    uint32_t bd_m8 = req->bit_depth_minus8;
    uint32_t log2_poc = (req->log2_max_poc >= 4u && req->log2_max_poc <= 16u) ? req->log2_max_poc : 8u;

    if (req->input_surf && (w == 0u || h == 0u)) {
        w = (uint32_t)IOSurfaceGetWidth(req->input_surf);
        h = (uint32_t)IOSurfaceGetHeight(req->input_surf);
    }
    if (w < 64u || h < 64u || w > 8192u || h > 4320u) return -2;

    if (ninpia_vcn_hevc_enc_init(c, s, w, h, bd_m8, log2_poc) != 0) return -3;

    /* Zero-copy IOSurface input when 256B-aligned, else AVX2 NT streaming upload into VCN input_bo */
    uint32_t bpp = (s->bit_depth_minus8 > 0u) ? 2u : 1u;
    uint32_t row_bytes = s->width * bpp;
    uint8_t *dst_y  = (uint8_t *)s->input_bo.cpu_ptr;
    uint8_t *dst_uv = dst_y + s->in_chroma_off;
    NinpiaVcnZcSurf zc_in;
    memset(&zc_in, 0, sizeof(zc_in));
    if (req->input_surf &&
        ninpia_vcn_zc_begin(c, req->input_surf, s->width, s->height, bpp, /*read_only=*/true, /*allow_sub256=*/false, &zc_in)) {
        /* Direct MMHUB read from caller IOSurface — 0 CPU copy */
    } else if (req->input_surf) {
        if (IOSurfaceGetPlaneCount(req->input_surf) < 2) return -5;
        if (IOSurfaceLock(req->input_surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return -4;
        const uint8_t *sy = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(req->input_surf, 0);
        const uint8_t *su = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(req->input_surf, 1);
        size_t swy = IOSurfaceGetWidthOfPlane(req->input_surf, 0);
        size_t swu = IOSurfaceGetWidthOfPlane(req->input_surf, 1);
        size_t sby = IOSurfaceGetBytesPerRowOfPlane(req->input_surf, 0);
        size_t sbu = IOSurfaceGetBytesPerRowOfPlane(req->input_surf, 1);
        size_t shy = IOSurfaceGetHeightOfPlane(req->input_surf, 0);
        size_t shu = IOSurfaceGetHeightOfPlane(req->input_surf, 1);
        /* HEVC SPS pic_width/pic_height are CTU-aligned (e.g. 1920x1088 for a 1920x1080 IOSurface).
         * Clamp copy extents to actual IOSurface plane dimensions and edge-pad up to aligned_h/width. */
        uint32_t copy_w_px = (swy > 0u && swy < (size_t)s->width) ? (uint32_t)swy : s->width;
        uint32_t copy_row_y = copy_w_px * bpp;
        uint32_t copy_uv_px = (swu > 0u && swu * 2u < (size_t)copy_w_px) ? (uint32_t)(swu * 2u) : copy_w_px;
        uint32_t copy_row_uv = copy_uv_px * bpp;
        uint32_t copy_h = (shy > 0u && shy < (size_t)s->height) ? (uint32_t)shy : s->height;
        uint32_t ch = s->height / 2u;
        uint32_t copy_ch = (shu > 0u && shu < (size_t)ch) ? (uint32_t)shu : ch;
        if (!sy || !su || shy == 0u || shu == 0u || copy_h == 0u || copy_ch == 0u ||
            copy_row_y == 0u || copy_row_uv == 0u || sby < copy_row_y || sbu < copy_row_uv) {
            IOSurfaceUnlock(req->input_surf, kIOSurfaceLockReadOnly, NULL);
            return -5;
        }
        if (copy_row_y == row_bytes) {
            ninpia_vcn_copy_plane_nt(dst_y, s->in_pitch, sy, sby, copy_row_y, copy_h);
        } else {
            for (uint32_t y = 0; y < copy_h; y++) {
                uint8_t *dy = dst_y + (size_t)y * s->in_pitch;
                memcpy(dy, sy + (size_t)y * sby, copy_row_y);
                for (uint32_t x = copy_row_y; x + bpp <= row_bytes; x += bpp)
                    memcpy(dy + x, dy + copy_row_y - bpp, bpp);
            }
        }
        for (uint32_t y = copy_h; y < s->aligned_h; y++) {
            memcpy(dst_y + (size_t)y * s->in_pitch, dst_y + (size_t)(copy_h - 1u) * s->in_pitch, row_bytes);
        }
        uint32_t ach = s->aligned_h / 2u;
        uint32_t uv_elem = 2u * bpp;
        if (copy_row_uv == row_bytes) {
            ninpia_vcn_copy_plane_nt(dst_uv, s->in_pitch, su, sbu, copy_row_uv, copy_ch);
        } else {
            for (uint32_t y = 0; y < copy_ch; y++) {
                uint8_t *du = dst_uv + (size_t)y * s->in_pitch;
                memcpy(du, su + (size_t)y * sbu, copy_row_uv);
                if (copy_row_uv >= uv_elem) {
                    for (uint32_t x = copy_row_uv; x + uv_elem <= row_bytes; x += uv_elem)
                        memcpy(du + x, du + copy_row_uv - uv_elem, uv_elem);
                }
            }
        }
        for (uint32_t y = copy_ch; y < ach; y++) {
            memcpy(dst_uv + (size_t)y * s->in_pitch, dst_uv + (size_t)(copy_ch - 1u) * s->in_pitch, row_bytes);
        }
        IOSurfaceUnlock(req->input_surf, kIOSurfaceLockReadOnly, NULL);
    } else {
        if (!req->luma_ptr || !req->chroma_ptr || req->luma_stride < row_bytes || req->chroma_stride < row_bytes) return -6;
        for (uint32_t y = 0; y < s->height; y++) {
            memcpy(dst_y + (size_t)y * s->in_pitch, req->luma_ptr + (size_t)y * req->luma_stride, row_bytes);
        }
        for (uint32_t y = s->height; y < s->aligned_h; y++) {
            memcpy(dst_y + (size_t)y * s->in_pitch, dst_y + (size_t)(s->height - 1u) * s->in_pitch, row_bytes);
        }
        uint32_t ch = s->height / 2u;
        uint32_t ach = s->aligned_h / 2u;
        for (uint32_t y = 0; y < ch; y++) {
            memcpy(dst_uv + (size_t)y * s->in_pitch, req->chroma_ptr + (size_t)y * req->chroma_stride, row_bytes);
        }
        for (uint32_t y = ch; y < ach; y++) {
            memcpy(dst_uv + (size_t)y * s->in_pitch, dst_uv + (size_t)(ch - 1u) * s->in_pitch, row_bytes);
        }
    }

    uint32_t pic_type = req->pic_type;
    if (pic_type != NINPIA_RENC_PIC_TYPE_I && pic_type != NINPIA_RENC_PIC_TYPE_P) {
        /* VCN 4.0.2 HEVC FW encodes I/P (no HEVC B-frame FW mode); promote any B request cleanly to P */
        pic_type = NINPIA_RENC_PIC_TYPE_P;
    }

    uint32_t rec_slot = req->rec_slot % s->num_recon;
    uint32_t ref_slot = 0xFFFFFFFFu;
    if (pic_type == NINPIA_RENC_PIC_TYPE_P) {
        if (req->ref_slot < s->num_recon && s->slots[req->ref_slot].valid) {
            ref_slot = req->ref_slot;
        } else if (s->slots[s->last_rec_slot].valid) {
            ref_slot = s->last_rec_slot;
        } else {
            pic_type = NINPIA_RENC_PIC_TYPE_I;
            ref_slot = 0xFFFFFFFFu;
        }
        if (pic_type == NINPIA_RENC_PIC_TYPE_P && ref_slot == rec_slot) {
            rec_slot = (ref_slot + 1u) % s->num_recon;
        }
    }

    uint32_t nal_unit_type = req->nal_unit_type;
    if (pic_type == NINPIA_RENC_PIC_TYPE_I) {
        if (nal_unit_type != 19u && nal_unit_type != 20u && nal_unit_type != 21u) nal_unit_type = 19u; /* IDR_W_RADL */
    } else {
        if (nal_unit_type >= 16u && nal_unit_type <= 23u) nal_unit_type = 1u; /* TRAIL_R */
    }
    uint32_t tid_plus1 = req->temporal_id_plus1 ? req->temporal_id_plus1 : 1u;
    if (tid_plus1 > 7u) tid_plus1 = 1u;

    uint32_t poc_mask = (1u << s->log2_max_poc) - 1u;
    uint32_t poc_lsb  = req->poc_lsb & poc_mask;
    if (nal_unit_type == 19u || nal_unit_type == 20u) poc_lsb = 0u;

    int32_t delta_poc = 1;
    if (pic_type == NINPIA_RENC_PIC_TYPE_P && ref_slot < s->num_recon && s->slots[ref_slot].valid) {
        int32_t ref_poc = s->slots[ref_slot].poc;
        int32_t diff = (int32_t)poc_lsb - ref_poc;
        if (diff <= 0) diff += (int32_t)(1u << s->log2_max_poc);
        if (diff <= 0 || diff > 32768) diff = 1;
        delta_poc = diff;
    }

    uint32_t qp = req->qp;
    if (qp < 10u) qp = 10u;
    if (qp > 51u) qp = 51u;

    /* Clear feedback buffer */
    volatile uint32_t *fb = (volatile uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + NINPIA_ENC_FB_OFF);
    memset((void *)fb, 0, 256u);

    /* Build VCN 4.0.2 HEVC per-frame encode IB */
    NinpiaEncIb ib;
    ninpia_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + NINPIA_ENC_IB_OFF));

    /* 1. SESSION_INFO */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SESSION_INFO);
    ninpia_ib_u32(&ib, NINPIA_RENC_IF_VERSION);
    ninpia_ib_addr(&ib, s->session_bo.gpu_va);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 0);

    /* 2. TASK_INFO (allowed_max_num_feedbacks = 1) */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    ninpia_ib_u32(&ib, ++s->task_id);
    ninpia_ib_u32(&ib, 1u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 3. ENCODE_LATENCY */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_ENCODE_LATENCY);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 4. LAYER_SELECT */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_LAYER_SELECT);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 5. RC_PER_PIC_EX */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_RC_PER_PIC_EX);
    ninpia_ib_u32(&ib, qp);
    ninpia_ib_u32(&ib, qp);
    ninpia_ib_u32(&ib, qp);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 51u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 51u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 51u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 6. SLICE_HEADER (HEVC template — exact match to Mesa radeon_vcn_enc_2_0.c!) */
    {
        uint32_t tmpl[16];
        uint32_t inst[16];
        uint32_t nbits[16];
        memset(tmpl, 0, sizeof(tmpl));
        memset(inst, 0, sizeof(inst));
        memset(nbits, 0, sizeof(nbits));
        uint32_t ii = 0, bits_copied = 0;

        NinpiaBitWriter bw;
        ninpia_bw_init_dwords(&bw, tmpl, 16u);
        ninpia_bw_set_epb(&bw, 0);

        /* Segment 0: HEVC 2-byte NALU header (without start code; VCN FW emits 00 00 00 01) */
        ninpia_bw_bits(&bw, 0u, 1u);
        ninpia_bw_bits(&bw, nal_unit_type, 6u);
        ninpia_bw_bits(&bw, 0u, 6u);
        ninpia_bw_bits(&bw, tid_plus1, 3u);
        ninpia_bw_flush_dw_seg(&bw);
        inst[ii]  = NINPIA_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        /* FIRST_SLICE */
        inst[ii++] = NINPIA_RENC_HEVC_HDR_FIRST_SLICE;

        /* Segment 1: [no_output_of_prior_pics_flag if IRAP] + slice_pic_parameter_set_id */
        if (nal_unit_type >= 16u && nal_unit_type <= 23u) {
            ninpia_bw_bits(&bw, 0u, 1u);
        }
        ninpia_bw_ue(&bw, 0u); /* pps_id = 0 */
        ninpia_bw_flush_dw_seg(&bw);
        inst[ii]  = NINPIA_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        /* SLICE_SEGMENT + DEPENDENT_SLICE_END */
        inst[ii++] = NINPIA_RENC_HEVC_HDR_SLICE_SEG;
        inst[ii++] = NINPIA_RENC_HEVC_HDR_DEP_SLICE_END;

        /* Segment 2: slice_type, POC, short_term_ref_pic_set, P-slice fields */
        ninpia_bw_ue(&bw, (pic_type == NINPIA_RENC_PIC_TYPE_I) ? 2u : 1u);
        if (nal_unit_type != 19u && nal_unit_type != 20u) {
            ninpia_bw_bits(&bw, poc_lsb, s->log2_max_poc);
            if (pic_type == NINPIA_RENC_PIC_TYPE_P) {
                if (delta_poc == 1) {
                    /* Reference SPS st_rps[0] (1 negative ref, delta = -1) */
                    ninpia_bw_bits(&bw, 1u, 1u); /* short_term_ref_pic_set_sps_flag = 1 */
                } else {
                    /* Inline short_term_ref_pic_set for arbitrary POC delta */
                    ninpia_bw_bits(&bw, 0u, 1u); /* short_term_ref_pic_set_sps_flag = 0 */
                    ninpia_bw_bits(&bw, 0u, 1u); /* inter_ref_pic_set_prediction_flag = 0 */
                    ninpia_bw_ue(&bw, 1u);       /* num_negative_pics = 1 */
                    ninpia_bw_ue(&bw, 0u);       /* num_positive_pics = 0 */
                    ninpia_bw_ue(&bw, (uint32_t)(delta_poc - 1)); /* delta_poc_s0_minus1 */
                    ninpia_bw_bits(&bw, 1u, 1u); /* used_by_curr_pic_s0_flag = 1 */
                }
            } else {
                /* Non-IDR I-slice: inline empty st_rps (0 neg, 0 pos) */
                ninpia_bw_bits(&bw, 0u, 1u); /* short_term_ref_pic_set_sps_flag = 0 */
                ninpia_bw_bits(&bw, 0u, 1u); /* inter_ref_pic_set_prediction_flag = 0 */
                ninpia_bw_ue(&bw, 0u);       /* num_negative_pics = 0 */
                ninpia_bw_ue(&bw, 0u);       /* num_positive_pics = 0 */
            }
        }
        if (pic_type == NINPIA_RENC_PIC_TYPE_P) {
            ninpia_bw_bits(&bw, 0u, 1u); /* num_ref_idx_active_override_flag = 0 */
            ninpia_bw_bits(&bw, 0u, 1u); /* cabac_init_flag = 0 (matches spec_misc.cabac_init_flag=0) */
            ninpia_bw_ue(&bw, 0u);       /* five_minus_max_num_merge_cand = 0 -> max 5 */
        }
        ninpia_bw_flush_dw_seg(&bw);
        inst[ii]  = NINPIA_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        /* SLICE_QP_DELTA */
        inst[ii++] = NINPIA_RENC_HEVC_HDR_QP_DELTA;

        /* Segment 3: slice_loop_filter_across_slices_enabled_flag = 1 */
        ninpia_bw_bits(&bw, 1u, 1u);
        ninpia_bw_flush_dw_seg(&bw);
        inst[ii]  = NINPIA_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        inst[ii++] = NINPIA_RENC_HDR_END;

        ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_SLICE_HEADER);
        for (int j = 0; j < 16; j++) ninpia_ib_u32(&ib, tmpl[j]);
        for (int j = 0; j < 16; j++) {
            ninpia_ib_u32(&ib, inst[j]);
            ninpia_ib_u32(&ib, nbits[j]);
        }
        ninpia_ib_pkt_end(&ib, 1);
    }

    /* 7. INPUT_FORMAT (7 dwords! ac_vcn_enc.h: 8_BIT=0, 10_BIT=1; NV12=0, P010=1) */
    uint32_t fmt_bd   = (s->bit_depth_minus8 > 0u) ? 1u : 0u;
    uint32_t fmt_pack = (s->bit_depth_minus8 > 0u) ? 1u : 0u;
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_INPUT_FORMAT);
    ninpia_ib_u32(&ib, 0u);       /* input_color_volume */
    ninpia_ib_u32(&ib, 0u);       /* input_color_space = YUV (0) */
    ninpia_ib_u32(&ib, 0u);       /* input_color_range = STUDIO (0) */
    ninpia_ib_u32(&ib, 0u);       /* input_chroma_subsampling = 4:2:0 (0) */
    ninpia_ib_u32(&ib, 0u);       /* input_chroma_location = INTERSTITIAL (0) */
    ninpia_ib_u32(&ib, fmt_bd);   /* input_color_bit_depth */
    ninpia_ib_u32(&ib, fmt_pack); /* input_color_packing_format = NV12(0) / P010(1) */
    ninpia_ib_pkt_end(&ib, 1);

    /* 8. OUTPUT_FORMAT */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_OUTPUT_FORMAT);
    ninpia_ib_u32(&ib, 0u);     /* color_volume */
    ninpia_ib_u32(&ib, 0u);     /* color_range */
    ninpia_ib_u32(&ib, 0u);     /* chroma_location */
    ninpia_ib_u32(&ib, fmt_bd); /* color_bit_depth */
    ninpia_ib_pkt_end(&ib, 1);

    /* 9. INTRA_REFRESH */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_INTRA_REFRESH);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 10. CTX_BUFFER (VCN 4.0 layout: 4 dwords per recon slot + colloc_off) */
    uint32_t rec_luma_sz = s->rec_pitch * s->rec_h * bpp;
    uint32_t rec_slot_sz = ninpia_enc_align(rec_luma_sz + s->rec_pitch * (s->rec_h / 2u) * bpp, 4096u);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_CTX_BUFFER);
    ninpia_ib_addr(&ib, s->dpb_bo.gpu_va);
    ninpia_ib_u32(&ib, 0u); /* swizzle_mode = LINEAR */
    ninpia_ib_u32(&ib, s->rec_pitch);
    ninpia_ib_u32(&ib, s->rec_pitch);
    ninpia_ib_u32(&ib, s->num_recon);
    for (uint32_t i = 0; i < NINPIA_RENC_MAX_RECON_PICS; i++) {
        if (i < s->num_recon) {
            uint32_t base = i * rec_slot_sz;
            ninpia_ib_u32(&ib, base);
            ninpia_ib_u32(&ib, base + rec_luma_sz);
        } else {
            ninpia_ib_u32(&ib, 0u);
            ninpia_ib_u32(&ib, 0u);
        }
        ninpia_ib_u32(&ib, 0u); /* unused offset 1 (AV1 only) */
        ninpia_ib_u32(&ib, 0u); /* unused offset 2 (AV1 only) */
    }
    ninpia_ib_u32(&ib, 0u); /* pre_encode_luma_pitch */
    ninpia_ib_u32(&ib, 0u); /* pre_encode_chroma_pitch */
    for (uint32_t i = 0; i < NINPIA_RENC_MAX_RECON_PICS; i++) {
        ninpia_ib_u32(&ib, 0u);
        ninpia_ib_u32(&ib, 0u);
        ninpia_ib_u32(&ib, 0u);
        ninpia_ib_u32(&ib, 0u);
    }
    ninpia_ib_u32(&ib, 0u); /* pre_encode rgb r */
    ninpia_ib_u32(&ib, 0u); /* pre_encode rgb g */
    ninpia_ib_u32(&ib, 0u); /* pre_encode rgb b */
    ninpia_ib_u32(&ib, 0u); /* two_pass_search_center_map_offset */
    ninpia_ib_u32(&ib, s->colloc_off);
    ninpia_ib_pkt_end(&ib, 1);

    /* 11. BITSTREAM_BUF */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_BITSTREAM_BUF);
    ninpia_ib_u32(&ib, 0u); /* LINEAR */
    ninpia_ib_addr(&ib, s->bs_bo.gpu_va);
    ninpia_ib_u32(&ib, NINPIA_ENC_BS_BO_SIZE);
    ninpia_ib_u32(&ib, 0u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 12. FEEDBACK_BUF */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_FEEDBACK_BUF);
    ninpia_ib_u32(&ib, 0u); /* LINEAR */
    ninpia_ib_addr(&ib, s->work_bo.gpu_va + NINPIA_ENC_FB_OFF);
    ninpia_ib_u32(&ib, 4096u);
    ninpia_ib_u32(&ib, 40u);
    ninpia_ib_pkt_end(&ib, 1);

    /* 13. ENCODE_PARAMS (luma pitch in pixels/elements, chroma pitch in UV pairs) */
    uint32_t eff_in_pitch       = zc_in.active ? zc_in.layout.pitch_bytes : s->in_pitch;
    uint64_t enc_luma_va        = zc_in.active ? (zc_in.gpu_va + zc_in.layout.luma_off) : s->input_bo.gpu_va;
    uint64_t enc_chroma_va      = zc_in.active ? (zc_in.gpu_va + zc_in.layout.chroma_off) : (s->input_bo.gpu_va + s->in_chroma_off);
    uint32_t luma_pitch_units   = eff_in_pitch / bpp;
    uint32_t chroma_pitch_units = eff_in_pitch / (2u * bpp);
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_PARAM_ENCODE_PARAMS);
    ninpia_ib_u32(&ib, pic_type);
    ninpia_ib_u32(&ib, NINPIA_ENC_BS_BO_SIZE - 4096u);
    ninpia_ib_addr(&ib, enc_luma_va);
    ninpia_ib_addr(&ib, enc_chroma_va);
    ninpia_ib_u32(&ib, luma_pitch_units);
    ninpia_ib_u32(&ib, chroma_pitch_units);
    ninpia_ib_u32(&ib, 0u); /* input swizzle = LINEAR */
    ninpia_ib_u32(&ib, ref_slot);
    ninpia_ib_u32(&ib, rec_slot);
    ninpia_ib_pkt_end(&ib, 1);

    /* 13b. Per-frame OP_PRESET immediately before OP_ENCODE (matches Mesa VCN 4.0 & AV1/AVC) */
    ninpia_ib_pkt_begin(&ib, s->preset_op ? s->preset_op : NINPIA_RENC_OP_PRESET_SPEED);
    ninpia_ib_pkt_end(&ib, 1);

    /* 14. OP_ENCODE */
    ninpia_ib_pkt_begin(&ib, NINPIA_RENC_OP_ENCODE);
    ninpia_ib_pkt_end(&ib, 1);

    uint32_t ib_bytes = ninpia_ib_finish(&ib);
    __sync_synchronize();
    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_ENC_IB_OFF, ib_bytes, NULL);
    __sync_synchronize();
    ninpia_vcn_zc_end(c, &zc_in);
    if (rc != 0) return -7;

    /* Read VCN 4.0.2 feedback */
    uint32_t fb_status = fb[1];
    uint32_t vcn_bytes = 0u;
    if (fb_status != 0u && fb[6] >= fb[8]) {
        vcn_bytes = fb[6] - fb[8];
    }
    if (out_fb_status) *out_fb_status = fb_status;
    if (vcn_bytes == 0u || vcn_bytes > NINPIA_ENC_BS_BO_SIZE) return -8;

    /* Update DPB slot metadata */
    s->slots[rec_slot].valid = 1u;
    s->slots[rec_slot].poc   = (int32_t)poc_lsb;
    s->last_rec_slot         = rec_slot;
    s->last_poc              = (int32_t)poc_lsb;
    s->frame_counter++;

    /* Assemble optional AUD + VPS + SPS + PPS first and verify total fits out_ring_sz */
    uint8_t hdr_buf[1024];
    uint32_t hdr_len = 0u;
    if (req->emit_aud) {
        hdr_len += ninpia_hevc_emit_aud(hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len, pic_type);
    }
    if (req->emit_vps) {
        hdr_len += ninpia_hevc_emit_vps(s, hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len);
    }
    if (req->emit_sps) {
        hdr_len += ninpia_hevc_emit_sps(s, hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len);
    }
    if (req->emit_pps) {
        hdr_len += ninpia_hevc_emit_pps(s, hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len);
    }

    if ((uint64_t)hdr_len + (uint64_t)vcn_bytes > (uint64_t)out_ring_sz) return -9;
    if (hdr_len > 0u && ninpia_hevc_ring_append(out_ring, out_ring_sz, &s->ext_ring_wptr, hdr_buf, hdr_len) != 0) return -9;
    if (ninpia_hevc_ring_append(out_ring, out_ring_sz, &s->ext_ring_wptr,
                             (const uint8_t *)s->bs_bo.cpu_ptr, vcn_bytes) != 0) return -9;

    uint32_t total = hdr_len + vcn_bytes;
    if (out_total_bytes) *out_total_bytes = total;
    return 0;
}

/* ---------- AppleGVAHEVCEncoder AVD cmd_params wrapper (verified against AMDRadeonVADriver2) ---------- */
static inline int ninpia_vcn_hevc_enc_frame(NinpiaVcnClient *c, NinpiaVcnHevcEncSession *s,
                                         void *cmd_params, uint8_t *bs_ring, uint32_t bs_ring_sz,
                                         uint32_t *out_bytes, uint32_t *out_fb_status) {
    if (!c || !s || !cmd_params || !bs_ring || bs_ring_sz < 4096u) return -1;
    uint8_t *cp = (uint8_t *)cmd_params;

    IOSurfaceRef surf  = *(IOSurfaceRef *)(cp + 0x10);
    uint32_t ref_slot  = *(const uint32_t *)(cp + 0x18);
    const uint8_t *vps = *(const uint8_t *const *)(cp + 0x318);
    const uint8_t *sps = *(const uint8_t *const *)(cp + 0x320);
    const uint8_t *pps = *(const uint8_t *const *)(cp + 0x328);
    uint32_t nal_type  = *(const uint32_t *)(cp + 0x33c);
    uint32_t tid_p1    = *(const uint32_t *)(cp + 0x344);
    const uint8_t *sh  = *(const uint8_t *const *)(cp + 0x350);
    uint32_t rec_slot  = *(const uint32_t *)(cp + 0x380);
    const uint8_t *qpi = *(const uint8_t *const *)(cp + 0x3b0);
    uint8_t *stats     = *(uint8_t **)(cp + 0x3b8);

    if (!surf) return -2;

    uint32_t w = (uint32_t)IOSurfaceGetWidth(surf);
    uint32_t h = (uint32_t)IOSurfaceGetHeight(surf);
    uint32_t bd_m8 = 0u;
    uint32_t log2_poc = 8u;
    OSType pf = IOSurfaceGetPixelFormat(surf);
    if (pf == 0x78343230u || pf == 0x78663230u || pf == 0x50303130u) bd_m8 = 2u;
    if (sps) {
        /* AppleGVA's SPS height is 64-row CTU-padded (e.g. 2176 for 4K 2160), which would exceed
         * the IOSurface's true plane height and defeat VCN zero-copy. Clamp to IOSurface dimensions
         * when present so 3840x2160 stays 3840x2160 (mod-16 -> direct MMHUB zero-copy!). */
        uint32_t sw = *(const uint32_t *)(sps + 0xe10);
        uint32_t sh_h = *(const uint32_t *)(sps + 0xe14);
        if (sw >= 64u && sw <= 8192u && (w == 0u || sw < w)) w = sw;
        if (sh_h >= 64u && sh_h <= 4320u && (h == 0u || sh_h < h)) h = sh_h;
        uint32_t lbd = *(const uint32_t *)(sps + 0xe2c);
        uint32_t cbd = *(const uint32_t *)(sps + 0xe30);
        if (lbd == 2u && cbd == 2u) bd_m8 = 2u;
        uint32_t poc_m4 = *(const uint32_t *)(sps + 0xe34);
        if (poc_m4 <= 12u) log2_poc = poc_m4 + 4u;
    } else if (s->initialized) {
        w = s->width;
        h = s->height;
        if (bd_m8 == 0u) bd_m8 = s->bit_depth_minus8;
        log2_poc = s->log2_max_poc;
    }

    uint32_t slice_type = sh ? *(const uint32_t *)(sh + 0x14) : NINPIA_RENC_PIC_TYPE_I;
    uint32_t pic_type = (slice_type == 0u) ? NINPIA_RENC_PIC_TYPE_B :
                        ((slice_type == 1u) ? NINPIA_RENC_PIC_TYPE_P : NINPIA_RENC_PIC_TYPE_I);
    uint32_t poc_lsb  = sh ? *(const uint32_t *)(sh + 0x20) : s->frame_counter;
    uint32_t qp       = qpi ? *(const uint32_t *)(qpi + 0x10) : 26u;
    if (qp < 10u || qp > 51u) qp = 26u;

    NinpiaHevcEncFrameReq req;
    memset(&req, 0, sizeof(req));
    req.input_surf        = surf;
    req.width             = w;
    req.height            = h;
    req.bit_depth_minus8  = bd_m8;
    req.log2_max_poc      = log2_poc;
    req.pic_type          = pic_type;
    req.nal_unit_type     = nal_type;
    req.temporal_id_plus1 = tid_p1 ? tid_p1 : 1u;
    req.poc_lsb           = poc_lsb;
    req.qp                = qp;
    req.rec_slot          = rec_slot;
    req.ref_slot          = ref_slot;
    req.emit_aud          = (s->emit_aud_flag != 0u) ? 1 : 0;
    req.emit_vps          = (vps != NULL) ? 1 : 0;
    req.emit_sps          = (sps != NULL) ? 1 : 0;
    req.emit_pps          = (pps != NULL) ? 1 : 0;

    uint32_t total = 0u;
    int rc = ninpia_vcn_hevc_enc_submit_req(c, s, &req, bs_ring, bs_ring_sz, &total, out_fb_status);
    if (rc != 0) return rc;

    /* Return updated circular ring write pointer at cmd_params + 0x3a8 */
    *(uint64_t *)(cp + 0x3a8) = (uint64_t)s->ext_ring_wptr;

    /* Populate AVD_AMD_HEVC_Enc_Stats_t (offset +0x68 verified from AVDVcn3HevcEncDataProcessor::ProcessEncodeStatus) */
    if (stats) {
        if (s->stats_compact_flag) {
            *(uint32_t *)(stats + 0x68) = (total & 0x00FFFFFFu) | ((qp & 0xFFu) << 24);
        } else {
            *(uint32_t *)(stats + 0x68) = total * 8u;
        }
    }

    if (out_bytes) *out_bytes = total;
    return 0;
}

#endif /* NINPIA_VCN_HEVC_ENC_H */
