#ifndef PHX_VCN_HEVC_ENC_H
#define PHX_VCN_HEVC_ENC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOSurface/IOSurface.h>
#include "phx_vcn_client.h"
#include "phx_vcn_avc_enc.h"

/*
 * Native AMD VCN 4.0.2 (Phoenix / Radeon 780M) HEVC (H.265) Hardware Encoder
 * Unified Queue (SQ) engine_type = RADEON_VCN_ENGINE_TYPE_ENCODE (2)
 * Cross-verified against Mesa radeon_vcn_enc_{1_2,2_0,3_0,4_0}.c,
 * Apple AppleGVAHEVCEncoder.bundle, and AMDRadeonVADriver2.bundle.
 */

#define PHX_RENC_STD_HEVC                   0u

/* VCN 2.0/3.0/4.0 HEVC IB param IDs */
#define PHX_RENC_HEVC_SLICE_CONTROL         0x00100001u
#define PHX_RENC_HEVC_SPEC_MISC             0x00100002u
#define PHX_RENC_HEVC_LOOP_FILTER           0x00100003u

/* HEVC slice header template instructions (ac_vcn_enc.h) */
#define PHX_RENC_HEVC_HDR_DEP_SLICE_END     0x00010000u
#define PHX_RENC_HEVC_HDR_FIRST_SLICE       0x00010001u
#define PHX_RENC_HEVC_HDR_SLICE_SEG         0x00010002u
#define PHX_RENC_HEVC_HDR_QP_DELTA          0x00010003u
#define PHX_RENC_HEVC_HDR_SAO_ENABLE        0x00010004u
#define PHX_RENC_HEVC_HDR_LF_ACROSS         0x00010005u

#define PHX_HEVC_MAX_SLOTS                  16u

typedef struct PhxHevcEncSlotInfo {
    uint32_t valid;
    int32_t  poc;
} PhxHevcEncSlotInfo;

typedef struct PhxVcnHevcEncSession {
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
    uint32_t            task_id;
    uint32_t            ext_ring_wptr;
    uint32_t            stats_compact_flag; /* SetContextParam id=8 val[0] */
    uint32_t            emit_aud_flag;      /* SetContextParam id=8 val[1] */
    uint32_t            last_rec_slot;
    int32_t             last_poc;
    uint32_t            frame_counter;
    PhxHevcEncSlotInfo  slots[PHX_HEVC_MAX_SLOTS];
    PhxVcnBo            session_bo;
    PhxVcnBo            dpb_bo;
    PhxVcnBo            input_bo;
    PhxVcnBo            bs_bo;
    PhxVcnBo            work_bo;
} PhxVcnHevcEncSession;

static inline void phx_vcn_hevc_enc_destroy(PhxVcnClient *c, PhxVcnHevcEncSession *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        PhxEncIb ib;
        phx_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_ENC_IB_OFF));
        phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_SESSION_INFO);
        phx_ib_u32(&ib, PHX_RENC_IF_VERSION);
        phx_ib_addr(&ib, s->session_bo.gpu_va);
        phx_ib_u32(&ib, 0u);
        phx_ib_pkt_end(&ib, 0);

        phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_TASK_INFO);
        ib.task_size_ptr = &ib.buf[ib.cdw++];
        phx_ib_u32(&ib, ++s->task_id);
        phx_ib_u32(&ib, 0u);
        phx_ib_pkt_end(&ib, 1);

        phx_ib_pkt_begin(&ib, PHX_RENC_OP_CLOSE_SESSION);
        phx_ib_pkt_end(&ib, 1);

        uint32_t ib_bytes = phx_ib_finish(&ib);
        (void)phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_ENC_IB_OFF, ib_bytes, NULL);
    }
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->bs_bo);
    phx_vcn_bo_free(c, &s->input_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->session_bo);
    uint32_t keep_compact = s->stats_compact_flag;
    uint32_t keep_aud     = s->emit_aud_flag;
    memset(s, 0, sizeof(*s));
    s->stats_compact_flag = keep_compact;
    s->emit_aud_flag      = keep_aud;
}

static inline uint32_t phx_hevc_pick_level_idc(uint32_t w, uint32_t h) {
    uint64_t px = (uint64_t)w * (uint64_t)h;
    if (px <= 1280ull * 720ull)  return 93u;   /* Level 3.1 */
    if (px <= 1920ull * 1080ull) return 123u;  /* Level 4.1 */
    if (px <= 3840ull * 2160ull) return 153u;  /* Level 5.1 */
    return 180u;                               /* Level 6.0 */
}

