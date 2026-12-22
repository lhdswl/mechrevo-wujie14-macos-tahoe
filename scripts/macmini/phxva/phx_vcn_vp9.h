#ifndef PHX_VCN_VP9_H
#define PHX_VCN_VP9_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOSurface/IOSurface.h>
#include "phx_vcn_client.h"
#include "phx_vcn_avc.h"
#include "phx_vcn_vp9_default.h"

/*
 * Native AMD VCN 4.0.2 (Phoenix / Radeon 780M) VP9 (8-bit Profile 0 & 10-bit Profile 2)
 * Hardware Video Decoder — Unified Queue (SQ) engine_type = DECODE (0)
 * Cross-verified against Mesa src/amd/common/ac_vcn_dec.{h,c} and AppleGVA Flow_VP9Decoder.
 */

#define RDECODE_CODEC_VP9                             0x00000011u
#define RDECODE_MESSAGE_VP9                           0x0000000Eu
#define RDECODE_MESSAGE_DYNAMIC_DPB                   0x00000010u
#define RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK            0x00000001u
#define RDECODE_CMDBUF_FLAGS_PROB_TBL_BUFFER          0x00001000u
#define RDECODE_VP9_PROBS_DATA_SIZE                   2304u

typedef struct rvcn_dec_message_dynamic_dpb_t2_s {
    uint32_t dpbConfigFlags;
    uint32_t dpbLumaPitch;
    uint32_t dpbLumaAlignedHeight;
    uint32_t dpbLumaAlignedSize;
    uint32_t dpbChromaPitch;
    uint32_t dpbChromaAlignedHeight;
    uint32_t dpbChromaAlignedSize;
    uint32_t dpbArraySize;
    uint32_t dpbCurrLo;
    uint32_t dpbCurrHi;
    uint32_t dpbAddrLo[16];
    uint32_t dpbAddrHi[16];
} rvcn_dec_message_dynamic_dpb_t2_t;

typedef struct rvcn_dec_message_header_3_s {
    uint32_t header_size;
    uint32_t total_size;
    uint32_t num_buffers;
    uint32_t msg_type;
    uint32_t stream_handle;
    uint32_t status_report_feedback_number;
    rvcn_dec_message_index_t index[3];
} rvcn_dec_message_header_3_t;

/* VP9 Frame header flags */
#define RDECODE_VP9_FLAG_SHOW_EXISTING_FRAME          (1u << 0)
#define RDECODE_VP9_FLAG_FRAME_TYPE                   (1u << 1)
#define RDECODE_VP9_FLAG_ERROR_RESILIENT_MODE         (1u << 2)
#define RDECODE_VP9_FLAG_INTRA_ONLY                   (1u << 3)
#define RDECODE_VP9_FLAG_ALLOW_HIGH_PRECISION_MV      (1u << 4)
#define RDECODE_VP9_FLAG_REFRESH_FRAME_CONTEXT        (1u << 5)
#define RDECODE_VP9_FLAG_FRAME_PARALLEL_DECODING      (1u << 6)
#define RDECODE_VP9_FLAG_SEGMENTATION_ENABLED         (1u << 7)
#define RDECODE_VP9_FLAG_SEGMENTATION_UPDATE_MAP      (1u << 8)
#define RDECODE_VP9_FLAG_SEGMENTATION_TEMPORAL_UPDATE (1u << 9)
#define RDECODE_VP9_FLAG_SEGMENTATION_UPDATE_DATA     (1u << 10)
#define RDECODE_VP9_FLAG_MODE_REF_DELTA_ENABLED       (1u << 11)
#define RDECODE_VP9_FLAG_MODE_REF_DELTA_UPDATE        (1u << 12)
#define RDECODE_VP9_FLAG_USE_PREV_IN_FIND_MV_REFS     (1u << 13)
#define RDECODE_VP9_FLAG_USE_UNCOMPRESSED_HEADER      (1u << 14)
#define RDECODE_VP9_FLAG_USE_FRAME_SIZE_AS_OFFSET     (1u << 15)

typedef struct rvcn_dec_message_vp9_s {
    uint32_t frame_header_flags;
    uint8_t  frame_context_idx;
    uint8_t  reset_frame_context;
    uint8_t  curr_pic_idx;
    uint8_t  interp_filter;

    uint8_t  filter_level;
    uint8_t  sharpness_level;
    uint8_t  lf_adj_level[8][4][2];
    uint8_t  base_qindex;
    int8_t   y_dc_delta_q;
    int8_t   uv_ac_delta_q;
    int8_t   uv_dc_delta_q;

    uint8_t  log2_tile_cols;
    uint8_t  log2_tile_rows;
    uint8_t  tx_mode;
    uint8_t  reference_mode;
    uint8_t  chroma_format;

    uint8_t  ref_frame_map[8];
    uint8_t  frame_refs[3];
    uint8_t  ref_frame_sign_bias[3];
    uint8_t  frame_to_show;
    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;

    uint8_t  p010_mode;
    uint8_t  msb_mode;
    uint8_t  luma_10to8;
    uint8_t  chroma_10to8;

    uint32_t vp9_frame_size;
    uint32_t compressed_header_size;
    uint32_t uncompressed_header_size;
    uint8_t  reserved[2];
} rvcn_dec_message_vp9_t;

typedef struct rvcn_dec_vp9_nmv_ctx_mask_s {
    uint16_t classes_mask[2];
    uint16_t bits_mask[2];
    uint8_t  joints_mask;
    uint8_t  sign_mask[2];
    uint8_t  class0_mask[2];
    uint8_t  class0_fp_mask[2];
    uint8_t  fp_mask[2];
    uint8_t  class0_hp_mask[2];
    uint8_t  hp_mask[2];
    uint8_t  reserve[11];
} rvcn_dec_vp9_nmv_ctx_mask_t;

typedef struct rvcn_dec_vp9_nmv_component_s {
    uint8_t sign;
    uint8_t classes[10];
    uint8_t class0[1];
    uint8_t bits[10];
    uint8_t class0_fp[2][3];
    uint8_t fp[3];
    uint8_t class0_hp;
    uint8_t hp;
} rvcn_dec_vp9_nmv_component_t;

typedef struct rvcn_dec_vp9_probs_s {
    rvcn_dec_vp9_nmv_ctx_mask_t  nmvc_mask;
    uint8_t                      coef_probs[4][2][2][6][6][3];
    uint8_t                      y_mode_prob[4][9];
    uint8_t                      uv_mode_prob[10][9];
    uint8_t                      single_ref_prob[5][2];
    uint8_t                      switchable_interp_prob[4][2];
    uint8_t                      partition_prob[16][3];
    uint8_t                      inter_mode_probs[7][3];
    uint8_t                      mbskip_probs[3];
    uint8_t                      intra_inter_prob[4];
    uint8_t                      comp_inter_prob[5];
    uint8_t                      comp_ref_prob[5];
    uint8_t                      tx_probs_32x32[2][3];
    uint8_t                      tx_probs_16x16[2][2];
    uint8_t                      tx_probs_8x8[2][1];
    uint8_t                      mv_joints[3];
    rvcn_dec_vp9_nmv_component_t mv_comps[2];
} rvcn_dec_vp9_probs_t;

