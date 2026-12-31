#ifndef NINPIA_VCN_AV1_DEC_H
#define NINPIA_VCN_AV1_DEC_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <IOSurface/IOSurface.h>
#include "ninpia_vcn_client.h"
#include "ninpia_vcn_avc.h"
#include "ninpia_vcn_vp9.h"

#ifndef MIN2
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX2
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef CLAMP
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
#endif

#include "ninpia_vcn_av1_default.h"

/*
 * Native AMD VCN 4.0.2 (Phoenix / Radeon 780M) AV1 (8-bit & 10-bit Main Profile)
 * Hardware Video Decoder — Unified Queue (SQ) engine_type = DECODE (0), TIER2 Dynamic DPB.
 * Cross-verified against Mesa src/amd/common/ac_vcn_dec.{h,c} (RDECODE_AV1_VER_1).
 */

#define RDECODE_CODEC_AV1                             0x00000013u
#define RDECODE_MESSAGE_AV1                           0x00000011u

/* AV1 Frame header flags (Mesa ac_vcn_dec.h) */
#define RDECODE_AV1_FLAG_SHOW_FRAME                   (1u << 0)
#define RDECODE_AV1_FLAG_DISABLE_CDF_UPDATE           (1u << 1)
#define RDECODE_AV1_FLAG_REFRESH_FRAME_CONTEXT        (1u << 2)
#define RDECODE_AV1_FLAG_INTRA_ONLY                   (1u << 3)
#define RDECODE_AV1_FLAG_ALLOW_INTRABC                (1u << 4)
#define RDECODE_AV1_FLAG_ALLOW_HIGH_PRECISION_MV      (1u << 5)
#define RDECODE_AV1_FLAG_MONOCHROME                   (1u << 6)
#define RDECODE_AV1_FLAG_SKIP_MODE_FLAG               (1u << 7)
#define RDECODE_AV1_FLAG_USING_QMATRIX                (1u << 8)
#define RDECODE_AV1_FLAG_ENABLE_FILTER_INTRA          (1u << 9)
#define RDECODE_AV1_FLAG_ENABLE_INTRA_EDGE_FILTER     (1u << 10)
#define RDECODE_AV1_FLAG_ENABLE_INTERINTRA_COMPOUND   (1u << 11)
#define RDECODE_AV1_FLAG_ENABLE_MASKED_COMPOUND       (1u << 12)
#define RDECODE_AV1_FLAG_ALLOW_WARPED_MOTION          (1u << 13)
#define RDECODE_AV1_FLAG_ENABLE_DUAL_FILTER           (1u << 14)
#define RDECODE_AV1_FLAG_ENABLE_ORDER_HINT            (1u << 15)
#define RDECODE_AV1_FLAG_ENABLE_JNT_COMP              (1u << 16)
#define RDECODE_AV1_FLAG_ALLOW_REF_FRAME_MVS          (1u << 17)
#define RDECODE_AV1_FLAG_ALLOW_SCREEN_CONTENT_TOOLS   (1u << 18)
#define RDECODE_AV1_FLAG_CUR_FRAME_FORCE_INTEGER_MV   (1u << 19)
#define RDECODE_AV1_FLAG_MODE_REF_DELTA_ENABLED       (1u << 20)
#define RDECODE_AV1_FLAG_MODE_REF_DELTA_UPDATE        (1u << 21)
#define RDECODE_AV1_FLAG_DELTA_Q_PRESENT_FLAG         (1u << 22)
#define RDECODE_AV1_FLAG_DELTA_LF_PRESENT_FLAG        (1u << 23)
#define RDECODE_AV1_FLAG_REDUCED_TX_SET_USED          (1u << 24)
#define RDECODE_AV1_FLAG_SEGMENTATION_ENABLED         (1u << 25)
#define RDECODE_AV1_FLAG_SEGMENTATION_UPDATE_MAP      (1u << 26)
#define RDECODE_AV1_FLAG_SEGMENTATION_TEMPORAL_UPDATE (1u << 27)
#define RDECODE_AV1_FLAG_DELTA_LF_MULTI               (1u << 28)
#define RDECODE_AV1_FLAG_SWITCHABLE_SKIP_MODE         (1u << 29)
#define RDECODE_AV1_FLAG_SKIP_REFERENCE_UPDATE        (1u << 30)
#define RDECODE_AV1_FLAG_DISABLE_REF_FRAME_MVS        (1u << 31)

typedef enum {
    RVCN_DEC_AV1_IDENTITY      = 0,
    RVCN_DEC_AV1_TRANSLATION   = 1,
    RVCN_DEC_AV1_ROTZOOM       = 2,
    RVCN_DEC_AV1_AFFINE        = 3,
    RVCN_DEC_AV1_HORTRAPEZOID  = 4,
    RVCN_DEC_AV1_VERTRAPEZOID  = 5,
    RVCN_DEC_AV1_HOMOGRAPHY    = 6,
    RVCN_DEC_AV1_TRANS_TYPES   = 7,
} rvcn_dec_transformation_type_e;

typedef struct {
    rvcn_dec_transformation_type_e wmtype;
    int32_t wmmat[8];
    int16_t alpha, beta, gamma, delta;
} rvcn_dec_warped_motion_params_t;

typedef struct {
    uint8_t  apply_grain;
    uint8_t  scaling_points_y[14][2];
    uint8_t  num_y_points;
    uint8_t  scaling_points_cb[10][2];
    uint8_t  num_cb_points;
    uint8_t  scaling_points_cr[10][2];
    uint8_t  num_cr_points;
    uint8_t  scaling_shift;
    uint8_t  ar_coeff_lag;
    int8_t   ar_coeffs_y[24];
    int8_t   ar_coeffs_cb[25];
    int8_t   ar_coeffs_cr[25];
    uint8_t  ar_coeff_shift;
    uint8_t  cb_mult;
    uint8_t  cb_luma_mult;
    uint16_t cb_offset;
    uint8_t  cr_mult;
    uint8_t  cr_luma_mult;
    uint16_t cr_offset;
    uint8_t  overlap_flag;
    uint8_t  clip_to_restricted_range;
    uint8_t  bit_depth_minus_8;
    uint8_t  chroma_scaling_from_luma;
    uint8_t  grain_scale_shift;
    uint16_t random_seed;
} rvcn_dec_film_grain_params_t;

typedef struct rvcn_dec_av1_tile_info_s {
    uint32_t offset;
    uint32_t size;
} rvcn_dec_av1_tile_info_t;

typedef struct rvcn_dec_message_av1_s {
    uint32_t frame_header_flags;
    uint32_t current_frame_id;
    uint32_t frame_offset;

    uint8_t  profile;
    uint8_t  is_annexb;
    uint8_t  frame_type;
    uint8_t  primary_ref_frame;
    uint8_t  curr_pic_idx;

    uint8_t  sb_size;
    uint8_t  interp_filter;
    uint8_t  filter_level[2];
    uint8_t  filter_level_u;
    uint8_t  filter_level_v;
    uint8_t  sharpness_level;
    int8_t   ref_deltas[8];
    int8_t   mode_deltas[2];
    uint8_t  base_qindex;
    int8_t   y_dc_delta_q;
    int8_t   u_dc_delta_q;
    int8_t   v_dc_delta_q;
    int8_t   u_ac_delta_q;
    int8_t   v_ac_delta_q;
    int8_t   qm_y;
    int8_t   qm_u;
    int8_t   qm_v;
    int8_t   delta_q_res;
    int8_t   delta_lf_res;

    uint8_t  tile_cols;
    uint8_t  tile_rows;
    uint8_t  tx_mode;
    uint8_t  reference_mode;
    uint8_t  chroma_format;
    uint32_t tile_size_bytes;
    uint32_t context_update_tile_id;
    uint32_t tile_col_start_sb[65];
    uint32_t tile_row_start_sb[65];
    uint32_t max_width;
    uint32_t max_height;
    uint32_t width;
    uint32_t height;
    uint32_t superres_upscaled_width;
    uint8_t  superres_scale_denominator;
    uint8_t  order_hint_bits;

    uint8_t  ref_frame_map[8];
    uint32_t ref_frame_offset[8];
    uint8_t  frame_refs[7];
    uint8_t  ref_frame_sign_bias[7];

    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;

    int32_t  feature_data[8][8];
    uint8_t  feature_mask[8];

    uint8_t  cdef_damping;
    uint8_t  cdef_bits;
    uint16_t cdef_strengths[16];
    uint16_t cdef_uv_strengths[16];
    uint8_t  frame_restoration_type[3];
    uint8_t  log2_restoration_unit_size_minus5[3];

    uint8_t  p010_mode;
    uint8_t  msb_mode;
    uint8_t  luma_10to8;
    uint8_t  chroma_10to8;
    uint8_t  preskip_segid;
    uint8_t  last_active_segid;
    uint8_t  seg_lossless_flag;
    uint8_t  coded_lossless;
    rvcn_dec_film_grain_params_t film_grain;
    uint32_t uncompressed_header_size;
    rvcn_dec_warped_motion_params_t global_motion[8];
    rvcn_dec_av1_tile_info_t tile_info[256];
    uint8_t  reserved[3];
    uint32_t av1_intrabc_workaround;
} rvcn_dec_message_av1_t;

typedef struct rvcn_dec_av1_fg_init_buf_s {
    int16_t  luma_grain_block[64][96];
    int16_t  cb_grain_block[32][48];
    int16_t  cr_grain_block[32][48];
    int16_t  scaling_lut_y[256];
    int16_t  scaling_lut_cb[256];
    int16_t  scaling_lut_cr[256];
    uint16_t temp_tile_left_seed[256];
} rvcn_dec_av1_fg_init_buf_t;

typedef struct rvcn_dec_av1_segment_fg_s {
    union {
        struct {
            uint8_t feature_data[128];
            uint8_t feature_mask[8];
        } seg;
        uint8_t segment_data[256];
    };
    rvcn_dec_av1_fg_init_buf_t fg_buf;
} rvcn_dec_av1_segment_fg_t;

