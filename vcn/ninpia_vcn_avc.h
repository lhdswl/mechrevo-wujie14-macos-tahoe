#ifndef NINPIA_VCN_AVC_H
#define NINPIA_VCN_AVC_H

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <IOSurface/IOSurface.h>
#include "ninpia_vcn_client.h"

/* Bit-exact VCN 4.0.2 decode message structures (matching Mesa ac_vcn_dec.h & AMDRadeonVADriver2) */
#define RDECODE_CMDBUF_FLAGS_MSG_BUFFER              0x00000001u
#define RDECODE_CMDBUF_FLAGS_DPB_BUFFER              0x00000002u
#define RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER        0x00000004u
#define RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER  0x00000008u
#define RDECODE_CMDBUF_FLAGS_FEEDBACK_BUFFER         0x00000010u
#define RDECODE_CMDBUF_FLAGS_IT_SCALING_BUFFER       0x00000200u
#define RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER          0x00000800u
#define RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER  0x00100000u

#define RDECODE_MSG_CREATE                           0x00000000u
#define RDECODE_MSG_DECODE                           0x00000001u
#define RDECODE_MSG_DESTROY                          0x00000002u

#define RDECODE_MESSAGE_CREATE                       0x00000001u
#define RDECODE_MESSAGE_DECODE                       0x00000002u
#define RDECODE_MESSAGE_AVC                          0x00000006u

#define RDECODE_CODEC_H264_PERF                      0x00000007u
#define RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11         0x00000003u
#define RDECODE_SESSION_CONTEXT_SIZE                 (128u * 1024u)

typedef struct rvcn_decode_buffer_s {
    uint32_t valid_buf_flag;
    uint32_t msg_buffer_address_hi, msg_buffer_address_lo;
    uint32_t dpb_buffer_address_hi, dpb_buffer_address_lo;
    uint32_t target_buffer_address_hi, target_buffer_address_lo;
    uint32_t session_context_buffer_address_hi, session_context_buffer_address_lo;
    uint32_t bitstream_buffer_address_hi, bitstream_buffer_address_lo;
    uint32_t context_buffer_address_hi, context_buffer_address_lo;
    uint32_t feedback_buffer_address_hi, feedback_buffer_address_lo;
    uint32_t luma_hist_buffer_address_hi, luma_hist_buffer_address_lo;
    uint32_t prob_tbl_buffer_address_hi, prob_tbl_buffer_address_lo;
    uint32_t sclr_coeff_buffer_address_hi, sclr_coeff_buffer_address_lo;
    uint32_t it_sclr_table_buffer_address_hi, it_sclr_table_buffer_address_lo;
    uint32_t sclr_target_buffer_address_hi, sclr_target_buffer_address_lo;
    uint32_t subsample_hi, subsample_lo;
    uint32_t mpeg2_pic_param_hi, mpeg2_pic_param_lo;
    uint32_t mpeg2_mb_control_hi, mpeg2_mb_control_lo;
    uint32_t mpeg2_idct_coeff_hi, mpeg2_idct_coeff_lo;
} rvcn_decode_buffer_t;
_Static_assert(sizeof(rvcn_decode_buffer_t) == 132, "rvcn_decode_buffer_t == 33 dwords");

typedef struct rvcn_dec_message_index_s {
    uint32_t message_id;
    uint32_t offset;
    uint32_t size;
    uint32_t filled;
} rvcn_dec_message_index_t;

typedef struct rvcn_dec_message_header_s {
    uint32_t header_size;
    uint32_t total_size;
    uint32_t num_buffers;
    uint32_t msg_type;
    uint32_t stream_handle;
    uint32_t status_report_feedback_number;
    rvcn_dec_message_index_t index[2];
} rvcn_dec_message_header_2_t;

typedef struct rvcn_dec_message_create_s {
    uint32_t stream_type;
    uint32_t session_flags;
    uint32_t width_in_samples;
    uint32_t height_in_samples;
} rvcn_dec_message_create_t;

typedef struct rvcn_dec_message_decode_s {
    uint32_t stream_type;
    uint32_t decode_flags;
    uint32_t width_in_samples;
    uint32_t height_in_samples;
    uint32_t bsd_size;
    uint32_t dpb_size;
    uint32_t dt_size;
    uint32_t sct_size;
    uint32_t sc_coeff_size;
    uint32_t hw_ctxt_size;
    uint32_t sw_ctxt_size;
    uint32_t pic_param_size;
    uint32_t mb_cntl_size;
    uint32_t reserved0[4];
    uint32_t decode_buffer_flags;

    uint32_t db_pitch;
    uint32_t db_aligned_height;
    uint32_t db_tiling_mode;
    uint32_t db_swizzle_mode;
    uint32_t db_array_mode;
    uint32_t db_field_mode;
    uint32_t db_surf_tile_config;

    uint32_t dt_pitch;
    uint32_t dt_uv_pitch;
    uint32_t dt_tiling_mode;
    uint32_t dt_swizzle_mode;
    uint32_t dt_array_mode;
    uint32_t dt_field_mode;
    uint32_t dt_out_format;
    uint32_t dt_surf_tile_config;
    uint32_t dt_uv_surf_tile_config;
    uint32_t dt_luma_top_offset;
    uint32_t dt_luma_bottom_offset;
    uint32_t dt_chroma_top_offset;
    uint32_t dt_chroma_bottom_offset;
    uint32_t dt_chromaV_top_offset;
    uint32_t dt_chromaV_bottom_offset;

    uint32_t mif_wrc_en;
    uint32_t db_pitch_uv;
    uint8_t  reserved1[20];
} rvcn_dec_message_decode_t;
_Static_assert(sizeof(rvcn_dec_message_decode_t) == 0xbc, "rvcn_dec_message_decode_t == 0xbc");