typedef struct rvcn_dec_vp9_probs_segment_s {
    union {
        rvcn_dec_vp9_probs_t probs;
        uint8_t              probs_data[RDECODE_VP9_PROBS_DATA_SIZE];
    };
    union {
        struct {
            uint32_t feature_data[8];
            uint8_t  tree_probs[7];
            uint8_t  pred_probs[3];
            uint8_t  abs_delta;
            uint8_t  feature_mask[8];
        } seg;
        uint8_t segment_data[256];
    };
} rvcn_dec_vp9_probs_segment_t;

_Static_assert(sizeof(rvcn_dec_vp9_probs_segment_t) == 2304 + 256, "vp9 probs_segment size");

static inline void phx_vp9_fill_default_probs(void *ptr) {
    rvcn_dec_vp9_probs_t *probs = (rvcn_dec_vp9_probs_t *)ptr;
    memcpy(&probs->coef_probs[0], default_coef_probs_4x4, sizeof(default_coef_probs_4x4));
    memcpy(&probs->coef_probs[1], default_coef_probs_8x8, sizeof(default_coef_probs_8x8));
    memcpy(&probs->coef_probs[2], default_coef_probs_16x16, sizeof(default_coef_probs_16x16));
    memcpy(&probs->coef_probs[3], default_coef_probs_32x32, sizeof(default_coef_probs_32x32));
    memcpy(probs->y_mode_prob, default_if_y_probs, sizeof(default_if_y_probs));
    memcpy(probs->uv_mode_prob, default_if_uv_probs, sizeof(default_if_uv_probs));
    memcpy(probs->single_ref_prob, default_single_ref_p, sizeof(default_single_ref_p));
    memcpy(probs->switchable_interp_prob, default_switchable_interp_prob, sizeof(default_switchable_interp_prob));
    memcpy(probs->partition_prob, default_partition_probs, sizeof(default_partition_probs));
    memcpy(probs->inter_mode_probs, default_inter_mode_probs, sizeof(default_inter_mode_probs));
    memcpy(probs->mbskip_probs, default_skip_probs, sizeof(default_skip_probs));
    memcpy(probs->intra_inter_prob, default_intra_inter_p, sizeof(default_intra_inter_p));
    memcpy(probs->comp_inter_prob, default_comp_inter_p, sizeof(default_comp_inter_p));
    memcpy(probs->comp_ref_prob, default_comp_ref_p, sizeof(default_comp_ref_p));
    memcpy(probs->tx_probs_32x32, default_tx_probs_32x32, sizeof(default_tx_probs_32x32));
    memcpy(probs->tx_probs_16x16, default_tx_probs_16x16, sizeof(default_tx_probs_16x16));
    memcpy(probs->tx_probs_8x8, default_tx_probs_8x8, sizeof(default_tx_probs_8x8));
    memcpy(probs->mv_joints, default_nmv_joints, sizeof(default_nmv_joints));
    memcpy(&probs->mv_comps[0], default_nmv_components, sizeof(default_nmv_components));
    memset(&probs->nmvc_mask, 0, sizeof(rvcn_dec_vp9_nmv_ctx_mask_t));
}

/* ---------- VP9 Bitstream Uncompressed Header Parser (VP9 Spec Section 6.2) ---------- */
typedef struct PhxVp9BitReader {
    const uint8_t *data;
    size_t         len;
    size_t         bitpos;
} PhxVp9BitReader;

static inline uint32_t phx_vp9_rb(PhxVp9BitReader *br, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t byte_idx = br->bitpos >> 3;
        uint32_t bit = 0;
        if (byte_idx < br->len) {
            bit = (uint32_t)((br->data[byte_idx] >> (7 - (br->bitpos & 7))) & 1u);
        }
        v = (v << 1) | bit;
        br->bitpos++;
    }
    return v;
}

static inline int32_t phx_vp9_rs(PhxVp9BitReader *br, int n) {
    int32_t mag = (int32_t)phx_vp9_rb(br, n);
    uint32_t sign = phx_vp9_rb(br, 1);
    return sign ? -mag : mag;
}

static inline int32_t phx_vp9_delta_q(PhxVp9BitReader *br) {
    if (!phx_vp9_rb(br, 1)) return 0;
    return phx_vp9_rs(br, 4);
}