/* ---------- VCN 4.0.2 AV1 Context & Film Grain Initialization (Mesa RDECODE_AV1_VER_1) ---------- */
static inline uint32_t ninpia_av1_align(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint32_t ninpia_av1_frame_ctx_size(void) {
    return ninpia_av1_align((uint32_t)sizeof(rvcn_av1_vcn4_frame_context_t), 2048u);
}

static inline uint32_t ninpia_av1_calc_ctx_size(void) {
    uint32_t fcs = ninpia_av1_frame_ctx_size();
    uint32_t ctx_size = (9u + 4u) * fcs + 9u * 64u * 34u * 512u + 9u * 64u * 34u * 256u * 5u;

    uint32_t num_64  = 68u;
    uint32_t num_128 = 34u;
    uint32_t p64  = ninpia_av1_align(32u * num_64, 256u) * 2u;
    uint32_t p128 = ninpia_av1_align(32u * num_128, 256u) * 2u;
    uint32_t lf64  = p64  * (ninpia_av1_align(1728u, 64u) / 64u);
    uint32_t lf128 = p128 * (ninpia_av1_align(3008u, 64u) / 64u);
    uint32_t sr64  = p64  * (ninpia_av1_align(3232u, 64u) / 64u);
    uint32_t sr128 = p128 * (ninpia_av1_align(6208u, 64u) / 64u);
    uint32_t out64  = p64  * (ninpia_av1_align(1312u, 64u) / 64u);
    uint32_t out128 = p128 * (ninpia_av1_align(2336u, 64u) / 64u);
    uint32_t fg64   = p64  * (ninpia_av1_align(384u, 64u) / 64u);
    uint32_t fg128  = p128 * (ninpia_av1_align(640u, 64u) / 64u);

    ctx_size += (MAX2(lf64, lf128) + MAX2(sr64, sr128) + MAX2(out64, out128) + MAX2(fg64, fg128)) * 2u + 68u * 512u;
    return ninpia_av1_align(ctx_size, 4096u);
}

static inline void ninpia_av1_vcn4_init_mode_probs(rvcn_av1_vcn4_frame_context_t *fc) {
    memcpy(fc->palette_y_size_cdf, default_palette_y_size_cdf, sizeof(default_palette_y_size_cdf));
    memcpy(fc->palette_uv_size_cdf, default_palette_uv_size_cdf, sizeof(default_palette_uv_size_cdf));
    memcpy(fc->palette_y_color_index_cdf, default_palette_y_color_index_cdf, sizeof(default_palette_y_color_index_cdf));
    memcpy(fc->palette_uv_color_index_cdf, default_palette_uv_color_index_cdf, sizeof(default_palette_uv_color_index_cdf));
    memcpy(fc->kf_y_cdf, default_kf_y_mode_cdf, sizeof(default_kf_y_mode_cdf));
    memcpy(fc->angle_delta_cdf, default_angle_delta_cdf, sizeof(default_angle_delta_cdf));
    memcpy(fc->comp_inter_cdf, default_comp_inter_cdf, sizeof(default_comp_inter_cdf));
    memcpy(fc->comp_ref_type_cdf, default_comp_ref_type_cdf, sizeof(default_comp_ref_type_cdf));
    memcpy(fc->uni_comp_ref_cdf, default_uni_comp_ref_cdf, sizeof(default_uni_comp_ref_cdf));
    memcpy(fc->palette_y_mode_cdf, default_palette_y_mode_cdf, sizeof(default_palette_y_mode_cdf));
    memcpy(fc->palette_uv_mode_cdf, default_palette_uv_mode_cdf, sizeof(default_palette_uv_mode_cdf));
    memcpy(fc->comp_ref_cdf, default_comp_ref_cdf, sizeof(default_comp_ref_cdf));
    memcpy(fc->comp_bwdref_cdf, default_comp_bwdref_cdf, sizeof(default_comp_bwdref_cdf));
    memcpy(fc->single_ref_cdf, default_single_ref_cdf, sizeof(default_single_ref_cdf));
    memcpy(fc->txfm_partition_cdf, default_txfm_partition_cdf, sizeof(default_txfm_partition_cdf));
    memcpy(fc->compound_index_cdf, default_compound_idx_cdfs, sizeof(default_compound_idx_cdfs));
    memcpy(fc->comp_group_idx_cdf, default_comp_group_idx_cdfs, sizeof(default_comp_group_idx_cdfs));
    memcpy(fc->newmv_cdf, default_newmv_cdf, sizeof(default_newmv_cdf));
    memcpy(fc->zeromv_cdf, default_zeromv_cdf, sizeof(default_zeromv_cdf));
    memcpy(fc->refmv_cdf, default_refmv_cdf, sizeof(default_refmv_cdf));
    memcpy(fc->drl_cdf, default_drl_cdf, sizeof(default_drl_cdf));
    memcpy(fc->motion_mode_cdf, default_motion_mode_cdf, sizeof(default_motion_mode_cdf));
    memcpy(fc->obmc_cdf, default_obmc_cdf, sizeof(default_obmc_cdf));
    memcpy(fc->inter_compound_mode_cdf, default_inter_compound_mode_cdf, sizeof(default_inter_compound_mode_cdf));
    memcpy(fc->compound_type_cdf, default_compound_type_cdf, sizeof(default_compound_type_cdf));
    memcpy(fc->wedge_idx_cdf, default_wedge_idx_cdf, sizeof(default_wedge_idx_cdf));
    memcpy(fc->interintra_cdf, default_interintra_cdf, sizeof(default_interintra_cdf));
    memcpy(fc->wedge_interintra_cdf, default_wedge_interintra_cdf, sizeof(default_wedge_interintra_cdf));
    memcpy(fc->interintra_mode_cdf, default_interintra_mode_cdf, sizeof(default_interintra_mode_cdf));
    memcpy(fc->pred_cdf, default_segment_pred_cdf, sizeof(default_segment_pred_cdf));
    memcpy(fc->switchable_restore_cdf, default_switchable_restore_cdf, sizeof(default_switchable_restore_cdf));
    memcpy(fc->wiener_restore_cdf, default_wiener_restore_cdf, sizeof(default_wiener_restore_cdf));
    memcpy(fc->sgrproj_restore_cdf, default_sgrproj_restore_cdf, sizeof(default_sgrproj_restore_cdf));
    memcpy(fc->y_mode_cdf, default_if_y_mode_cdf, sizeof(default_if_y_mode_cdf));
    memcpy(fc->uv_mode_cdf, default_uv_mode_cdf, sizeof(default_uv_mode_cdf));
    memcpy(fc->switchable_interp_cdf, default_switchable_interp_cdf, sizeof(default_switchable_interp_cdf));
    memcpy(fc->partition_cdf, default_partition_cdf, sizeof(default_partition_cdf));
    memcpy(fc->intra_ext_tx_cdf, &default_intra_ext_tx_cdf[1], sizeof(default_intra_ext_tx_cdf[1]) * 2);
    memcpy(fc->inter_ext_tx_cdf, &default_inter_ext_tx_cdf[1], sizeof(default_inter_ext_tx_cdf[1]) * 3);
    memcpy(fc->skip_cdfs, default_skip_cdfs, sizeof(default_skip_cdfs));
    memcpy(fc->intra_inter_cdf, default_intra_inter_cdf, sizeof(default_intra_inter_cdf));
    memcpy(fc->tree_cdf, default_seg_tree_cdf, sizeof(default_seg_tree_cdf));
    for (int i = 0; i < SPATIAL_PREDICTION_PROBS; ++i)
        memcpy(fc->spatial_pred_seg_cdf[i], default_spatial_pred_seg_tree_cdf[i], sizeof(default_spatial_pred_seg_tree_cdf[i]));
    memcpy(fc->tx_size_cdf, default_tx_size_cdf, sizeof(default_tx_size_cdf));
    memcpy(fc->delta_q_cdf, default_delta_q_cdf, sizeof(default_delta_q_cdf));
    memcpy(fc->skip_mode_cdfs, default_skip_mode_cdfs, sizeof(default_skip_mode_cdfs));
    memcpy(fc->delta_lf_cdf, default_delta_lf_cdf, sizeof(default_delta_lf_cdf));
    memcpy(fc->delta_lf_multi_cdf, default_delta_lf_multi_cdf, sizeof(default_delta_lf_multi_cdf));
    memcpy(fc->cfl_sign_cdf, default_cfl_sign_cdf, sizeof(default_cfl_sign_cdf));
    memcpy(fc->cfl_alpha_cdf, default_cfl_alpha_cdf, sizeof(default_cfl_alpha_cdf));
    memcpy(fc->filter_intra_cdfs, default_filter_intra_cdfs, sizeof(default_filter_intra_cdfs));
    memcpy(fc->filter_intra_mode_cdf, default_filter_intra_mode_cdf, sizeof(default_filter_intra_mode_cdf));
    memcpy(fc->intrabc_cdf, default_intrabc_cdf, sizeof(default_intrabc_cdf));
}

static inline void ninpia_av1_vcn4_init_mv_probs(rvcn_av1_vcn4_frame_context_t *fc) {
    memcpy(fc->nmvc_joints_cdf, default_nmv_context.joints_cdf, sizeof(default_nmv_context.joints_cdf));
    memcpy(fc->nmvc_0_bits_cdf, default_nmv_context.comps[0].bits_cdf, sizeof(default_nmv_context.comps[0].bits_cdf));
    memcpy(fc->nmvc_0_class0_cdf, default_nmv_context.comps[0].class0_cdf, sizeof(default_nmv_context.comps[0].class0_cdf));
    memcpy(fc->nmvc_0_class0_fp_cdf, default_nmv_context.comps[0].class0_fp_cdf, sizeof(default_nmv_context.comps[0].class0_fp_cdf));
    memcpy(fc->nmvc_0_class0_hp_cdf, default_nmv_context.comps[0].class0_hp_cdf, sizeof(default_nmv_context.comps[0].class0_hp_cdf));
    memcpy(fc->nmvc_0_classes_cdf, default_nmv_context.comps[0].classes_cdf, sizeof(default_nmv_context.comps[0].classes_cdf));
    memcpy(fc->nmvc_0_fp_cdf, default_nmv_context.comps[0].fp_cdf, sizeof(default_nmv_context.comps[0].fp_cdf));
    memcpy(fc->nmvc_0_hp_cdf, default_nmv_context.comps[0].hp_cdf, sizeof(default_nmv_context.comps[0].hp_cdf));
    memcpy(fc->nmvc_0_sign_cdf, default_nmv_context.comps[0].sign_cdf, sizeof(default_nmv_context.comps[0].sign_cdf));
    memcpy(fc->nmvc_1_bits_cdf, default_nmv_context.comps[1].bits_cdf, sizeof(default_nmv_context.comps[1].bits_cdf));
    memcpy(fc->nmvc_1_class0_cdf, default_nmv_context.comps[1].class0_cdf, sizeof(default_nmv_context.comps[1].class0_cdf));
    memcpy(fc->nmvc_1_class0_fp_cdf, default_nmv_context.comps[1].class0_fp_cdf, sizeof(default_nmv_context.comps[1].class0_fp_cdf));
    memcpy(fc->nmvc_1_class0_hp_cdf, default_nmv_context.comps[1].class0_hp_cdf, sizeof(default_nmv_context.comps[1].class0_hp_cdf));
    memcpy(fc->nmvc_1_classes_cdf, default_nmv_context.comps[1].classes_cdf, sizeof(default_nmv_context.comps[1].classes_cdf));
    memcpy(fc->nmvc_1_fp_cdf, default_nmv_context.comps[1].fp_cdf, sizeof(default_nmv_context.comps[1].fp_cdf));
    memcpy(fc->nmvc_1_hp_cdf, default_nmv_context.comps[1].hp_cdf, sizeof(default_nmv_context.comps[1].hp_cdf));
    memcpy(fc->nmvc_1_sign_cdf, default_nmv_context.comps[1].sign_cdf, sizeof(default_nmv_context.comps[1].sign_cdf));
    memcpy(fc->ndvc_joints_cdf, default_nmv_context.joints_cdf, sizeof(default_nmv_context.joints_cdf));
    memcpy(fc->ndvc_0_bits_cdf, default_nmv_context.comps[0].bits_cdf, sizeof(default_nmv_context.comps[0].bits_cdf));
    memcpy(fc->ndvc_0_class0_cdf, default_nmv_context.comps[0].class0_cdf, sizeof(default_nmv_context.comps[0].class0_cdf));
    memcpy(fc->ndvc_0_class0_fp_cdf, default_nmv_context.comps[0].class0_fp_cdf, sizeof(default_nmv_context.comps[0].class0_fp_cdf));
    memcpy(fc->ndvc_0_class0_hp_cdf, default_nmv_context.comps[0].class0_hp_cdf, sizeof(default_nmv_context.comps[0].class0_hp_cdf));
    memcpy(fc->ndvc_0_classes_cdf, default_nmv_context.comps[0].classes_cdf, sizeof(default_nmv_context.comps[0].classes_cdf));
    memcpy(fc->ndvc_0_fp_cdf, default_nmv_context.comps[0].fp_cdf, sizeof(default_nmv_context.comps[0].fp_cdf));
    memcpy(fc->ndvc_0_hp_cdf, default_nmv_context.comps[0].hp_cdf, sizeof(default_nmv_context.comps[0].hp_cdf));
    memcpy(fc->ndvc_0_sign_cdf, default_nmv_context.comps[0].sign_cdf, sizeof(default_nmv_context.comps[0].sign_cdf));
    memcpy(fc->ndvc_1_bits_cdf, default_nmv_context.comps[1].bits_cdf, sizeof(default_nmv_context.comps[1].bits_cdf));
    memcpy(fc->ndvc_1_class0_cdf, default_nmv_context.comps[1].class0_cdf, sizeof(default_nmv_context.comps[1].class0_cdf));
    memcpy(fc->ndvc_1_class0_fp_cdf, default_nmv_context.comps[1].class0_fp_cdf, sizeof(default_nmv_context.comps[1].class0_fp_cdf));
    memcpy(fc->ndvc_1_class0_hp_cdf, default_nmv_context.comps[1].class0_hp_cdf, sizeof(default_nmv_context.comps[1].class0_hp_cdf));
    memcpy(fc->ndvc_1_classes_cdf, default_nmv_context.comps[1].classes_cdf, sizeof(default_nmv_context.comps[1].classes_cdf));
    memcpy(fc->ndvc_1_fp_cdf, default_nmv_context.comps[1].fp_cdf, sizeof(default_nmv_context.comps[1].fp_cdf));
    memcpy(fc->ndvc_1_hp_cdf, default_nmv_context.comps[1].hp_cdf, sizeof(default_nmv_context.comps[1].hp_cdf));
    memcpy(fc->ndvc_1_sign_cdf, default_nmv_context.comps[1].sign_cdf, sizeof(default_nmv_context.comps[1].sign_cdf));
}

static inline void ninpia_av1_vcn4_init_coef_probs(rvcn_av1_vcn4_frame_context_t *fc, int index) {
    memcpy(fc->txb_skip_cdf, av1_default_txb_skip_cdfs[index], sizeof(av1_default_txb_skip_cdfs[index]));
    char *p = (char *)fc->eob_extra_cdf;
    unsigned sz = (unsigned)sizeof(av1_default_eob_extra_cdfs[0][0][0][0]) * EOB_COEF_CONTEXTS_VCN4;
    for (int i = 0; i < AV1_TX_SIZES; i++) {
        for (int j = 0; j < AV1_PLANE_TYPES; j++) {
            memcpy(p, &av1_default_eob_extra_cdfs[index][i][j][3], sz);
            p += sz;
        }
    }
    memcpy(fc->dc_sign_cdf, av1_default_dc_sign_cdfs[index], sizeof(av1_default_dc_sign_cdfs[index]));
    memcpy(fc->coeff_br_cdf, av1_default_coeff_lps_multi_cdfs[index], sizeof(av1_default_coeff_lps_multi_cdfs[index]));
    memcpy(fc->coeff_base_cdf, av1_default_coeff_base_multi_cdfs[index], sizeof(av1_default_coeff_base_multi_cdfs[index]));
    memcpy(fc->coeff_base_eob_cdf, av1_default_coeff_base_eob_multi_cdfs[index], sizeof(av1_default_coeff_base_eob_multi_cdfs[index]));
    memcpy(fc->eob_flag_cdf16, av1_default_eob_multi16_cdfs[index], sizeof(av1_default_eob_multi16_cdfs[index]));
    memcpy(fc->eob_flag_cdf32, av1_default_eob_multi32_cdfs[index], sizeof(av1_default_eob_multi32_cdfs[index]));
    memcpy(fc->eob_flag_cdf64, av1_default_eob_multi64_cdfs[index], sizeof(av1_default_eob_multi64_cdfs[index]));
    memcpy(fc->eob_flag_cdf128, av1_default_eob_multi128_cdfs[index], sizeof(av1_default_eob_multi128_cdfs[index]));
    memcpy(fc->eob_flag_cdf256, av1_default_eob_multi256_cdfs[index], sizeof(av1_default_eob_multi256_cdfs[index]));
    memcpy(fc->eob_flag_cdf512, av1_default_eob_multi512_cdfs[index], sizeof(av1_default_eob_multi512_cdfs[index]));
    memcpy(fc->eob_flag_cdf1024, av1_default_eob_multi1024_cdfs[index], sizeof(av1_default_eob_multi1024_cdfs[index]));
}

static inline void ninpia_av1_init_hw_ctx_probs(uint8_t *hw_ctx) {
    uint32_t fcs = ninpia_av1_frame_ctx_size();
    for (int i = 0; i < 4; i++) {
        rvcn_av1_vcn4_frame_context_t *fc = (rvcn_av1_vcn4_frame_context_t *)(hw_ctx + (size_t)i * fcs);
        ninpia_av1_vcn4_init_mode_probs(fc);
        ninpia_av1_vcn4_init_mv_probs(fc);
        ninpia_av1_vcn4_init_coef_probs(fc, i);
    }
}

static inline int32_t ninpia_av1_fg_rng(uint16_t *seed, int32_t bits) {
    uint16_t v = *seed;
    uint16_t bit = (uint16_t)(((v >> 0) ^ (v >> 1) ^ (v >> 3) ^ (v >> 12)) & 1u);
    v = (uint16_t)((v >> 1) | (bit << 15));
    *seed = v;
    return (int32_t)((v >> (16 - bits)) & ((1u << bits) - 1u));
}

static inline void ninpia_av1_fg_init_scaling(const uint8_t pts[][2], uint8_t num, uint8_t max_num, int16_t lut[256]) {
    if (num == 0) return;
    if (num > max_num) num = max_num;
    for (int32_t i = 0; i < pts[0][0] && i < 256; i++) lut[i] = pts[0][1];
    for (int32_t i = 0; i < (int32_t)num - 1; i++) {
        int32_t dy = (int32_t)pts[i + 1][1] - (int32_t)pts[i][1];
        int32_t dx = (int32_t)pts[i + 1][0] - (int32_t)pts[i][0];
        if (dx <= 0) continue;
        int64_t delta = dy * (int64_t)((65536 + (dx >> 1)) / dx);
        for (int32_t x = 0; x < dx && (int32_t)pts[i][0] + x < 256; x++) {
            lut[pts[i][0] + x] = (int16_t)(pts[i][1] + (int32_t)((x * delta + 32768) >> 16));
        }
    }
    for (int32_t i = pts[num - 1][0]; i < 256; i++) lut[i] = pts[num - 1][1];
}

static inline void ninpia_av1_init_film_grain_buf(const rvcn_dec_film_grain_params_t *fg, rvcn_dec_av1_fg_init_buf_t *fb) {
    int32_t filt_y[73][82], filt_cb[38][44], filt_cr[38][44];
    int16_t tmp_y[64][80] = {{0}}, tmp_cb[32][40] = {{0}}, tmp_cr[32][40] = {{0}};
    int32_t bd = fg->bit_depth_minus_8 + 8;
    int16_t center = (int16_t)(128 << (bd - 8));
    int16_t gmin = (int16_t)(-center);
    int16_t gmax = (int16_t)((256 << (bd - 8)) - 1 - center);
    int32_t shift = 12 - bd + fg->grain_scale_shift;
    int32_t lag = AV1_CLAMP((int32_t)fg->ar_coeff_lag, 0, 3);

    uint16_t seed = fg->random_seed;
    memset(filt_y, 0, sizeof(filt_y));
    for (int y = 0; y < 73; y++) {
        for (int x = 0; x < 82; x++) {
            int32_t g = 0;
            if (fg->num_y_points > 0) {
                int32_t r = ninpia_av1_fg_rng(&seed, 11);
                g = gaussian_sequence[CLAMP(r, 0, 2047)];
            }
            filt_y[y][x] = ROUND_POWER_OF_TWO(g, shift);
        }
    }
    for (int y = 3; y < 73; y++) {
        for (int x = 3; x < 79; x++) {
            int32_t s = 0, pos = 0;
            for (int dr = -lag; dr <= 0; dr++) {
                for (int dc = -lag; dc <= lag; dc++) {
                    if (dr == 0 && dc == 0) break;
                    s += filt_y[y + dr][x + dc] * fg->ar_coeffs_y[pos++];
                }
            }
            filt_y[y][x] = AV1_CLAMP(filt_y[y][x] + ROUND_POWER_OF_TWO(s, fg->ar_coeff_shift), gmin, gmax);
        }
    }

    memset(filt_cb, 0, sizeof(filt_cb));
    seed = (uint16_t)(fg->random_seed ^ 0xb524u);
    for (int y = 0; y < 38; y++) {
        for (int x = 0; x < 44; x++) {
            int32_t g = 0;
            if (fg->num_cb_points || fg->chroma_scaling_from_luma) {
                int32_t r = ninpia_av1_fg_rng(&seed, 11);
                g = gaussian_sequence[CLAMP(r, 0, 2047)];
            }
            filt_cb[y][x] = ROUND_POWER_OF_TWO(g, shift);
        }
    }
    memset(filt_cr, 0, sizeof(filt_cr));
    seed = (uint16_t)(fg->random_seed ^ 0x49d8u);
    for (int y = 0; y < 38; y++) {
        for (int x = 0; x < 44; x++) {
            int32_t g = 0;
            if (fg->num_cr_points || fg->chroma_scaling_from_luma) {
                int32_t r = ninpia_av1_fg_rng(&seed, 11);
                g = gaussian_sequence[CLAMP(r, 0, 2047)];
            }
            filt_cr[y][x] = ROUND_POWER_OF_TWO(g, shift);
        }
    }
    for (int y = 3; y < 38; y++) {
        for (int x = 3; x < 41; x++) {
            int32_t s0 = 0, s1 = 0, pos = 0;
            for (int dr = -lag; dr <= 0; dr++) {
                for (int dc = -lag; dc <= lag; dc++) {
                    int32_t c0 = fg->ar_coeffs_cb[pos];
                    int32_t c1 = fg->ar_coeffs_cr[pos];
                    if (dr == 0 && dc == 0) {
                        if (fg->num_y_points > 0) {
                            int lx = ((x - 3) << 1) + 3;
                            int ly = ((y - 3) << 1) + 3;
                            int32_t luma = filt_y[ly][lx] + filt_y[ly][lx + 1] + filt_y[ly + 1][lx] + filt_y[ly + 1][lx + 1];
                            luma = ROUND_POWER_OF_TWO(luma, 2);
                            s0 += luma * c0;
                            s1 += luma * c1;
                        }
                        break;
                    }
                    s0 += filt_cb[y + dr][x + dc] * c0;
                    s1 += filt_cr[y + dr][x + dc] * c1;
                    pos++;
                }
            }
            filt_cb[y][x] = AV1_CLAMP(filt_cb[y][x] + ROUND_POWER_OF_TWO(s0, fg->ar_coeff_shift), gmin, gmax);
            filt_cr[y][x] = AV1_CLAMP(filt_cr[y][x] + ROUND_POWER_OF_TWO(s1, fg->ar_coeff_shift), gmin, gmax);
        }
    }
    for (int i = 9; i < 73; i++) for (int j = 9; j < 82; j++) tmp_y[i - 9][j - 9] = (int16_t)filt_y[i][j];
    for (int i = 6; i < 38; i++) for (int j = 6; j < 44; j++) {
        tmp_cb[i - 6][j - 6] = (int16_t)filt_cb[i][j];
        tmp_cr[i - 6][j - 6] = (int16_t)filt_cr[i][j];
    }
    int16_t *py = &fb->luma_grain_block[0][0];
    int16_t *pcb = &fb->cb_grain_block[0][0];
    int16_t *pcr = &fb->cr_grain_block[0][0];
    for (int i = 0; i < 64; i++) {
        for (int j = 0; j < 80; j++) *py++ = tmp_y[i][j];
        if (((i + 1) % 4) == 0) py += 64;
    }
    for (int i = 0; i < 32; i++) {
        for (int j = 0; j < 40; j++) { *pcb++ = tmp_cb[i][j]; *pcr++ = tmp_cr[i][j]; }
        if (((i + 1) % 8) == 0) { pcb += 64; pcr += 64; }
    }
    memset(fb->scaling_lut_y, 0, sizeof(fb->scaling_lut_y));
    ninpia_av1_fg_init_scaling(fg->scaling_points_y, fg->num_y_points, 14u, fb->scaling_lut_y);
    if (fg->chroma_scaling_from_luma) {
        memcpy(fb->scaling_lut_cb, fb->scaling_lut_y, sizeof(fb->scaling_lut_y));
        memcpy(fb->scaling_lut_cr, fb->scaling_lut_y, sizeof(fb->scaling_lut_y));
    } else {
        memset(fb->scaling_lut_cb, 0, sizeof(fb->scaling_lut_cb));
        memset(fb->scaling_lut_cr, 0, sizeof(fb->scaling_lut_cr));
        ninpia_av1_fg_init_scaling(fg->scaling_points_cb, fg->num_cb_points, 10u, fb->scaling_lut_cb);
        ninpia_av1_fg_init_scaling(fg->scaling_points_cr, fg->num_cr_points, 10u, fb->scaling_lut_cr);
    }
}

/* ---------- AV1 OBU Bitstream Parser (AV1 Spec Section 5) ---------- */
typedef struct NinpiaAv1BR {
    const uint8_t *data;
    size_t         len;
    size_t         bitpos;
} NinpiaAv1BR;

static inline uint32_t ninpia_av1_f(NinpiaAv1BR *br, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t idx = br->bitpos >> 3;
        uint32_t bit = (idx < br->len) ? (uint32_t)((br->data[idx] >> (7 - (br->bitpos & 7))) & 1u) : 0u;
        v = (v << 1) | bit;
        br->bitpos++;
    }
    return v;
}

