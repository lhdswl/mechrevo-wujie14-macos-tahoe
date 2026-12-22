#ifndef PHX_VCN_HEVC_H
#define PHX_VCN_HEVC_H

#include <stdint.h>
#include <string.h>
#include <IOSurface/IOSurface.h>
#include "phx_vcn_client.h"
#include "phx_vcn_avc.h"

#define RDECODE_CODEC_H265   0x00000010u
#define RDECODE_MESSAGE_HEVC 0x0000000Du

typedef struct rvcn_dec_message_hevc_s {
    uint32_t sps_info_flags;                          /* +0x00 */
    uint32_t pps_info_flags;                          /* +0x04 */
    uint8_t  chroma_format;                           /* +0x08 */
    uint8_t  bit_depth_luma_minus8;                   /* +0x09 */
    uint8_t  bit_depth_chroma_minus8;                 /* +0x0a */
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;       /* +0x0b */
    uint8_t  sps_max_dec_pic_buffering_minus1;        /* +0x0c */
    uint8_t  log2_min_luma_coding_block_size_minus3;  /* +0x0d */
    uint8_t  log2_diff_max_min_luma_coding_block_size;/* +0x0e */
    uint8_t  log2_min_transform_block_size_minus2;    /* +0x0f */
    uint8_t  log2_diff_max_min_transform_block_size;  /* +0x10 */
    uint8_t  max_transform_hierarchy_depth_inter;     /* +0x11 */
    uint8_t  max_transform_hierarchy_depth_intra;     /* +0x12 */
    uint8_t  pcm_sample_bit_depth_luma_minus1;        /* +0x13 */
    uint8_t  pcm_sample_bit_depth_chroma_minus1;      /* +0x14 */
    uint8_t  log2_min_pcm_luma_coding_block_size_minus3;     /* +0x15 */
    uint8_t  log2_diff_max_min_pcm_luma_coding_block_size;   /* +0x16 */
    uint8_t  num_extra_slice_header_bits;             /* +0x17 */
    uint8_t  num_short_term_ref_pic_sets;             /* +0x18 */
    uint8_t  num_long_term_ref_pic_sps;               /* +0x19 */
    uint8_t  num_ref_idx_l0_default_active_minus1;    /* +0x1a */
    uint8_t  num_ref_idx_l1_default_active_minus1;    /* +0x1b */
    int8_t   pps_cb_qp_offset;                        /* +0x1c */
    int8_t   pps_cr_qp_offset;                        /* +0x1d */
    int8_t   pps_beta_offset_div2;                    /* +0x1e */
    int8_t   pps_tc_offset_div2;                      /* +0x1f */
    uint8_t  diff_cu_qp_delta_depth;                  /* +0x20 */
    uint8_t  num_tile_columns_minus1;                 /* +0x21 */
    uint8_t  num_tile_rows_minus1;                    /* +0x22 */
    uint8_t  log2_parallel_merge_level_minus2;        /* +0x23 */
    uint16_t column_width_minus1[19];                 /* +0x24 */
    uint16_t row_height_minus1[21];                   /* +0x4a */
    int8_t   init_qp_minus26;                         /* +0x74 */
    uint8_t  num_delta_pocs_ref_rps_idx;              /* +0x75 */
    uint8_t  curr_idx;                                /* +0x76 */
    uint8_t  reserved0;                               /* +0x77 */
    int32_t  curr_poc;                                /* +0x78 */
    uint8_t  ref_pic_list[16];                        /* +0x7c */
    int32_t  poc_list[16];                            /* +0x8c */
    uint8_t  ref_pic_set_st_curr_before[8];           /* +0xcc */
    uint8_t  ref_pic_set_st_curr_after[8];            /* +0xd4 */
    uint8_t  ref_pic_set_lt_curr[8];                  /* +0xdc */
    uint8_t  ucScalingListDCCoefSizeID2[6];           /* +0xe4 */
    uint8_t  ucScalingListDCCoefSizeID3[2];           /* +0xea */
    uint8_t  highestTid;                              /* +0xec */
    uint8_t  isNonRef;                                /* +0xed */
    uint8_t  p010_mode;                               /* +0xee */
    uint8_t  msb_mode;                                /* +0xef */
    uint8_t  luma_10to8;                              /* +0xf0 */
    uint8_t  chroma_10to8;                            /* +0xf1 */
    uint8_t  hevc_reserved[2];                        /* +0xf2 */
    uint8_t  direct_reflist[2][15];                   /* +0xf4 */
    uint32_t st_rps_bits;                             /* +0x114 (padded to 4B? check!) */
    uint8_t  reserved_1[15];
} rvcn_dec_message_hevc_t;

_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, column_width_minus1) == 0x24, "col_w @ 0x24");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, row_height_minus1) == 0x4a, "row_h @ 0x4a");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, init_qp_minus26) == 0x74, "init_qp @ 0x74");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, curr_poc) == 0x78, "curr_poc @ 0x78");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, ref_pic_list) == 0x7c, "ref_pic_list @ 0x7c");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, poc_list) == 0x8c, "poc_list @ 0x8c");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, ref_pic_set_st_curr_before) == 0xcc, "st_before @ 0xcc");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, ucScalingListDCCoefSizeID2) == 0xe4, "dc2 @ 0xe4");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, highestTid) == 0xec, "highestTid @ 0xec");
_Static_assert(__builtin_offsetof(rvcn_dec_message_hevc_t, p010_mode) == 0xee, "p010_mode @ 0xee");