static inline int32_t phx_vp9_clamp(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

/* Persistent VP9 decoder state across frames (loop filter deltas, segmentation, 8-slot ref map) */
typedef struct PhxVp9State {
    int8_t   lf_ref_deltas[4];
    int8_t   lf_mode_deltas[2];

    uint8_t  seg_tree_probs[7];
    uint8_t  seg_pred_probs[3];
    uint8_t  seg_abs_delta;
    uint8_t  seg_feature_mask[8];
    int16_t  seg_feature_data[8][4];

    uint8_t  ref_dpb_idx[8];     /* 8 VP9 virtual ref slots -> physical DPB slot 0..8 */
    uint32_t ref_width[8];
    uint32_t ref_height[8];

    uint32_t prev_width;
    uint32_t prev_height;
    uint8_t  prev_show_frame;
    uint8_t  prev_frame_is_intra;
    uint8_t  bit_depth;          /* 8 or 10 */
} PhxVp9State;

typedef struct PhxVp9ParsedHdr {
    uint8_t  profile;
    uint8_t  show_existing_frame;
    uint8_t  frame_to_show_map_idx;
    uint8_t  frame_type;         /* 0 = KEY, 1 = INTER */
    uint8_t  show_frame;
    uint8_t  error_resilient_mode;
    uint8_t  intra_only;
    uint8_t  reset_frame_context;
    uint8_t  refresh_frame_flags;
    uint8_t  frame_context_idx;
    uint8_t  refresh_frame_context;
    uint8_t  frame_parallel_decoding_mode;
    uint8_t  allow_high_precision_mv;
    uint8_t  interp_filter;
    uint8_t  ref_frame_idx[3];
    uint8_t  ref_frame_sign_bias[3];

    uint32_t width;
    uint32_t height;
    uint8_t  bit_depth;          /* 8 or 10 */

    uint8_t  lf_level;
    uint8_t  lf_sharpness;
    uint8_t  lf_delta_enabled;
    uint8_t  lf_delta_update;

    uint8_t  base_q_idx;
    int8_t   y_dc_delta_q;
    int8_t   uv_dc_delta_q;
    int8_t   uv_ac_delta_q;

    uint8_t  seg_enabled;
    uint8_t  seg_update_map;
    uint8_t  seg_temporal_update;
    uint8_t  seg_update_data;

    uint8_t  log2_tile_cols;
    uint8_t  log2_tile_rows;
    uint32_t uncompressed_header_size;
    uint32_t compressed_header_size;
    uint8_t  use_prev_frame_mvs;
} PhxVp9ParsedHdr;

static inline void phx_vp9_state_reset_lf_seg(PhxVp9State *st) {
    st->lf_ref_deltas[0] = 1;
    st->lf_ref_deltas[1] = 0;
    st->lf_ref_deltas[2] = -1;
    st->lf_ref_deltas[3] = -1;
    st->lf_mode_deltas[0] = 0;
    st->lf_mode_deltas[1] = 0;
    memset(st->seg_tree_probs, 255, sizeof(st->seg_tree_probs));
    memset(st->seg_pred_probs, 255, sizeof(st->seg_pred_probs));
    st->seg_abs_delta = 0;
    memset(st->seg_feature_mask, 0, sizeof(st->seg_feature_mask));
    memset(st->seg_feature_data, 0, sizeof(st->seg_feature_data));
}

static inline void phx_vp9_state_init(PhxVp9State *st) {
    memset(st, 0, sizeof(*st));
    st->bit_depth = 8;
    for (int i = 0; i < 8; i++) st->ref_dpb_idx[i] = 0;
    phx_vp9_state_reset_lf_seg(st);
}

static inline int phx_vp9_parse_uncompressed_hdr(PhxVp9State *st, const uint8_t *bs, size_t bs_len,
                                                 PhxVp9ParsedHdr *h) {
    static const uint8_t kInterpLiteral[4] = { 1, 0, 2, 3 }; /* SMOOTH, REGULAR, SHARP, BILINEAR */
    if (!bs || bs_len < 1) return -1;
    memset(h, 0, sizeof(*h));

    PhxVp9BitReader br = { bs, bs_len, 0 };
    uint32_t marker = phx_vp9_rb(&br, 2);
    if (marker != 2u) return -2;

    uint32_t profile_low  = phx_vp9_rb(&br, 1);
    uint32_t profile_high = phx_vp9_rb(&br, 1);
    h->profile = (uint8_t)((profile_high << 1) | profile_low);
    if (h->profile == 3u) (void)phx_vp9_rb(&br, 1); /* reserved_zero */

    h->show_existing_frame = (uint8_t)phx_vp9_rb(&br, 1);
    if (h->show_existing_frame) {
        h->frame_to_show_map_idx = (uint8_t)phx_vp9_rb(&br, 3);
        h->width     = st->ref_width[h->frame_to_show_map_idx];
        h->height    = st->ref_height[h->frame_to_show_map_idx];
        h->bit_depth = st->bit_depth ? st->bit_depth : 8u;
        return 0;
    }

    h->frame_type           = (uint8_t)phx_vp9_rb(&br, 1);
    h->show_frame           = (uint8_t)phx_vp9_rb(&br, 1);
    h->error_resilient_mode = (uint8_t)phx_vp9_rb(&br, 1);
    h->bit_depth            = st->bit_depth ? st->bit_depth : ((h->profile >= 2u) ? 10u : 8u);

    int frame_is_intra = (h->frame_type == 0u);

    if (h->frame_type == 0u) {
        /* KEY_FRAME */
        uint32_t sc0 = phx_vp9_rb(&br, 8);
        uint32_t sc1 = phx_vp9_rb(&br, 8);
        uint32_t sc2 = phx_vp9_rb(&br, 8);
        if (sc0 != 0x49u || sc1 != 0x83u || sc2 != 0x42u) return -3;

        /* color_config */
        if (h->profile >= 2u) {
            uint32_t ten_or_twelve = phx_vp9_rb(&br, 1);
            h->bit_depth = ten_or_twelve ? 12u : 10u;
        } else {
            h->bit_depth = 8u;
        }
        st->bit_depth = h->bit_depth;
        uint32_t color_space = phx_vp9_rb(&br, 3);
        if (color_space != 7u) {
            (void)phx_vp9_rb(&br, 1); /* color_range */
            if (h->profile == 1u || h->profile == 3u) {
                (void)phx_vp9_rb(&br, 1); /* subsampling_x */
                (void)phx_vp9_rb(&br, 1); /* subsampling_y */
                (void)phx_vp9_rb(&br, 1); /* reserved_zero */
            }
        } else {
            if (h->profile == 1u || h->profile == 3u) {
                (void)phx_vp9_rb(&br, 1); /* reserved_zero */
            }
        }

        h->width  = phx_vp9_rb(&br, 16) + 1u;
        h->height = phx_vp9_rb(&br, 16) + 1u;
        if (phx_vp9_rb(&br, 1)) {
            (void)phx_vp9_rb(&br, 16);
            (void)phx_vp9_rb(&br, 16);
        }
        h->refresh_frame_flags = 0xFFu;
        h->reset_frame_context = 0u;
        phx_vp9_state_reset_lf_seg(st);
    } else {
        /* INTER_FRAME */
        if (!h->show_frame) {
            h->intra_only = (uint8_t)phx_vp9_rb(&br, 1);
        }
        if (h->intra_only) frame_is_intra = 1;

        if (!h->error_resilient_mode) {
            h->reset_frame_context = (uint8_t)phx_vp9_rb(&br, 2);
        }

        if (h->intra_only) {
            uint32_t sc0 = phx_vp9_rb(&br, 8);
            uint32_t sc1 = phx_vp9_rb(&br, 8);
            uint32_t sc2 = phx_vp9_rb(&br, 8);
            if (sc0 != 0x49u || sc1 != 0x83u || sc2 != 0x42u) return -4;

            if (h->profile > 0u) {
                if (h->profile >= 2u) {
                    uint32_t ten_or_twelve = phx_vp9_rb(&br, 1);
                    h->bit_depth = ten_or_twelve ? 12u : 10u;
                } else {
                    h->bit_depth = 8u;
                }
                st->bit_depth = h->bit_depth;
                uint32_t color_space = phx_vp9_rb(&br, 3);
                if (color_space != 7u) {
                    (void)phx_vp9_rb(&br, 1);
                    if (h->profile == 1u || h->profile == 3u) {
                        (void)phx_vp9_rb(&br, 3);
                    }
                } else if (h->profile == 1u || h->profile == 3u) {
                    (void)phx_vp9_rb(&br, 1);
                }
            }
            h->refresh_frame_flags = (uint8_t)phx_vp9_rb(&br, 8);
            h->width  = phx_vp9_rb(&br, 16) + 1u;
            h->height = phx_vp9_rb(&br, 16) + 1u;
            if (phx_vp9_rb(&br, 1)) {
                (void)phx_vp9_rb(&br, 16);
                (void)phx_vp9_rb(&br, 16);
            }
            phx_vp9_state_reset_lf_seg(st);
        } else {
            h->refresh_frame_flags = (uint8_t)phx_vp9_rb(&br, 8);
            for (int i = 0; i < 3; i++) {
                h->ref_frame_idx[i]       = (uint8_t)phx_vp9_rb(&br, 3);
                h->ref_frame_sign_bias[i] = (uint8_t)phx_vp9_rb(&br, 1);
            }
            /* frame_size_with_refs */
            int found_ref = 0;
            for (int i = 0; i < 3; i++) {
                if (phx_vp9_rb(&br, 1)) {
                    uint8_t slot = h->ref_frame_idx[i];
                    h->width  = st->ref_width[slot];
                    h->height = st->ref_height[slot];
                    found_ref = 1;
                    break;
                }
            }
            if (!found_ref) {
                h->width  = phx_vp9_rb(&br, 16) + 1u;
                h->height = phx_vp9_rb(&br, 16) + 1u;
            }
            if (phx_vp9_rb(&br, 1)) {
                (void)phx_vp9_rb(&br, 16);
                (void)phx_vp9_rb(&br, 16);
            }

            h->allow_high_precision_mv = (uint8_t)phx_vp9_rb(&br, 1);
            if (phx_vp9_rb(&br, 1)) {
                h->interp_filter = 4u; /* SWITCHABLE */
            } else {
                h->interp_filter = kInterpLiteral[phx_vp9_rb(&br, 2)];
            }
            if (h->error_resilient_mode) {
                phx_vp9_state_reset_lf_seg(st);
            }
        }
    }

    if (!h->error_resilient_mode) {
        h->refresh_frame_context        = (uint8_t)phx_vp9_rb(&br, 1);
        h->frame_parallel_decoding_mode = (uint8_t)phx_vp9_rb(&br, 1);
    } else {
        h->refresh_frame_context        = 0u;
        h->frame_parallel_decoding_mode = 1u;
    }
    h->frame_context_idx = (uint8_t)phx_vp9_rb(&br, 2);
    if (frame_is_intra || h->error_resilient_mode) {
        h->frame_context_idx = 0u;
    }

    /* loop_filter_params */
    h->lf_level         = (uint8_t)phx_vp9_rb(&br, 6);
    h->lf_sharpness     = (uint8_t)phx_vp9_rb(&br, 3);
    h->lf_delta_enabled = (uint8_t)phx_vp9_rb(&br, 1);
    if (h->lf_delta_enabled) {
        h->lf_delta_update = (uint8_t)phx_vp9_rb(&br, 1);
        if (h->lf_delta_update) {
            for (int i = 0; i < 4; i++) {
                if (phx_vp9_rb(&br, 1)) st->lf_ref_deltas[i] = (int8_t)phx_vp9_rs(&br, 6);
            }
            for (int i = 0; i < 2; i++) {
                if (phx_vp9_rb(&br, 1)) st->lf_mode_deltas[i] = (int8_t)phx_vp9_rs(&br, 6);
            }
        }
    }

    /* quantization_params */
    h->base_q_idx    = (uint8_t)phx_vp9_rb(&br, 8);
    h->y_dc_delta_q  = (int8_t)phx_vp9_delta_q(&br);
    h->uv_dc_delta_q = (int8_t)phx_vp9_delta_q(&br);
    h->uv_ac_delta_q = (int8_t)phx_vp9_delta_q(&br);

    /* segmentation_params */
    h->seg_enabled = (uint8_t)phx_vp9_rb(&br, 1);
    if (h->seg_enabled) {
        h->seg_update_map = (uint8_t)phx_vp9_rb(&br, 1);
        if (h->seg_update_map) {
            for (int i = 0; i < 7; i++) {
                st->seg_tree_probs[i] = phx_vp9_rb(&br, 1) ? (uint8_t)phx_vp9_rb(&br, 8) : 255u;
            }
            h->seg_temporal_update = (uint8_t)phx_vp9_rb(&br, 1);
            for (int i = 0; i < 3; i++) {
                if (h->seg_temporal_update) {
                    st->seg_pred_probs[i] = phx_vp9_rb(&br, 1) ? (uint8_t)phx_vp9_rb(&br, 8) : 255u;
                } else {
                    st->seg_pred_probs[i] = 255u;
                }
            }
        }
        h->seg_update_data = (uint8_t)phx_vp9_rb(&br, 1);
        if (h->seg_update_data) {
            st->seg_abs_delta = (uint8_t)phx_vp9_rb(&br, 1);
            memset(st->seg_feature_mask, 0, sizeof(st->seg_feature_mask));
            memset(st->seg_feature_data, 0, sizeof(st->seg_feature_data));
            for (int i = 0; i < 8; i++) {
                if (phx_vp9_rb(&br, 1)) { /* SEG_LVL_ALT_Q */
                    st->seg_feature_mask[i] |= (1u << 0);
                    st->seg_feature_data[i][0] = (int16_t)phx_vp9_rs(&br, 8);
                }
                if (phx_vp9_rb(&br, 1)) { /* SEG_LVL_ALT_L */
                    st->seg_feature_mask[i] |= (1u << 1);
                    st->seg_feature_data[i][1] = (int16_t)phx_vp9_rs(&br, 6);
                }
                if (phx_vp9_rb(&br, 1)) { /* SEG_LVL_REF_FRAME */
                    st->seg_feature_mask[i] |= (1u << 2);
                    st->seg_feature_data[i][2] = (int16_t)phx_vp9_rb(&br, 2);
                }
                if (phx_vp9_rb(&br, 1)) { /* SEG_LVL_SKIP */
                    st->seg_feature_mask[i] |= (1u << 3);
                    st->seg_feature_data[i][3] = 1;
                }
            }
        }
    }

    /* tile_info */
    uint32_t sb64_cols = (h->width + 63u) >> 6;
    uint32_t min_log2 = 0, max_log2 = 0;
    while ((64u << min_log2) < sb64_cols) min_log2++;
    while ((sb64_cols >> max_log2) >= 4u) max_log2++;
    if (max_log2 > 0u) max_log2--;
    uint32_t log2_cols = min_log2;
    while (log2_cols < max_log2 && phx_vp9_rb(&br, 1)) log2_cols++;
    h->log2_tile_cols = (uint8_t)log2_cols;

    uint32_t log2_rows = phx_vp9_rb(&br, 1);
    if (log2_rows) log2_rows += phx_vp9_rb(&br, 1);
    h->log2_tile_rows = (uint8_t)log2_rows;

    h->compressed_header_size   = phx_vp9_rb(&br, 16);
    h->uncompressed_header_size = (uint32_t)((br.bitpos + 7u) >> 3);

    h->use_prev_frame_mvs = (!h->error_resilient_mode && !frame_is_intra &&
                             st->prev_width == h->width && st->prev_height == h->height &&
                             st->prev_show_frame && !st->prev_frame_is_intra) ? 1u : 0u;
    return 0;
}

/* ---------- VCN 4.0.2 VP9 Decode Session ---------- */
#define PHX_VP9_NUM_DPB_SLOTS  9u
#define PHX_VP9_WORK_MSG_OFF   0x00000u
#define PHX_VP9_WORK_PROB_OFF  0x01000u
#define PHX_VP9_WORK_FB_OFF    0x02000u
#define PHX_VP9_WORK_IB_OFF    0x03000u
#define PHX_VP9_WORK_BS_OFF    0x04000u
#define PHX_VP9_WORK_BS_CAP    (4u * 1024u * 1024u)
#define PHX_VP9_WORK_BO_SIZE   (PHX_VP9_WORK_BS_OFF + PHX_VP9_WORK_BS_CAP)

typedef struct PhxVcnVp9Session {
    int         initialized;
    uint32_t    stream_handle;
    uint32_t    max_w;
    uint32_t    max_h;
    uint32_t    bit_depth;    /* 8 or 10 */
    uint32_t    db_pitch;     /* pitch in pixels/elements */
    uint32_t    db_aligned_h;
    uint32_t    db_luma_sz;
    uint32_t    db_chroma_sz;
    uint32_t    db_slot_sz;
    uint32_t    dpb_size;
    uint32_t    dt_pitch;
    uint32_t    dt_chroma_off;
    uint32_t    dt_size;
    uint32_t    hw_ctx_size;
    uint32_t    frame_counter;
    PhxVp9State vp9;
    PhxVcnBo    session_bo;
    PhxVcnBo    dpb_bo;
    PhxVcnBo    target_bo;
    PhxVcnBo    work_bo;
} PhxVcnVp9Session;

static inline uint32_t phx_vp9_align(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static inline void phx_vcn_vp9_destroy(PhxVcnClient *c, PhxVcnVp9Session *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        uint8_t *w = (uint8_t *)s->work_bo.cpu_ptr;
        uint32_t *msg = (uint32_t *)(w + PHX_VP9_WORK_MSG_OFF);
        memset(msg, 0, 256);
        msg[0] = 0x28u;
        msg[1] = 0x18u;
        msg[2] = 0u;
        msg[3] = RDECODE_MSG_DESTROY;
        msg[4] = s->stream_handle;
        msg[5] = 0u;

        rvcn_decode_buffer_t db;
        memset(&db, 0, sizeof(db));
        db.valid_buf_flag = RDECODE_CMDBUF_FLAGS_MSG_BUFFER | RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;
        uint64_t mva = s->work_bo.gpu_va + PHX_VP9_WORK_MSG_OFF;
        db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
        db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
        uint64_t sva = s->session_bo.gpu_va;
        db.session_context_buffer_address_hi = (uint32_t)(sva >> 32);
        db.session_context_buffer_address_lo = (uint32_t)(sva & 0xFFFFFFFFu);
        phx_vcn_emit_unified_ib((uint32_t *)(w + PHX_VP9_WORK_IB_OFF), &db);
        (void)phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_VP9_WORK_IB_OFF, 43u * 4u, NULL);
    }
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->target_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
}