static inline uint32_t ninpia_av1_uvlc(NinpiaAv1BR *br) {
    int leading = 0;
    while (leading < 32 && ninpia_av1_f(br, 1) == 0u) leading++;
    if (leading >= 32) return 0xFFFFFFFFu;
    uint32_t v = ninpia_av1_f(br, leading);
    return v + (1u << leading) - 1u;
}

static inline int32_t ninpia_av1_su(NinpiaAv1BR *br, int n) {
    uint32_t v = ninpia_av1_f(br, n);
    uint32_t sign_mask = 1u << (n - 1);
    return (v & sign_mask) ? (int32_t)(v - (sign_mask << 1)) : (int32_t)v;
}

static inline uint32_t ninpia_av1_ns(NinpiaAv1BR *br, uint32_t n) {
    if (n <= 1u) return 0u;
    int w = 0;
    uint32_t t = n;
    while (t > 0u) { w++; t >>= 1; }
    uint32_t m = (1u << w) - n;
    uint32_t v = ninpia_av1_f(br, w - 1);
    if (v < m) return v;
    uint32_t extra = ninpia_av1_f(br, 1);
    return (v << 1) - m + extra;
}

static inline int32_t ninpia_av1_decode_subexp(NinpiaAv1BR *br, int32_t num_syms, int32_t k) {
    int32_t i = 0, mk = 0;
    for (;;) {
        int32_t b2 = i ? (k + i - 1) : k;
        int32_t a = 1 << b2;
        if (num_syms <= mk + 3 * a) {
            return (int32_t)ninpia_av1_ns(br, (uint32_t)(num_syms - mk)) + mk;
        } else {
            if (ninpia_av1_f(br, 1)) {
                i++;
                mk += a;
            } else {
                return (int32_t)ninpia_av1_f(br, b2) + mk;
            }
        }
    }
}

static inline int32_t ninpia_av1_inverse_recenter(int32_t r, int32_t v) {
    if (v > 2 * r) return v;
    if (v & 1) return r - ((v + 1) >> 1);
    return r + (v >> 1);
}

static inline int32_t ninpia_av1_decode_signed_subexp_with_ref(NinpiaAv1BR *br, int32_t low, int32_t high, int32_t r, int32_t k) {
    int32_t n = high - low;
    int32_t rel_r = r - low;
    int32_t v = ninpia_av1_decode_subexp(br, n, k);
    int32_t x;
    if ((rel_r << 1) <= n) {
        x = ninpia_av1_inverse_recenter(rel_r, v);
    } else {
        x = n - 1 - ninpia_av1_inverse_recenter(n - 1 - rel_r, v);
    }
    return x + low;
}

static inline uint32_t ninpia_av1_tile_log2(uint32_t blk_size, uint32_t target) {
    uint32_t k = 0;
    while ((blk_size << k) < target) k++;
    return k;
}

static inline int ninpia_av1_read_leb128(const uint8_t *p, size_t max_len, uint64_t *val_out, size_t *bytes_out) {
    uint64_t val = 0;
    for (size_t i = 0; i < 8 && i < max_len; i++) {
        val |= ((uint64_t)(p[i] & 0x7Fu)) << (i * 7u);
        if (!(p[i] & 0x80u)) {
            *val_out = val;
            *bytes_out = i + 1;
            return 0;
        }
    }
    return -1;
}

typedef struct NinpiaAv1SeqHdr {
    int      valid;
    uint8_t  seq_profile;
    uint8_t  reduced_still_picture_header;
    uint8_t  decoder_model_info_present;
    uint8_t  buffer_delay_length_minus1;
    uint8_t  frame_id_numbers_present;
    uint8_t  delta_frame_id_length_minus2;
    uint8_t  additional_frame_id_length_minus1;
    uint8_t  use_128x128_superblock;
    uint8_t  enable_filter_intra;
    uint8_t  enable_intra_edge_filter;
    uint8_t  enable_interintra_compound;
    uint8_t  enable_masked_compound;
    uint8_t  enable_warped_motion;
    uint8_t  enable_dual_filter;
    uint8_t  enable_order_hint;
    uint8_t  enable_jnt_comp;
    uint8_t  enable_ref_frame_mvs;
    uint8_t  seq_choose_screen_content_tools;
    uint8_t  seq_force_screen_content_tools;
    uint8_t  seq_choose_integer_mv;
    uint8_t  seq_force_integer_mv;
    uint8_t  order_hint_bits; /* 0 if !enable_order_hint, else 1..8 */
    uint8_t  enable_superres;
    uint8_t  enable_cdef;
    uint8_t  enable_restoration;
    uint8_t  film_grain_params_present;
    uint8_t  bit_depth;
    uint8_t  mono_chrome;
    uint8_t  subsampling_x;
    uint8_t  subsampling_y;
    uint8_t  separate_uv_delta_q;
    uint32_t max_frame_width;
    uint32_t max_frame_height;
    uint8_t  frame_width_bits;
    uint8_t  frame_height_bits;
    uint8_t  color_primaries;
    uint8_t  transfer_characteristics;
    uint8_t  matrix_coefficients;
    uint8_t  color_range;
    uint8_t  color_desc_present;
} NinpiaAv1SeqHdr;

typedef struct NinpiaAv1RefSlot {
    uint8_t  valid;
    uint8_t  dpb_idx;
    uint8_t  frame_type;
    uint32_t width;
    uint32_t height;
    uint32_t upscaled_width;
    uint32_t order_hint;
    uint32_t frame_id;
    int8_t   lf_ref_deltas[8];
    int8_t   lf_mode_deltas[2];
    uint8_t  seg_feature_mask[8];
    int32_t  seg_feature_data[8][8];
    uint8_t  gm_type[8];
    int32_t  gm_params[8][6];
    rvcn_dec_film_grain_params_t film_grain;
} NinpiaAv1RefSlot;

typedef struct NinpiaAv1ParsedFrame {
    uint8_t  show_existing_frame;
    uint8_t  frame_to_show_map_idx;
    uint8_t  frame_type; /* 0=KEY, 1=INTER, 2=INTRA_ONLY, 3=SWITCH */
    uint8_t  show_frame;
    uint8_t  showable_frame;
    uint8_t  error_resilient_mode;
    uint8_t  disable_cdf_update;
    uint8_t  allow_screen_content_tools;
    uint8_t  force_integer_mv;
    uint32_t current_frame_id;
    uint32_t width;
    uint32_t height;
    uint32_t upscaled_width;
    uint8_t  use_superres;
    uint8_t  superres_denom;
    uint8_t  allow_intrabc;
    uint8_t  refresh_frame_flags;
    uint32_t order_hint;
    uint8_t  primary_ref_frame;
    uint8_t  ref_frame_idx[7];
    uint8_t  ref_frame_sign_bias[7];
    uint8_t  allow_high_precision_mv;
    uint8_t  interp_filter;
    uint8_t  is_motion_mode_switchable;
    uint8_t  use_ref_frame_mvs;
    uint8_t  disable_frame_end_update_cdf;

    uint8_t  tile_cols;
    uint8_t  tile_rows;
    uint8_t  tile_cols_log2;
    uint8_t  tile_rows_log2;
    uint32_t tile_col_start_sb[65];
    uint32_t tile_row_start_sb[65];
    uint32_t context_update_tile_id;
    uint8_t  tile_size_bytes;

    uint8_t  base_q_idx;
    int8_t   delta_q_y_dc;
    int8_t   delta_q_u_dc;
    int8_t   delta_q_u_ac;
    int8_t   delta_q_v_dc;
    int8_t   delta_q_v_ac;
    uint8_t  using_qmatrix;
    int8_t   qm_y, qm_u, qm_v;

    uint8_t  seg_enabled;
    uint8_t  seg_update_map;
    uint8_t  seg_temporal_update;
    uint8_t  seg_update_data;
    uint8_t  seg_feature_mask[8];
    int32_t  seg_feature_data[8][8];
    uint8_t  coded_lossless;

    uint8_t  delta_q_present;
    uint8_t  delta_q_res;
    uint8_t  delta_lf_present;
    uint8_t  delta_lf_res;
    uint8_t  delta_lf_multi;

    uint8_t  lf_level[4];
    uint8_t  lf_sharpness;
    uint8_t  lf_delta_enabled;
    uint8_t  lf_delta_update;
    int8_t   lf_ref_deltas[8];
    int8_t   lf_mode_deltas[2];

    uint8_t  cdef_damping_minus3;
    uint8_t  cdef_bits;
    uint8_t  cdef_y_pri[8], cdef_y_sec[8];
    uint8_t  cdef_uv_pri[8], cdef_uv_sec[8];

    uint8_t  lr_type[3];
    uint8_t  lr_unit_shift[3]; /* log2_restoration_unit_size - 5 */

    uint8_t  tx_mode;
    uint8_t  reference_select;
    uint8_t  skip_mode_present;
    uint8_t  allow_warped_motion;
    uint8_t  reduced_tx_set;

    uint8_t  gm_type[8];
    int32_t  gm_params[8][6];

    rvcn_dec_film_grain_params_t film_grain;

    uint32_t num_tiles;
    rvcn_dec_av1_tile_info_t tiles[256];
} NinpiaAv1ParsedFrame;

static inline int ninpia_av1_rel_dist(uint32_t a, uint32_t b, uint8_t order_hint_bits) {
    if (!order_hint_bits) return 0;
    int diff = (int)a - (int)b;
    int m = 1 << (order_hint_bits - 1);
    diff = (diff & (m - 1)) - (diff & m);
    return diff;
}

static inline void ninpia_av1_default_lf_deltas(int8_t ref_d[8], int8_t mode_d[2]) {
    ref_d[0] = 1; ref_d[1] = 0; ref_d[2] = 0; ref_d[3] = 0;
    ref_d[4] = -1; ref_d[5] = 0; ref_d[6] = -1; ref_d[7] = -1;
    mode_d[0] = 0; mode_d[1] = 0;
}

static inline void ninpia_av1_default_gm(uint8_t gm_type[8], int32_t gm_params[8][6]) {
    for (int i = 0; i < 8; i++) {
        gm_type[i] = 0;
        gm_params[i][0] = 0;
        gm_params[i][1] = 0;
        gm_params[i][2] = 1 << 16;
        gm_params[i][3] = 0;
        gm_params[i][4] = 0;
        gm_params[i][5] = 1 << 16;
    }
}