typedef struct rvcn_mvc_element_s {
    uint16_t viewOrderIndex;
    uint16_t viewId;
    uint16_t numOfAnchorRefsInL0;
    uint16_t viewIdOfAnchorRefsInL0[15];
    uint16_t numOfAnchorRefsInL1;
    uint16_t viewIdOfAnchorRefsInL1[15];
    uint16_t numOfNonAnchorRefsInL0;
    uint16_t viewIdOfNonAnchorRefsInL0[15];
    uint16_t numOfNonAnchorRefsInL1;
    uint16_t viewIdOfNonAnchorRefsInL1[15];
} rvcn_mvc_element_t;

typedef struct rvcn_dec_message_avc_s {
    uint32_t profile;
    uint32_t level;
    uint32_t sps_info_flags;
    uint32_t pps_info_flags;
    uint8_t  chroma_format;
    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;
    uint8_t  log2_max_frame_num_minus4;
    uint8_t  pic_order_cnt_type;
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;
    uint8_t  num_ref_frames;
    uint8_t  reserved_8bit;
    int8_t   pic_init_qp_minus26;
    int8_t   pic_init_qs_minus26;
    int8_t   chroma_qp_index_offset;
    int8_t   second_chroma_qp_index_offset;
    uint8_t  num_slice_groups_minus1;
    uint8_t  slice_group_map_type;
    uint8_t  num_ref_idx_l0_active_minus1;
    uint8_t  num_ref_idx_l1_active_minus1;
    uint16_t slice_group_change_rate_minus1;
    uint16_t reserved_16bit_1;
    uint8_t  scaling_list_4x4[6][16];
    uint8_t  scaling_list_8x8[2][64];
    uint32_t frame_num;
    uint32_t frame_num_list[16];
    int32_t  curr_field_order_cnt_list[2];
    int32_t  field_order_cnt_list[16][2];
    uint32_t decoded_pic_idx;
    uint32_t curr_pic_ref_frame_num;
    uint8_t  ref_frame_list[16];
    uint32_t reserved[122];
    struct {
        uint32_t numViews;
        uint32_t viewId0;
        rvcn_mvc_element_t mvcElements[1];
    } mvc;
    uint16_t non_existing_frame_flags;
    uint32_t used_for_reference_flags;
} rvcn_dec_message_avc_t;
_Static_assert(sizeof(rvcn_dec_message_avc_t) == 1124, "rvcn_dec_message_avc_t == 1124 (Mesa ac_vcn_dec.h)");
_Static_assert(__builtin_offsetof(rvcn_dec_message_avc_t, frame_num) == 0x104, "frame_num @ 0x104");
_Static_assert(__builtin_offsetof(rvcn_dec_message_avc_t, curr_field_order_cnt_list) == 0x148, "curr_foc @ 0x148");
_Static_assert(__builtin_offsetof(rvcn_dec_message_avc_t, decoded_pic_idx) == 0x1d0, "decoded_pic_idx @ 0x1d0");

typedef struct rvcn_dec_feedback_header_s {
    uint32_t header_size;
    uint32_t total_size;
    uint32_t num_buffers;
    uint32_t status_report_feedback_number;
    uint32_t status;
    uint32_t value;
    uint32_t errorBits;
    uint32_t index_pad[3];
} rvcn_dec_feedback_header_t;

typedef struct NinpiaVcnAvcSession {
    int       initialized;
    uint32_t  stream_handle;
    uint32_t  width;
    uint32_t  height;
    uint32_t  aligned_w;
    uint32_t  aligned_h;
    uint32_t  dt_pitch;
    uint32_t  dt_chroma_off;
    uint32_t  dt_size;
    uint32_t  dpb_size;
    uint32_t  num_dpb_slots;
    uint32_t  hw_ctx_size;
    uint32_t  frame_counter;
    NinpiaVcnBo  session_bo;  /* SW context (128 KiB) + HW context */
    NinpiaVcnBo  dpb_bo;      /* Tier-0 DPB */
    NinpiaVcnBo  target_bo;   /* Linear NV12 decode target */
    NinpiaVcnBo  work_bo;     /* IB + msg + feedback + ITS + bitstream (4 MiB) */
} NinpiaVcnAvcSession;