static inline int phx_vcn_hevc_enc_init(PhxVcnClient *c, PhxVcnHevcEncSession *s,
                                        uint32_t width, uint32_t height,
                                        uint32_t bit_depth_minus8,
                                        uint32_t log2_max_poc) {
    if (!c || !c->conn || !(c->info_flags & PHXN_INFO_VCN) || !s) return -1;
    if (width < 64u || height < 64u || width > 8192u || height > 4320u) return -1;
    if (log2_max_poc < 4u || log2_max_poc > 16u) log2_max_poc = 8u;
    if (bit_depth_minus8 != 0u && bit_depth_minus8 != 2u) bit_depth_minus8 = 0u;

    if (s->initialized && s->width == width && s->height == height &&
        s->bit_depth_minus8 == bit_depth_minus8 && s->log2_max_poc == log2_max_poc) {
        return 0;
    }
    if (s->initialized) phx_vcn_hevc_enc_destroy(c, s);

    uint32_t bpp       = (bit_depth_minus8 > 0u) ? 2u : 1u;
    uint32_t aligned_w = phx_enc_align(width, 64u);
    uint32_t aligned_h = phx_enc_align(height, 16u);
    uint32_t in_pitch  = phx_enc_align(width * bpp, 256u);
    /* Mesa radeon_vcn_enc.c: rec_luma_pitch is in pixels (aligned to 256), while luma_size *= 2 for 10-bit */
    uint32_t rec_pitch = phx_enc_align(aligned_w, 256u);
    uint32_t rec_h     = phx_enc_align(aligned_h, 64u);
    uint32_t num_recon = 8u;

    uint32_t rec_luma_sz   = rec_pitch * rec_h * bpp;
    uint32_t rec_chroma_sz = rec_pitch * (rec_h / 2u) * bpp;
    uint32_t rec_slot_sz   = phx_enc_align(rec_luma_sz + rec_chroma_sz, 4096u);
    uint32_t colloc_off    = rec_slot_sz * num_recon;
    uint32_t colloc_sz     = 2u * 1024u * 1024u;
    uint32_t dpb_sz        = phx_enc_align(colloc_off + colloc_sz, 65536u);

    uint32_t in_luma_sz    = in_pitch * aligned_h;
    uint32_t in_chroma_sz  = in_pitch * (aligned_h / 2u);
    uint32_t input_sz      = phx_enc_align(in_luma_sz + in_chroma_sz, 65536u);

    if (phx_vcn_bo_alloc(c, 128u * 1024u, &s->session_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, dpb_sz, &s->dpb_bo) != 0)           goto fail;
    if (phx_vcn_bo_alloc(c, input_sz, &s->input_bo) != 0)       goto fail;
    if (phx_vcn_bo_alloc(c, PHX_ENC_BS_BO_SIZE, &s->bs_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, PHX_ENC_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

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
    s->level_idc        = phx_hevc_pick_level_idc(width, height);
    s->log2_max_poc     = log2_max_poc;
    s->target_bitrate   = 8000000u;
    s->peak_bitrate     = 12000000u;
    s->fps_num          = 30u;
    s->fps_den          = 1u;
    s->vbv_size         = 8000000u;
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

    PhxEncIb ib;
    phx_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_ENC_IB_OFF));

    /* 1. SESSION_INFO */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_SESSION_INFO);
    phx_ib_u32(&ib, PHX_RENC_IF_VERSION);
    phx_ib_addr(&ib, s->session_bo.gpu_va);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 0);

    /* 2. TASK_INFO */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    phx_ib_u32(&ib, ++s->task_id);
    phx_ib_u32(&ib, 0u); /* allowed_max_num_feedbacks = 0 for init */
    phx_ib_pkt_end(&ib, 1);

    /* 3. OP_INITIALIZE */
    phx_ib_pkt_begin(&ib, PHX_RENC_OP_INITIALIZE);
    phx_ib_pkt_end(&ib, 1);

    /* 4. SESSION_INIT (HEVC) */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_SESSION_INIT);
    phx_ib_u32(&ib, PHX_RENC_STD_HEVC);
    phx_ib_u32(&ib, s->aligned_w);
    phx_ib_u32(&ib, s->aligned_h);
    phx_ib_u32(&ib, s->aligned_w - s->width);
    phx_ib_u32(&ib, s->aligned_h - s->height);
    phx_ib_u32(&ib, 0u); /* pre_encode_mode */
    phx_ib_u32(&ib, 0u); /* pre_encode_chroma_enabled */
    phx_ib_u32(&ib, 0u); /* slice_output_enabled */
    phx_ib_u32(&ib, 0u); /* display_remote */
    phx_ib_u32(&ib, 0u); /* VCN 4.0 trailing 0 */
    phx_ib_pkt_end(&ib, 1);

    /* 5. LAYER_CONTROL */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_LAYER_CONTROL);
    phx_ib_u32(&ib, 1u);
    phx_ib_u32(&ib, 1u);
    phx_ib_pkt_end(&ib, 1);

    /* 6. SLICE_CONTROL_HEVC (FIXED_CTBS) */
    phx_ib_pkt_begin(&ib, PHX_RENC_HEVC_SLICE_CONTROL);
    phx_ib_u32(&ib, 0u);       /* RENCODE_HEVC_SLICE_CONTROL_MODE_FIXED_CTBS */
    phx_ib_u32(&ib, num_ctbs);
    phx_ib_u32(&ib, num_ctbs);
    phx_ib_pkt_end(&ib, 1);

    /* 7. SPEC_MISC_HEVC (9 dwords for VCN 3.0/4.0) */
    phx_ib_pkt_begin(&ib, PHX_RENC_HEVC_SPEC_MISC);
    phx_ib_u32(&ib, 0u); /* log2_min_luma_coding_block_size_minus3 = 0 (8x8) */
    phx_ib_u32(&ib, 1u); /* amp_disabled = 1 */
    phx_ib_u32(&ib, 1u); /* strong_intra_smoothing_enabled = 1 */
    phx_ib_u32(&ib, 0u); /* constrained_intra_pred_flag = 0 */
    phx_ib_u32(&ib, 0u); /* cabac_init_flag = 0 */
    phx_ib_u32(&ib, 1u); /* half_pel_enabled = 1 */
    phx_ib_u32(&ib, 1u); /* quarter_pel_enabled = 1 */
    phx_ib_u32(&ib, 0u); /* transform_skip_discarded = 0 (VCN 3.0/4.0) */
    phx_ib_u32(&ib, 0u); /* cu_qp_delta_enabled_flag = 0 (VCN 3.0/4.0) */
    phx_ib_pkt_end(&ib, 1);

    /* 8. RC_SESSION_INIT (CQP / per-pic QP from caller) */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_RC_SESSION_INIT);
    phx_ib_u32(&ib, 0u);  /* RENCODE_RATE_CONTROL_METHOD_NONE */
    phx_ib_u32(&ib, 64u); /* vbv_buffer_level */
    phx_ib_pkt_end(&ib, 1);

    /* 9. LOOP_FILTER_HEVC (7 dwords for VCN 2.0/3.0/4.0) */
    phx_ib_pkt_begin(&ib, PHX_RENC_HEVC_LOOP_FILTER);
    phx_ib_u32(&ib, 1u); /* loop_filter_across_slices_enabled = 1 */
    phx_ib_u32(&ib, 0u); /* deblocking_filter_disabled = 0 */
    phx_ib_u32(&ib, 0u); /* beta_offset_div2 = 0 */
    phx_ib_u32(&ib, 0u); /* tc_offset_div2 = 0 */
    phx_ib_u32(&ib, 0u); /* cb_qp_offset = 0 */
    phx_ib_u32(&ib, 0u); /* cr_qp_offset = 0 */
    phx_ib_u32(&ib, 1u); /* disable_sao = 1 (!sample_adaptive_offset_enabled_flag) */
    phx_ib_pkt_end(&ib, 1);

    /* 10. QUALITY_PARAMS */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_QUALITY_PARAMS);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 11. LAYER_SELECT */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_LAYER_SELECT);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 12. RC_LAYER_INIT */
    uint32_t avg_bits = (uint32_t)(((uint64_t)s->target_bitrate * s->fps_den) / s->fps_num);
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_RC_LAYER_INIT);
    phx_ib_u32(&ib, s->target_bitrate);
    phx_ib_u32(&ib, s->peak_bitrate);
    phx_ib_u32(&ib, s->fps_num);
    phx_ib_u32(&ib, s->fps_den);
    phx_ib_u32(&ib, s->vbv_size);
    phx_ib_u32(&ib, avg_bits);
    phx_ib_u32(&ib, 0u);          /* max_au_size */
    phx_ib_u32(&ib, 0x01010000u); /* qp_delta */
    phx_ib_pkt_end(&ib, 1);

    /* 13. RC_PER_PIC_EX (default QP=26) */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_RC_PER_PIC_EX);
    phx_ib_u32(&ib, 26u); /* qp_i */
    phx_ib_u32(&ib, 26u); /* qp_p */
    phx_ib_u32(&ib, 26u); /* qp_b */
    phx_ib_u32(&ib, 0u);  /* min_qp_i */
    phx_ib_u32(&ib, 51u); /* max_qp_i */
    phx_ib_u32(&ib, 0u);  /* min_qp_p */
    phx_ib_u32(&ib, 51u); /* max_qp_p */
    phx_ib_u32(&ib, 0u);  /* min_qp_b */
    phx_ib_u32(&ib, 51u); /* max_qp_b */
    phx_ib_u32(&ib, 0u);  /* max_au_size_i */
    phx_ib_u32(&ib, 0u);  /* max_au_size_p */
    phx_ib_u32(&ib, 0u);  /* max_au_size_b */
    phx_ib_u32(&ib, 0u);  /* enabled_filler_data */
    phx_ib_u32(&ib, 0u);  /* skip_frame_enable */
    phx_ib_u32(&ib, 0u);  /* enforce_hrd */
    phx_ib_u32(&ib, 0u);  /* qvbr_quality_level */
    phx_ib_pkt_end(&ib, 1);

    /* 14. OP_INIT_RC + OP_INIT_RC_VBV + OP_PRESET_SPEED */
    phx_ib_pkt_begin(&ib, PHX_RENC_OP_INIT_RC);
    phx_ib_pkt_end(&ib, 1);

    phx_ib_pkt_begin(&ib, PHX_RENC_OP_INIT_RC_VBV);
    phx_ib_pkt_end(&ib, 1);

    phx_ib_pkt_begin(&ib, PHX_RENC_OP_PRESET_SPEED);
    phx_ib_pkt_end(&ib, 1);

    uint32_t ib_bytes = phx_ib_finish(&ib);
    __sync_synchronize();
    int rc = phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_ENC_IB_OFF, ib_bytes, NULL);
    __sync_synchronize();
    if (rc != 0) goto fail;

    s->initialized = 1;
    return 0;