static inline int ninpia_av1_parse_seq_hdr(const uint8_t *data, size_t len, NinpiaAv1SeqHdr *s) {
    memset(s, 0, sizeof(*s));
    NinpiaAv1BR br = { data, len, 0 };
    s->seq_profile = (uint8_t)ninpia_av1_f(&br, 3);
    (void)ninpia_av1_f(&br, 1); /* still_picture */
    s->reduced_still_picture_header = (uint8_t)ninpia_av1_f(&br, 1);
    if (s->reduced_still_picture_header) {
        (void)ninpia_av1_f(&br, 5); /* seq_level_idx[0] */
    } else {
        uint32_t timing_present = ninpia_av1_f(&br, 1);
        if (timing_present) {
            (void)ninpia_av1_f(&br, 32); (void)ninpia_av1_f(&br, 32);
            if (ninpia_av1_f(&br, 1)) (void)ninpia_av1_uvlc(&br);
            s->decoder_model_info_present = (uint8_t)ninpia_av1_f(&br, 1);
            if (s->decoder_model_info_present) {
                s->buffer_delay_length_minus1 = (uint8_t)ninpia_av1_f(&br, 5);
                (void)ninpia_av1_f(&br, 32);
                (void)ninpia_av1_f(&br, 5);
                (void)ninpia_av1_f(&br, 5);
            }
        }
        uint32_t initial_display_delay = ninpia_av1_f(&br, 1);
        uint32_t op_cnt = ninpia_av1_f(&br, 5);
        for (uint32_t i = 0; i <= op_cnt; i++) {
            (void)ninpia_av1_f(&br, 12);
            uint32_t lvl = ninpia_av1_f(&br, 5);
            if (lvl > 7u) (void)ninpia_av1_f(&br, 1);
            if (s->decoder_model_info_present) {
                if (ninpia_av1_f(&br, 1)) {
                    int n = (int)s->buffer_delay_length_minus1 + 1;
                    (void)ninpia_av1_f(&br, n); (void)ninpia_av1_f(&br, n); (void)ninpia_av1_f(&br, 1);
                }
            }
            if (initial_display_delay) {
                if (ninpia_av1_f(&br, 1)) (void)ninpia_av1_f(&br, 4);
            }
        }
    }
    s->frame_width_bits  = (uint8_t)(ninpia_av1_f(&br, 4) + 1u);
    s->frame_height_bits = (uint8_t)(ninpia_av1_f(&br, 4) + 1u);
    s->max_frame_width   = ninpia_av1_f(&br, s->frame_width_bits) + 1u;
    s->max_frame_height  = ninpia_av1_f(&br, s->frame_height_bits) + 1u;

    if (!s->reduced_still_picture_header) {
        s->frame_id_numbers_present = (uint8_t)ninpia_av1_f(&br, 1);
        if (s->frame_id_numbers_present) {
            s->delta_frame_id_length_minus2     = (uint8_t)ninpia_av1_f(&br, 4);
            s->additional_frame_id_length_minus1 = (uint8_t)ninpia_av1_f(&br, 3);
        }
    }
    s->use_128x128_superblock   = (uint8_t)ninpia_av1_f(&br, 1);
    s->enable_filter_intra      = (uint8_t)ninpia_av1_f(&br, 1);
    s->enable_intra_edge_filter = (uint8_t)ninpia_av1_f(&br, 1);
    if (s->reduced_still_picture_header) {
        s->seq_force_screen_content_tools = 2u;
        s->seq_force_integer_mv = 2u;
    } else {
        s->enable_interintra_compound = (uint8_t)ninpia_av1_f(&br, 1);
        s->enable_masked_compound     = (uint8_t)ninpia_av1_f(&br, 1);
        s->enable_warped_motion       = (uint8_t)ninpia_av1_f(&br, 1);
        s->enable_dual_filter         = (uint8_t)ninpia_av1_f(&br, 1);
        s->enable_order_hint          = (uint8_t)ninpia_av1_f(&br, 1);
        if (s->enable_order_hint) {
            s->enable_jnt_comp      = (uint8_t)ninpia_av1_f(&br, 1);
            s->enable_ref_frame_mvs = (uint8_t)ninpia_av1_f(&br, 1);
        }
        s->seq_choose_screen_content_tools = (uint8_t)ninpia_av1_f(&br, 1);
        s->seq_force_screen_content_tools  = s->seq_choose_screen_content_tools ? 2u : (uint8_t)ninpia_av1_f(&br, 1);
        if (s->seq_force_screen_content_tools > 0u) {
            s->seq_choose_integer_mv = (uint8_t)ninpia_av1_f(&br, 1);
            s->seq_force_integer_mv  = s->seq_choose_integer_mv ? 2u : (uint8_t)ninpia_av1_f(&br, 1);
        } else {
            s->seq_force_integer_mv = 2u;
        }
        if (s->enable_order_hint) {
            s->order_hint_bits = (uint8_t)(ninpia_av1_f(&br, 3) + 1u);
        }
    }
    s->enable_superres           = (uint8_t)ninpia_av1_f(&br, 1);
    s->enable_cdef               = (uint8_t)ninpia_av1_f(&br, 1);
    s->enable_restoration        = (uint8_t)ninpia_av1_f(&br, 1);

    /* color_config */
    uint32_t high_bd = ninpia_av1_f(&br, 1);
    if (s->seq_profile == 2u && high_bd) {
        s->bit_depth = ninpia_av1_f(&br, 1) ? 12u : 10u;
    } else {
        s->bit_depth = high_bd ? 10u : 8u;
    }
    if (s->seq_profile != 1u) s->mono_chrome = (uint8_t)ninpia_av1_f(&br, 1);
    uint32_t cp = 2u, tc = 2u, mc = 2u;
    if (ninpia_av1_f(&br, 1)) {
        s->color_desc_present = 1u;
        cp = ninpia_av1_f(&br, 8);
        tc = ninpia_av1_f(&br, 8);
        mc = ninpia_av1_f(&br, 8);
    }
    s->color_primaries          = (uint8_t)cp;
    s->transfer_characteristics = (uint8_t)tc;
    s->matrix_coefficients      = (uint8_t)mc;
    if (s->mono_chrome) {
        s->color_range = (uint8_t)ninpia_av1_f(&br, 1); /* color_range */
        s->subsampling_x = 1u; s->subsampling_y = 1u;
    } else if (cp == 1u && tc == 13u && mc == 0u) {
        s->color_range = 1u;
        s->subsampling_x = 0u; s->subsampling_y = 0u;
    } else {
        s->color_range = (uint8_t)ninpia_av1_f(&br, 1); /* color_range */
        if (s->seq_profile == 0u) {
            s->subsampling_x = 1u; s->subsampling_y = 1u;
        } else if (s->seq_profile == 1u) {
            s->subsampling_x = 0u; s->subsampling_y = 0u;
        } else {
            if (s->bit_depth == 12u) {
                s->subsampling_x = (uint8_t)ninpia_av1_f(&br, 1);
                s->subsampling_y = s->subsampling_x ? (uint8_t)ninpia_av1_f(&br, 1) : 0u;
            } else {
                s->subsampling_x = 1u; s->subsampling_y = 0u;
            }
        }
        if (s->subsampling_x && s->subsampling_y) (void)ninpia_av1_f(&br, 2); /* chroma_sample_position */
    }
    s->separate_uv_delta_q = s->mono_chrome ? 0u : (uint8_t)ninpia_av1_f(&br, 1);
    s->film_grain_params_present = (uint8_t)ninpia_av1_f(&br, 1);
    s->valid = 1;
    return 0;
}

static inline int32_t ninpia_av1_read_delta_q(NinpiaAv1BR *br) {
    return ninpia_av1_f(br, 1) ? ninpia_av1_su(br, 7) : 0;
}

/* AV1 Spec 7.8: set_frame_refs() for frame_refs_short_signaling == 1 */
static inline void ninpia_av1_set_frame_refs(const NinpiaAv1SeqHdr *seq, const NinpiaAv1RefSlot refs[8],
                                          uint32_t cur_oh, uint8_t last_idx, uint8_t gold_idx,
                                          uint8_t ref_frame_idx[7]) {
    int8_t rf[7];
    uint8_t used[8] = {0};
    for (int i = 0; i < 7; i++) rf[i] = -1;
    rf[0] = (int8_t)last_idx; used[last_idx] = 1;
    rf[3] = (int8_t)gold_idx; used[gold_idx] = 1;

    int shifted_oh[8];
    uint32_t cur_frame_hint = 1u << (seq->order_hint_bits - 1u);
    for (int i = 0; i < 8; i++) {
        shifted_oh[i] = (int)cur_frame_hint + ninpia_av1_rel_dist(refs[i].order_hint, cur_oh, seq->order_hint_bits);
    }
    int last_oh = shifted_oh[last_idx];
    int gold_oh = shifted_oh[gold_idx];

    /* find_latest_backward -> ALTREF_FRAME (6) */
    int best = -1, best_oh = 0;
    for (int i = 0; i < 8; i++) {
        if (!used[i] && shifted_oh[i] >= (int)cur_frame_hint && (best < 0 || shifted_oh[i] >= best_oh)) {
            best = i; best_oh = shifted_oh[i];
        }
    }
    if (best >= 0) { rf[6] = (int8_t)best; used[best] = 1; }

    /* find_earliest_backward -> BWDREF_FRAME (4) */
    best = -1; best_oh = 0;
    for (int i = 0; i < 8; i++) {
        if (!used[i] && shifted_oh[i] >= (int)cur_frame_hint && (best < 0 || shifted_oh[i] < best_oh)) {
            best = i; best_oh = shifted_oh[i];
        }
    }
    if (best >= 0) { rf[4] = (int8_t)best; used[best] = 1; }

    /* find_earliest_backward -> ALTREF2_FRAME (5) */
    best = -1; best_oh = 0;
    for (int i = 0; i < 8; i++) {
        if (!used[i] && shifted_oh[i] >= (int)cur_frame_hint && (best < 0 || shifted_oh[i] < best_oh)) {
            best = i; best_oh = shifted_oh[i];
        }
    }
    if (best >= 0) { rf[5] = (int8_t)best; used[best] = 1; }

    /* Remaining in order: LAST2(1), LAST3(2), BWDREF(4), ALTREF2(5), ALTREF(6) -> find_latest_forward */
    static const int kOrder[5] = { 1, 2, 4, 5, 6 };
    for (int k = 0; k < 5; k++) {
        int r = kOrder[k];
        if (rf[r] >= 0) continue;
        best = -1; best_oh = 0;
        for (int i = 0; i < 8; i++) {
            if (!used[i] && shifted_oh[i] < (int)cur_frame_hint && (best < 0 || shifted_oh[i] >= best_oh)) {
                best = i; best_oh = shifted_oh[i];
            }
        }
        if (best >= 0) { rf[r] = (int8_t)best; used[best] = 1; }
    }

    /* Any still-unassigned slot gets earliest overall ref */
    int earliest = 0;
    for (int i = 1; i < 8; i++) if (shifted_oh[i] < shifted_oh[earliest]) earliest = i;
    for (int i = 0; i < 7; i++) {
        ref_frame_idx[i] = (rf[i] >= 0) ? (uint8_t)rf[i] : (uint8_t)earliest;
    }
    (void)last_oh; (void)gold_oh;
}