typedef struct PhxHevcDpbSlot {
    uint32_t pic_idx;  /* +0x54 in AMDRadeonVADriver2 */
    int32_t  poc;      /* +0x58 */
    uint32_t in_use;   /* +0x5c (0=free, 1=ST, 2=LT) */
    uint32_t poc_lsb;  /* +0x60 */
} PhxHevcDpbSlot;

typedef struct PhxVcnHevcSession {
    int            initialized;
    uint32_t       stream_handle;
    uint32_t       width;
    uint32_t       height;
    uint32_t       bit_depth; /* 8 or 10 */
    uint32_t       aligned_w;
    uint32_t       aligned_h;
    uint32_t       dt_pitch;       /* bytes per row (for 8-bit) or pixels/elements */
    uint32_t       dt_chroma_off;
    uint32_t       dt_size;
    uint32_t       dpb_size;
    uint32_t       num_dpb_slots;
    uint32_t       hw_ctx_size;
    uint32_t       frame_counter;
    PhxHevcDpbSlot dpb_cache[16];
    PhxVcnBo       session_bo;
    PhxVcnBo       dpb_bo;
    PhxVcnBo       target_bo;
    PhxVcnBo       work_bo;
} PhxVcnHevcSession;

static inline void phx_vcn_hevc_destroy(PhxVcnClient *c, PhxVcnHevcSession *s) {
    if (!s || !s->initialized) return;
    if (c && c->conn && s->work_bo.cpu_ptr) {
        uint8_t *w = (uint8_t *)s->work_bo.cpu_ptr;
        uint32_t *msg = (uint32_t *)(w + PHX_WORK_MSG_OFF);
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
        uint64_t mva = s->work_bo.gpu_va + PHX_WORK_MSG_OFF;
        db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
        db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
        db.session_context_buffer_address_hi = (uint32_t)(s->session_bo.gpu_va >> 32);
        db.session_context_buffer_address_lo = (uint32_t)(s->session_bo.gpu_va & 0xFFFFFFFFu);
        phx_vcn_emit_unified_ib((uint32_t *)(w + PHX_WORK_IB_OFF), &db);
        __sync_synchronize();
        phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_WORK_IB_OFF, 43u * 4u, NULL);
    }
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->target_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
}

static inline int phx_vcn_hevc_init(PhxVcnClient *c, PhxVcnHevcSession *s,
                                    uint32_t w, uint32_t h, uint32_t max_refs, uint32_t bit_depth) {
    if (!c || !c->conn || !(c->info_flags & PHXN_INFO_VCN)) return -1;

    if (max_refs < 4) max_refs = 4;
    if (max_refs > 16) max_refs = 16;
    uint32_t num_dpb_slots = max_refs + 2;
    uint32_t dpb_frame = phx_align(w, 256u) * phx_align(h, 256u);
    dpb_frame = (bit_depth > 8) ? phx_align((dpb_frame * 9u) / 4u, 256u) : phx_align((dpb_frame * 3u) / 2u, 256u);
    /* Keep single Tier-0 DPB BO safely under PhxBringup kGttMaxBo (256 MiB) & conserve 4K GTT */
    uint32_t max_slots_budget = (240u << 20) / (dpb_frame ? dpb_frame : 1u);
    if (w >= 3840u && max_slots_budget > 12u) max_slots_budget = 12u; /* HEVC L5.1/5.2 4K spec max is 6 refs */
    if (max_slots_budget < 6u) max_slots_budget = 6u;
    if (num_dpb_slots > max_slots_budget) num_dpb_slots = max_slots_budget;

    if (s->initialized && s->width == w && s->height == h && s->bit_depth == bit_depth &&
        s->num_dpb_slots >= num_dpb_slots) return 0;
    if (s->initialized) phx_vcn_hevc_destroy(c, s);
    memset(s, 0, sizeof(*s));

    uint32_t bpp = (bit_depth > 8) ? 2u : 1u;

    s->stream_handle = phx_vcn_alloc_stream_handle();
    s->num_dpb_slots = num_dpb_slots;
    s->width = w;
    s->height = h;
    s->bit_depth = bit_depth;
    s->aligned_w = phx_align(w, 256u);
    s->aligned_h = phx_align(h, 64u);
    s->dt_pitch = s->aligned_w * bpp;
    s->dt_chroma_off = s->dt_pitch * s->aligned_h;
    s->dt_size = phx_align(s->dt_chroma_off + (s->dt_chroma_off / 2u), 4096u);

    uint32_t w16 = phx_align(w, 16u);
    uint32_t h16 = phx_align(h, 16u);
    if (bit_depth > 8) {
        uint32_t w_ctb = (w16 + 63u) >> 6;
        uint32_t h_ctb = (h16 + 63u) >> 6;
        uint32_t row_sz = phx_align(w_ctb * 16u * 16u, 256u);
        uint32_t cm_sz = num_dpb_slots * row_sz * h_ctb;
        uint32_t max_mb = (h16 * 8u + 2047u) / 2048u;
        uint32_t db_pxl = 2u * (max_mb * 2u * 2048u + 1024u);
        uint32_t db_ctx = (4096u / 16u) * (32u + 16u * 4u);
        s->hw_ctx_size = phx_align(cm_sz + db_ctx + db_pxl, 4096u);
    } else {
        s->hw_ctx_size = phx_align(((w16 + 255u) / 16u) * ((h16 + 255u) / 16u) * 16u * num_dpb_slots + 52u * 1024u, 4096u);
    }

    s->dpb_size = phx_align(dpb_frame * num_dpb_slots, 4096u);

    if (phx_vcn_bo_alloc(c, RDECODE_SESSION_CONTEXT_SIZE + s->hw_ctx_size, &s->session_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, s->dpb_size, &s->dpb_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, s->dt_size, &s->target_bo) != 0) goto fail;
    if (phx_vcn_bo_alloc(c, PHX_WORK_BO_SIZE, &s->work_bo) != 0) goto fail;

    memset(s->session_bo.cpu_ptr, 0, s->session_bo.size);
    memset(s->target_bo.cpu_ptr, 0, s->target_bo.size);
    memset(s->work_bo.cpu_ptr, 0, 0x10000);

    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    uint32_t *msg = (uint32_t *)(wb + PHX_WORK_MSG_OFF);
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
    msg[10] = RDECODE_CODEC_H265;
    msg[11] = 0u;
    msg[12] = w16;
    msg[13] = h16;

    rvcn_decode_buffer_t db;
    memset(&db, 0, sizeof(db));
    db.valid_buf_flag = RDECODE_CMDBUF_FLAGS_MSG_BUFFER | RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER;
    uint64_t mva = s->work_bo.gpu_va + PHX_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(mva >> 32);
    db.msg_buffer_address_lo = (uint32_t)(mva & 0xFFFFFFFFu);
    db.session_context_buffer_address_hi = (uint32_t)(s->session_bo.gpu_va >> 32);
    db.session_context_buffer_address_lo = (uint32_t)(s->session_bo.gpu_va & 0xFFFFFFFFu);
    phx_vcn_emit_unified_ib((uint32_t *)(wb + PHX_WORK_IB_OFF), &db);
    __sync_synchronize();

    int rc = phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_WORK_IB_OFF, 43u * 4u, NULL);
    if (rc != 0) goto fail;
    s->initialized = 1;
    return 0;