fail:
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->bs_bo);
    phx_vcn_bo_free(c, &s->input_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->session_bo);
    return -1;
}

/* ---------- HEVC Annex-B AUD / VPS / SPS / PPS builders (matches Mesa VCN 4.0) ---------- */
static inline uint32_t phx_hevc_emit_aud(uint8_t *out, uint32_t cap, uint32_t pic_type) {
    if (cap < 7u) return 0u;
    /* pic_type in HEVC AUD: 0=I, 1=P/I, 2=B/P/I */
    uint8_t pt = (pic_type == PHX_RENC_PIC_TYPE_I) ? 0u : ((pic_type == PHX_RENC_PIC_TYPE_P) ? 1u : 2u);
    out[0] = 0x00u; out[1] = 0x00u; out[2] = 0x00u; out[3] = 0x01u;
    out[4] = 0x46u; /* nal_unit_type = 35 (AUD_NUT) */
    out[5] = 0x01u; /* nuh_temporal_id_plus1 = 1 */
    out[6] = (uint8_t)((pt << 5) | 0x10u); /* pic_type(3) + rbsp_stop_one_bit(1) + 0000 */
    return 7u;
}

static inline uint32_t phx_hevc_emit_vps(const PhxVcnHevcEncSession *s, uint8_t *out, uint32_t cap) {
    PhxBitWriter bw;
    phx_bw_init_bytes(&bw, out, cap);
    phx_bw_set_epb(&bw, 0);
    phx_bw_bits(&bw, 0x00000001u, 32u);
    phx_bw_bits(&bw, 0x4001u, 16u); /* NALU type 32 (VPS_NUT), temporal_id_plus1=1 */
    phx_bw_set_epb(&bw, 1);

    phx_bw_bits(&bw, 0u, 4u);       /* vps_video_parameter_set_id = 0 */
    phx_bw_bits(&bw, 3u, 2u);       /* vps_base_layer_internal_flag=1, available_flag=1 */
    phx_bw_bits(&bw, 0u, 6u);       /* vps_max_layers_minus1 = 0 */
    phx_bw_bits(&bw, 0u, 3u);       /* vps_max_sub_layers_minus1 = 0 */
    phx_bw_bits(&bw, 1u, 1u);       /* vps_temporal_id_nesting_flag = 1 */
    phx_bw_bits(&bw, 0xFFFFu, 16u); /* vps_reserved_0xffff_16bits */

    /* profile_tier_level(1, 0) */
    phx_bw_bits(&bw, 0u, 2u);              /* general_profile_space = 0 */
    phx_bw_bits(&bw, 0u, 1u);              /* general_tier_flag = 0 (Main tier) */
    phx_bw_bits(&bw, s->profile_idc, 5u);  /* 1 = Main, 2 = Main 10 */
    phx_bw_bits(&bw, (s->profile_idc == 2u) ? 0x20000000u : 0x60000000u, 32u);
    phx_bw_bits(&bw, 0xB0000000u, 32u);    /* progressive, non-interlaced, non-packed, frame_only */
    phx_bw_bits(&bw, 0u, 16u);
    phx_bw_bits(&bw, s->level_idc, 8u);

    phx_bw_bits(&bw, 0u, 1u); /* vps_sub_layer_ordering_info_present_flag = 0 */
    phx_bw_ue(&bw, 4u);       /* vps_max_dec_pic_buffering_minus1[0] = 4 */
    phx_bw_ue(&bw, 0u);       /* vps_max_num_reorder_pics[0] = 0 */
    phx_bw_ue(&bw, 0u);       /* vps_max_latency_increase_plus1[0] = 0 */

    phx_bw_bits(&bw, 0u, 6u); /* vps_max_layer_id = 0 */
    phx_bw_ue(&bw, 0u);       /* vps_num_layer_sets_minus1 = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* vps_timing_info_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* vps_extension_flag = 0 */

    phx_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

static inline uint32_t phx_hevc_emit_sps(const PhxVcnHevcEncSession *s, uint8_t *out, uint32_t cap) {
    PhxBitWriter bw;
    phx_bw_init_bytes(&bw, out, cap);
    phx_bw_set_epb(&bw, 0);
    phx_bw_bits(&bw, 0x00000001u, 32u);
    phx_bw_bits(&bw, 0x4201u, 16u); /* NALU type 33 (SPS_NUT), temporal_id_plus1=1 */
    phx_bw_set_epb(&bw, 1);

    phx_bw_bits(&bw, 0u, 4u); /* sps_video_parameter_set_id = 0 */
    phx_bw_bits(&bw, 0u, 3u); /* sps_max_sub_layers_minus1 = 0 */
    phx_bw_bits(&bw, 1u, 1u); /* sps_temporal_id_nesting_flag = 1 */

    /* profile_tier_level(1, 0) */
    phx_bw_bits(&bw, 0u, 2u);
    phx_bw_bits(&bw, 0u, 1u);
    phx_bw_bits(&bw, s->profile_idc, 5u);
    phx_bw_bits(&bw, (s->profile_idc == 2u) ? 0x20000000u : 0x60000000u, 32u);
    phx_bw_bits(&bw, 0xB0000000u, 32u);
    phx_bw_bits(&bw, 0u, 16u);
    phx_bw_bits(&bw, s->level_idc, 8u);

    phx_bw_ue(&bw, 0u);          /* sps_seq_parameter_set_id = 0 */
    phx_bw_ue(&bw, 1u);          /* chroma_format_idc = 1 (4:2:0) */
    phx_bw_ue(&bw, s->aligned_w);
    phx_bw_ue(&bw, s->aligned_h);

    uint32_t pad_w = s->aligned_w - s->width;
    uint32_t pad_h = s->aligned_h - s->height;
    if (pad_w != 0u || pad_h != 0u) {
        phx_bw_bits(&bw, 1u, 1u);
        phx_bw_ue(&bw, 0u);
        phx_bw_ue(&bw, pad_w / 2u);
        phx_bw_ue(&bw, 0u);
        phx_bw_ue(&bw, pad_h / 2u);
    } else {
        phx_bw_bits(&bw, 0u, 1u);
    }

    phx_bw_ue(&bw, s->bit_depth_minus8);
    phx_bw_ue(&bw, s->bit_depth_minus8);
    phx_bw_ue(&bw, s->log2_max_poc - 4u);

    phx_bw_bits(&bw, 0u, 1u); /* sps_sub_layer_ordering_info_present_flag = 0 */
    phx_bw_ue(&bw, 4u);       /* sps_max_dec_pic_buffering_minus1[0] = 4 */
    phx_bw_ue(&bw, 0u);       /* sps_max_num_reorder_pics[0] = 0 */
    phx_bw_ue(&bw, 0u);       /* sps_max_latency_increase_plus1[0] = 0 */

    phx_bw_ue(&bw, 0u); /* log2_min_luma_coding_block_size_minus3 = 0 (8x8) */
    phx_bw_ue(&bw, 3u); /* log2_diff_max_min_luma_coding_block_size = 3 (64x64 CTB) */
    phx_bw_ue(&bw, 0u); /* log2_min_luma_transform_block_size_minus2 = 0 (4x4) */
    phx_bw_ue(&bw, 3u); /* log2_diff_max_min_transform_block_size = 3 (32x32) */
    phx_bw_ue(&bw, 4u); /* max_transform_hierarchy_depth_inter = 4 (Mesa VCN 4.0) */
    phx_bw_ue(&bw, 4u); /* max_transform_hierarchy_depth_intra = 4 (Mesa VCN 4.0) */

    phx_bw_bits(&bw, 0u, 1u); /* scaling_list_enabled_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* amp_enabled_flag = 0 (matches spec_misc.amp_disabled=1) */
    phx_bw_bits(&bw, 0u, 1u); /* sample_adaptive_offset_enabled_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* pcm_enabled_flag = 0 */

    /* num_short_term_ref_pic_sets = 1: st_rps[0] = 1 negative ref at delta_poc = -1 */
    phx_bw_ue(&bw, 1u);
    phx_bw_ue(&bw, 1u); /* num_negative_pics = 1 */
    phx_bw_ue(&bw, 0u); /* num_positive_pics = 0 */
    phx_bw_ue(&bw, 0u); /* delta_poc_s0_minus1[0] = 0 -> delta = -1 */
    phx_bw_bits(&bw, 1u, 1u); /* used_by_curr_pic_s0_flag[0] = 1 */

    phx_bw_bits(&bw, 0u, 1u); /* long_term_ref_pics_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* sps_temporal_mvp_enabled_flag = 0 */
    phx_bw_bits(&bw, 1u, 1u); /* strong_intra_smoothing_enabled_flag = 1 */
    phx_bw_bits(&bw, 0u, 1u); /* vui_parameters_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* sps_extension_present_flag = 0 */

    phx_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

static inline uint32_t phx_hevc_emit_pps(const PhxVcnHevcEncSession *s, uint8_t *out, uint32_t cap) {
    (void)s;
    PhxBitWriter bw;
    phx_bw_init_bytes(&bw, out, cap);
    phx_bw_set_epb(&bw, 0);
    phx_bw_bits(&bw, 0x00000001u, 32u);
    phx_bw_bits(&bw, 0x4401u, 16u); /* NALU type 34 (PPS_NUT), temporal_id_plus1=1 */
    phx_bw_set_epb(&bw, 1);

    phx_bw_ue(&bw, 0u);       /* pps_pic_parameter_set_id = 0 */
    phx_bw_ue(&bw, 0u);       /* pps_seq_parameter_set_id = 0 */
    phx_bw_bits(&bw, 1u, 1u); /* dependent_slice_segments_enabled_flag = 1 (Mesa VCN 3/4) */
    phx_bw_bits(&bw, 0u, 1u); /* output_flag_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 3u); /* num_extra_slice_header_bits = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* sign_data_hiding_enabled_flag = 0 */
    phx_bw_bits(&bw, 1u, 1u); /* cabac_init_present_flag = 1 */
    phx_bw_ue(&bw, 0u);       /* num_ref_idx_l0_default_active_minus1 = 0 */
    phx_bw_ue(&bw, 0u);       /* num_ref_idx_l1_default_active_minus1 = 0 */
    phx_bw_se(&bw, 0);        /* init_qp_minus26 = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* constrained_intra_pred_flag = 0 */
    phx_bw_bits(&bw, 1u, 1u); /* transform_skip_enabled_flag = 1 (matches transform_skip_discarded=0) */
    phx_bw_bits(&bw, 0u, 1u); /* cu_qp_delta_enabled_flag = 0 (matches spec_misc.cu_qp_delta_enabled=0) */
    phx_bw_se(&bw, 0);        /* pps_cb_qp_offset = 0 */
    phx_bw_se(&bw, 0);        /* pps_cr_qp_offset = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* pps_slice_chroma_qp_offsets_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* weighted_pred_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* weighted_bipred_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* transquant_bypass_enabled_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* tiles_enabled_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* entropy_coding_sync_enabled_flag = 0 */
    phx_bw_bits(&bw, 1u, 1u); /* pps_loop_filter_across_slices_enabled_flag = 1 */
    phx_bw_bits(&bw, 1u, 1u); /* deblocking_filter_control_present_flag = 1 */
    phx_bw_bits(&bw, 0u, 1u); /* deblocking_filter_override_enabled_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* pps_deblocking_filter_disabled_flag = 0 */
    phx_bw_se(&bw, 0);        /* pps_beta_offset_div2 = 0 */
    phx_bw_se(&bw, 0);        /* pps_tc_offset_div2 = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* pps_scaling_list_data_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* lists_modification_present_flag = 0 */
    phx_bw_ue(&bw, 0u);       /* log2_parallel_merge_level_minus2 = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* slice_segment_header_extension_present_flag = 0 */
    phx_bw_bits(&bw, 0u, 1u); /* pps_extension_present_flag = 0 */

    phx_bw_rbsp_trailing(&bw);
    return bw.byte_len;
}

/* ---------- Core VCN 4.0.2 HEVC Hardware Frame Encode (usable both by AVD stub & direct selftest) ---------- */
typedef struct PhxHevcEncFrameReq {
    const uint8_t *luma_ptr;      /* CPU NV12/P010 Y plane (if input_surf == NULL) */
    uint32_t       luma_stride;
    const uint8_t *chroma_ptr;    /* CPU NV12/P010 UV plane (if input_surf == NULL) */
    uint32_t       chroma_stride;
    IOSurfaceRef   input_surf;    /* macOS IOSurface (if non-NULL, locked & copied) */
    uint32_t       width;
    uint32_t       height;
    uint32_t       bit_depth_minus8; /* 0 = 8-bit, 2 = 10-bit */
    uint32_t       log2_max_poc;     /* default 8 */
    uint32_t       pic_type;         /* PHX_RENC_PIC_TYPE_I (2) or _P (1) */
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
} PhxHevcEncFrameReq;

static inline int phx_hevc_ring_append(uint8_t *ring, uint32_t ring_sz, uint32_t *wptr,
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

static inline int phx_vcn_hevc_enc_submit_req(PhxVcnClient *c, PhxVcnHevcEncSession *s,
                                              const PhxHevcEncFrameReq *req,
                                              uint8_t *out_ring, uint32_t out_ring_sz,
                                              uint32_t *out_total_bytes, uint32_t *out_fb_status) {
    if (!c || !c->conn || !(c->info_flags & PHXN_INFO_VCN) || !s || !req || !out_ring || out_ring_sz < 4096u) return -1;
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

    if (phx_vcn_hevc_enc_init(c, s, w, h, bd_m8, log2_poc) != 0) return -3;

    /* Copy input Y + UV planes into VCN input_bo */
    uint32_t bpp = (s->bit_depth_minus8 > 0u) ? 2u : 1u;
    uint32_t row_bytes = s->width * bpp;
    uint8_t *dst_y  = (uint8_t *)s->input_bo.cpu_ptr;
    uint8_t *dst_uv = dst_y + s->in_chroma_off;

    if (req->input_surf) {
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
        for (uint32_t y = 0; y < copy_h; y++) {
            uint8_t *dy = dst_y + (size_t)y * s->in_pitch;
            memcpy(dy, sy + (size_t)y * sby, copy_row_y);
            for (uint32_t x = copy_row_y; x + bpp <= row_bytes; x += bpp)
                memcpy(dy + x, dy + copy_row_y - bpp, bpp);
        }
        for (uint32_t y = copy_h; y < s->aligned_h; y++) {
            memcpy(dst_y + (size_t)y * s->in_pitch, dst_y + (size_t)(copy_h - 1u) * s->in_pitch, row_bytes);
        }
        uint32_t ach = s->aligned_h / 2u;
        uint32_t uv_elem = 2u * bpp;
        for (uint32_t y = 0; y < copy_ch; y++) {
            uint8_t *du = dst_uv + (size_t)y * s->in_pitch;
            memcpy(du, su + (size_t)y * sbu, copy_row_uv);
            if (copy_row_uv >= uv_elem) {
                for (uint32_t x = copy_row_uv; x + uv_elem <= row_bytes; x += uv_elem)
                    memcpy(du + x, du + copy_row_uv - uv_elem, uv_elem);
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
    if (pic_type != PHX_RENC_PIC_TYPE_I && pic_type != PHX_RENC_PIC_TYPE_P) {
        /* VCN 4.0.2 HEVC FW encodes I/P (no HEVC B-frame FW mode); promote any B request cleanly to P */
        pic_type = PHX_RENC_PIC_TYPE_P;
    }

    uint32_t rec_slot = req->rec_slot % s->num_recon;
    uint32_t ref_slot = 0xFFFFFFFFu;
    if (pic_type == PHX_RENC_PIC_TYPE_P) {
        if (req->ref_slot < s->num_recon && s->slots[req->ref_slot].valid) {
            ref_slot = req->ref_slot;
        } else if (s->slots[s->last_rec_slot].valid) {
            ref_slot = s->last_rec_slot;
        } else {
            pic_type = PHX_RENC_PIC_TYPE_I;
            ref_slot = 0xFFFFFFFFu;
        }
        if (pic_type == PHX_RENC_PIC_TYPE_P && ref_slot == rec_slot) {
            rec_slot = (ref_slot + 1u) % s->num_recon;
        }
    }

    uint32_t nal_unit_type = req->nal_unit_type;
    if (pic_type == PHX_RENC_PIC_TYPE_I) {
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
    if (pic_type == PHX_RENC_PIC_TYPE_P && ref_slot < s->num_recon && s->slots[ref_slot].valid) {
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
    volatile uint32_t *fb = (volatile uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_ENC_FB_OFF);
    memset((void *)fb, 0, 256u);

    /* Build VCN 4.0.2 HEVC per-frame encode IB */
    PhxEncIb ib;
    phx_ib_init(&ib, (uint32_t *)((uint8_t *)s->work_bo.cpu_ptr + PHX_ENC_IB_OFF));

    /* 1. SESSION_INFO */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_SESSION_INFO);
    phx_ib_u32(&ib, PHX_RENC_IF_VERSION);
    phx_ib_addr(&ib, s->session_bo.gpu_va);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 0);

    /* 2. TASK_INFO (allowed_max_num_feedbacks = 1) */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_TASK_INFO);
    ib.task_size_ptr = &ib.buf[ib.cdw++];
    phx_ib_u32(&ib, ++s->task_id);
    phx_ib_u32(&ib, 1u);
    phx_ib_pkt_end(&ib, 1);

    /* 3. ENCODE_LATENCY */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_ENCODE_LATENCY);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 4. LAYER_SELECT */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_LAYER_SELECT);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 5. RC_PER_PIC_EX */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_RC_PER_PIC_EX);
    phx_ib_u32(&ib, qp);
    phx_ib_u32(&ib, qp);
    phx_ib_u32(&ib, qp);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 51u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 51u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 51u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 6. SLICE_HEADER (HEVC template — exact match to Mesa radeon_vcn_enc_2_0.c!) */
    {
        uint32_t tmpl[16];
        uint32_t inst[16];
        uint32_t nbits[16];
        memset(tmpl, 0, sizeof(tmpl));
        memset(inst, 0, sizeof(inst));
        memset(nbits, 0, sizeof(nbits));
        uint32_t ii = 0, bits_copied = 0;

        PhxBitWriter bw;
        phx_bw_init_dwords(&bw, tmpl, 16u);
        phx_bw_set_epb(&bw, 0);

        /* Segment 0: HEVC 2-byte NALU header (without start code; VCN FW emits 00 00 00 01) */
        phx_bw_bits(&bw, 0u, 1u);
        phx_bw_bits(&bw, nal_unit_type, 6u);
        phx_bw_bits(&bw, 0u, 6u);
        phx_bw_bits(&bw, tid_plus1, 3u);
        phx_bw_flush_dw_seg(&bw);
        inst[ii]  = PHX_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        /* FIRST_SLICE */
        inst[ii++] = PHX_RENC_HEVC_HDR_FIRST_SLICE;

        /* Segment 1: [no_output_of_prior_pics_flag if IRAP] + slice_pic_parameter_set_id */
        if (nal_unit_type >= 16u && nal_unit_type <= 23u) {
            phx_bw_bits(&bw, 0u, 1u);
        }
        phx_bw_ue(&bw, 0u); /* pps_id = 0 */
        phx_bw_flush_dw_seg(&bw);
        inst[ii]  = PHX_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        /* SLICE_SEGMENT + DEPENDENT_SLICE_END */
        inst[ii++] = PHX_RENC_HEVC_HDR_SLICE_SEG;
        inst[ii++] = PHX_RENC_HEVC_HDR_DEP_SLICE_END;

        /* Segment 2: slice_type, POC, short_term_ref_pic_set, P-slice fields */
        phx_bw_ue(&bw, (pic_type == PHX_RENC_PIC_TYPE_I) ? 2u : 1u);
        if (nal_unit_type != 19u && nal_unit_type != 20u) {
            phx_bw_bits(&bw, poc_lsb, s->log2_max_poc);
            if (pic_type == PHX_RENC_PIC_TYPE_P) {
                if (delta_poc == 1) {
                    /* Reference SPS st_rps[0] (1 negative ref, delta = -1) */
                    phx_bw_bits(&bw, 1u, 1u); /* short_term_ref_pic_set_sps_flag = 1 */
                } else {
                    /* Inline short_term_ref_pic_set for arbitrary POC delta */
                    phx_bw_bits(&bw, 0u, 1u); /* short_term_ref_pic_set_sps_flag = 0 */
                    phx_bw_bits(&bw, 0u, 1u); /* inter_ref_pic_set_prediction_flag = 0 */
                    phx_bw_ue(&bw, 1u);       /* num_negative_pics = 1 */
                    phx_bw_ue(&bw, 0u);       /* num_positive_pics = 0 */
                    phx_bw_ue(&bw, (uint32_t)(delta_poc - 1)); /* delta_poc_s0_minus1 */
                    phx_bw_bits(&bw, 1u, 1u); /* used_by_curr_pic_s0_flag = 1 */
                }
            } else {
                /* Non-IDR I-slice: inline empty st_rps (0 neg, 0 pos) */
                phx_bw_bits(&bw, 0u, 1u); /* short_term_ref_pic_set_sps_flag = 0 */
                phx_bw_bits(&bw, 0u, 1u); /* inter_ref_pic_set_prediction_flag = 0 */
                phx_bw_ue(&bw, 0u);       /* num_negative_pics = 0 */
                phx_bw_ue(&bw, 0u);       /* num_positive_pics = 0 */
            }
        }
        if (pic_type == PHX_RENC_PIC_TYPE_P) {
            phx_bw_bits(&bw, 0u, 1u); /* num_ref_idx_active_override_flag = 0 */
            phx_bw_bits(&bw, 0u, 1u); /* cabac_init_flag = 0 (matches spec_misc.cabac_init_flag=0) */
            phx_bw_ue(&bw, 0u);       /* five_minus_max_num_merge_cand = 0 -> max 5 */
        }
        phx_bw_flush_dw_seg(&bw);
        inst[ii]  = PHX_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        /* SLICE_QP_DELTA */
        inst[ii++] = PHX_RENC_HEVC_HDR_QP_DELTA;

        /* Segment 3: slice_loop_filter_across_slices_enabled_flag = 1 */
        phx_bw_bits(&bw, 1u, 1u);
        phx_bw_flush_dw_seg(&bw);
        inst[ii]  = PHX_RENC_HDR_COPY;
        nbits[ii] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ii++;

        inst[ii++] = PHX_RENC_HDR_END;

        phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_SLICE_HEADER);
        for (int j = 0; j < 16; j++) phx_ib_u32(&ib, tmpl[j]);
        for (int j = 0; j < 16; j++) {
            phx_ib_u32(&ib, inst[j]);
            phx_ib_u32(&ib, nbits[j]);
        }
        phx_ib_pkt_end(&ib, 1);
    }

    /* 7. INPUT_FORMAT (7 dwords! ac_vcn_enc.h: 8_BIT=0, 10_BIT=1; NV12=0, P010=1) */
    uint32_t fmt_bd   = (s->bit_depth_minus8 > 0u) ? 1u : 0u;
    uint32_t fmt_pack = (s->bit_depth_minus8 > 0u) ? 1u : 0u;
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_INPUT_FORMAT);
    phx_ib_u32(&ib, 0u);       /* input_color_volume */
    phx_ib_u32(&ib, 0u);       /* input_color_space = YUV (0) */
    phx_ib_u32(&ib, 0u);       /* input_color_range = STUDIO (0) */
    phx_ib_u32(&ib, 0u);       /* input_chroma_subsampling = 4:2:0 (0) */
    phx_ib_u32(&ib, 0u);       /* input_chroma_location = INTERSTITIAL (0) */
    phx_ib_u32(&ib, fmt_bd);   /* input_color_bit_depth */
    phx_ib_u32(&ib, fmt_pack); /* input_color_packing_format = NV12(0) / P010(1) */
    phx_ib_pkt_end(&ib, 1);

    /* 8. OUTPUT_FORMAT */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_OUTPUT_FORMAT);
    phx_ib_u32(&ib, 0u);     /* color_volume */
    phx_ib_u32(&ib, 0u);     /* color_range */
    phx_ib_u32(&ib, 0u);     /* chroma_location */
    phx_ib_u32(&ib, fmt_bd); /* color_bit_depth */
    phx_ib_pkt_end(&ib, 1);

    /* 9. INTRA_REFRESH */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_INTRA_REFRESH);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 10. CTX_BUFFER (VCN 4.0 layout: 4 dwords per recon slot + colloc_off) */
    uint32_t rec_luma_sz = s->rec_pitch * s->rec_h * bpp;
    uint32_t rec_slot_sz = phx_enc_align(rec_luma_sz + s->rec_pitch * (s->rec_h / 2u) * bpp, 4096u);
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_CTX_BUFFER);
    phx_ib_addr(&ib, s->dpb_bo.gpu_va);
    phx_ib_u32(&ib, 0u); /* swizzle_mode = LINEAR */
    phx_ib_u32(&ib, s->rec_pitch);
    phx_ib_u32(&ib, s->rec_pitch);
    phx_ib_u32(&ib, s->num_recon);
    for (uint32_t i = 0; i < PHX_RENC_MAX_RECON_PICS; i++) {
        if (i < s->num_recon) {
            uint32_t base = i * rec_slot_sz;
            phx_ib_u32(&ib, base);
            phx_ib_u32(&ib, base + rec_luma_sz);
        } else {
            phx_ib_u32(&ib, 0u);
            phx_ib_u32(&ib, 0u);
        }
        phx_ib_u32(&ib, 0u); /* unused offset 1 (AV1 only) */
        phx_ib_u32(&ib, 0u); /* unused offset 2 (AV1 only) */
    }
    phx_ib_u32(&ib, 0u); /* pre_encode_luma_pitch */
    phx_ib_u32(&ib, 0u); /* pre_encode_chroma_pitch */
    for (uint32_t i = 0; i < PHX_RENC_MAX_RECON_PICS; i++) {
        phx_ib_u32(&ib, 0u);
        phx_ib_u32(&ib, 0u);
        phx_ib_u32(&ib, 0u);
        phx_ib_u32(&ib, 0u);
    }
    phx_ib_u32(&ib, 0u); /* pre_encode rgb r */
    phx_ib_u32(&ib, 0u); /* pre_encode rgb g */
    phx_ib_u32(&ib, 0u); /* pre_encode rgb b */
    phx_ib_u32(&ib, 0u); /* two_pass_search_center_map_offset */
    phx_ib_u32(&ib, s->colloc_off);
    phx_ib_pkt_end(&ib, 1);

    /* 11. BITSTREAM_BUF */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_BITSTREAM_BUF);
    phx_ib_u32(&ib, 0u); /* LINEAR */
    phx_ib_addr(&ib, s->bs_bo.gpu_va);
    phx_ib_u32(&ib, PHX_ENC_BS_BO_SIZE);
    phx_ib_u32(&ib, 0u);
    phx_ib_pkt_end(&ib, 1);

    /* 12. FEEDBACK_BUF */
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_FEEDBACK_BUF);
    phx_ib_u32(&ib, 0u); /* LINEAR */
    phx_ib_addr(&ib, s->work_bo.gpu_va + PHX_ENC_FB_OFF);
    phx_ib_u32(&ib, 4096u);
    phx_ib_u32(&ib, 40u);
    phx_ib_pkt_end(&ib, 1);

    /* 13. ENCODE_PARAMS (luma pitch in pixels/elements, chroma pitch in UV pairs) */
    uint32_t luma_pitch_units   = s->in_pitch / bpp;
    uint32_t chroma_pitch_units = s->in_pitch / (2u * bpp);
    phx_ib_pkt_begin(&ib, PHX_RENC_PARAM_ENCODE_PARAMS);
    phx_ib_u32(&ib, pic_type);
    phx_ib_u32(&ib, PHX_ENC_BS_BO_SIZE - 4096u);
    phx_ib_addr(&ib, s->input_bo.gpu_va);
    phx_ib_addr(&ib, s->input_bo.gpu_va + s->in_chroma_off);
    phx_ib_u32(&ib, luma_pitch_units);
    phx_ib_u32(&ib, chroma_pitch_units);
    phx_ib_u32(&ib, 0u); /* input swizzle = LINEAR */
    phx_ib_u32(&ib, ref_slot);
    phx_ib_u32(&ib, rec_slot);
    phx_ib_pkt_end(&ib, 1);

    /* 14. OP_ENCODE */
    phx_ib_pkt_begin(&ib, PHX_RENC_OP_ENCODE);
    phx_ib_pkt_end(&ib, 1);

    uint32_t ib_bytes = phx_ib_finish(&ib);
    __sync_synchronize();
    int rc = phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_ENC_IB_OFF, ib_bytes, NULL);
    __sync_synchronize();
    if (rc != 0) return -7;

    /* Read VCN 4.0.2 feedback */
    uint32_t fb_status = fb[1];
    uint32_t vcn_bytes = 0u;
    if (fb_status != 0u && fb[6] >= fb[8]) {
        vcn_bytes = fb[6] - fb[8];
    }
    if (out_fb_status) *out_fb_status = fb_status;
    if (vcn_bytes == 0u || vcn_bytes > PHX_ENC_BS_BO_SIZE) return -8;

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
        hdr_len += phx_hevc_emit_aud(hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len, pic_type);
    }
    if (req->emit_vps) {
        hdr_len += phx_hevc_emit_vps(s, hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len);
    }
    if (req->emit_sps) {
        hdr_len += phx_hevc_emit_sps(s, hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len);
    }
    if (req->emit_pps) {
        hdr_len += phx_hevc_emit_pps(s, hdr_buf + hdr_len, (uint32_t)sizeof(hdr_buf) - hdr_len);
    }

    if ((uint64_t)hdr_len + (uint64_t)vcn_bytes > (uint64_t)out_ring_sz) return -9;
    if (hdr_len > 0u && phx_hevc_ring_append(out_ring, out_ring_sz, &s->ext_ring_wptr, hdr_buf, hdr_len) != 0) return -9;
    if (phx_hevc_ring_append(out_ring, out_ring_sz, &s->ext_ring_wptr,
                             (const uint8_t *)s->bs_bo.cpu_ptr, vcn_bytes) != 0) return -9;

    uint32_t total = hdr_len + vcn_bytes;
    if (out_total_bytes) *out_total_bytes = total;
    return 0;
}