static inline int ninpia_av1_parse_frame_hdr(const NinpiaAv1SeqHdr *seq, const NinpiaAv1RefSlot refs[8],
                                          NinpiaAv1BR *br, NinpiaAv1ParsedFrame *f) {
    static const uint8_t kSegFeatBits[8]   = { 8, 6, 6, 6, 6, 3, 0, 0 };
    static const uint8_t kSegFeatSigned[8] = { 1, 1, 1, 1, 1, 0, 0, 0 };
    static const uint8_t kLrRemap[4]       = { 0, 3, 1, 2 }; /* NONE, SWITCHABLE, WIENER, SGRPROJ */

    memset(f, 0, sizeof(*f));
    f->qm_y = -1; f->qm_u = -1; f->qm_v = -1; /* 0xff = not using qmatrix */
    f->superres_denom = 8u;
    ninpia_av1_default_lf_deltas(f->lf_ref_deltas, f->lf_mode_deltas);
    ninpia_av1_default_gm(f->gm_type, f->gm_params);

    uint32_t id_len = seq->frame_id_numbers_present
                    ? (uint32_t)seq->additional_frame_id_length_minus1 + seq->delta_frame_id_length_minus2 + 3u
                    : 0u;

    if (seq->reduced_still_picture_header) {
        f->frame_type = 0u; /* KEY */
        f->show_frame = 1u;
        f->disable_cdf_update = 0u;
        f->allow_screen_content_tools = (seq->seq_force_screen_content_tools == 2u) ? 0u : seq->seq_force_screen_content_tools;
        f->force_integer_mv = (seq->seq_force_integer_mv == 2u) ? 0u : seq->seq_force_integer_mv;
        f->width = f->upscaled_width = seq->max_frame_width;
        f->height = seq->max_frame_height;
        f->refresh_frame_flags = 0xFFu;
        f->primary_ref_frame = 7u;
        f->disable_frame_end_update_cdf = 1u;
    } else {
        f->show_existing_frame = (uint8_t)ninpia_av1_f(br, 1);
        if (f->show_existing_frame) {
            f->frame_to_show_map_idx = (uint8_t)ninpia_av1_f(br, 3);
            if (seq->decoder_model_info_present) { /* skip if present */ }
            if (seq->frame_id_numbers_present) (void)ninpia_av1_f(br, (int)id_len);
            const NinpiaAv1RefSlot *rs = &refs[f->frame_to_show_map_idx];
            f->width = rs->width;
            f->height = rs->height;
            f->upscaled_width = rs->upscaled_width;
            f->show_frame = 1u;
            return 0;
        }
        f->frame_type = (uint8_t)ninpia_av1_f(br, 2);
        f->show_frame = (uint8_t)ninpia_av1_f(br, 1);
        if (f->show_frame) {
            f->showable_frame = (f->frame_type != 0u) ? 1u : 0u;
        } else {
            f->showable_frame = (uint8_t)ninpia_av1_f(br, 1);
        }
        if (f->frame_type == 3u || (f->frame_type == 0u && f->show_frame)) {
            f->error_resilient_mode = 1u;
        } else {
            f->error_resilient_mode = (uint8_t)ninpia_av1_f(br, 1);
        }
        f->disable_cdf_update = (uint8_t)ninpia_av1_f(br, 1);
        if (seq->seq_force_screen_content_tools == 2u) {
            f->allow_screen_content_tools = (uint8_t)ninpia_av1_f(br, 1);
        } else {
            f->allow_screen_content_tools = seq->seq_force_screen_content_tools;
        }
        if (f->allow_screen_content_tools) {
            if (seq->seq_force_integer_mv == 2u) {
                f->force_integer_mv = (uint8_t)ninpia_av1_f(br, 1);
            } else {
                f->force_integer_mv = seq->seq_force_integer_mv;
            }
        } else {
            f->force_integer_mv = 0u;
        }
        if (seq->frame_id_numbers_present) {
            f->current_frame_id = ninpia_av1_f(br, (int)id_len);
        }
        uint32_t frame_size_override = (f->frame_type == 3u) ? 1u : ninpia_av1_f(br, 1);
        if (seq->enable_order_hint) {
            f->order_hint = ninpia_av1_f(br, seq->order_hint_bits);
        }
        int frame_is_intra = (f->frame_type == 0u || f->frame_type == 2u);
        if (frame_is_intra || f->error_resilient_mode) {
            f->primary_ref_frame = 7u;
        } else {
            f->primary_ref_frame = (uint8_t)ninpia_av1_f(br, 3);
        }
        if (f->frame_type == 3u || (f->frame_type == 0u && f->show_frame)) {
            f->refresh_frame_flags = 0xFFu;
        } else {
            f->refresh_frame_flags = (uint8_t)ninpia_av1_f(br, 8);
        }
        if (!frame_is_intra && f->error_resilient_mode && seq->enable_order_hint) {
            for (int i = 0; i < 8; i++) (void)ninpia_av1_f(br, seq->order_hint_bits);
        }
        if (frame_is_intra) {
            f->force_integer_mv = 1u;
            if (frame_size_override) {
                f->width  = ninpia_av1_f(br, seq->frame_width_bits) + 1u;
                f->height = ninpia_av1_f(br, seq->frame_height_bits) + 1u;
            } else {
                f->width  = seq->max_frame_width;
                f->height = seq->max_frame_height;
            }
            /* superres_params */
            f->upscaled_width = f->width;
            if (seq->enable_superres && ninpia_av1_f(br, 1)) {
                f->use_superres = 1u;
                f->superres_denom = (uint8_t)(ninpia_av1_f(br, 3) + 9u);
                f->width = (f->upscaled_width * 8u + f->superres_denom / 2u) / f->superres_denom;
            }
            /* render_size */
            if (ninpia_av1_f(br, 1)) { (void)ninpia_av1_f(br, 16); (void)ninpia_av1_f(br, 16); }
            if (f->allow_screen_content_tools && f->upscaled_width == f->width) {
                f->allow_intrabc = (uint8_t)ninpia_av1_f(br, 1);
            }
        } else {
            uint32_t frame_refs_short_signaling = 0u;
            if (seq->enable_order_hint) {
                frame_refs_short_signaling = ninpia_av1_f(br, 1);
                if (frame_refs_short_signaling) {
                    uint8_t last_idx = (uint8_t)ninpia_av1_f(br, 3);
                    uint8_t gold_idx = (uint8_t)ninpia_av1_f(br, 3);
                    ninpia_av1_set_frame_refs(seq, refs, f->order_hint, last_idx, gold_idx, f->ref_frame_idx);
                }
            }
            for (int i = 0; i < 7; i++) {
                if (!frame_refs_short_signaling) f->ref_frame_idx[i] = (uint8_t)ninpia_av1_f(br, 3);
                if (seq->frame_id_numbers_present) (void)ninpia_av1_f(br, (int)seq->delta_frame_id_length_minus2 + 2);
            }
            if (frame_size_override && !f->error_resilient_mode) {
                int found = 0;
                for (int i = 0; i < 7; i++) {
                    if (ninpia_av1_f(br, 1)) {
                        const NinpiaAv1RefSlot *rs = &refs[f->ref_frame_idx[i]];
                        f->width = rs->upscaled_width;
                        f->height = rs->height;
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    f->width  = ninpia_av1_f(br, seq->frame_width_bits) + 1u;
                    f->height = ninpia_av1_f(br, seq->frame_height_bits) + 1u;
                }
            } else if (frame_size_override) {
                f->width  = ninpia_av1_f(br, seq->frame_width_bits) + 1u;
                f->height = ninpia_av1_f(br, seq->frame_height_bits) + 1u;
            } else {
                f->width  = seq->max_frame_width;
                f->height = seq->max_frame_height;
            }
            f->upscaled_width = f->width;
            if (seq->enable_superres && ninpia_av1_f(br, 1)) {
                f->use_superres = 1u;
                f->superres_denom = (uint8_t)(ninpia_av1_f(br, 3) + 9u);
                f->width = (f->upscaled_width * 8u + f->superres_denom / 2u) / f->superres_denom;
            }
            if (ninpia_av1_f(br, 1)) { (void)ninpia_av1_f(br, 16); (void)ninpia_av1_f(br, 16); }

            if (!f->force_integer_mv) {
                f->allow_high_precision_mv = (uint8_t)ninpia_av1_f(br, 1);
            }
            if (ninpia_av1_f(br, 1)) {
                f->interp_filter = 4u; /* SWITCHABLE */
            } else {
                f->interp_filter = (uint8_t)ninpia_av1_f(br, 2);
            }
            f->is_motion_mode_switchable = (uint8_t)ninpia_av1_f(br, 1);
            if (!f->error_resilient_mode && seq->enable_ref_frame_mvs) {
                f->use_ref_frame_mvs = (uint8_t)ninpia_av1_f(br, 1);
            }
        }
        if (!f->disable_cdf_update) {
            f->disable_frame_end_update_cdf = (uint8_t)ninpia_av1_f(br, 1);
        } else {
            f->disable_frame_end_update_cdf = 1u;
        }
    }

    int frame_is_intra = (f->frame_type == 0u || f->frame_type == 2u);
    /* Inherit loop filter deltas & segmentation from primary_ref_frame if valid */
    if (!frame_is_intra && f->primary_ref_frame < 7u) {
        const NinpiaAv1RefSlot *prs = &refs[f->ref_frame_idx[f->primary_ref_frame]];
        if (prs->valid) {
            memcpy(f->lf_ref_deltas, prs->lf_ref_deltas, sizeof(f->lf_ref_deltas));
            memcpy(f->lf_mode_deltas, prs->lf_mode_deltas, sizeof(f->lf_mode_deltas));
            memcpy(f->seg_feature_mask, prs->seg_feature_mask, sizeof(f->seg_feature_mask));
            memcpy(f->seg_feature_data, prs->seg_feature_data, sizeof(f->seg_feature_data));
        }
    }

    /* ref_frame_sign_bias */
    if (seq->enable_order_hint && !frame_is_intra) {
        for (int i = 0; i < 7; i++) {
            int rd = ninpia_av1_rel_dist(refs[f->ref_frame_idx[i]].order_hint, f->order_hint, seq->order_hint_bits);
            f->ref_frame_sign_bias[i] = (rd > 0) ? 1u : 0u;
        }
    }

    /* tile_info (AV1 Spec 5.9.15) */
    if (f->width == 0u || f->height == 0u || f->width > 8192u || f->height > 4320u) return -1;
    uint32_t sb_shift = seq->use_128x128_superblock ? 7u : 6u;
    uint32_t mi_cols = 2u * ((f->width + 7u) >> 3);
    uint32_t mi_rows = 2u * ((f->height + 7u) >> 3);
    uint32_t sb_cols = seq->use_128x128_superblock ? ((mi_cols + 31u) >> 5) : ((mi_cols + 15u) >> 4);
    uint32_t sb_rows = seq->use_128x128_superblock ? ((mi_rows + 31u) >> 5) : ((mi_rows + 15u) >> 4);
    if (sb_cols == 0u || sb_rows == 0u) return -1;
    uint32_t max_tile_w_sb = 4096u >> sb_shift;
    uint32_t max_tile_area_sb = (4096u * 2304u) >> (2u * sb_shift);
    uint32_t min_log2_cols = ninpia_av1_tile_log2(max_tile_w_sb, sb_cols);
    uint32_t max_log2_cols = ninpia_av1_tile_log2(1u, MIN2(sb_cols, 64u));
    uint32_t max_log2_rows = ninpia_av1_tile_log2(1u, MIN2(sb_rows, 64u));
    uint32_t min_log2_tiles = MAX2(min_log2_cols, ninpia_av1_tile_log2(max_tile_area_sb, sb_rows * sb_cols));

    uint32_t uniform = ninpia_av1_f(br, 1);
    if (uniform) {
        uint32_t lc = min_log2_cols;
        while (lc < max_log2_cols && ninpia_av1_f(br, 1)) lc++;
        f->tile_cols_log2 = (uint8_t)lc;
        uint32_t tile_w_sb = (sb_cols + (1u << lc) - 1u) >> lc;
        if (tile_w_sb == 0u) return -1;
        uint32_t i = 0;
        for (uint32_t sb = 0; sb < sb_cols; sb += tile_w_sb) {
            if (i >= 64u) return -1;
            f->tile_col_start_sb[i++] = sb;
        }
        f->tile_col_start_sb[i] = sb_cols;
        f->tile_cols = (uint8_t)i;

        uint32_t min_log2_rows = (min_log2_tiles > lc) ? (min_log2_tiles - lc) : 0u;
        uint32_t lr = min_log2_rows;
        while (lr < max_log2_rows && ninpia_av1_f(br, 1)) lr++;
        f->tile_rows_log2 = (uint8_t)lr;
        uint32_t tile_h_sb = (sb_rows + (1u << lr) - 1u) >> lr;
        if (tile_h_sb == 0u) return -1;
        i = 0;
        for (uint32_t sb = 0; sb < sb_rows; sb += tile_h_sb) {
            if (i >= 64u) return -1;
            f->tile_row_start_sb[i++] = sb;
        }
        f->tile_row_start_sb[i] = sb_rows;
        f->tile_rows = (uint8_t)i;
    } else {
        uint32_t widest = 0, start = 0, i = 0;
        while (start < sb_cols) {
            if (i >= 64u) return -1;
            f->tile_col_start_sb[i++] = start;
            uint32_t max_w = MIN2(sb_cols - start, max_tile_w_sb);
            uint32_t w = ninpia_av1_ns(br, max_w) + 1u;
            start += w;
            if (w > widest) widest = w;
        }
        if (i == 0u || widest == 0u) return -1;
        f->tile_col_start_sb[i] = sb_cols;
        f->tile_cols = (uint8_t)i;
        f->tile_cols_log2 = (uint8_t)ninpia_av1_tile_log2(1u, i);

        uint32_t max_tile_h_sb = MAX2(max_tile_area_sb / widest, 1u);
        start = 0; i = 0;
        while (start < sb_rows) {
            if (i >= 64u) return -1;
            f->tile_row_start_sb[i++] = start;
            uint32_t max_h = MIN2(sb_rows - start, max_tile_h_sb);
            uint32_t h = ninpia_av1_ns(br, max_h) + 1u;
            start += h;
        }
        if (i == 0u) return -1;
        f->tile_row_start_sb[i] = sb_rows;
        f->tile_rows = (uint8_t)i;
        f->tile_rows_log2 = (uint8_t)ninpia_av1_tile_log2(1u, i);
    }
    if (f->tile_cols_log2 > 0u || f->tile_rows_log2 > 0u) {
        f->context_update_tile_id = ninpia_av1_f(br, (int)(f->tile_cols_log2 + f->tile_rows_log2));
        f->tile_size_bytes = (uint8_t)(ninpia_av1_f(br, 2) + 1u);
    } else {
        f->context_update_tile_id = 0u;
        f->tile_size_bytes = 0u;
    }

    /* quantization_params */
    f->base_q_idx   = (uint8_t)ninpia_av1_f(br, 8);
    f->delta_q_y_dc = (int8_t)ninpia_av1_read_delta_q(br);
    if (!seq->mono_chrome) {
        uint32_t diff_uv = seq->separate_uv_delta_q ? ninpia_av1_f(br, 1) : 0u;
        f->delta_q_u_dc = (int8_t)ninpia_av1_read_delta_q(br);
        f->delta_q_u_ac = (int8_t)ninpia_av1_read_delta_q(br);
        if (diff_uv) {
            f->delta_q_v_dc = (int8_t)ninpia_av1_read_delta_q(br);
            f->delta_q_v_ac = (int8_t)ninpia_av1_read_delta_q(br);
        } else {
            f->delta_q_v_dc = f->delta_q_u_dc;
            f->delta_q_v_ac = f->delta_q_u_ac;
        }
    }
    f->using_qmatrix = (uint8_t)ninpia_av1_f(br, 1);
    if (f->using_qmatrix) {
        f->qm_y = (int8_t)ninpia_av1_f(br, 4);
        f->qm_u = (int8_t)ninpia_av1_f(br, 4);
        f->qm_v = seq->separate_uv_delta_q ? (int8_t)ninpia_av1_f(br, 4) : f->qm_u;
    }

    /* segmentation_params */
    f->seg_enabled = (uint8_t)ninpia_av1_f(br, 1);
    if (f->seg_enabled) {
        if (f->primary_ref_frame == 7u) {
            f->seg_update_map = 1u;
            f->seg_temporal_update = 0u;
            f->seg_update_data = 1u;
        } else {
            f->seg_update_map = (uint8_t)ninpia_av1_f(br, 1);
            if (f->seg_update_map) f->seg_temporal_update = (uint8_t)ninpia_av1_f(br, 1);
            f->seg_update_data = (uint8_t)ninpia_av1_f(br, 1);
        }
        if (f->seg_update_data) {
            memset(f->seg_feature_mask, 0, sizeof(f->seg_feature_mask));
            memset(f->seg_feature_data, 0, sizeof(f->seg_feature_data));
            for (int i = 0; i < 8; i++) {
                for (int j = 0; j < 8; j++) {
                    if (ninpia_av1_f(br, 1)) {
                        f->seg_feature_mask[i] |= (uint8_t)(1u << j);
                        int bits = kSegFeatBits[j];
                        if (bits > 0) {
                            f->seg_feature_data[i][j] = kSegFeatSigned[j] ? ninpia_av1_su(br, bits + 1) : (int32_t)ninpia_av1_f(br, bits);
                        } else {
                            f->seg_feature_data[i][j] = 1;
                        }
                    }
                }
            }
        }
    } else {
        memset(f->seg_feature_mask, 0, sizeof(f->seg_feature_mask));
        memset(f->seg_feature_data, 0, sizeof(f->seg_feature_data));
    }

    /* Check coded_lossless */
    int all_lossless = 1;
    for (int i = 0; i < 8; i++) {
        int q = f->base_q_idx;
        if (f->seg_enabled && (f->seg_feature_mask[i] & 1u)) q = CLAMP(q + f->seg_feature_data[i][0], 0, 255);
        int ll = (q == 0 && f->delta_q_y_dc == 0 && f->delta_q_u_dc == 0 && f->delta_q_u_ac == 0 &&
                  f->delta_q_v_dc == 0 && f->delta_q_v_ac == 0);
        if (!ll) all_lossless = 0;
    }
    f->coded_lossless = (uint8_t)all_lossless;
    int all_ll_no_sr = all_lossless && (f->width == f->upscaled_width);

    /* delta_q_params */
    if (f->base_q_idx > 0u) {
        f->delta_q_present = (uint8_t)ninpia_av1_f(br, 1);
        if (f->delta_q_present) f->delta_q_res = (uint8_t)ninpia_av1_f(br, 2);
    }
    /* delta_lf_params */
    if (f->delta_q_present && !f->allow_intrabc) {
        f->delta_lf_present = (uint8_t)ninpia_av1_f(br, 1);
        if (f->delta_lf_present) {
            f->delta_lf_res   = (uint8_t)ninpia_av1_f(br, 2);
            f->delta_lf_multi = (uint8_t)ninpia_av1_f(br, 1);
        }
    }

    /* loop_filter_params */
    if (!f->coded_lossless && !f->allow_intrabc) {
        f->lf_level[0] = (uint8_t)ninpia_av1_f(br, 6);
        f->lf_level[1] = (uint8_t)ninpia_av1_f(br, 6);
        if (!seq->mono_chrome && (f->lf_level[0] || f->lf_level[1])) {
            f->lf_level[2] = (uint8_t)ninpia_av1_f(br, 6);
            f->lf_level[3] = (uint8_t)ninpia_av1_f(br, 6);
        }
        f->lf_sharpness     = (uint8_t)ninpia_av1_f(br, 3);
        f->lf_delta_enabled = (uint8_t)ninpia_av1_f(br, 1);
        if (f->lf_delta_enabled) {
            f->lf_delta_update = (uint8_t)ninpia_av1_f(br, 1);
            if (f->lf_delta_update) {
                for (int i = 0; i < 8; i++) {
                    if (ninpia_av1_f(br, 1)) f->lf_ref_deltas[i] = (int8_t)ninpia_av1_su(br, 7);
                }
                for (int i = 0; i < 2; i++) {
                    if (ninpia_av1_f(br, 1)) f->lf_mode_deltas[i] = (int8_t)ninpia_av1_su(br, 7);
                }
            }
        }
    }

    /* cdef_params */
    if (!f->coded_lossless && !f->allow_intrabc && seq->enable_cdef) {
        f->cdef_damping_minus3 = (uint8_t)ninpia_av1_f(br, 2);
        f->cdef_bits           = (uint8_t)ninpia_av1_f(br, 2);
        int n_cdef = 1 << f->cdef_bits;
        for (int i = 0; i < n_cdef; i++) {
            f->cdef_y_pri[i] = (uint8_t)ninpia_av1_f(br, 4);
            f->cdef_y_sec[i] = (uint8_t)ninpia_av1_f(br, 2);
            if (!seq->mono_chrome) {
                f->cdef_uv_pri[i] = (uint8_t)ninpia_av1_f(br, 4);
                f->cdef_uv_sec[i] = (uint8_t)ninpia_av1_f(br, 2);
            }
        }
    }

    /* lr_params */
    if (!all_ll_no_sr && !f->allow_intrabc && seq->enable_restoration) {
        int uses_lr = 0, uses_chroma_lr = 0;
        int num_planes = seq->mono_chrome ? 1 : 3;
        for (int i = 0; i < num_planes; i++) {
            f->lr_type[i] = kLrRemap[ninpia_av1_f(br, 2)];
            if (f->lr_type[i] != 0u) {
                uses_lr = 1;
                if (i > 0) uses_chroma_lr = 1;
            }
        }
        if (uses_lr) {
            uint32_t lr_shift = seq->use_128x128_superblock ? (ninpia_av1_f(br, 1) + 1u) : ninpia_av1_f(br, 1);
            if (!seq->use_128x128_superblock && lr_shift) lr_shift += ninpia_av1_f(br, 1);
            uint32_t luma_log2_m5 = lr_shift + 1u; /* 6-5=1, 7-5=2, 8-5=3 */
            f->lr_unit_shift[0] = (uint8_t)luma_log2_m5;
            uint32_t uv_shift = (seq->subsampling_x && seq->subsampling_y && uses_chroma_lr) ? ninpia_av1_f(br, 1) : 0u;
            f->lr_unit_shift[1] = (uint8_t)(luma_log2_m5 - uv_shift);
            f->lr_unit_shift[2] = (uint8_t)(luma_log2_m5 - uv_shift);
        }
    }

    /* tx_mode */
    if (f->coded_lossless) {
        f->tx_mode = 0u; /* ONLY_4X4 */
    } else {
        f->tx_mode = ninpia_av1_f(br, 1) ? 2u : 1u; /* TX_MODE_SELECT : TX_MODE_LARGEST */
    }

    /* frame_reference_mode */
    if (!frame_is_intra) {
        f->reference_select = (uint8_t)ninpia_av1_f(br, 1);
    }

    /* skip_mode_params (AV1 Spec 5.9.22) */
    int skip_mode_allowed = 0;
    if (!frame_is_intra && f->reference_select && seq->enable_order_hint) {
        int fwd_idx = -1, bwd_idx = -1;
        int fwd_hint = 0, bwd_hint = 0;
        for (int i = 0; i < 7; i++) {
            int rh = (int)refs[f->ref_frame_idx[i]].order_hint;
            if (ninpia_av1_rel_dist((uint32_t)rh, f->order_hint, seq->order_hint_bits) < 0) {
                if (fwd_idx < 0 || ninpia_av1_rel_dist((uint32_t)rh, (uint32_t)fwd_hint, seq->order_hint_bits) > 0) {
                    fwd_idx = i; fwd_hint = rh;
                }
            } else if (ninpia_av1_rel_dist((uint32_t)rh, f->order_hint, seq->order_hint_bits) > 0) {
                if (bwd_idx < 0 || ninpia_av1_rel_dist((uint32_t)rh, (uint32_t)bwd_hint, seq->order_hint_bits) < 0) {
                    bwd_idx = i; bwd_hint = rh;
                }
            }
        }
        if (fwd_idx >= 0 && bwd_idx >= 0) {
            skip_mode_allowed = 1;
        } else if (fwd_idx >= 0) {
            int sec_idx = -1, sec_hint = 0;
            for (int i = 0; i < 7; i++) {
                int rh = (int)refs[f->ref_frame_idx[i]].order_hint;
                if (ninpia_av1_rel_dist((uint32_t)rh, (uint32_t)fwd_hint, seq->order_hint_bits) < 0) {
                    if (sec_idx < 0 || ninpia_av1_rel_dist((uint32_t)rh, (uint32_t)sec_hint, seq->order_hint_bits) > 0) {
                        sec_idx = i; sec_hint = rh;
                    }
                }
            }
            if (sec_idx >= 0) skip_mode_allowed = 1;
        }
    }
    if (skip_mode_allowed) {
        f->skip_mode_present = (uint8_t)ninpia_av1_f(br, 1);
    }

    /* allow_warped_motion */
    if (!frame_is_intra && !f->error_resilient_mode && seq->enable_warped_motion) {
        f->allow_warped_motion = (uint8_t)ninpia_av1_f(br, 1);
    }

    /* reduced_tx_set */
    f->reduced_tx_set = (uint8_t)ninpia_av1_f(br, 1);

    /* global_motion_params (AV1 Spec 5.9.24) */
    if (!frame_is_intra) {
        const NinpiaAv1RefSlot *prs = (f->primary_ref_frame < 7u) ? &refs[f->ref_frame_idx[f->primary_ref_frame]] : NULL;
        for (int ref = 1; ref <= 7; ref++) {
            uint8_t type = 0u;
            if (ninpia_av1_f(br, 1)) {
                if (ninpia_av1_f(br, 1)) type = 2u; /* ROTZOOM */
                else type = ninpia_av1_f(br, 1) ? 1u : 3u; /* TRANSLATION : AFFINE */
            }
            f->gm_type[ref] = type;
            int32_t prev[6] = { 0, 0, 1 << 16, 0, 0, 1 << 16 };
            if (prs && prs->valid) memcpy(prev, prs->gm_params[ref], sizeof(prev));

            int abs_bits, prec_bits, sub;
            if (type >= 2u) {
                /* read_global_param(2..5) */
                abs_bits = 12; prec_bits = 15; sub = 1;
                int32_t prec_diff = 16 - prec_bits;
                int32_t round_v = (1 << prec_diff) >> 1;
                int32_t mx = 1 << abs_bits;
                int32_t r2 = CLAMP((prev[2] >> prec_diff) - (sub << prec_bits), -mx, mx);
                f->gm_params[ref][2] = (ninpia_av1_decode_signed_subexp_with_ref(br, -mx, mx + 1, r2, 3) + (sub << prec_bits)) << prec_diff;
                int32_t r3 = CLAMP((prev[3] >> prec_diff), -mx, mx);
                f->gm_params[ref][3] = ninpia_av1_decode_signed_subexp_with_ref(br, -mx, mx + 1, r3, 3) << prec_diff;
                if (type == 3u) {
                    int32_t r4 = CLAMP((prev[4] >> prec_diff), -mx, mx);
                    f->gm_params[ref][4] = ninpia_av1_decode_signed_subexp_with_ref(br, -mx, mx + 1, r4, 3) << prec_diff;
                    int32_t r5 = CLAMP((prev[5] >> prec_diff) - (sub << prec_bits), -mx, mx);
                    f->gm_params[ref][5] = (ninpia_av1_decode_signed_subexp_with_ref(br, -mx, mx + 1, r5, 3) + (sub << prec_bits)) << prec_diff;
                } else {
                    f->gm_params[ref][4] = -f->gm_params[ref][3];
                    f->gm_params[ref][5] =  f->gm_params[ref][2];
                }
                (void)round_v;
            }
            if (type >= 1u) {
                if (type == 1u) {
                    abs_bits = 9 - !f->allow_high_precision_mv;
                    prec_bits = 3 - !f->allow_high_precision_mv;
                } else {
                    abs_bits = 12;
                    prec_bits = 6;
                }
                int32_t prec_diff = 16 - prec_bits;
                int32_t mx = 1 << abs_bits;
                int32_t r0 = CLAMP(prev[0] >> prec_diff, -mx, mx);
                int32_t r1 = CLAMP(prev[1] >> prec_diff, -mx, mx);
                f->gm_params[ref][0] = ninpia_av1_decode_signed_subexp_with_ref(br, -mx, mx + 1, r0, 3) << prec_diff;
                f->gm_params[ref][1] = ninpia_av1_decode_signed_subexp_with_ref(br, -mx, mx + 1, r1, 3) << prec_diff;
            }
        }
    }

    /* film_grain_params (AV1 Spec 5.9.30) */
    if (seq->film_grain_params_present && (f->show_frame || f->showable_frame)) {
        /* Note: spec checks show_frame || showable_frame; we only decode if present */
        if (ninpia_av1_f(br, 1)) {
            rvcn_dec_film_grain_params_t *fg = &f->film_grain;
            fg->apply_grain = 1u;
            fg->random_seed = (uint16_t)ninpia_av1_f(br, 16);
            uint32_t update_grain = (f->frame_type == 1u) ? ninpia_av1_f(br, 1) : 1u;
            if (!update_grain) {
                uint32_t fg_ref = ninpia_av1_f(br, 3);
                uint16_t saved_seed = fg->random_seed;
                *fg = refs[fg_ref].film_grain;
                fg->apply_grain = 1u;
                fg->random_seed = saved_seed;
            } else {
                fg->num_y_points = (uint8_t)ninpia_av1_f(br, 4);
                if (fg->num_y_points > 14u) return -1;
                for (uint32_t i = 0; i < fg->num_y_points; i++) {
                    fg->scaling_points_y[i][0] = (uint8_t)ninpia_av1_f(br, 8);
                    fg->scaling_points_y[i][1] = (uint8_t)ninpia_av1_f(br, 8);
                }
                fg->chroma_scaling_from_luma = seq->mono_chrome ? 0u : (uint8_t)ninpia_av1_f(br, 1);
                if (!seq->mono_chrome && !fg->chroma_scaling_from_luma) {
                    fg->num_cb_points = (uint8_t)ninpia_av1_f(br, 4);
                    if (fg->num_cb_points > 10u) return -1;
                    for (uint32_t i = 0; i < fg->num_cb_points; i++) {
                        fg->scaling_points_cb[i][0] = (uint8_t)ninpia_av1_f(br, 8);
                        fg->scaling_points_cb[i][1] = (uint8_t)ninpia_av1_f(br, 8);
                    }
                    fg->num_cr_points = (uint8_t)ninpia_av1_f(br, 4);
                    if (fg->num_cr_points > 10u) return -1;
                    for (uint32_t i = 0; i < fg->num_cr_points; i++) {
                        fg->scaling_points_cr[i][0] = (uint8_t)ninpia_av1_f(br, 8);
                        fg->scaling_points_cr[i][1] = (uint8_t)ninpia_av1_f(br, 8);
                    }
                }
                fg->scaling_shift = (uint8_t)(ninpia_av1_f(br, 2) + 8u);
                fg->ar_coeff_lag  = (uint8_t)ninpia_av1_f(br, 2);
                int num_pos_luma  = 2 * fg->ar_coeff_lag * (fg->ar_coeff_lag + 1);
                int num_pos_chr   = num_pos_luma + (fg->num_y_points > 0 ? 1 : 0);
                if (fg->num_y_points > 0) {
                    for (int i = 0; i < num_pos_luma; i++) fg->ar_coeffs_y[i] = (int8_t)((int)ninpia_av1_f(br, 8) - 128);
                }
                if (fg->chroma_scaling_from_luma || fg->num_cb_points > 0) {
                    for (int i = 0; i < num_pos_chr; i++) fg->ar_coeffs_cb[i] = (int8_t)((int)ninpia_av1_f(br, 8) - 128);
                }
                if (fg->chroma_scaling_from_luma || fg->num_cr_points > 0) {
                    for (int i = 0; i < num_pos_chr; i++) fg->ar_coeffs_cr[i] = (int8_t)((int)ninpia_av1_f(br, 8) - 128);
                }
                fg->ar_coeff_shift    = (uint8_t)(ninpia_av1_f(br, 2) + 6u);
                fg->grain_scale_shift = (uint8_t)ninpia_av1_f(br, 2);
                if (fg->num_cb_points > 0) {
                    fg->cb_mult      = (uint8_t)ninpia_av1_f(br, 8);
                    fg->cb_luma_mult = (uint8_t)ninpia_av1_f(br, 8);
                    fg->cb_offset    = (uint16_t)ninpia_av1_f(br, 9);
                }
                if (fg->num_cr_points > 0) {
                    fg->cr_mult      = (uint8_t)ninpia_av1_f(br, 8);
                    fg->cr_luma_mult = (uint8_t)ninpia_av1_f(br, 8);
                    fg->cr_offset    = (uint16_t)ninpia_av1_f(br, 9);
                }
                fg->overlap_flag             = (uint8_t)ninpia_av1_f(br, 1);
                fg->clip_to_restricted_range = (uint8_t)ninpia_av1_f(br, 1);
                fg->bit_depth_minus_8        = (uint8_t)(seq->bit_depth - 8u);
            }
        }
    }
    return 0;
}

static inline int ninpia_av1_parse_tile_group(const uint8_t *tu_base, const uint8_t *tg_data, size_t tg_len,
                                           NinpiaAv1ParsedFrame *f) {
    uint32_t total_tiles = (uint32_t)f->tile_cols * (uint32_t)f->tile_rows;
    if (total_tiles == 0u || total_tiles > 256u) return -1;
    NinpiaAv1BR br = { tg_data, tg_len, 0 };
    uint32_t tg_start = 0u, tg_end = total_tiles - 1u;
    if (total_tiles > 1u) {
        if (ninpia_av1_f(&br, 1)) {
            int tile_bits = (int)(f->tile_cols_log2 + f->tile_rows_log2);
            tg_start = ninpia_av1_f(&br, tile_bits);
            tg_end   = ninpia_av1_f(&br, tile_bits);
        }
    }
    /* Byte-align */
    size_t pos = (br.bitpos + 7u) >> 3;
    for (uint32_t t = tg_start; t <= tg_end && t < 256u; t++) {
        uint32_t tile_sz = 0u;
        if (t == tg_end) {
            if (pos > tg_len) return -2;
            tile_sz = (uint32_t)(tg_len - pos);
        } else {
            uint32_t nbytes = f->tile_size_bytes;
            if (nbytes < 1u || nbytes > 4u || pos + nbytes > tg_len) return -3;
            uint32_t sz_m1 = 0u;
            for (uint32_t b = 0; b < nbytes; b++) sz_m1 |= ((uint32_t)tg_data[pos + b]) << (b * 8u);
            pos += nbytes;
            tile_sz = sz_m1 + 1u;
        }
        if (pos + tile_sz > tg_len) return -4;
        f->tiles[t].offset = (uint32_t)((tg_data + pos) - tu_base);
        f->tiles[t].size   = tile_sz;
        pos += tile_sz;
        if (t + 1u > f->num_tiles) f->num_tiles = t + 1u;
    }
    return 0;
}

/* ---------- VCN 4.0.2 AV1 Decode Session (TIER2 Dynamic DPB) ---------- */
#define NINPIA_AV1_NUM_DPB_SLOTS  9u
#define NINPIA_AV1_WORK_MSG_OFF   0x00000u
#define NINPIA_AV1_WORK_PROB_OFF  0x04000u  /* >= sizeof(rvcn_dec_av1_segment_fg_t) (~18 KB) */
#define NINPIA_AV1_WORK_IB_OFF    0x0C000u
#define NINPIA_AV1_WORK_BS_OFF    0x10000u
#define NINPIA_AV1_WORK_BS_CAP    (4u * 1024u * 1024u)
#define NINPIA_AV1_WORK_BO_SIZE   (NINPIA_AV1_WORK_BS_OFF + NINPIA_AV1_WORK_BS_CAP)

typedef struct NinpiaVcnAv1Session {
    int            initialized;
    uint32_t       stream_handle;
    uint32_t       max_w;
    uint32_t       max_h;
    uint32_t       bit_depth;
    uint32_t       db_pitch;
    uint32_t       db_aligned_h;
    uint32_t       db_luma_sz;
    uint32_t       db_chroma_sz;
    uint32_t       db_slot_sz;
    uint32_t       dt_pitch;
    uint32_t       dt_chroma_off;
    uint32_t       dt_size;
    uint32_t       hw_ctx_size;
    uint32_t       frame_counter;
    NinpiaAv1SeqHdr   seq;
    NinpiaAv1RefSlot  refs[8];
    NinpiaVcnBo       session_bo;
    NinpiaVcnBo       dpb_bo;
    NinpiaVcnBo       target_bo;
    NinpiaVcnBo       work_bo;
    /* Linear post-film-grain display cache per DPB slot (populated when showable_frame=1 for show_existing_frame) */
    uint8_t       *slot_disp[NINPIA_AV1_NUM_DPB_SLOTS];
    uint32_t       slot_disp_pitch[NINPIA_AV1_NUM_DPB_SLOTS];
    uint32_t       slot_disp_chroma_off[NINPIA_AV1_NUM_DPB_SLOTS];
    uint32_t       slot_disp_size[NINPIA_AV1_NUM_DPB_SLOTS];
    uint32_t       slot_disp_bpp[NINPIA_AV1_NUM_DPB_SLOTS];
} NinpiaVcnAv1Session;

static inline void ninpia_vcn_av1_destroy(NinpiaVcnClient *c, NinpiaVcnAv1Session *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        uint8_t *w = (uint8_t *)s->work_bo.cpu_ptr;
        uint32_t *msg = (uint32_t *)(w + NINPIA_AV1_WORK_MSG_OFF);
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
        uint64_t mva = s->work_bo.gpu_va + NINPIA_AV1_WORK_MSG_OFF;
        db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
        db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
        uint64_t sva = s->session_bo.gpu_va;
        db.session_context_buffer_address_hi = (uint32_t)(sva >> 32);
        db.session_context_buffer_address_lo = (uint32_t)(sva & 0xFFFFFFFFu);
        ninpia_vcn_emit_unified_ib((uint32_t *)(w + NINPIA_AV1_WORK_IB_OFF), &db);
        (void)ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_AV1_WORK_IB_OFF, 43u * 4u, NULL);
    }
    for (uint32_t k = 0; k < NINPIA_AV1_NUM_DPB_SLOTS; k++) {
        free(s->slot_disp[k]);
        s->slot_disp[k] = NULL;
    }
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->target_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    NinpiaAv1SeqHdr saved_seq = s->seq;
    memset(s, 0, sizeof(*s));
    s->seq = saved_seq;
}