fail:
    phx_vcn_bo_free(c, &s->work_bo);
    phx_vcn_bo_free(c, &s->target_bo);
    phx_vcn_bo_free(c, &s->dpb_bo);
    phx_vcn_bo_free(c, &s->session_bo);
    memset(s, 0, sizeof(*s));
    return -2;
}

static inline void phx_hevc_fill_scaling_lists(
    const uint8_t *sps, const uint8_t *pps,
    rvcn_dec_message_hevc_t *hevc, uint8_t *its_buf)
{
    static const uint8_t scan4[16] = {
        0, 4, 1, 8, 5, 2, 12, 9, 6, 3, 13, 10, 7, 14, 11, 15
    };
    static const uint8_t scan8[64] = {
        0, 8, 1, 16, 9, 2, 24, 17, 10, 3, 32, 25, 18, 11, 4, 40,
        33, 26, 19, 12, 5, 48, 41, 34, 27, 20, 13, 6, 56, 49, 42, 35,
        28, 21, 14, 7, 57, 50, 43, 36, 29, 22, 15, 58, 51, 44, 37, 30,
        23, 59, 52, 45, 38, 31, 60, 53, 46, 39, 61, 54, 47, 62, 55, 63
    };
    if (!sps[0x1154] && !pps[0x00fc]) {
        memset(its_buf, 16, 0x3e8);
        memset(hevc->ucScalingListDCCoefSizeID2, 16, 6);
        memset(hevc->ucScalingListDCCoefSizeID3, 16, 2);
        return;
    }
    const uint8_t *base = pps[0x00fc] ? (pps + 0x100) : (sps + 0x1158);
    /* 4x4 [6][16] @ base + 0xac -> its + 0x000 */
    for (int i = 0; i < 6; i++) {
        const uint32_t *src = (const uint32_t *)(base + 0xac + i * 0x100);
        for (int k = 0; k < 16; k++) its_buf[i * 16 + k] = (uint8_t)src[scan4[k]];
    }
    /* 8x8 [6][64] @ base + 0x6ac -> its + 0x060 */
    for (int i = 0; i < 6; i++) {
        const uint32_t *src = (const uint32_t *)(base + 0x6ac + i * 0x100);
        for (int k = 0; k < 64; k++) its_buf[0x60 + i * 64 + k] = (uint8_t)src[scan8[k]];
    }
    /* 16x16 [6][64] @ base + 0xcac -> its + 0x1e0 */
    for (int i = 0; i < 6; i++) {
        const uint32_t *src = (const uint32_t *)(base + 0xcac + i * 0x100);
        for (int k = 0; k < 64; k++) its_buf[0x1e0 + i * 64 + k] = (uint8_t)src[scan8[k]];
    }
    /* 32x32 [2][64] @ base + 0x12ac -> its + 0x360 */
    for (int i = 0; i < 2; i++) {
        const uint32_t *src = (const uint32_t *)(base + 0x12ac + i * 0x100);
        for (int k = 0; k < 64; k++) its_buf[0x360 + i * 64 + k] = (uint8_t)src[scan8[k]];
    }
    /* DC coefs */
    for (int i = 0; i < 6; i++) {
        uint8_t dc = (uint8_t)(*(const uint32_t *)(base + 0x18ac + i * 4));
        its_buf[0x3e0 + i] = dc;
        hevc->ucScalingListDCCoefSizeID2[i] = dc;
    }
    uint8_t dc3_0 = (uint8_t)(*(const uint32_t *)(base + 0x18c4));
    uint8_t dc3_1 = (uint8_t)(*(const uint32_t *)(base + 0x18c8));
    its_buf[0x3e6] = dc3_0;
    its_buf[0x3e7] = dc3_1;
    hevc->ucScalingListDCCoefSizeID3[0] = dc3_0;
    hevc->ucScalingListDCCoefSizeID3[1] = dc3_1;
}