/* ---------- AppleGVAHEVCEncoder AVD cmd_params wrapper (verified against AMDRadeonVADriver2) ---------- */
static inline int phx_vcn_hevc_enc_frame(PhxVcnClient *c, PhxVcnHevcEncSession *s,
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
        uint32_t sw = *(const uint32_t *)(sps + 0xe10);
        uint32_t sh_h = *(const uint32_t *)(sps + 0xe14);
        if (sw >= 64u && sw <= 8192u && sh_h >= 64u && sh_h <= 4320u) {
            w = sw;
            h = sh_h;
        }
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

    uint32_t slice_type = sh ? *(const uint32_t *)(sh + 0x14) : PHX_RENC_PIC_TYPE_I;
    uint32_t pic_type = (slice_type == 0u) ? PHX_RENC_PIC_TYPE_B :
                        ((slice_type == 1u) ? PHX_RENC_PIC_TYPE_P : PHX_RENC_PIC_TYPE_I);
    uint32_t poc_lsb  = sh ? *(const uint32_t *)(sh + 0x20) : s->frame_counter;
    uint32_t qp       = qpi ? *(const uint32_t *)(qpi + 0x10) : 26u;
    if (qp < 10u || qp > 51u) qp = 26u;

    PhxHevcEncFrameReq req;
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
    int rc = phx_vcn_hevc_enc_submit_req(c, s, &req, bs_ring, bs_ring_sz, &total, out_fb_status);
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

#endif /* PHX_VCN_HEVC_ENC_H */