static inline int ninpia_vcn_av1_init(NinpiaVcnClient *c, NinpiaVcnAv1Session *s,
                                   uint32_t width, uint32_t height, uint32_t bit_depth) {
    if (!c || !c->conn || !s || width < 16u || height < 16u || width > 8192u || height > 4320u) return -1;
    if (bit_depth != 10u) bit_depth = 8u;
    if (s->initialized && width <= s->max_w && height <= s->max_h && s->bit_depth == bit_depth) {
        return 0;
    }
    if (s->initialized) ninpia_vcn_av1_destroy(c, s);

    uint32_t max_w = ninpia_av1_align(width, 64u);
    uint32_t max_h = ninpia_av1_align(height, 64u);
    uint32_t bpp   = (bit_depth > 8u) ? 2u : 1u;

    uint32_t hw_ctx_sz = ninpia_av1_calc_ctx_size();
    uint32_t sess_sz   = ninpia_av1_align(RDECODE_SESSION_CONTEXT_SIZE + hw_ctx_sz, 65536u);

    uint64_t dt_pitch_bytes64 = ninpia_av1_align(max_w * bpp, 256u);
    uint64_t dt_h64           = ninpia_av1_align(max_h, 64u);
    uint64_t dt_chroma_off64  = dt_pitch_bytes64 * dt_h64;
    uint64_t db_chroma_sz64   = dt_pitch_bytes64 * (dt_h64 / 2u);
    uint64_t slot_sz64        = (dt_chroma_off64 + db_chroma_sz64 + 65535ULL) & ~65535ULL;
    uint64_t dpb_sz64         = slot_sz64 * NINPIA_AV1_NUM_DPB_SLOTS;
    uint64_t bo_cap           = (c->gtt_max_bo >= (64ULL << 20)) ? c->gtt_max_bo : (256ULL << 20);
    if (slot_sz64 == 0 || dpb_sz64 > 0x3FFFFFFFULL || dpb_sz64 > bo_cap) return -1;
    uint32_t dt_pitch_bytes = (uint32_t)dt_pitch_bytes64;
    uint32_t dt_h           = (uint32_t)dt_h64;
    uint32_t dt_chroma_off  = (uint32_t)dt_chroma_off64;
    uint32_t db_chroma_sz   = (uint32_t)db_chroma_sz64;
    uint32_t slot_sz        = (uint32_t)slot_sz64;
    uint32_t dpb_sz         = (uint32_t)dpb_sz64;

    if (ninpia_vcn_bo_alloc(c, sess_sz, &s->session_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, dpb_sz,  &s->dpb_bo) != 0)     goto fail;
    if (ninpia_vcn_bo_alloc(c, slot_sz, &s->target_bo) != 0)  goto fail;
    if (ninpia_vcn_bo_alloc(c, NINPIA_AV1_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->session_bo.cpu_ptr, 0, s->session_bo.size);
    memset(s->work_bo.cpu_ptr, 0, NINPIA_AV1_WORK_BS_OFF);
    ninpia_av1_init_hw_ctx_probs((uint8_t *)s->session_bo.cpu_ptr + RDECODE_SESSION_CONTEXT_SIZE);

    s->stream_handle = ninpia_vcn_alloc_stream_handle();
    s->max_w         = max_w;
    s->max_h         = max_h;
    s->bit_depth     = bit_depth;
    s->db_pitch      = dt_pitch_bytes / bpp;
    s->db_aligned_h  = dt_h;
    s->db_luma_sz    = dt_chroma_off;
    s->db_chroma_sz  = db_chroma_sz;
    s->db_slot_sz    = slot_sz;
    s->dt_pitch      = dt_pitch_bytes / bpp;
    s->dt_chroma_off = dt_chroma_off;
    s->dt_size       = slot_sz;
    s->hw_ctx_size   = hw_ctx_sz;
    s->frame_counter = 0;
    memset(s->refs, 0, sizeof(s->refs));

    /* Submit RDECODE_MSG_CREATE */
    uint8_t *w = (uint8_t *)s->work_bo.cpu_ptr;
    rvcn_dec_message_header_2_t *hdr = (rvcn_dec_message_header_2_t *)(w + NINPIA_AV1_WORK_MSG_OFF);
    memset(hdr, 0, 256);
    uint32_t coff = sizeof(rvcn_dec_message_header_2_t);
    rvcn_dec_message_create_t *cr = (rvcn_dec_message_create_t *)(w + NINPIA_AV1_WORK_MSG_OFF + coff);
    hdr->header_size = sizeof(rvcn_dec_message_header_2_t) - sizeof(rvcn_dec_message_index_t);
    hdr->total_size  = coff + sizeof(rvcn_dec_message_create_t);
    hdr->num_buffers = 1u;
    hdr->msg_type    = RDECODE_MSG_CREATE;
    hdr->stream_handle = s->stream_handle;
    hdr->index[0].message_id = RDECODE_MESSAGE_CREATE;
    hdr->index[0].offset     = coff;
    hdr->index[0].size       = sizeof(rvcn_dec_message_create_t);
    cr->stream_type      = RDECODE_CODEC_AV1;
    cr->session_flags    = 0u;
    cr->width_in_samples = max_w;
    cr->height_in_samples = max_h;

    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    db.valid_buf_flag = RDECODE_CMDBUF_FLAGS_MSG_BUFFER | RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;
    uint64_t mva = s->work_bo.gpu_va + NINPIA_AV1_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
    db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
    uint64_t sva = s->session_bo.gpu_va;
    db.session_context_buffer_address_hi = (uint32_t)(sva >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(sva & 0xFFFFFFFFu);
    ninpia_vcn_emit_unified_ib((uint32_t *)(w + NINPIA_AV1_WORK_IB_OFF), &db);
    __sync_synchronize();

    if (ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_AV1_WORK_IB_OFF, 43u * 4u, NULL) != 0) goto fail;
    s->initialized = 1;
    return 0;

fail:
    for (uint32_t k = 0; k < NINPIA_AV1_NUM_DPB_SLOTS; k++) {
        free(s->slot_disp[k]);
        s->slot_disp[k] = NULL;
    }
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->target_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    {
        NinpiaAv1SeqHdr saved_seq = s->seq;
        memset(s, 0, sizeof(*s));
        s->seq = saved_seq;
    }
    return -1;
}

static inline uint8_t ninpia_av1_pick_free_dpb_slot(const NinpiaAv1RefSlot refs[8], uint8_t refresh_flags) {
    uint32_t curr_used = 0u, surv_used = 0u;
    for (int i = 0; i < 8; i++) {
        if (refs[i].valid) {
            curr_used |= (1u << (refs[i].dpb_idx & 15u));
            if (!(refresh_flags & (1u << i))) surv_used |= (1u << (refs[i].dpb_idx & 15u));
        }
    }
    for (uint8_t k = 0; k < NINPIA_AV1_NUM_DPB_SLOTS; k++) if (!(curr_used & (1u << k))) return k;
    for (uint8_t k = 0; k < NINPIA_AV1_NUM_DPB_SLOTS; k++) if (!(surv_used & (1u << k))) return k;
    return 0;
}

static inline void ninpia_av1_copy_to_surf(const uint8_t *src_y, const uint8_t *src_uv, uint32_t src_pitch_bytes,
                                        uint32_t w, uint32_t h, uint32_t bpp, IOSurfaceRef out_surf) {
    ninpia_vcn_copy_nv12_to_surf(src_y, src_uv, src_pitch_bytes, w, h, bpp, out_surf);
}

static inline int ninpia_vcn_av1_submit_frame(NinpiaVcnClient *c, NinpiaVcnAv1Session *s,
                                           const uint8_t *tu_data, uint32_t tu_size,
                                           const NinpiaAv1ParsedFrame *f, IOSurfaceRef out_surf,
                                           int *produced_frame_out) {
    if (!s->seq.valid) return -10;
    uint32_t w = f->upscaled_width ? f->upscaled_width : f->width;
    uint32_t h = f->height;
    uint32_t bd = s->seq.bit_depth;
    if (w < 16u || h < 16u || w > 8192u || h > 4320u || bd > 10u) return -11;

    uint32_t alloc_w = MAX2(s->seq.max_frame_width, w);
    uint32_t alloc_h = MAX2(s->seq.max_frame_height, h);
    if (alloc_w > 8192u || alloc_h > 4320u) return -11;
    if (!s->initialized || alloc_w > s->max_w || alloc_h > s->max_h || s->bit_depth != bd) {
        if (ninpia_vcn_av1_init(c, s, alloc_w, alloc_h, bd) != 0) return -12;
    }

    uint32_t target_bd = bd;
    if (out_surf) {
        OSType pf = IOSurfaceGetPixelFormat(out_surf);
        if (pf == 0x78343230u || pf == 0x78663230u || pf == 0x50303130u) target_bd = 10u;
        else if (pf == 0x34323076u || pf == 0x34323066u || pf == 0x4e563132u) target_bd = 8u;
    }
    if (target_bd > bd) target_bd = bd; /* target_bo is allocated for stream bit_depth; never 2x overrun */
    uint32_t out_bpp = (target_bd > 8u) ? 2u : 1u;
    uint32_t out_pitch_bytes = ninpia_av1_align(w * out_bpp, 256u);
    uint32_t out_pitch_px    = out_pitch_bytes / out_bpp;
    uint32_t out_h_aligned   = ninpia_av1_align(h, 64u);
    uint32_t out_chroma_off  = out_pitch_bytes * out_h_aligned;

    if (f->show_existing_frame) {
        const NinpiaAv1RefSlot *rs = &s->refs[f->frame_to_show_map_idx];
        if (!rs->valid) return -13;
        uint8_t dslot = rs->dpb_idx % NINPIA_AV1_NUM_DPB_SLOTS;
        if (s->slot_disp[dslot]) {
            const uint8_t *disp = s->slot_disp[dslot];
            uint32_t disp_bpp = s->slot_disp_bpp[dslot] ? s->slot_disp_bpp[dslot] : out_bpp;
            ninpia_av1_copy_to_surf(disp, disp + s->slot_disp_chroma_off[dslot], s->slot_disp_pitch[dslot],
                                 rs->upscaled_width, rs->height, disp_bpp, out_surf);
        } else {
            const uint8_t *slot = (const uint8_t *)s->dpb_bo.cpu_ptr + (size_t)dslot * s->db_slot_sz;
            uint32_t dpb_bpp = (s->bit_depth > 8u) ? 2u : 1u;
            uint32_t src_pitch = s->db_pitch * dpb_bpp;
            ninpia_av1_copy_to_surf(slot, slot + s->db_luma_sz, src_pitch, rs->upscaled_width, rs->height, dpb_bpp, out_surf);
        }
        if (produced_frame_out) *produced_frame_out = 1;
        return 0;
    }

    uint8_t curr_idx = ninpia_av1_pick_free_dpb_slot(s->refs, f->refresh_frame_flags) % NINPIA_AV1_NUM_DPB_SLOTS;
    if (s->dpb_bo.size < (uint64_t)NINPIA_AV1_NUM_DPB_SLOTS * (uint64_t)s->db_slot_sz) return -15;

    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    if (tu_size > NINPIA_AV1_WORK_BS_CAP) return -14;
    memcpy(wb + NINPIA_AV1_WORK_BS_OFF, tu_data, tu_size);
    uint32_t pad = (tu_size + 64u <= NINPIA_AV1_WORK_BS_CAP) ? 64u : (NINPIA_AV1_WORK_BS_CAP - tu_size);
    memset(wb + NINPIA_AV1_WORK_BS_OFF + tu_size, 0, pad);

    /* Build DECODE message: header_3 + decode_t + dynamic_dpb_t2_t + av1_t */
    uint8_t *mb = wb + NINPIA_AV1_WORK_MSG_OFF;
    uint32_t off_dec  = sizeof(rvcn_dec_message_header_3_t);
    uint32_t off_ddpb = off_dec + sizeof(rvcn_dec_message_decode_t);
    uint32_t off_av1  = off_ddpb + sizeof(rvcn_dec_message_dynamic_dpb_t2_t);
    uint32_t total_msg = off_av1 + sizeof(rvcn_dec_message_av1_t);
    _Static_assert(sizeof(rvcn_dec_message_header_3_t) + sizeof(rvcn_dec_message_decode_t) +
                   sizeof(rvcn_dec_message_dynamic_dpb_t2_t) + sizeof(rvcn_dec_message_av1_t) <=
                   (NINPIA_AV1_WORK_PROB_OFF - NINPIA_AV1_WORK_MSG_OFF), "AV1 msg exceeds MSG region");
    memset(mb, 0, total_msg);
    rvcn_dec_message_header_3_t *hdr = (rvcn_dec_message_header_3_t *)mb;
    rvcn_dec_message_decode_t         *dec = (rvcn_dec_message_decode_t *)(mb + off_dec);
    rvcn_dec_message_dynamic_dpb_t2_t *t2  = (rvcn_dec_message_dynamic_dpb_t2_t *)(mb + off_ddpb);
    rvcn_dec_message_av1_t            *av1 = (rvcn_dec_message_av1_t *)(mb + off_av1);

    hdr->header_size = sizeof(rvcn_dec_message_header_2_t) - sizeof(rvcn_dec_message_index_t);
    hdr->total_size  = total_msg;
    hdr->num_buffers = 3u;
    hdr->msg_type    = RDECODE_MSG_DECODE;
    hdr->stream_handle = s->stream_handle;
    hdr->status_report_feedback_number = ++s->frame_counter;

    hdr->index[0].message_id = RDECODE_MESSAGE_DECODE;
    hdr->index[0].offset     = off_dec;
    hdr->index[0].size       = sizeof(rvcn_dec_message_decode_t);
    hdr->index[1].message_id = RDECODE_MESSAGE_AV1;
    hdr->index[1].offset     = off_av1;
    hdr->index[1].size       = sizeof(rvcn_dec_message_av1_t);
    hdr->index[2].message_id = RDECODE_MESSAGE_DYNAMIC_DPB;
    hdr->index[2].offset     = off_ddpb;
    hdr->index[2].size       = sizeof(rvcn_dec_message_dynamic_dpb_t2_t);

    /* Zero-copy IOSurface direct decode: only hidden (!show_frame) or film-grain showable frames
     * require slot_disp caching for show_existing_frame; regular displayed frames (I and P) decode
     * zero-copy directly into 256B-aligned out_surf (Tier-2 DPB requires strict 256B offsets). */
    NinpiaVcnZcSurf zc_surf;
    memset(&zc_surf, 0, sizeof(zc_surf));
    const bool need_slot_disp = (!f->show_frame && f->showable_frame && f->refresh_frame_flags != 0u) ||
                                (f->film_grain.apply_grain && f->showable_frame && f->refresh_frame_flags != 0u);
    const bool want_zc = (out_surf != NULL) && f->show_frame && !need_slot_disp;
    if (want_zc) {
        (void)ninpia_vcn_zc_begin(c, out_surf, w, h, out_bpp, /*read_only=*/false, /*allow_sub256=*/false, &zc_surf);
    }

    dec->stream_type          = RDECODE_CODEC_AV1;
    dec->decode_flags         = RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK;
    dec->width_in_samples     = w;
    dec->height_in_samples    = h;
    dec->bsd_size             = tu_size;
    dec->dpb_size             = 0u;
    dec->dt_size              = zc_surf.active ? zc_surf.layout.surf_size : s->dt_size;
    dec->hw_ctxt_size         = s->hw_ctx_size;
    dec->sw_ctxt_size         = RDECODE_SESSION_CONTEXT_SIZE;
    dec->db_pitch             = s->db_pitch;
    dec->db_pitch_uv          = s->db_pitch / 2u;
    dec->db_aligned_height    = s->db_aligned_h;
    dec->db_swizzle_mode      = 0u; /* LINEAR */
    dec->db_array_mode        = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_pitch             = zc_surf.active ? zc_surf.layout.pitch_px : out_pitch_px;
    dec->dt_uv_pitch          = (zc_surf.active ? zc_surf.layout.pitch_px : out_pitch_px) / 2u;
    dec->dt_swizzle_mode      = 0u; /* LINEAR */
    dec->dt_array_mode        = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_luma_top_offset   = zc_surf.active ? zc_surf.layout.luma_off : 0u;
    dec->dt_chroma_top_offset = zc_surf.active ? zc_surf.layout.chroma_off : out_chroma_off;
    dec->mif_wrc_en           = 1u;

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
        uint8_t dslot = s->refs[i].valid ? (s->refs[i].dpb_idx % NINPIA_AV1_NUM_DPB_SLOTS) : curr_idx;
        uint64_t rva = s->dpb_bo.gpu_va + (uint64_t)dslot * s->db_slot_sz;
        t2->dpbAddrLo[i] = (uint32_t)(rva & 0xFFFFFFFFu);
        t2->dpbAddrHi[i] = (uint32_t)(rva >> 32);
    }

    /* Fill rvcn_dec_message_av1_t (exact match to Mesa ac_vcn_dec.c build_av1_msg!) */
    uint32_t fl = 0u;
    if (f->show_frame)                     fl |= RDECODE_AV1_FLAG_SHOW_FRAME;
    if (f->disable_cdf_update)             fl |= RDECODE_AV1_FLAG_DISABLE_CDF_UPDATE;
    if (!f->disable_frame_end_update_cdf)  fl |= RDECODE_AV1_FLAG_REFRESH_FRAME_CONTEXT;
    if (f->frame_type == 2u)               fl |= RDECODE_AV1_FLAG_INTRA_ONLY;
    if (f->allow_intrabc)                  fl |= RDECODE_AV1_FLAG_ALLOW_INTRABC;
    if (f->allow_high_precision_mv)        fl |= RDECODE_AV1_FLAG_ALLOW_HIGH_PRECISION_MV;
    if (s->seq.mono_chrome)                fl |= RDECODE_AV1_FLAG_MONOCHROME;
    if (f->skip_mode_present)              fl |= RDECODE_AV1_FLAG_SKIP_MODE_FLAG;
    if (f->using_qmatrix)                  fl |= RDECODE_AV1_FLAG_USING_QMATRIX;
    if (s->seq.enable_filter_intra)        fl |= RDECODE_AV1_FLAG_ENABLE_FILTER_INTRA;
    if (s->seq.enable_intra_edge_filter)   fl |= RDECODE_AV1_FLAG_ENABLE_INTRA_EDGE_FILTER;
    if (s->seq.enable_interintra_compound) fl |= RDECODE_AV1_FLAG_ENABLE_INTERINTRA_COMPOUND;
    if (s->seq.enable_masked_compound)     fl |= RDECODE_AV1_FLAG_ENABLE_MASKED_COMPOUND;
    if (f->allow_warped_motion)            fl |= RDECODE_AV1_FLAG_ALLOW_WARPED_MOTION;
    if (s->seq.enable_dual_filter)         fl |= RDECODE_AV1_FLAG_ENABLE_DUAL_FILTER;
    if (s->seq.enable_order_hint)          fl |= RDECODE_AV1_FLAG_ENABLE_ORDER_HINT;
    if (s->seq.enable_jnt_comp)            fl |= RDECODE_AV1_FLAG_ENABLE_JNT_COMP;
    if (f->use_ref_frame_mvs)              fl |= RDECODE_AV1_FLAG_ALLOW_REF_FRAME_MVS;
    if (f->allow_screen_content_tools)     fl |= RDECODE_AV1_FLAG_ALLOW_SCREEN_CONTENT_TOOLS;
    if (f->force_integer_mv)               fl |= RDECODE_AV1_FLAG_CUR_FRAME_FORCE_INTEGER_MV;
    if (f->lf_delta_enabled)               fl |= RDECODE_AV1_FLAG_MODE_REF_DELTA_ENABLED;
    if (f->lf_delta_update)                fl |= RDECODE_AV1_FLAG_MODE_REF_DELTA_UPDATE;
    if (f->delta_q_present)                fl |= RDECODE_AV1_FLAG_DELTA_Q_PRESENT_FLAG;
    if (f->delta_lf_present)               fl |= RDECODE_AV1_FLAG_DELTA_LF_PRESENT_FLAG;
    if (f->reduced_tx_set)                 fl |= RDECODE_AV1_FLAG_REDUCED_TX_SET_USED;
    if (f->seg_enabled)                    fl |= RDECODE_AV1_FLAG_SEGMENTATION_ENABLED;
    if (f->seg_update_map)                 fl |= RDECODE_AV1_FLAG_SEGMENTATION_UPDATE_MAP;
    if (f->seg_temporal_update)            fl |= RDECODE_AV1_FLAG_SEGMENTATION_TEMPORAL_UPDATE;
    if (f->delta_lf_multi)                 fl |= RDECODE_AV1_FLAG_DELTA_LF_MULTI;
    if (f->is_motion_mode_switchable)      fl |= RDECODE_AV1_FLAG_SWITCHABLE_SKIP_MODE;
    if (f->refresh_frame_flags == 0u)      fl |= RDECODE_AV1_FLAG_SKIP_REFERENCE_UPDATE;
    if (!s->seq.enable_ref_frame_mvs)      fl |= RDECODE_AV1_FLAG_DISABLE_REF_FRAME_MVS;

    av1->frame_header_flags = fl;
    av1->current_frame_id   = f->current_frame_id;
    av1->frame_offset       = f->order_hint;
    av1->profile            = s->seq.seq_profile;
    av1->frame_type         = f->frame_type;
    av1->primary_ref_frame  = f->primary_ref_frame;
    av1->curr_pic_idx       = curr_idx;
    av1->sb_size            = s->seq.use_128x128_superblock;
    av1->interp_filter      = f->interp_filter;
    av1->filter_level[0]    = f->lf_level[0];
    av1->filter_level[1]    = f->lf_level[1];
    av1->filter_level_u     = f->lf_level[2];
    av1->filter_level_v     = f->lf_level[3];
    av1->sharpness_level    = f->lf_sharpness;
    av1->mode_deltas[0]     = f->lf_mode_deltas[0];
    av1->mode_deltas[1]     = f->lf_mode_deltas[1];
    av1->base_qindex        = f->base_q_idx;
    av1->y_dc_delta_q       = f->delta_q_y_dc;
    av1->u_dc_delta_q       = f->delta_q_u_dc;
    av1->v_dc_delta_q       = f->delta_q_v_dc;
    av1->u_ac_delta_q       = f->delta_q_u_ac;
    av1->v_ac_delta_q       = f->delta_q_v_ac;
    av1->qm_y               = f->qm_y;
    av1->qm_u               = f->qm_u;
    av1->qm_v               = f->qm_v;
    av1->delta_q_res        = (int8_t)(1 << f->delta_q_res);
    av1->delta_lf_res       = (int8_t)(1 << f->delta_lf_res);
    av1->tile_cols          = f->tile_cols;
    av1->tile_rows          = f->tile_rows;
    av1->tx_mode            = f->tx_mode;
    av1->reference_mode     = f->reference_select ? 2u : 0u;
    av1->chroma_format      = s->seq.mono_chrome ? 0u : 1u;
    av1->tile_size_bytes    = 0xFFu;
    av1->context_update_tile_id = f->context_update_tile_id;
    av1->max_width          = s->seq.max_frame_width;
    av1->max_height         = s->seq.max_frame_height;
    av1->width              = f->width;
    av1->height             = f->height;
    av1->superres_upscaled_width    = w;
    av1->superres_scale_denominator = f->superres_denom;
    av1->order_hint_bits    = s->seq.order_hint_bits;
    av1->bit_depth_luma_minus8   = (uint8_t)(bd - 8u);
    av1->bit_depth_chroma_minus8 = (uint8_t)(bd - 8u);
    av1->coded_lossless     = f->coded_lossless;

    if (bd > 8u) {
        if (target_bd > 8u) {
            av1->p010_mode = 1u;
            av1->msb_mode  = 1u;
        } else {
            av1->luma_10to8   = 5u; /* RANDOM dither */
            av1->chroma_10to8 = 5u;
        }
    }

    for (uint32_t i = 0; i <= f->tile_cols && i < 65u; i++) av1->tile_col_start_sb[i] = f->tile_col_start_sb[i];
    for (uint32_t i = 0; i <= f->tile_rows && i < 65u; i++) av1->tile_row_start_sb[i] = f->tile_row_start_sb[i];

    for (int i = 0; i < 8; i++) {
        av1->ref_frame_map[i]    = s->refs[i].valid ? s->refs[i].dpb_idx : 0u;
        av1->ref_frame_offset[i] = s->refs[i].valid ? s->refs[i].order_hint : 0u;
        av1->ref_deltas[i]       = f->lf_ref_deltas[i];
        av1->global_motion[i].wmtype = (rvcn_dec_transformation_type_e)f->gm_type[i];
        for (int j = 0; j < 6; j++) av1->global_motion[i].wmmat[j] = f->gm_params[i][j];
    }
    for (int i = 0; i < 7; i++) {
        uint8_t rslot = f->ref_frame_idx[i];
        av1->frame_refs[i]          = s->refs[rslot].valid ? s->refs[rslot].dpb_idx : 0u;
        av1->ref_frame_sign_bias[i] = f->ref_frame_sign_bias[i];
    }

    for (int i = 0; i < 8; i++) {
        int q = f->base_q_idx;
        if (f->seg_enabled && (f->seg_feature_mask[i] & 1u)) q = CLAMP(q + f->seg_feature_data[i][0], 0, 255);
        int ll = (q == 0 && f->delta_q_y_dc == 0 && f->delta_q_u_dc == 0 && f->delta_q_u_ac == 0 &&
                  f->delta_q_v_dc == 0 && f->delta_q_v_ac == 0);
        av1->seg_lossless_flag |= (uint8_t)(ll << i);
        av1->feature_mask[i] = f->seg_feature_mask[i];
        for (int j = 0; j < 8; j++) {
            av1->feature_data[i][j] = f->seg_feature_data[i][j];
            if (f->seg_feature_mask[i] & (1u << j)) {
                av1->last_active_segid = (uint8_t)i;
                if (j >= 5) av1->preskip_segid = 1u;
            }
        }
    }

    av1->cdef_damping = (uint8_t)(f->cdef_damping_minus3 + 3u);
    av1->cdef_bits    = f->cdef_bits;
    for (int i = 0; i < 8; i++) {
        av1->cdef_strengths[i]    = (uint16_t)((f->cdef_y_pri[i] << 2) | (f->cdef_y_sec[i] & 3u));
        av1->cdef_uv_strengths[i] = (uint16_t)((f->cdef_uv_pri[i] << 2) | (f->cdef_uv_sec[i] & 3u));
    }
    for (int i = 0; i < 3; i++) {
        av1->frame_restoration_type[i]         = f->lr_type[i];
        av1->log2_restoration_unit_size_minus5[i] = f->lr_unit_shift[i];
    }
    for (uint32_t i = 0; i < f->num_tiles && i < 256u; i++) {
        av1->tile_info[i] = f->tiles[i];
    }

    rvcn_dec_av1_segment_fg_t *seg_fg = (rvcn_dec_av1_segment_fg_t *)(wb + NINPIA_AV1_WORK_PROB_OFF);
    if (f->film_grain.apply_grain) {
        memset(seg_fg, 0, sizeof(*seg_fg));
        av1->film_grain = f->film_grain;
        ninpia_av1_init_film_grain_buf(&av1->film_grain, &seg_fg->fg_buf);
    } else {
        /* Skip ~18 KiB uncached GTT zeroing of fg_buf when film grain is disabled */
        memset(&seg_fg->seg, 0, sizeof(seg_fg->seg));
    }
    /* Note: feature_data is int16_t[8][8] in Mesa ac_video_dec_av1 (128 bytes); copy low 16 bits */
    int16_t fd16[8][8];
    for (int i = 0; i < 8; i++) for (int j = 0; j < 8; j++) fd16[i][j] = (int16_t)f->seg_feature_data[i][j];
    memcpy(seg_fg->seg.feature_data, fd16, sizeof(fd16));
    memcpy(seg_fg->seg.feature_mask, f->seg_feature_mask, 8);

    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    uint32_t dflags = RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER
                    | RDECODE_CMDBUF_FLAGS_MSG_BUFFER
                    | RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER
                    | RDECODE_CMDBUF_FLAGS_PROB_TBL_BUFFER
                    | RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER
                    | RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER;
    db.valid_buf_flag        = dflags;
    dec->decode_buffer_flags = dflags & ~RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;

    uint64_t va;
    va = s->session_bo.gpu_va;
    db.session_context_buffer_address_hi = (uint32_t)(va >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->session_bo.gpu_va + RDECODE_SESSION_CONTEXT_SIZE;
    db.context_buffer_address_hi = (uint32_t)(va >> 32);
    db.context_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + NINPIA_AV1_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(va >> 32);
    db.msg_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + NINPIA_AV1_WORK_PROB_OFF;
    db.prob_tbl_buffer_address_hi = (uint32_t)(va >> 32);
    db.prob_tbl_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + NINPIA_AV1_WORK_BS_OFF;
    db.bitstream_buffer_address_hi = (uint32_t)(va >> 32);
    db.bitstream_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = zc_surf.active ? zc_surf.gpu_va : s->target_bo.gpu_va;
    db.target_buffer_address_hi = (uint32_t)(va >> 32);
    db.target_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    ninpia_vcn_emit_unified_ib((uint32_t *)(wb + NINPIA_AV1_WORK_IB_OFF), &db);
    __sync_synchronize();

    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_AV1_WORK_IB_OFF, 43u * 4u, NULL);
    __sync_synchronize();
    const bool did_zc = zc_surf.active;
    ninpia_vcn_zc_end(c, &zc_surf);
    if (rc != 0) return rc;

    /* Update 8-slot reference map */
    for (int i = 0; i < 8; i++) {
        if (f->refresh_frame_flags & (1u << i)) {
            NinpiaAv1RefSlot *rs = &s->refs[i];
            rs->valid          = 1u;
            rs->dpb_idx        = curr_idx;
            rs->frame_type     = f->frame_type;
            rs->width          = f->width;
            rs->height         = f->height;
            rs->upscaled_width = w;
            rs->order_hint     = f->order_hint;
            rs->frame_id       = f->current_frame_id;
            memcpy(rs->lf_ref_deltas, f->lf_ref_deltas, sizeof(rs->lf_ref_deltas));
            memcpy(rs->lf_mode_deltas, f->lf_mode_deltas, sizeof(rs->lf_mode_deltas));
            memcpy(rs->seg_feature_mask, f->seg_feature_mask, sizeof(rs->seg_feature_mask));
            memcpy(rs->seg_feature_data, f->seg_feature_data, sizeof(rs->seg_feature_data));
            memcpy(rs->gm_type, f->gm_type, sizeof(rs->gm_type));
            memcpy(rs->gm_params, f->gm_params, sizeof(rs->gm_params));
            rs->film_grain = f->film_grain;
        }
    }

    /* Cache linear post-film-grain target_bo ONLY for hidden/film-grain showable frames */
    if (need_slot_disp && !did_zc) {
        uint64_t need64 = (uint64_t)out_chroma_off + (uint64_t)out_pitch_bytes * ((h + 1u) >> 1);
        if (need64 <= s->target_bo.size && need64 <= UINT32_MAX) {
            uint32_t need = (uint32_t)need64;
            if (s->slot_disp_size[curr_idx] < need) {
                free(s->slot_disp[curr_idx]);
                s->slot_disp[curr_idx] = (uint8_t *)malloc(need);
                s->slot_disp_size[curr_idx] = s->slot_disp[curr_idx] ? need : 0u;
            }
            if (s->slot_disp[curr_idx]) {
                memcpy(s->slot_disp[curr_idx], s->target_bo.cpu_ptr, need);
                s->slot_disp_pitch[curr_idx]      = out_pitch_bytes;
                s->slot_disp_chroma_off[curr_idx] = out_chroma_off;
                s->slot_disp_bpp[curr_idx]        = out_bpp;
            }
        }
    }

    if (f->show_frame) {
        if (!did_zc) {
            const uint8_t *src_y  = (const uint8_t *)s->target_bo.cpu_ptr;
            const uint8_t *src_uv = src_y + out_chroma_off;
            ninpia_av1_copy_to_surf(src_y, src_uv, out_pitch_bytes, w, h, out_bpp, out_surf);
        }
        if (produced_frame_out) *produced_frame_out = 1;
    }
    ninpia_vcn_telemetry_ping("DEC", "AV1", w, h, s->bit_depth);
    return 0;
}