static inline uint32_t phx_hevc_parse_nal_type(const uint8_t *bs, uint32_t len) {
    uint32_t i = 0;
    while (i + 3 < len) {
        if (bs[i] == 0 && bs[i + 1] == 0) {
            if (bs[i + 2] == 1 && i + 3 < len) return (bs[i + 3] >> 1) & 0x3fu;
            if (bs[i + 2] == 0 && i + 4 < len && bs[i + 3] == 1) return (bs[i + 4] >> 1) & 0x3fu;
        }
        i++;
    }
    return len > 0 ? ((bs[0] >> 1) & 0x3fu) : 0u;
}

static inline int phx_vcn_hevc_decode_frame(
    PhxVcnClient *c, PhxVcnHevcSession *s,
    const void *cmd_params, const uint8_t *bs_pool_buf, uint32_t bs_buf_size,
    IOSurfaceRef out_surf,
    uint32_t *fb_status_out, uint32_t *fb_err_out, uint32_t *bs_bytes_out)
{
    if (!c || !s || !cmd_params || !bs_pool_buf || bs_buf_size == 0) return -1;
    const uint8_t *cp = (const uint8_t *)cmd_params;
    const uint8_t *sps = *(const uint8_t *const *)(cp + 0x18);
    const uint8_t *pps = *(const uint8_t *const *)(cp + 0x20);
    uint32_t num_slices = *(const uint32_t *)(cp + 0x28);
    const uint8_t *slices = *(const uint8_t *const *)(cp + 0x30);
    if (!sps || !pps || !slices || num_slices == 0 || num_slices > 4096u) return -2;

    uint32_t width = *(const uint32_t *)(sps + 0xe10);
    uint32_t height = *(const uint32_t *)(sps + 0xe14);
    if (width < 16u || height < 16u || width > 8192u || height > 4320u) return -2;
    uint32_t max_sub_layers = *(const uint32_t *)(sps + 0x04);
    if (max_sub_layers > 7) max_sub_layers = 0;
    uint32_t max_refs = *(const uint32_t *)(sps + 0xe3c + max_sub_layers * 4u) + 1u;
    uint32_t bd_luma = *(const uint32_t *)(sps + 0xe2c);
    uint32_t bd_chroma = *(const uint32_t *)(sps + 0xe30);
    uint32_t bit_depth = (bd_luma > 0 || bd_chroma > 0) ? 10u : 8u;

    uint64_t bs_off = *(const uint64_t *)(slices + 0x10);
    uint64_t total_bs64 = 0;
    for (uint32_t i = 0; i < num_slices; i++) {
        total_bs64 += *(const uint32_t *)(slices + (size_t)i * 0x328u + 0x18u);
    }
    if (total_bs64 == 0 || total_bs64 > (PHX_WORK_BO_SIZE - PHX_WORK_BS_OFF - 256u) ||
        bs_off > (uint64_t)bs_buf_size || total_bs64 > (uint64_t)bs_buf_size - bs_off) {
        if (bs_bytes_out) *bs_bytes_out = (total_bs64 <= UINT32_MAX) ? (uint32_t)total_bs64 : UINT32_MAX;
        return -3;
    }
    uint32_t total_bs = (uint32_t)total_bs64;
    if (bs_bytes_out) *bs_bytes_out = total_bs;

    uint32_t surf_bpp = (out_surf && IOSurfaceGetBytesPerElementOfPlane(out_surf, 0) >= 2) ? 2u : 1u;
    uint32_t target_bd = (bit_depth > 8 && surf_bpp == 2u) ? 10u : 8u;
    uint32_t out_bpp = (target_bd > 8u) ? 2u : 1u;
    /* Note: session DPB uses stream bit_depth; target_bo uses out_bpp <= stream bpp (supports P010 and 10->8 downconv) */
    if (phx_vcn_hevc_init(c, s, width, height, max_refs, bit_depth) != 0) return -4;

    uint8_t *wb = (uint8_t *)s->work_bo.cpu_ptr;
    const uint8_t *bs_src = bs_pool_buf + bs_off;
    memcpy(wb + PHX_WORK_BS_OFF, bs_src, total_bs);
    memset(wb + PHX_WORK_BS_OFF + total_bs, 0, 128);

    /* Feedback header */
    rvcn_dec_feedback_header_t *fb = (rvcn_dec_feedback_header_t *)(wb + PHX_WORK_FB_OFF);
    memset(fb, 0, 256);
    fb->header_size = 28u + 12u;
    fb->total_size = fb->header_size;
    fb->status_report_feedback_number = ++s->frame_counter;

    /* Build DECODE + HEVC message */
    uint8_t *msg_base = wb + PHX_WORK_MSG_OFF;
    uint32_t off_dec = 0x38u;
    uint32_t off_hevc = off_dec + sizeof(rvcn_dec_message_decode_t);
    uint32_t hevc_msg_sz = sizeof(rvcn_dec_message_hevc_t);
    uint32_t total_msg = off_hevc + hevc_msg_sz;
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
    hdr->index[1].message_id = RDECODE_MESSAGE_HEVC;
    hdr->index[1].offset = off_hevc;
    hdr->index[1].size = hevc_msg_sz;

    rvcn_dec_message_decode_t *dec = (rvcn_dec_message_decode_t *)(msg_base + off_dec);
    dec->stream_type = RDECODE_CODEC_H265;
    dec->decode_flags = 0u;
    dec->width_in_samples = width;
    dec->height_in_samples = height;
    dec->bsd_size = total_bs;
    dec->dpb_size = s->dpb_size;
    dec->dt_size = s->dt_size;
    dec->hw_ctxt_size = s->hw_ctx_size;
    dec->sw_ctxt_size = RDECODE_SESSION_CONTEXT_SIZE;

    dec->db_pitch = s->aligned_w;
    dec->db_pitch_uv = phx_align(width / 2u, 256u);
    dec->db_aligned_height = s->aligned_h;
    dec->db_tiling_mode = 0u;
    dec->db_swizzle_mode = 0u;
    dec->db_array_mode = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;

    uint32_t out_pitch_bytes = s->aligned_w * out_bpp;
    uint32_t out_chroma_off = out_pitch_bytes * s->aligned_h;
    dec->dt_pitch = s->aligned_w;        /* in pixels (1B for NV12, 2B for P010) */
    dec->dt_uv_pitch = s->aligned_w / 2u; /* in UV pairs */
    dec->dt_tiling_mode = 0u;
    dec->dt_swizzle_mode = 0u;           /* LINEAR */
    dec->dt_array_mode = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_field_mode = 0u;
    dec->dt_out_format = 0u;             /* NV12 / P010 */
    dec->dt_luma_top_offset = 0u;
    dec->dt_chroma_top_offset = out_chroma_off;
    dec->mif_wrc_en = 1u;

    /* Populate rvcn_dec_message_hevc_t directly from AppleGVA's parsed SPS/PPS/Slice (verified vs AMDRadeonVADriver2) */
    rvcn_dec_message_hevc_t *hevc = (rvcn_dec_message_hevc_t *)(msg_base + off_hevc);

    uint32_t sps_flags = 0;
    sps_flags |= ((uint32_t)sps[0x1154] & 1u) << 0; /* scaling_list_enabled */
    sps_flags |= ((uint32_t)sps[0x2a34] & 1u) << 1; /* amp_enabled */
    sps_flags |= ((uint32_t)sps[0x2a35] & 1u) << 2; /* sample_adaptive_offset_enabled */
    sps_flags |= ((uint32_t)sps[0x2a36] & 1u) << 3; /* pcm_enabled */
    sps_flags |= ((uint32_t)sps[0x2a48] & 1u) << 4; /* pcm_loop_filter_disabled */
    sps_flags |= ((uint32_t)sps[0x8dd8] & 1u) << 5; /* long_term_ref_pics_present */
    sps_flags |= ((uint32_t)sps[0x8e80] & 1u) << 6; /* sps_temporal_mvp_enabled */
    sps_flags |= ((uint32_t)sps[0x8e81] & 1u) << 7; /* strong_intra_smoothing_enabled */
    sps_flags |= ((uint32_t)sps[0x0e0c] & 1u) << 8; /* separate_colour_plane */
    hevc->sps_info_flags = sps_flags;

    uint32_t pps_flags = 0;
    pps_flags |= ((uint32_t)pps[0x0008] & 1u) << 0;
    pps_flags |= ((uint32_t)pps[0x0009] & 1u) << 1;
    pps_flags |= ((uint32_t)pps[0x0010] & 1u) << 2;
    pps_flags |= ((uint32_t)pps[0x0011] & 1u) << 3;
    pps_flags |= ((uint32_t)pps[0x0020] & 1u) << 4;
    pps_flags |= ((uint32_t)pps[0x0021] & 1u) << 5;
    pps_flags |= ((uint32_t)pps[0x0022] & 1u) << 6;
    pps_flags |= ((uint32_t)pps[0x0030] & 1u) << 7;
    pps_flags |= ((uint32_t)pps[0x0031] & 1u) << 8;
    pps_flags |= ((uint32_t)pps[0x0032] & 1u) << 9;
    pps_flags |= ((uint32_t)pps[0x0033] & 1u) << 10;
    pps_flags |= ((uint32_t)pps[0x0034] & 1u) << 11;
    pps_flags |= ((uint32_t)pps[0x0035] & 1u) << 12;
    pps_flags |= ((uint32_t)pps[0x0040] & 1u) << 13;
    pps_flags |= ((uint32_t)pps[0x00ec] & 1u) << 14;
    pps_flags |= ((uint32_t)pps[0x00ed] & 1u) << 15;
    pps_flags |= ((uint32_t)pps[0x00ef] & 1u) << 16;
    pps_flags |= ((uint32_t)pps[0x00f0] & 1u) << 17;
    pps_flags |= ((uint32_t)pps[0x19dc] & 1u) << 18;
    pps_flags |= ((uint32_t)pps[0x19e4] & 1u) << 19;
    hevc->pps_info_flags = pps_flags;

    hevc->chroma_format = sps[0x0e08];
    hevc->bit_depth_luma_minus8 = (uint8_t)bd_luma;
    hevc->bit_depth_chroma_minus8 = (uint8_t)bd_chroma;
    hevc->log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)(*(const uint32_t *)(sps + 0x0e34));
    hevc->sps_max_dec_pic_buffering_minus1 = (uint8_t)(*(const uint32_t *)(sps + 0x0e3c + max_sub_layers * 4u));
    hevc->log2_min_luma_coding_block_size_minus3 = (uint8_t)(*(const uint32_t *)(sps + 0x113c));
    hevc->log2_diff_max_min_luma_coding_block_size = (uint8_t)(*(const uint32_t *)(sps + 0x1140));
    hevc->log2_min_transform_block_size_minus2 = (uint8_t)(*(const uint32_t *)(sps + 0x1144));
    hevc->log2_diff_max_min_transform_block_size = (uint8_t)(*(const uint32_t *)(sps + 0x1148));
    hevc->max_transform_hierarchy_depth_inter = (uint8_t)(*(const uint32_t *)(sps + 0x114c));
    hevc->max_transform_hierarchy_depth_intra = (uint8_t)(*(const uint32_t *)(sps + 0x1150));
    hevc->pcm_sample_bit_depth_luma_minus1 = (uint8_t)(*(const uint32_t *)(sps + 0x2a38));
    hevc->pcm_sample_bit_depth_chroma_minus1 = (uint8_t)(*(const uint32_t *)(sps + 0x2a3c));
    hevc->log2_min_pcm_luma_coding_block_size_minus3 = (uint8_t)(*(const uint32_t *)(sps + 0x2a40));
    hevc->log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)(*(const uint32_t *)(sps + 0x2a44));
    hevc->num_extra_slice_header_bits = (uint8_t)(*(const uint32_t *)(pps + 0x000c));
    uint32_t num_st_rps = *(const uint32_t *)(sps + 0x2a4c);
    hevc->num_short_term_ref_pic_sets = (uint8_t)num_st_rps;
    hevc->num_long_term_ref_pic_sps = sps[0x8ddc];
    hevc->num_ref_idx_l0_default_active_minus1 = (uint8_t)(*(const uint32_t *)(pps + 0x0014));
    hevc->num_ref_idx_l1_default_active_minus1 = (uint8_t)(*(const uint32_t *)(pps + 0x0018));
    hevc->pps_cb_qp_offset = (int8_t)(*(const int32_t *)(pps + 0x0028));
    hevc->pps_cr_qp_offset = (int8_t)(*(const int32_t *)(pps + 0x002c));
    hevc->pps_beta_offset_div2 = (int8_t)(*(const int32_t *)(pps + 0x00f4));
    hevc->pps_tc_offset_div2 = (int8_t)(*(const int32_t *)(pps + 0x00f8));
    hevc->diff_cu_qp_delta_depth = (uint8_t)(*(const uint32_t *)(pps + 0x0024));
    uint32_t n_tile_cols = *(const uint32_t *)(pps + 0x0038);
    uint32_t n_tile_rows = *(const uint32_t *)(pps + 0x003c);
    hevc->num_tile_columns_minus1 = (uint8_t)n_tile_cols;
    hevc->num_tile_rows_minus1 = (uint8_t)n_tile_rows;
    hevc->log2_parallel_merge_level_minus2 = pps[0x19e0];
    if (pps[0x0034]) { /* tiles_enabled_flag */
        for (uint32_t i = 0; i < n_tile_cols && i < 19; i++)
            hevc->column_width_minus1[i] = (uint16_t)(*(const uint32_t *)(pps + 0x0044 + i * 4u));
        for (uint32_t i = 0; i < n_tile_rows && i < 21; i++)
            hevc->row_height_minus1[i] = (uint16_t)(*(const uint32_t *)(pps + 0x0094 + i * 4u));
    }
    hevc->init_qp_minus26 = (int8_t)(*(const int32_t *)(pps + 0x001c));

    const uint8_t *sh = *(const uint8_t *const *)(slices + 0x20);
    if (sh && sh[0x24] == 0) {
        int32_t idx = (int32_t)num_st_rps - 1 - *(const int32_t *)(sh + 0x30);
        if (idx >= 0 && idx < 64) hevc->num_delta_pocs_ref_rps_idx = sps[0x2b34 + (size_t)idx * 0x188u];
    }

    uint32_t curr_idx = *(const uint32_t *)(cp + 0x00);
    int32_t  curr_poc = *(const int32_t *)(cp + 0x04);
    uint32_t curr_is_ref = *(const uint32_t *)(cp + 0x08);
    hevc->curr_idx = (uint8_t)curr_idx;
    hevc->curr_poc = curr_poc;

    /* Decode RPS & match against 16-entry DPB cache (exact port of AvdHevcDecDataProcessor::decodeRPS) */
    memset(hevc->ref_pic_list, 0xff, sizeof(hevc->ref_pic_list));
    memset(hevc->ref_pic_set_st_curr_before, 0xff, sizeof(hevc->ref_pic_set_st_curr_before));
    memset(hevc->ref_pic_set_st_curr_after, 0xff, sizeof(hevc->ref_pic_set_st_curr_after));
    memset(hevc->ref_pic_set_lt_curr, 0xff, sizeof(hevc->ref_pic_set_lt_curr));

    uint32_t nal_type = phx_hevc_parse_nal_type(bs_src, total_bs);
    if ((nal_type & ~7u) == 16u) {
        for (int i = 0; i < 16; i++) s->dpb_cache[i].in_use = 0;
    }
    if (!((nal_type == 19u || nal_type == 20u)) && sh) {
        int32_t st_before[16], st_after[16], st_foll[16], lt_curr[16], lt_foll[16];
        int lt_curr_msb[16], lt_foll_msb[16];
        int n_bef = 0, n_aft = 0, n_foll = 0, n_ltc = 0, n_ltf = 0;

        uint32_t num_neg = *(const uint32_t *)(sh + 0x108);
        for (uint32_t i = 0; i < num_neg && i < 16; i++) {
            int32_t poc = curr_poc + *(const int32_t *)(sh + 0x134 + i * 4u);
            if (sh[0x114 + i]) { if (n_bef < 16) st_before[n_bef++] = poc; }
            else               { if (n_foll < 16) st_foll[n_foll++] = poc; }
        }
        uint32_t num_pos = *(const uint32_t *)(sh + 0x10c);
        for (uint32_t i = 0; i < num_pos && i < 16; i++) {
            int32_t poc = curr_poc + *(const int32_t *)(sh + 0x174 + i * 4u);
            if (sh[0x124 + i]) { if (n_aft < 16) st_after[n_aft++] = poc; }
            else               { if (n_foll < 16) st_foll[n_foll++] = poc; }
        }
        uint32_t num_lt = *(const uint32_t *)(sh + 0x1b4) + *(const uint32_t *)(sh + 0x1b8);
        uint32_t poc_bits = *(const uint32_t *)(sps + 0x0e34) + 4u;
        for (uint32_t i = 0; i < num_lt && i < 16; i++) {
            int32_t poc = *(const int32_t *)(sh + 0x7bc + i * 4u);
            int msb = sh[0x24c + i] != 0;
            if (msb) {
                uint32_t delta_msb = (*(const uint32_t *)(sh + 0x80c + i * 4u)) << poc_bits;
                poc = curr_poc + poc - (int32_t)(delta_msb + *(const uint32_t *)(sh + 0x20));
            }
            if (sh[0x7fc + i]) { if (n_ltc < 16) { lt_curr[n_ltc] = poc; lt_curr_msb[n_ltc] = msb; n_ltc++; } }
            else               { if (n_ltf < 16) { lt_foll[n_ltf] = poc; lt_foll_msb[n_ltf] = msb; n_ltf++; } }
        }

        for (int i = 0; i < 16; i++) s->dpb_cache[i].in_use = 0;
        int out_n = 0;
        for (int i = 0; i < n_bef && out_n < 16; i++) {
            for (int j = 0; j < 16; j++) {
                if (s->dpb_cache[j].poc == st_before[i]) {
                    if (i < 8) hevc->ref_pic_set_st_curr_before[i] = (uint8_t)out_n;
                    s->dpb_cache[j].in_use = 1;
                    hevc->poc_list[out_n] = s->dpb_cache[j].poc;
                    hevc->ref_pic_list[out_n] = (uint8_t)s->dpb_cache[j].pic_idx;
                    out_n++;
                    break;
                }
            }
        }
        for (int i = 0; i < n_aft && out_n < 16; i++) {
            for (int j = 0; j < 16; j++) {
                if (s->dpb_cache[j].poc == st_after[i]) {
                    if (i < 8) hevc->ref_pic_set_st_curr_after[i] = (uint8_t)out_n;
                    s->dpb_cache[j].in_use = 1;
                    hevc->poc_list[out_n] = s->dpb_cache[j].poc;
                    hevc->ref_pic_list[out_n] = (uint8_t)s->dpb_cache[j].pic_idx;
                    out_n++;
                    break;
                }
            }
        }
        for (int i = 0; i < n_foll && out_n < 16; i++) {
            for (int j = 0; j < 16; j++) {
                if (s->dpb_cache[j].poc == st_foll[i]) {
                    s->dpb_cache[j].in_use = 1;
                    hevc->poc_list[out_n] = s->dpb_cache[j].poc;
                    hevc->ref_pic_list[out_n] = (uint8_t)s->dpb_cache[j].pic_idx;
                    out_n++;
                    break;
                }
            }
        }
        for (int i = 0; i < n_ltc && out_n < 16; i++) {
            for (int j = 0; j < 16; j++) {
                int match = lt_curr_msb[i] ? (s->dpb_cache[j].poc == lt_curr[i]) : ((int32_t)s->dpb_cache[j].poc_lsb == lt_curr[i]);
                if (match) {
                    if (i < 8) hevc->ref_pic_set_lt_curr[i] = (uint8_t)out_n;
                    s->dpb_cache[j].in_use = 2;
                    hevc->poc_list[out_n] = s->dpb_cache[j].poc;
                    hevc->ref_pic_list[out_n] = (uint8_t)s->dpb_cache[j].pic_idx;
                    out_n++;
                    break;
                }
            }
        }
        for (int i = 0; i < n_ltf && out_n < 16; i++) {
            for (int j = 0; j < 16; j++) {
                int match = lt_foll_msb[i] ? (s->dpb_cache[j].poc == lt_foll[i]) : ((int32_t)s->dpb_cache[j].poc_lsb == lt_foll[i]);
                if (match) {
                    s->dpb_cache[j].in_use = 2;
                    hevc->poc_list[out_n] = s->dpb_cache[j].poc;
                    hevc->ref_pic_list[out_n] = (uint8_t)s->dpb_cache[j].pic_idx;
                    out_n++;
                    break;
                }
            }
        }
    }

    /* Update DPB cache with current picture */
    int free_slot = 15;
    for (int i = 0; i < 16; i++) {
        if (s->dpb_cache[i].in_use == 0) { free_slot = i; break; }
    }
    s->dpb_cache[free_slot].pic_idx = curr_idx;
    s->dpb_cache[free_slot].poc = curr_poc;
    s->dpb_cache[free_slot].in_use = curr_is_ref ? 1u : 1u;
    s->dpb_cache[free_slot].poc_lsb = sh ? *(const uint32_t *)(sh + 0x20) : 0u;

    /* Scaling lists & DC coefs (full SPS/PPS support, matching AMDRadeonVADriver2) */
    phx_hevc_fill_scaling_lists(sps, pps, hevc, wb + PHX_WORK_ITS_OFF);
    hevc->highestTid = (uint8_t)max_sub_layers;
    hevc->isNonRef = 0;
    if (bit_depth > 8) {
        if (target_bd > 8) {
            hevc->p010_mode = 1;
            hevc->msb_mode = 1;
        } else {
            hevc->luma_10to8 = 1;
            hevc->chroma_10to8 = 1;
        }
    }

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
    va = s->work_bo.gpu_va + PHX_WORK_MSG_OFF;
    db.msg_buffer_address_hi = (uint32_t)(va >> 32);
    db.msg_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->dpb_bo.gpu_va;
    db.dpb_buffer_address_hi = (uint32_t)(va >> 32);
    db.dpb_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + PHX_WORK_ITS_OFF;
    db.it_sclr_table_buffer_address_hi = (uint32_t)(va >> 32);
    db.it_sclr_table_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + PHX_WORK_FB_OFF;
    db.feedback_buffer_address_hi = (uint32_t)(va >> 32);
    db.feedback_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->work_bo.gpu_va + PHX_WORK_BS_OFF;
    db.bitstream_buffer_address_hi = (uint32_t)(va >> 32);
    db.bitstream_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);
    va = s->target_bo.gpu_va;
    db.target_buffer_address_hi = (uint32_t)(va >> 32);
    db.target_buffer_address_lo = (uint32_t)(va & 0xFFFFFFFFu);

    phx_vcn_emit_unified_ib((uint32_t *)(wb + PHX_WORK_IB_OFF), &db);
    __sync_synchronize();

    int rc = phx_vcn_submit_and_wait(c, s->work_bo.gpu_va + PHX_WORK_IB_OFF, 43u * 4u, NULL);
    __sync_synchronize();
    if (fb_status_out) *fb_status_out = fb->status;
    if (fb_err_out) *fb_err_out = fb->errorBits;
    if (rc != 0) return rc;

    /* Copy VCN 4.0.2 hardware-decoded linear NV12/P010 -> AppleGVA output IOSurfaceRef */
    if (out_surf && IOSurfaceGetPlaneCount(out_surf) >= 2 && IOSurfaceLock(out_surf, 0, NULL) == kIOReturnSuccess) {
        const uint8_t *src_y  = (const uint8_t *)s->target_bo.cpu_ptr;
        const uint8_t *src_uv = src_y + out_chroma_off;
        uint8_t *dst_y = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(out_surf, 0);
        size_t dst_y_stride = IOSurfaceGetBytesPerRowOfPlane(out_surf, 0);
        size_t dst_w = IOSurfaceGetWidthOfPlane(out_surf, 0);
        size_t dst_h = IOSurfaceGetHeightOfPlane(out_surf, 0);
        size_t copy_bytes = (dst_w < width ? dst_w : width) * out_bpp;
        size_t copy_h = dst_h < height ? dst_h : height;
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

#endif /* PHX_VCN_HEVC_H */