static inline uint32_t ninpia_align(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static inline void ninpia_vcn_emit_unified_ib(uint32_t *ib, const rvcn_decode_buffer_t *db) {
    const uint32_t pack = 33u + 4u + 2u; /* 39 dwords */
    ib[0] = 0x10u;
    ib[1] = 0x30000002u; /* single queue checksum */
    ib[2] = 0u;
    ib[3] = pack;
    ib[4] = 0x10u;
    ib[5] = 0x30000001u; /* engine info */
    ib[6] = 0x3u;        /* decode engine */
    ib[7] = pack * 4u;
    ib[8] = 33u * 4u + 8u;
    ib[9] = 0x1u;        /* AMDGPU_VCN_IB_FLAG_DECODE_BUFFER */
    memcpy(&ib[10], db, sizeof(*db));
    uint32_t sum = 0;
    for (uint32_t i = 0; i < pack; i++) sum += ib[4 + i];
    ib[2] = sum;
}

/* Work BO layout (4 MiB):
 * +0x000000: IB (4 KiB)
 * +0x001000: MSG buffer (16 KiB)
 * +0x005000: FEEDBACK buffer (4 KiB)
 * +0x006000: IT_SCALING_TABLE buffer (4 KiB)
 * +0x010000: BITSTREAM buffer (up to 3.9 MiB)
 */
#define NINPIA_WORK_IB_OFF   0x000000u
#define NINPIA_WORK_MSG_OFF  0x001000u
#define NINPIA_WORK_FB_OFF   0x005000u
#define NINPIA_WORK_ITS_OFF  0x006000u
#define NINPIA_WORK_BS_OFF   0x010000u
#define NINPIA_WORK_BO_SIZE  (8u * 1024u * 1024u)

static inline void ninpia_avc_fill_scaling_lists(
    const uint8_t *sps, const uint8_t *pps,
    uint8_t sl4[6][16], uint8_t sl8[2][64], uint8_t *its_buf)
{
    static const uint8_t def4_intra[16] = {
        6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42
    };
    static const uint8_t def4_inter[16] = {
        10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
    };
    static const uint8_t def8_intra[64] = {
        6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
        23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
        27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
        31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42
    };
    static const uint8_t def8_inter[64] = {
        9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
        21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
        24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
        27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35
    };
    /* H.264 zigzag scan -> 2D raster order (exact match to AMDRadeonVADriver2 AssignQuantParam) */
    static const uint8_t zz4[16] = {
        0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
    };
    static const uint8_t zz8[64] = {
        0,  1,  8, 16,  9,  2,  3, 10,
       17, 24, 32, 25, 18, 11,  4,  5,
       12, 19, 26, 33, 40, 48, 41, 34,
       27, 20, 13,  6,  7, 14, 21, 28,
       35, 42, 49, 56, 57, 50, 43, 36,
       29, 22, 15, 23, 30, 37, 44, 51,
       58, 59, 52, 45, 38, 31, 39, 46,
       53, 60, 61, 54, 47, 55, 62, 63
    };
    uint32_t sps_present = *(const uint32_t *)(sps + 0x40);
    uint32_t pps_present = *(const uint32_t *)(pps + 0xbc);

    if (!sps_present && !pps_present) {
        memset(sl4, 16, 6 * 16);
        memset(sl8, 16, 2 * 64);
    } else {
        uint8_t tmp4[6][16];
        uint8_t tmp8[2][64];
        memset(tmp4, 16, sizeof(tmp4));
        memset(tmp8, 16, sizeof(tmp8));
        if (sps_present) {
            for (int i = 0; i < 6; i++) {
                uint32_t lp = *(const uint32_t *)(sps + 0x44 + i * 4);
                uint32_t ud = *(const uint32_t *)(sps + 0x3e4 + i * 4);
                if (lp && !ud) {
                    const uint32_t *src = (const uint32_t *)(sps + 0x64 + i * 0x40);
                    for (int k = 0; k < 16; k++) tmp4[i][k] = (uint8_t)src[k];
                } else if (lp && ud) {
                    memcpy(tmp4[i], (i < 3) ? def4_intra : def4_inter, 16);
                } else if (i == 0 || i == 3) {
                    memcpy(tmp4[i], (i == 0) ? def4_intra : def4_inter, 16);
                } else {
                    memcpy(tmp4[i], tmp4[i - 1], 16);
                }
            }
            for (int i = 0; i < 2; i++) {
                uint32_t lp = *(const uint32_t *)(sps + 0x5c + i * 4);
                uint32_t ud = *(const uint32_t *)(sps + 0x3fc + i * 4);
                if (lp && !ud) {
                    const uint32_t *src = (const uint32_t *)(sps + 0x1e4 + i * 0x100);
                    for (int k = 0; k < 64; k++) tmp8[i][k] = (uint8_t)src[k];
                } else {
                    memcpy(tmp8[i], (i == 0) ? def8_intra : def8_inter, 64);
                }
            }
        }
        if (pps_present) {
            for (int i = 0; i < 6; i++) {
                uint32_t lp = *(const uint32_t *)(pps + 0xc0 + i * 4);
                uint32_t ud = *(const uint32_t *)(pps + 0x460 + i * 4);
                if (lp && !ud) {
                    const uint32_t *src = (const uint32_t *)(pps + 0xe0 + i * 0x40);
                    for (int k = 0; k < 16; k++) tmp4[i][k] = (uint8_t)src[k];
                } else if (lp && ud) {
                    memcpy(tmp4[i], (i < 3) ? def4_intra : def4_inter, 16);
                } else if (!sps_present) {
                    if (i == 0 || i == 3) memcpy(tmp4[i], (i == 0) ? def4_intra : def4_inter, 16);
                    else memcpy(tmp4[i], tmp4[i - 1], 16);
                } else if (i != 0 && i != 3) {
                    memcpy(tmp4[i], tmp4[i - 1], 16);
                }
            }
            for (int i = 0; i < 2; i++) {
                uint32_t lp = *(const uint32_t *)(pps + 0xd8 + i * 4);
                uint32_t ud = *(const uint32_t *)(pps + 0x478 + i * 4);
                if (lp && !ud) {
                    const uint32_t *src = (const uint32_t *)(pps + 0x260 + i * 0x100);
                    for (int k = 0; k < 64; k++) tmp8[i][k] = (uint8_t)src[k];
                } else if (lp && ud) {
                    memcpy(tmp8[i], (i == 0) ? def8_intra : def8_inter, 64);
                } else if (!sps_present) {
                    memcpy(tmp8[i], (i == 0) ? def8_intra : def8_inter, 64);
                }
            }
        }
        for (int i = 0; i < 6; i++) {
            for (int k = 0; k < 16; k++) sl4[i][zz4[k]] = tmp4[i][k];
        }
        for (int i = 0; i < 2; i++) {
            for (int k = 0; k < 64; k++) sl8[i][zz8[k]] = tmp8[i][k];
        }
    }
    memcpy(its_buf, sl4, 6 * 16);
    memcpy(its_buf + 6 * 16, sl8, 2 * 64);
}

static inline void ninpia_vcn_avc_destroy(NinpiaVcnClient *c, NinpiaVcnAvcSession *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        uint8_t *w = (uint8_t *)s->work_bo.cpu_ptr;
        uint32_t *msg = (uint32_t *)(w + NINPIA_WORK_MSG_OFF);
        memset(msg, 0, 256);
        msg[0] = 0x28u; /* header_size */
        msg[1] = 0x18u; /* total_size */
        msg[2] = 0u;    /* num_buffers */
        msg[3] = RDECODE_MSG_DESTROY;
        msg[4] = s->stream_handle;
        msg[5] = 0u;
        rvcn_decode_buffer_t db;
        memset(&db, 0, sizeof(db));
        db.valid_buf_flag = RDECODE_CMDBUF_FLAGS_MSG_BUFFER | RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;
        uint64_t mva = s->work_bo.gpu_va + NINPIA_WORK_MSG_OFF;
        db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
        db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
        db.session_context_buffer_address_hi = (uint32_t)(s->session_bo.gpu_va >> 32);
        db.session_context_buffer_address_lo = (uint32_t)(s->session_bo.gpu_va & 0xFFFFFFFFu);
        ninpia_vcn_emit_unified_ib((uint32_t *)(w + NINPIA_WORK_IB_OFF), &db);
        __sync_synchronize();
        ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_WORK_IB_OFF, 43u * 4u, NULL);
    }
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->target_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
}