/* Decode an AV1 Temporal Unit (sequence of OBUs with obu_has_size_field=1, as in MP4/IVF/av01 CMSampleBuffer). */
static inline int ninpia_vcn_av1_decode_tu(NinpiaVcnClient *c, NinpiaVcnAv1Session *s,
                                        const uint8_t *tu_data, uint32_t tu_size,
                                        IOSurfaceRef out_surf, int *produced_frame_out) {
    if (!c || !s || !tu_data || tu_size < 2u) return -1;
    if (produced_frame_out) *produced_frame_out = 0;

    NinpiaAv1ParsedFrame pf;
    int have_fh = 0;
    size_t pos = 0;

    while (pos < tu_size) {
        uint8_t hdr_byte = tu_data[pos++];
        if (hdr_byte & 0x80u) return -2; /* obu_forbidden_bit */
        uint8_t obu_type      = (hdr_byte >> 3) & 0x0Fu;
        uint8_t has_ext       = (hdr_byte >> 2) & 0x01u;
        uint8_t has_size      = (hdr_byte >> 1) & 0x01u;
        if (has_ext) {
            if (pos >= tu_size) return -3;
            pos++;
        }
        uint64_t obu_sz = 0;
        if (has_size) {
            size_t leb_n = 0;
            if (ninpia_av1_read_leb128(tu_data + pos, tu_size - pos, &obu_sz, &leb_n) != 0) return -4;
            pos += leb_n;
        } else {
            obu_sz = tu_size - pos;
        }
        if (pos + obu_sz > tu_size) return -5;
        const uint8_t *payload = tu_data + pos;
        pos += (size_t)obu_sz;

        if (obu_type == 1u) { /* OBU_SEQUENCE_HEADER */
            if (ninpia_av1_parse_seq_hdr(payload, (size_t)obu_sz, &s->seq) != 0) return -6;
        } else if (obu_type == 3u) { /* OBU_FRAME_HEADER */
            if (!s->seq.valid) return -7;
            NinpiaAv1BR br = { payload, (size_t)obu_sz, 0 };
            if (ninpia_av1_parse_frame_hdr(&s->seq, s->refs, &br, &pf) != 0) return -8;
            have_fh = 1;
            if (pf.show_existing_frame) {
                int rc = ninpia_vcn_av1_submit_frame(c, s, tu_data, tu_size, &pf, out_surf, produced_frame_out);
                if (rc != 0) return rc;
                have_fh = 0;
            }
        } else if (obu_type == 4u) { /* OBU_TILE_GROUP */
            if (!have_fh) continue;
            if (ninpia_av1_parse_tile_group(tu_data, payload, (size_t)obu_sz, &pf) != 0) return -9;
            uint32_t expected_tiles = (uint32_t)pf.tile_cols * (uint32_t)pf.tile_rows;
            if (pf.num_tiles >= expected_tiles) {
                int rc = ninpia_vcn_av1_submit_frame(c, s, tu_data, tu_size, &pf, out_surf, produced_frame_out);
                if (rc != 0) return rc;
                have_fh = 0;
            }
        } else if (obu_type == 6u) { /* OBU_FRAME (header + tile_group combined) */
            if (!s->seq.valid) return -7;
            NinpiaAv1BR br = { payload, (size_t)obu_sz, 0 };
            if (ninpia_av1_parse_frame_hdr(&s->seq, s->refs, &br, &pf) != 0) return -8;
            if (pf.show_existing_frame) {
                int rc = ninpia_vcn_av1_submit_frame(c, s, tu_data, tu_size, &pf, out_surf, produced_frame_out);
                if (rc != 0) return rc;
            } else {
                size_t tg_off = (br.bitpos + 7u) >> 3;
                if (tg_off >= obu_sz) return -9;
                if (ninpia_av1_parse_tile_group(tu_data, payload + tg_off, (size_t)obu_sz - tg_off, &pf) != 0) return -9;
                int rc = ninpia_vcn_av1_submit_frame(c, s, tu_data, tu_size, &pf, out_surf, produced_frame_out);
                if (rc != 0) return rc;
            }
            have_fh = 0;
        }
    }
    return 0;
}