static inline int phx_vcn_vp9_init(PhxVcnClient *c, PhxVcnVp9Session *s,
                                   uint32_t width, uint32_t height, uint32_t bit_depth) {
    if (bit_depth != 10u) bit_depth = 8u;
    if (s->initialized && width <= s->max_w && height <= s->max_h && s->bit_depth == bit_depth) {
        return 0;
    }
    if (s->initialized) phx_vcn_vp9_destroy(c, s);

    /* Allocate generous max_w/max_h rounded to 64px */
    uint32_t max_w = phx_vp9_align(width, 64u);
    uint32_t max_h = phx_vp9_align(height, 64u);
    uint32_t bpp   = (bit_depth > 8u) ? 2u : 1u;

    /* Mesa ac_vcn_dec.c calc_ctx_size_vp9 (VCN >= 2.0) */
    uint32_t hw_ctx_sz = 2304u * 5u
                       + 32u * 2u * 128u * 68u
                       + 9u * 64u * 2u * 128u * 68u
                       + 8u * 2u * 2u * 8192u
                       + ((bit_depth > 8u) ? (8u * 2u * 4096u) : 0u);
    hw_ctx_sz = phx_vp9_align(hw_ctx_sz, 4096u);
    uint32_t sess_sz = phx_vp9_align(RDECODE_SESSION_CONTEXT_SIZE + hw_ctx_sz, 65536u);

    /* TIER2 Dynamic DPB: 9 linear slots (8 refs + 1 current), 256B-aligned pitch */
    uint32_t dt_pitch_bytes = phx_vp9_align(max_w * bpp, 256u);
    uint32_t dt_h           = phx_vp9_align(max_h, 64u);
    uint32_t dt_chroma_off  = dt_pitch_bytes * dt_h;
    uint32_t db_chroma_sz   = dt_pitch_bytes * (dt_h / 2u);
    uint32_t slot_sz        = phx_vp9_align(dt_chroma_off + db_chroma_sz, 65536u);
    uint32_t dpb_sz         = slot_sz * PHX_VP9_NUM_DPB_SLOTS;
    uint32_t dt_sz          = slot_sz;

    if (phx_vcn_bo_alloc(c, sess_sz, &s->session_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, dpb_sz,  &s->dpb_bo) != 0)     goto fail;
    if (phx_vcn_bo_alloc(c, dt_sz,   &s->target_bo) != 0)  goto fail;
    if (phx_vcn_bo_alloc(c, PHX_VP9_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->session_bo.cpu_ptr, 0, s->session_bo.size);
    memset(s->work_bo.cpu_ptr, 0, PHX_VP9_WORK_BS_OFF);
    /* Initialize VP9 default probabilities in hw_ctx (exact match to Mesa vcn_init_session_buf!) */
    phx_vp9_fill_default_probs((uint8_t *)s->session_bo.cpu_ptr + RDECODE_SESSION_CONTEXT_SIZE);

    s->stream_handle = phx_vcn_alloc_stream_handle();
    s->max_w         = max_w;
    s->max_h         = max_h;
    s->bit_depth     = bit_depth;
    s->db_pitch      = dt_pitch_bytes / bpp;
    s->db_aligned_h  = dt_h;
    s->db_luma_sz    = dt_chroma_off;
    s->db_chroma_sz  = db_chroma_sz;
    s->db_slot_sz    = slot_sz;
    s->dpb_size      = dpb_sz;
    s->dt_pitch      = dt_pitch_bytes / bpp; /* pitch in pixels/elements */
    s->dt_chroma_off = dt_chroma_off;
    s->dt_size       = dt_sz;
    s->hw_ctx_size   = hw_ctx_sz;
    s->frame_counter = 0;
    phx_vp9_state_init(&s->vp9);
    s->vp9.bit_depth = (uint8_t)bit_depth;

    /* Submit RDECODE_MSG_CREATE */
    uint8_t *w = (uint8_t *)s->work_bo.cpu_ptr;
    rvcn_dec_message_header_2_t *hdr = (rvcn_dec_message_header_2_t *)(w + PHX_VP9_WORK_MSG_OFF);
    memset(hdr, 0, 256);
    uint32_t create_off = sizeof(rvcn_dec_message_header_2_t);
    rvcn_dec_message_create_t *cr = (rvcn_dec_message_create_t *)(w + PHX_VP9_WORK_MSG_OFF + create_off);
    hdr->header_size     = sizeof(rvcn_dec_message_header_2_t) - sizeof(rvcn_dec_message_index_t);
    hdr->total_size      = create_off + sizeof(rvcn_dec_message_create_t);
    hdr->num_buffers     = 1u;
    hdr->msg_type        = RDECODE_MSG_CREATE;
    hdr->stream_handle   = s->stream_handle;
    hdr->index[0].message_id = RDECODE_MESSAGE_CREATE;
    hdr->index[0].offset     = create_off;
    hdr->index[0].size       = sizeof(rvcn_dec_message_create_t);
    cr->stream_type      = RDECODE_CODEC_VP9;
    cr->session_flags    = 0u;
    cr->width_in_samples = max_w;
    cr->height_in_samples = max_h;

    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    db.valid_buf_flag = RDECODE_CMDBUF_FLAGS_MSG_BUFFER | RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;
    uint64_t mva = s->work_bo.gpu_va + PHX_VP9_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
    db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
    uint64_t sva = s->session_bo.gpu_va;
    db.session_context_buffer_address_hi = (uint32_t)(sva >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(sva & 0xFFFFFFFFu);
    phx_vcn_emit_unified_ib((uint32_t *)(w + PHX_VP9_WORK_IB_OFF), &db);
    __sync_synchronize();

    if (phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_VP9_WORK_IB_OFF, 43u * 4u, NULL) != 0) {
        goto fail;
    }

    s->initialized = 1;
    return 0;

fail:
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->target_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
    return -1;
}

static inline uint8_t phx_vp9_pick_free_dpb_slot(const PhxVp9State *st, uint8_t refresh_flags) {
    /* Pick a DPB slot 0..8 not referenced by any surviving ref slot (slots NOT overwritten by refresh_flags) */
    uint32_t used = 0;
    for (int i = 0; i < 8; i++) {
        if (!(refresh_flags & (1u << i))) {
            used |= (1u << (st->ref_dpb_idx[i] & 15u));
        }
    }
    /* Also keep all 8 currently-mapped slots untouched during decode of this frame! */
    uint32_t curr_used = 0;
    for (int i = 0; i < 8; i++) {
        curr_used |= (1u << (st->ref_dpb_idx[i] & 15u));
    }
    for (uint8_t k = 0; k < PHX_VP9_NUM_DPB_SLOTS; k++) {
        if (!(curr_used & (1u << k))) return k;
    }
    for (uint8_t k = 0; k < PHX_VP9_NUM_DPB_SLOTS; k++) {
        if (!(used & (1u << k))) return k;
    }
    return 0;
}

/* Decode a single VP9 frame (raw VP9 frame bytes) on VCN 4.0.2 -> IOSurfaceRef (or target_bo) */
static inline int phx_vcn_vp9_decode_raw(PhxVcnClient *c, PhxVcnVp9Session *s,
                                         const uint8_t *bs_data, uint32_t bs_size,
                                         IOSurfaceRef out_surf,
                                         uint32_t *fb_status_out, uint32_t *fb_err_out) {
    if (!c || !s || !bs_data || bs_size < 1 || bs_size > PHX_VP9_WORK_BS_CAP) return -1;

    /* Always parse header into a stack copy so malformed frames never corrupt live session state */
    PhxVp9State next_st;
    if (s->initialized) {
        next_st = s->vp9;
    } else {
        phx_vp9_state_init(&next_st);
    }

    PhxVp9ParsedHdr h;
    if (phx_vp9_parse_uncompressed_hdr(&next_st, bs_data, bs_size, &h) != 0) return -2;

    if (h.width < 16u || h.height < 16u || h.width > 8192u || h.height > 4320u) return -3;
    if (h.bit_depth > 10u) return -4;

    if (!s->initialized || h.width > s->max_w || h.height > s->max_h || s->bit_depth != h.bit_depth) {
        if (phx_vcn_vp9_init(c, s, h.width, h.height, h.bit_depth) != 0) return -5;
        /* Re-parse into fresh session state copy so lf/seg updates are applied */
        next_st = s->vp9;
        if (phx_vp9_parse_uncompressed_hdr(&next_st, bs_data, bs_size, &h) != 0) return -2;
    }
    s->vp9 = next_st;

    uint8_t curr_idx = h.show_existing_frame
                     ? s->vp9.ref_dpb_idx[h.frame_to_show_map_idx]
                     : phx_vp9_pick_free_dpb_slot(&s->vp9, h.refresh_frame_flags);

    uint32_t target_bd = s->bit_depth;
    if (out_surf) {
        OSType pf = IOSurfaceGetPixelFormat(out_surf);
        if (pf == 0x78343230u || pf == 0x78663230u || pf == 0x50303130u) target_bd = 10u;
        else if (pf == 0x34323076u || pf == 0x34323066u || pf == 0x4e563132u) target_bd = 8u;
    }
    if (target_bd > s->bit_depth) target_bd = s->bit_depth; /* never 2x overrun an 8-bit target_bo */
    uint32_t out_bpp         = (target_bd > 8u) ? 2u : 1u;
    uint32_t out_pitch_bytes = phx_vp9_align(h.width * out_bpp, 256u);
    uint32_t out_pitch_px    = out_pitch_bytes / out_bpp;
    uint32_t out_h_aligned   = phx_vp9_align(h.height, 64u);
    uint32_t out_chroma_off  = out_pitch_bytes * out_h_aligned;

    /* Fast path for 1-byte show_existing_frame: our TIER2 DPB slot is already linear NV12/P010! */
    if (h.show_existing_frame && target_bd == s->bit_depth) {
        if (fb_status_out) *fb_status_out = 0u;
        if (fb_err_out)    *fb_err_out    = 0u;
        if (out_surf && IOSurfaceGetPlaneCount(out_surf) >= 2 && IOSurfaceLock(out_surf, 0, NULL) == kIOReturnSuccess) {
            const uint8_t *slot_base = (const uint8_t *)s->dpb_bo.cpu_ptr + (size_t)curr_idx * s->db_slot_sz;
            const uint8_t *src_y  = slot_base;
            const uint8_t *src_uv = slot_base + s->db_luma_sz;
            uint32_t src_pitch_bytes = s->db_pitch * out_bpp;
            uint8_t *dst_y = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 0);
            size_t dst_y_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 0);
            size_t dst_w = IOSurfaceGetWidthOfPlane(out_surf, 0);
            size_t dst_h = IOSurfaceGetHeightOfPlane(out_surf, 0);
            size_t copy_bytes = (dst_w < h.width ? dst_w : h.width) * out_bpp;
            size_t copy_h = dst_h < h.height ? dst_h : h.height;
            if (dst_y && copy_bytes <= dst_y_stride && copy_bytes <= src_pitch_bytes) {
                for (size_t row = 0; row < copy_h; row++) {
                    memcpy(dst_y + row * dst_y_stride, src_y + row * src_pitch_bytes, copy_bytes);
                }
            }
            uint8_t *dst_uv = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 1);
            size_t dst_uv_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 1);
            size_t dst_uv_h = IOSurfaceGetHeightOfPlane(out_surf, 1);
            size_t uv_h = (copy_h + 1u) >> 1;
            if (uv_h > dst_uv_h) uv_h = dst_uv_h;
            if (dst_uv && copy_bytes <= dst_uv_stride && copy_bytes <= src_pitch_bytes) {
                for (size_t row = 0; row < uv_h; row++) {
                    memcpy(dst_uv + row * dst_uv_stride, src_uv + row * src_pitch_bytes, copy_bytes);
                }
            }
            IOSurfaceUnlock(out_surf, 0, NULL);
        }
        return 0;
    }

    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    memcpy(wb + PHX_VP9_WORK_BS_OFF, bs_data, bs_size);
    /* Zero 64 bytes trailing padding for VCN bitstream reader */
    uint32_t pad_len = (bs_size + 64u <= PHX_VP9_WORK_BS_CAP) ? 64u : (PHX_VP9_WORK_BS_CAP - bs_size);
    memset(wb + PHX_VP9_WORK_BS_OFF + bs_size, 0, pad_len);

    /* Clear feedback */
    rvcn_dec_feedback_header_t *fb = (rvcn_dec_feedback_header_t *)(wb + PHX_VP9_WORK_FB_OFF);
    memset(fb, 0, 256);

    /* Build DECODE message header + decode_t + dynamic_dpb_t2_t + vp9_t (TIER2) */
    uint8_t *mb = wb + PHX_VP9_WORK_MSG_OFF;
    memset(mb, 0, 4096);
    rvcn_dec_message_header_3_t *hdr = (rvcn_dec_message_header_3_t *)mb;
    uint32_t off_dec  = sizeof(rvcn_dec_message_header_3_t);
    uint32_t off_ddpb = off_dec + sizeof(rvcn_dec_message_decode_t);
    uint32_t off_vp9  = off_ddpb + sizeof(rvcn_dec_message_dynamic_dpb_t2_t);
    rvcn_dec_message_decode_t         *dec = (rvcn_dec_message_decode_t *)(mb + off_dec);
    rvcn_dec_message_dynamic_dpb_t2_t *t2  = (rvcn_dec_message_dynamic_dpb_t2_t *)(mb + off_ddpb);
    rvcn_dec_message_vp9_t            *vp9 = (rvcn_dec_message_vp9_t *)(mb + off_vp9);

    hdr->header_size   = sizeof(rvcn_dec_message_header_2_t) - sizeof(rvcn_dec_message_index_t);
    hdr->total_size    = off_vp9 + sizeof(rvcn_dec_message_vp9_t);
    hdr->num_buffers   = 3u;
    hdr->msg_type      = RDECODE_MSG_DECODE;
    hdr->stream_handle = s->stream_handle;
    hdr->status_report_feedback_number = ++s->frame_counter;

    hdr->index[0].message_id = RDECODE_MESSAGE_DECODE;
    hdr->index[0].offset     = off_dec;
    hdr->index[0].size       = sizeof(rvcn_dec_message_decode_t);
    hdr->index[1].message_id = RDECODE_MESSAGE_VP9;
    hdr->index[1].offset     = off_vp9;
    hdr->index[1].size       = sizeof(rvcn_dec_message_vp9_t);
    hdr->index[2].message_id = RDECODE_MESSAGE_DYNAMIC_DPB;
    hdr->index[2].offset     = off_ddpb;
    hdr->index[2].size       = sizeof(rvcn_dec_message_dynamic_dpb_t2_t);

    dec->stream_type          = RDECODE_CODEC_VP9;
    dec->decode_flags         = RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK;
    dec->width_in_samples     = h.width;
    dec->height_in_samples    = h.height;
    dec->bsd_size             = bs_size;
    dec->dpb_size             = 0u;
    dec->dt_size              = s->dt_size;
    dec->hw_ctxt_size         = s->hw_ctx_size;
    dec->sw_ctxt_size         = RDECODE_SESSION_CONTEXT_SIZE;
    dec->db_pitch             = s->db_pitch;
    dec->db_pitch_uv          = s->db_pitch / 2u;
    dec->db_aligned_height    = s->db_aligned_h;
    dec->db_swizzle_mode      = 0u; /* LINEAR */
    dec->db_array_mode        = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_pitch             = out_pitch_px;
    dec->dt_uv_pitch          = out_pitch_px / 2u;
    dec->dt_swizzle_mode      = 0u; /* LINEAR */
    dec->dt_array_mode        = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_luma_top_offset   = 0u;
    dec->dt_chroma_top_offset = out_chroma_off;
    dec->mif_wrc_en           = 1u;

    /* Populate TIER2 dynamic DPB slot addresses (9 slots carved from s->dpb_bo) */
    uint64_t curr_va = s->dpb_bo.gpu_va + (uint64_t)curr_idx * s->db_slot_sz;
    t2->dpbArraySize           = 8u;
    t2->dpbCurrLo              = (uint32_t)(curr_va & 0xFFFFFFFFu);
    t2->dpbCurrHi              = (uint32_t)(curr_va >> 32);
    t2->dpbLumaPitch           = s->db_pitch;
    t2->dpbLumaAlignedHeight   = s->db_aligned_h;
    t2->dpbLumaAlignedSize     = s->db_luma_sz;
    t2->dpbChromaPitch         = s->db_pitch / 2u;
    t2->dpbChromaAlignedHeight = s->db_aligned_h / 2u;
    t2->dpbChromaAlignedSize   = s->db_chroma_sz;
    for (int i = 0; i < 8; i++) {
        uint64_t rva = s->dpb_bo.gpu_va + (uint64_t)(s->vp9.ref_dpb_idx[i] % PHX_VP9_NUM_DPB_SLOTS) * s->db_slot_sz;
        t2->dpbAddrLo[i] = (uint32_t)(rva & 0xFFFFFFFFu);
        t2->dpbAddrHi[i] = (uint32_t)(rva >> 32);
    }

    /* Fill rvcn_dec_message_vp9_t (exact match to Mesa ac_vcn_dec.c build_vp9_msg!) */
    uint32_t f = 0u;
    if (h.show_existing_frame)          f |= RDECODE_VP9_FLAG_SHOW_EXISTING_FRAME;
    if (h.frame_type)                   f |= RDECODE_VP9_FLAG_FRAME_TYPE;
    if (h.error_resilient_mode)         f |= RDECODE_VP9_FLAG_ERROR_RESILIENT_MODE;
    if (h.intra_only)                   f |= RDECODE_VP9_FLAG_INTRA_ONLY;
    if (h.allow_high_precision_mv)      f |= RDECODE_VP9_FLAG_ALLOW_HIGH_PRECISION_MV;
    if (h.refresh_frame_context)        f |= RDECODE_VP9_FLAG_REFRESH_FRAME_CONTEXT;
    if (h.frame_parallel_decoding_mode) f |= RDECODE_VP9_FLAG_FRAME_PARALLEL_DECODING;
    if (h.seg_enabled)                  f |= RDECODE_VP9_FLAG_SEGMENTATION_ENABLED;
    if (h.seg_update_map)               f |= RDECODE_VP9_FLAG_SEGMENTATION_UPDATE_MAP;
    if (h.seg_temporal_update)          f |= RDECODE_VP9_FLAG_SEGMENTATION_TEMPORAL_UPDATE;
    if (h.seg_update_data)              f |= RDECODE_VP9_FLAG_SEGMENTATION_UPDATE_DATA;
    if (h.lf_delta_enabled)             f |= RDECODE_VP9_FLAG_MODE_REF_DELTA_ENABLED;
    if (h.lf_delta_update)              f |= RDECODE_VP9_FLAG_MODE_REF_DELTA_UPDATE;
    if (h.use_prev_frame_mvs)           f |= RDECODE_VP9_FLAG_USE_PREV_IN_FIND_MV_REFS;
    vp9->frame_header_flags       = f;
    vp9->frame_context_idx        = h.frame_context_idx;
    vp9->reset_frame_context      = h.reset_frame_context;
    vp9->curr_pic_idx             = curr_idx;
    vp9->interp_filter            = h.interp_filter;
    vp9->filter_level             = h.lf_level;
    vp9->sharpness_level          = h.lf_sharpness;
    vp9->base_qindex              = h.base_q_idx;
    vp9->y_dc_delta_q             = h.y_dc_delta_q;
    vp9->uv_ac_delta_q            = h.uv_ac_delta_q;
    vp9->uv_dc_delta_q            = h.uv_dc_delta_q;
    vp9->log2_tile_cols           = h.log2_tile_cols;
    vp9->log2_tile_rows           = h.log2_tile_rows;
    vp9->chroma_format            = 1u;
    vp9->bit_depth_luma_minus8    = (uint8_t)(s->bit_depth - 8u);
    vp9->bit_depth_chroma_minus8  = (uint8_t)(s->bit_depth - 8u);
    vp9->frame_to_show            = h.show_existing_frame ? s->vp9.ref_dpb_idx[h.frame_to_show_map_idx] : 0u;
    vp9->vp9_frame_size           = 0u;
    vp9->uncompressed_header_size = h.uncompressed_header_size;
    vp9->compressed_header_size   = h.compressed_header_size;

    if (s->bit_depth > 8u) {
        if (target_bd > 8u) {
            vp9->p010_mode = 1u;
            vp9->msb_mode  = 1u;
        } else {
            vp9->luma_10to8   = 1u;
            vp9->chroma_10to8 = 1u;
        }
    }

    /* Loop filter adjustment levels (exact match to Mesa ac_vcn_dec.c lines 1400-1431) */
    int32_t scale = 1 << (h.lf_level >> 5);
    for (int seg = 0; seg < 8; seg++) {
        int32_t base_lvl = (int32_t)h.lf_level;
        if (h.seg_enabled && (s->vp9.seg_feature_mask[seg] & (1u << 1))) {
            int32_t sd = (int32_t)s->vp9.seg_feature_data[seg][1];
            if (!s->vp9.seg_abs_delta) sd += base_lvl;
            base_lvl = phx_vp9_clamp(sd, 0, 63);
        }
        if (!h.lf_delta_enabled) {
            vp9->lf_adj_level[seg][0][0] = (uint8_t)base_lvl;
        } else {
            vp9->lf_adj_level[seg][0][0] = (uint8_t)phx_vp9_clamp(base_lvl + s->vp9.lf_ref_deltas[0] * scale, 0, 63);
        }
        for (int rt = 1; rt < 4; rt++) {
            for (int mt = 0; mt < 2; mt++) {
                if (!h.lf_delta_enabled) {
                    vp9->lf_adj_level[seg][rt][mt] = (uint8_t)base_lvl;
                } else {
                    int32_t inter_lvl = base_lvl + ((int32_t)s->vp9.lf_ref_deltas[rt] + (int32_t)s->vp9.lf_mode_deltas[mt]) * scale;
                    vp9->lf_adj_level[seg][rt][mt] = (uint8_t)phx_vp9_clamp(inter_lvl, 0, 63);
                }
            }
        }
    }

    for (int i = 0; i < 8; i++) vp9->ref_frame_map[i] = s->vp9.ref_dpb_idx[i];
    for (int i = 0; i < 3; i++) {
        /* VCN expects DPB slot indices in frame_refs[] (matching ref_frame_map[] entries) */
        vp9->frame_refs[i]          = s->vp9.ref_dpb_idx[h.ref_frame_idx[i]];
        vp9->ref_frame_sign_bias[i] = h.ref_frame_sign_bias[i];
    }

    /* Segmentation prob/data buffer (sent via RDECODE_CMD_PROB_TBL_BUFFER) */
    rvcn_dec_vp9_probs_segment_t *ps = (rvcn_dec_vp9_probs_segment_t *)(wb + PHX_VP9_WORK_PROB_OFF);
    memset(ps, 0, sizeof(*ps));
    if (h.seg_enabled) {
        for (int i = 0; i < 8; i++) {
            ps->seg.feature_data[i] =
                ((uint32_t)(uint16_t)s->vp9.seg_feature_data[i][0]) |
                (((uint32_t)(uint8_t)s->vp9.seg_feature_data[i][1]) << 16) |
                (((uint32_t)s->vp9.seg_feature_data[i][2] & 0xFu) << 24) |
                (((uint32_t)s->vp9.seg_feature_data[i][3] & 0xFu) << 28);
            ps->seg.feature_mask[i] = s->vp9.seg_feature_mask[i];
        }
        memcpy(ps->seg.tree_probs, s->vp9.seg_tree_probs, 7);
        memcpy(ps->seg.pred_probs, s->vp9.seg_pred_probs, 3);
        ps->seg.abs_delta = s->vp9.seg_abs_delta;
    }

    /* Build Unified Ring decode_buffer IB (TIER2 omits RDECODE_CMDBUF_FLAGS_DPB_BUFFER) */
    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    uint32_t flags = RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER
                   | RDECODE_CMDBUF_FLAGS_MSG_BUFFER
                   | RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER
                   | RDECODE_CMDBUF_FLAGS_PROB_TBL_BUFFER
                   | RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER
                   | RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER;
    db.valid_buf_flag        = flags;
    dec->decode_buffer_flags = flags & ~RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;

    uint64_t va;
    va = s->session_bo.gpu_va;
    db.session_context_buffer_address_hi = (uint32_t)(va >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->session_bo.gpu_va + RDECODE_SESSION_CONTEXT_SIZE;
    db.context_buffer_address_hi = (uint32_t)(va >> 32);
    db.context_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + PHX_VP9_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(va >> 32);
    db.msg_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + PHX_VP9_WORK_PROB_OFF;
    db.prob_tbl_buffer_address_hi = (uint32_t)(va >> 32);
    db.prob_tbl_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + PHX_VP9_WORK_BS_OFF;
    db.bitstream_buffer_address_hi = (uint32_t)(va >> 32);
    db.bitstream_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->target_bo.gpu_va;
    db.target_buffer_address_hi = (uint32_t)(va >> 32);
    db.target_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    phx_vcn_emit_unified_ib((uint32_t *)(wb + PHX_VP9_WORK_IB_OFF), &db);
    __sync_synchronize();

    int rc = phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_VP9_WORK_IB_OFF, 43u * 4u, NULL);
    __sync_synchronize();
    if (fb_status_out) *fb_status_out = fb->status;
    if (fb_err_out)    *fb_err_out    = fb->errorBits;
    if (rc != 0) return rc;

    /* Update reference frame map & previous-frame tracking */
    if (!h.show_existing_frame) {
        for (int i = 0; i < 8; i++) {
            if (h.refresh_frame_flags & (1u << i)) {
                s->vp9.ref_dpb_idx[i] = curr_idx;
                s->vp9.ref_width[i]   = h.width;
                s->vp9.ref_height[i]  = h.height;
            }
        }
        s->vp9.prev_width          = h.width;
        s->vp9.prev_height         = h.height;
        s->vp9.prev_show_frame     = h.show_frame;
        s->vp9.prev_frame_is_intra = (h.frame_type == 0u || h.intra_only) ? 1u : 0u;
    }

    /* Copy decoded linear NV12/P010 -> output IOSurfaceRef */
    if (out_surf && IOSurfaceGetPlaneCount(out_surf) >= 2 && IOSurfaceLock(out_surf, 0, NULL) == kIOReturnSuccess) {
        const uint8_t *src_y  = (const uint8_t *)s->target_bo.cpu_ptr;
        const uint8_t *src_uv = src_y + out_chroma_off;
        uint8_t *dst_y = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 0);
        size_t dst_y_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 0);
        size_t dst_w = IOSurfaceGetWidthOfPlane(out_surf, 0);
        size_t dst_h = IOSurfaceGetHeightOfPlane(out_surf, 0);
        size_t copy_bytes = (dst_w < h.width ? dst_w : h.width) * out_bpp;
        size_t copy_h = dst_h < h.height ? dst_h : h.height;
        if (dst_y && copy_bytes <= dst_y_stride && copy_bytes <= out_pitch_bytes) {
            for (size_t row = 0; row < copy_h; row++) {
                memcpy(dst_y + row * dst_y_stride, src_y + row * out_pitch_bytes, copy_bytes);
            }
        }
        uint8_t *dst_uv = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 1);
        size_t dst_uv_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 1);
        size_t dst_uv_h = IOSurfaceGetHeightOfPlane(out_surf, 1);
        size_t copy_uv_h = dst_uv_h < (copy_h / 2) ? dst_uv_h : (copy_h / 2);
        if (dst_uv && copy_bytes <= dst_uv_stride && copy_bytes <= out_pitch_bytes) {
            for (size_t row = 0; row < copy_uv_h; row++) {
                memcpy(dst_uv + row * dst_uv_stride, src_uv + row * out_pitch_bytes, copy_bytes);
            }
        }
        IOSurfaceUnlock(out_surf, 0, NULL);
    }
    return 0;
}

#endif /* PHX_VCN_VP9_H */