static inline uint32_t ninpia_avc_compute_dpb_slots(uint32_t w, uint32_t h, uint32_t max_refs,
                                                 uint64_t gtt_max_bo, uint32_t *dpb_frame_out) {
    if (max_refs < 4u) max_refs = 4u;
    if (max_refs > 16u) max_refs = 16u;
    uint32_t want = max_refs + 2u;

    uint64_t df64 = (uint64_t)ninpia_align(w, 256u) * (uint64_t)ninpia_align(h, 256u);
    df64 += df64 / 2ULL;
    df64 = (df64 + 1023ULL) & ~1023ULL;
    if (df64 == 0ULL || df64 > 0x7FFFFFFFULL) df64 = 1ULL;
    uint32_t dpb_frame = (uint32_t)df64;
    if (dpb_frame_out) *dpb_frame_out = dpb_frame;

    uint64_t budget = (gtt_max_bo >= (512ULL << 20)) ? (384ULL << 20) : (240ULL << 20);
    if (gtt_max_bo >= (64ULL << 20) && budget > gtt_max_bo - (16ULL << 20)) {
        budget = gtt_max_bo - (16ULL << 20);
    }
    uint32_t max_slots_budget = (uint32_t)(budget / (uint64_t)dpb_frame);
    if (max_slots_budget < 6u) max_slots_budget = 6u;
    if (max_slots_budget > 18u) max_slots_budget = 18u;
    if (want > max_slots_budget) want = max_slots_budget;
    return want;
}