/* Optional helper: feed av1C configOBUs (from MP4/CMFormatDescription) so Sequence Header is primed before first frame */
static inline int ninpia_vcn_av1_parse_av1c(NinpiaVcnAv1Session *s, const uint8_t *av1c, size_t len) {
    if (!s || !av1c || len <= 4u) return -1;
    /* First 4 bytes are av1C header; bytes 4..len are configOBUs (usually OBU_SEQUENCE_HEADER) */
    size_t pos = 4u;
    while (pos < len) {
        uint8_t hb = av1c[pos++];
        uint8_t obu_type = (hb >> 3) & 0x0Fu;
        uint8_t has_ext  = (hb >> 2) & 0x01u;
        uint8_t has_size = (hb >> 1) & 0x01u;
        if (has_ext && pos < len) pos++;
        uint64_t sz = 0;
        if (has_size) {
            size_t n = 0;
            if (ninpia_av1_read_leb128(av1c + pos, len - pos, &sz, &n) != 0) break;
            pos += n;
        } else {
            sz = len - pos;
        }
        if (pos + sz > len) break;
        if (obu_type == 1u) {
            return ninpia_av1_parse_seq_hdr(av1c + pos, (size_t)sz, &s->seq);
        }
        pos += (size_t)sz;
    }
    return 0;
}

#endif /* NINPIA_VCN_AV1_DEC_H */