static inline int ninpia_vcn_avc_init(NinpiaVcnClient *c, NinpiaVcnAvcSession *s, uint32_t w, uint32_t h, uint32_t max_refs) {
    if (!c || !c->conn || !(c->info_flags & NINPIAN_INFO_VCN)) return -1;

    uint32_t dpb_frame = 0u;
    uint32_t num_dpb_slots = ninpia_avc_compute_dpb_slots(w, h, max_refs, c->gtt_max_bo, &dpb_frame);

    if (s->initialized && s->width == w && s->height == h && s->num_dpb_slots >= num_dpb_slots) return 0;
    if (s->initialized) ninpia_vcn_avc_destroy(c, s);
    memset(s, 0, sizeof(*s));

    s->stream_handle = ninpia_vcn_alloc_stream_handle();
    s->num_dpb_slots = num_dpb_slots;
    s->width = w;
    s->height = h;
    s->aligned_w = ninpia_align(w, 256u);
    s->aligned_h = ninpia_align(h, 64u);
    s->dt_pitch = s->aligned_w;
    s->dt_chroma_off = s->dt_pitch * s->aligned_h;
    s->dt_size = ninpia_align(s->dt_chroma_off + (s->dt_chroma_off / 2u), 4096u);

    uint32_t width_in_mb = ninpia_align(w, 16u) / 16u;
    uint32_t height_in_mb = ninpia_align(ninpia_align(h, 16u) / 16u, 2u);
    s->hw_ctx_size = num_dpb_slots * ninpia_align(width_in_mb * height_in_mb * 192u, 256u);

    s->dpb_size = ninpia_align(dpb_frame * num_dpb_slots, 4096u);

    if (ninpia_vcn_bo_alloc(c, RDECODE_SESSION_CONTEXT_SIZE + s->hw_ctx_size, &s->session_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, s->dpb_size, &s->dpb_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, s->dt_size, &s->target_bo) != 0) goto fail;
    if (ninpia_vcn_bo_alloc(c, NINPIA_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->session_bo.cpu_ptr, 0, s->session_bo.size);
    memset(s->target_bo.cpu_ptr, 0, s->target_bo.size);
    memset(s->work_bo.cpu_ptr, 0, 0x10000);

    /* Send CREATE message */
    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    uint32_t *msg = (uint32_t *)(wb + NINPIA_WORK_MSG_OFF);
    /* header_size=0x28 (1 index entry), total_size=0x38, num_buffers=1, msg_type=CREATE(0) */
    msg[0]  = 0x28u;
    msg[1]  = 0x38u;
    msg[2]  = 1u;
    msg[3]  = RDECODE_MSG_CREATE;
    msg[4]  = s->stream_handle;
    msg[5]  = 0u;
    msg[6]  = RDECODE_MESSAGE_CREATE;
    msg[7]  = 0x28u;
    msg[8]  = sizeof(rvcn_dec_message_create_t);
    msg[9]  = 0u;
    msg[10] = RDECODE_CODEC_H264_PERF;
    msg[11] = 0u;
    msg[12] = ninpia_align(w, 16u);
    msg[13] = ninpia_align(h, 16u);

    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    db.valid_buf_flag = RDECODE_CMDBUF_FLAGS_MSG_BUFFER | RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;
    uint64_t mva = s->work_bo.gpu_va + NINPIA_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
    db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
    db.session_context_buffer_address_hi = (uint32_t)(s->session_bo.gpu_va >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(s->session_bo.gpu_va & 0xFFFFFFFFu);
    ninpia_vcn_emit_unified_ib((uint32_t *)(wb + NINPIA_WORK_IB_OFF), &db);
    __sync_synchronize();

    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_WORK_IB_OFF, 43u * 4u, NULL);
    if (rc != 0) goto fail;
    s->initialized = 1;
    return 0;

fail:
    ninpia_vcn_bo_free(c, &s->work_bo);
    ninpia_vcn_bo_free(c, &s->target_bo);
    ninpia_vcn_bo_free(c, &s->dpb_bo);
    ninpia_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
    return -2;
}

/* Decode one H.264 picture from AppleGVA cmd_params directly on VCN 4.0.2 hardware and copy linear NV12 -> IOSurface */
static inline int ninpia_vcn_avc_decode_frame(
    NinpiaVcnClient *c, NinpiaVcnAvcSession *s,
    const void *cmd_params, const uint8_t *bs_pool_buf, uint32_t bs_buf_size,
    IOSurfaceRef out_surf,
    uint32_t *fb_status_out, uint32_t *fb_err_out, uint32_t *bs_bytes_out)
{
    if (!c || !s || !cmd_params || !bs_pool_buf || bs_buf_size == 0) return -1;
    const uint8_t *cp = (const uint8_t *)cmd_params;
    const uint8_t *sps = *(const uint8_t *const *)(cp + 0x260);
    const uint8_t *pps = *(const uint8_t *const *)(cp + 0x268);
    const uint8_t *const *pic_arr = *(const uint8_t *const *const *)(cp + 0x288);
    const uint8_t *pic_hdr = pic_arr ? pic_arr[0] : NULL;
    uint32_t num_slices = *(const uint32_t *)(cp + 0x278);
    const uint8_t *const *slices = *(const uint8_t *const *const *)(cp + 0x290);
    if (!sps || !pps || !pic_hdr || !slices || num_slices == 0 || num_slices > 4096u || !slices[0]) return -2;

    uint32_t w_mbs = *(const uint32_t *)(sps + 0x828) + 1u;
    uint32_t h_mbs = *(const uint32_t *)(sps + 0x82c) + 1u;
    uint32_t fmbs_only = (*(const uint32_t *)(sps + 0x830)) & 1u;
    if (w_mbs == 0u || w_mbs > 512u || h_mbs == 0u || h_mbs > 270u) return -2;
    uint32_t width = w_mbs * 16u;
    uint32_t height = h_mbs * (32u - 16u * fmbs_only);
    if (width < 16u || height < 16u || width > 8192u || height > 4320u) return -2;
    uint32_t max_refs = *(const uint32_t *)(sps + 0x820);

    uint64_t total_bs64 = 0;
    for (uint32_t i = 0; i < num_slices; i++) {
        if (!slices[i]) return -2;
        total_bs64 += *(const uint32_t *)(slices[i] + 0x00);
    }
    uint32_t bs_off = *(const uint32_t *)(slices[0] + 0x04);
    if (total_bs64 == 0 || total_bs64 > (NINPIA_WORK_BO_SIZE - NINPIA_WORK_BS_OFF - 256u) ||
        (uint64_t)bs_off > (uint64_t)bs_buf_size || total_bs64 > (uint64_t)bs_buf_size - (uint64_t)bs_off) {
        if (bs_bytes_out) *bs_bytes_out = (total_bs64 <= UINT32_MAX) ? (uint32_t)total_bs64 : UINT32_MAX;
        return -3;
    }
    uint32_t total_bs = (uint32_t)total_bs64;
    if (bs_bytes_out) *bs_bytes_out = total_bs;

    if (ninpia_vcn_avc_init(c, s, width, height, max_refs) != 0) return -4;

    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    /* Copy compressed bitstream into VCN work BO (pad 128 zero bytes as VCN requires) */
    memcpy(wb + NINPIA_WORK_BS_OFF, bs_pool_buf + bs_off, total_bs);
    memset(wb + NINPIA_WORK_BS_OFF + total_bs, 0, 128);

    /* Fill default flat 16 IT scaling table */
    memset(wb + NINPIA_WORK_ITS_OFF, 16, 6 * 16 + 2 * 64);

    /* Prepare feedback buffer */
    rvcn_dec_feedback_header_t *fb = (rvcn_dec_feedback_header_t *)(wb + NINPIA_WORK_FB_OFF);
    memset(fb, 0, 256);
    fb->header_size = 28u + 12u; /* sizeof header + 1 feature_index */
    fb->total_size = fb->header_size;
    fb->status_report_feedback_number = ++s->frame_counter;

    /* Build DECODE message: header (2 indices: DECODE + AVC) + decode_msg + avc_msg */
    uint8_t *msg_base = wb + NINPIA_WORK_MSG_OFF;
    uint32_t off_dec = 0x38u; /* 0x18 + 2 * 0x10 */
    uint32_t off_avc = off_dec + sizeof(rvcn_dec_message_decode_t);
    uint32_t total_msg = off_avc + sizeof(rvcn_dec_message_avc_t);
    memset(msg_base, 0, total_msg);

    rvcn_dec_message_header_2_t *hdr = (rvcn_dec_message_header_2_t *)msg_base;
    hdr->header_size = off_dec;
    hdr->total_size = total_msg;
    hdr->num_buffers = 2u;
    hdr->msg_type = RDECODE_MSG_DECODE;
    hdr->stream_handle = s->stream_handle;
    hdr->status_report_feedback_number = s->frame_counter;

    hdr->index[0].message_id = RDECODE_MESSAGE_DECODE;
    hdr->index[0].offset = off_dec;
    hdr->index[0].size = sizeof(rvcn_dec_message_decode_t);
    hdr->index[1].message_id = RDECODE_MESSAGE_AVC;
    hdr->index[1].offset = off_avc;
    hdr->index[1].size = sizeof(rvcn_dec_message_avc_t);

    rvcn_dec_message_decode_t *dec = (rvcn_dec_message_decode_t *)(msg_base + off_dec);
    dec->stream_type = RDECODE_CODEC_H264_PERF;
    dec->decode_flags = 0u; /* Tier-0 static DPB */
    dec->width_in_samples = width;
    NinpiaVcnZcSurf zc_surf;
    memset(&zc_surf, 0, sizeof(zc_surf));
    if (out_surf) {
        (void)ninpia_vcn_zc_begin(c, out_surf, width, height, 1u, /*read_only=*/false, /*allow_sub256=*/true, &zc_surf);
    }
    dec->height_in_samples = height;
    dec->bsd_size = total_bs;
    dec->dpb_size = s->dpb_size;
    dec->dt_size = zc_surf.active ? zc_surf.layout.surf_size : s->dt_size;
    dec->hw_ctxt_size = s->hw_ctx_size;
    dec->sw_ctxt_size = RDECODE_SESSION_CONTEXT_SIZE;

    dec->db_pitch = s->aligned_w;
    dec->db_pitch_uv = ninpia_align(width / 2u, 256u);
    dec->db_aligned_height = s->aligned_h;
    dec->db_tiling_mode = 0u;
    dec->db_swizzle_mode = 0u;
    dec->db_array_mode = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;

    dec->dt_pitch = zc_surf.active ? zc_surf.layout.pitch_px : s->dt_pitch;
    dec->dt_uv_pitch = (zc_surf.active ? zc_surf.layout.pitch_px : s->dt_pitch) / 2u; /* in 2-byte UV pairs */
    dec->dt_tiling_mode = 0u;
    dec->dt_swizzle_mode = 0u; /* LINEAR! */
    dec->dt_array_mode = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_field_mode = 0u;
    dec->dt_out_format = 0u;   /* NV12 */
    dec->dt_luma_top_offset = zc_surf.active ? zc_surf.layout.luma_off : 0u;
    dec->dt_chroma_top_offset = zc_surf.active ? zc_surf.layout.chroma_off : s->dt_chroma_off;
    dec->mif_wrc_en = 1u;

    /* Populate rvcn_dec_message_avc_t directly from AppleGVA's parsed SPS/PPS/PicHdr (verified from AMDRadeonVADriver2) */
    rvcn_dec_message_avc_t *avc = (rvcn_dec_message_avc_t *)(msg_base + off_avc);
    uint32_t prof_idc = *(const uint32_t *)(sps + 0x04);
    avc->profile = (prof_idc == 0x42u) ? 0u : ((prof_idc == 0x64u) ? 2u : 1u);
    avc->level = *(const uint32_t *)(sps + 0x24);

    uint32_t sps_flags = 0x80u; /* EXTENSION_SUPPORT_FLAG (Tier 0) */
    sps_flags |= (*(const uint32_t *)(sps + 0x410) & 1u) << 3;
    sps_flags |= (fmbs_only & 1u) << 2;
    if (*(const uint32_t *)(pic_hdr + 0x14) == 0) {
        sps_flags |= (*(const uint32_t *)(sps + 0x834) & 1u) << 1;
    }
    sps_flags |= (*(const uint32_t *)(sps + 0x838) & 1u);
    avc->sps_info_flags = sps_flags;

    uint32_t pps_flags = 0u;
    pps_flags |= (*(const uint32_t *)(pps + 0x0c) & 1u) << 8;
    pps_flags |= (*(const uint32_t *)(pps + 0x10) & 1u) << 7;
    pps_flags |= (*(const uint32_t *)(pps + 0x98) & 1u) << 6;
    pps_flags |= (*(const uint32_t *)(pps + 0x9c) & 3u) << 4;
    pps_flags |= (*(const uint32_t *)(pps + 0xac) & 1u) << 3;
    pps_flags |= (*(const uint32_t *)(pps + 0xb0) & 1u) << 2;
    pps_flags |= (*(const uint32_t *)(pps + 0xb4) & 1u) << 1;
    pps_flags |= (*(const uint32_t *)(pps + 0xb8) & 1u) << 0;
    avc->pps_info_flags = pps_flags;

    avc->chroma_format = (uint8_t)(*(const uint32_t *)(sps + 0x2c));
    avc->bit_depth_luma_minus8 = (uint8_t)(*(const uint32_t *)(sps + 0x34));
    avc->bit_depth_chroma_minus8 = (uint8_t)(*(const uint32_t *)(sps + 0x38));
    avc->log2_max_frame_num_minus4 = (uint8_t)(*(const uint32_t *)(sps + 0x404));
    avc->pic_order_cnt_type = (uint8_t)(*(const uint32_t *)(sps + 0x408));
    avc->log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)(*(const uint32_t *)(sps + 0x40c));
    uint32_t clamped_refs = max_refs;
    if (s->num_dpb_slots > 1u && clamped_refs >= s->num_dpb_slots) {
        clamped_refs = s->num_dpb_slots - 1u;
    }
    avc->num_ref_frames = (uint8_t)clamped_refs;

    avc->pic_init_qp_minus26 = (int8_t)(*(const int32_t *)(pps + 0xa0));
    avc->pic_init_qs_minus26 = (int8_t)(*(const int32_t *)(pps + 0xa4));
    avc->chroma_qp_index_offset = (int8_t)(*(const int32_t *)(pps + 0xa8));
    avc->second_chroma_qp_index_offset = (int8_t)(*(const int32_t *)(pps + 0x480));
    avc->num_slice_groups_minus1 = (uint8_t)(*(const uint32_t *)(pps + 0x14));
    avc->slice_group_map_type = (uint8_t)(*(const uint32_t *)(pps + 0x18));
    avc->num_ref_idx_l0_active_minus1 = (uint8_t)(*(const uint32_t *)(pps + 0x90));
    avc->num_ref_idx_l1_active_minus1 = (uint8_t)(*(const uint32_t *)(pps + 0x94));
    avc->slice_group_change_rate_minus1 = (uint16_t)(*(const uint32_t *)(pps + 0x80));

    ninpia_avc_fill_scaling_lists(sps, pps, avc->scaling_list_4x4, avc->scaling_list_8x8, wb + NINPIA_WORK_ITS_OFF);

    avc->frame_num = *(const uint32_t *)(pic_hdr + 0x10);
    avc->curr_field_order_cnt_list[0] = *(const int32_t *)(cp + 0x14);
    avc->curr_field_order_cnt_list[1] = *(const int32_t *)(cp + 0x18);
    /* Match AMDRadeonVADriver2 H264_PERF Tier-0: firmware manages DPB autonomously when these stay 0 */
    avc->decoded_pic_idx = 0u;
    avc->curr_pic_ref_frame_num = 0u;

    /* Build Unified Ring decode_buffer packet */
    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    uint32_t flags = RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER
                   | RDECODE_CMDBUF_FLAGS_MSG_BUFFER
                   | RDECODE_CMDBUF_FLAGS_DPB_BUFFER
                   | RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER
                   | RDECODE_CMDBUF_FLAGS_IT_SCALING_BUFFER
                   | RDECODE_CMDBUF_FLAGS_FEEDBACK_BUFFER
                   | RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER
                   | RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER;
    db.valid_buf_flag = flags;
    dec->decode_buffer_flags = flags & ~RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;

    uint64_t va;
    va = s->session_bo.gpu_va;
    db.session_context_buffer_address_hi = (uint32_t)(va >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = s->session_bo.gpu_va + RDECODE_SESSION_CONTEXT_SIZE;
    db.context_buffer_address_hi = (uint32_t)(va >> 32);
    db.context_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = s->work_bo.gpu_va + NINPIA_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(va >> 32);
    db.msg_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = s->dpb_bo.gpu_va;
    db.dpb_buffer_address_hi = (uint32_t)(va >> 32);
    db.dpb_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = s->work_bo.gpu_va + NINPIA_WORK_ITS_OFF;
    db.it_sclr_table_buffer_address_hi = (uint32_t)(va >> 32);
    db.it_sclr_table_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = s->work_bo.gpu_va + NINPIA_WORK_FB_OFF;
    db.feedback_buffer_address_hi = (uint32_t)(va >> 32);
    db.feedback_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = s->work_bo.gpu_va + NINPIA_WORK_BS_OFF;
    db.bitstream_buffer_address_hi = (uint32_t)(va >> 32);
    db.bitstream_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    va = zc_surf.active ? zc_surf.gpu_va : s->target_bo.gpu_va;
    db.target_buffer_address_hi = (uint32_t)(va >> 32);
    db.target_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    ninpia_vcn_emit_unified_ib((uint32_t *)(wb + NINPIA_WORK_IB_OFF), &db);
    __sync_synchronize();

    int rc = ninpia_vcn_submit_and_wait(c, s->work_bo.gpu_va + NINPIA_WORK_IB_OFF, 43u * 4u, NULL);
    __sync_synchronize();
    const bool did_zc = zc_surf.active;
    ninpia_vcn_zc_end(c, &zc_surf);
    if (fb_status_out) *fb_status_out = fb->status;
    if (fb_err_out) *fb_err_out = fb->errorBits;
    if (rc != 0) return rc;

    /* Copy VCN 4.0.2 hardware-decoded linear NV12 output -> AppleGVA output IOSurfaceRef (AVX2 NT fallback) */
    if (out_surf && !did_zc) {
        const uint8_t *src_y  = (const uint8_t *)s->target_bo.cpu_ptr;
        const uint8_t *src_uv = src_y + s->dt_chroma_off;
        ninpia_vcn_copy_nv12_to_surf(src_y, src_uv, s->dt_pitch, width, height, 1u, out_surf);
    }
    return 0;
}

#endif /* NINPIA_VCN_AVC_H */
