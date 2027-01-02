/*
 * gfx11_gfx.c — Bounds-checked AMD GFX11.0.3 (RDNA3 / Phoenix) graphics PM4
 *               command builder, Image 2D SRD builder, and Sampler SRD builder.
 *
 * All register offsets, shifts, masks, and packet layouts verified against
 * local Mesa 26.2 (85fda3b3). See gfx11_gfx_regs.h for exact file citations.
 */

#include "ninpia_metal/gfx11_gfx.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <string.h>

#define GFX11_MAX_DIM 16384u

/* --------------------------------------------------------------------------
 * Internal helpers
 * -------------------------------------------------------------------------- */
static int gfx_fail(pm4_cmdbuf_t *cb, int err)
{
    if (cb != NULL && cb->err == 0) {
        cb->err = err;
    }
    return -err;
}

static int gfx_check_cb(const pm4_cmdbuf_t *cb)
{
    if (cb == NULL || cb->buf == NULL) {
        return -EINVAL;
    }
    if (cb->err != 0) {
        return -cb->err;
    }
    if (cb->len_dw > cb->cap_dw) {
        return -EINVAL;
    }
    return 0;
}

static int gfx_reserve(pm4_cmdbuf_t *cb, uint32_t need_dw)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if ((cb->cap_dw - cb->len_dw) < need_dw) {
        return gfx_fail(cb, ENOBUFS);
    }
    return 0;
}

static inline void gfx_put(pm4_cmdbuf_t *cb, uint32_t dw)
{
    cb->buf[cb->len_dw++] = dw;
}

static uint32_t gfx_fui(float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static bool gfx_format_info(gfx11_color_format_t fmt, uint32_t *bpe_out,
                            uint32_t *cb_fmt_out, uint32_t *cb_num_out,
                            uint32_t *cb_swap_out, uint32_t *img_fmt_out,
                            uint32_t *sel_x_out, uint32_t *sel_y_out,
                            uint32_t *sel_z_out, uint32_t *sel_w_out,
                            uint32_t *bc_swz_out, bool *is_float_out)
{
    switch (fmt) {
    case GFX11_FMT_BGRA8_UNORM:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_8_8_8_8;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_ALT;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_8_8_8_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_Z;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_X;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_ZYXW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RGBA8_UNORM:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_8_8_8_8;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_8_8_8_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RGBA16_FLOAT:
        *bpe_out      = 8u;
        *cb_fmt_out   = GFX11_CB_FMT_16_16_16_16;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_16_16_16_16_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_BGRA8_SRGB:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_8_8_8_8;
        *cb_num_out   = GFX11_CB_NUM_SRGB;
        *cb_swap_out  = GFX11_CB_SWAP_ALT;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_8_8_8_SRGB;
        *sel_x_out    = GFX11_SQ_SEL_Z;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_X;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_ZYXW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RGBA8_SRGB:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_8_8_8_8;
        *cb_num_out   = GFX11_CB_NUM_SRGB;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_8_8_8_SRGB;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_R8_UNORM:
        *bpe_out      = 1u;
        *cb_fmt_out   = GFX11_CB_FMT_8;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RG8_UNORM:
        *bpe_out      = 2u;
        *cb_fmt_out   = GFX11_CB_FMT_8_8;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_8_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_R16_UNORM:
        *bpe_out      = 2u;
        *cb_fmt_out   = GFX11_CB_FMT_16;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_16_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RG16_UNORM:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_16_16;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_16_16_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_R16_FLOAT:
        *bpe_out      = 2u;
        *cb_fmt_out   = GFX11_CB_FMT_16;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_16_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_RG16_FLOAT:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_16_16;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_16_16_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_R32_FLOAT:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_32;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_32_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_R32_UINT:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_32;
        *cb_num_out   = GFX11_CB_NUM_UINT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_32_UINT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RG32_FLOAT:
        *bpe_out      = 8u;
        *cb_fmt_out   = GFX11_CB_FMT_32_32;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_32_32_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_RGBA16_UNORM:
        *bpe_out      = 8u;
        *cb_fmt_out   = GFX11_CB_FMT_16_16_16_16;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_16_16_16_16_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RGBA32_FLOAT:
        *bpe_out      = 16u;
        *cb_fmt_out   = GFX11_CB_FMT_32_32_32_32;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_32_32_32_32_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_RGB10A2_UNORM:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_2_10_10_10;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_2_10_10_10_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_BGR10A2_UNORM:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_2_10_10_10;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_ALT;
        *img_fmt_out  = GFX11_IMG_FORMAT_2_10_10_10_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_Z;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_X;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_ZYXW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_A8_UNORM:
        /* Native GFX11 A8_UNORM: CB uses COLOR_8 + SWAP_ALT_REV (___X) so .a renders/blends
         * natively; Image SRD maps memory byte X into .a with .rgb = 0. */
        *bpe_out      = 1u;
        *cb_fmt_out   = GFX11_CB_FMT_8;
        *cb_num_out   = GFX11_CB_NUM_UNORM;
        *cb_swap_out  = GFX11_CB_SWAP_ALT_REV;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_UNORM;
        *sel_x_out    = GFX11_SQ_SEL_0;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_X;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RG11B10_FLOAT:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_10_11_11;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_10_11_11_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_RGB9E5_FLOAT:
        /* Sampleable-only shared-exponent HDR format. */
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_INVALID;
        *cb_num_out   = GFX11_CB_NUM_FLOAT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_5_9_9_9_FLOAT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = true;
        return true;

    case GFX11_FMT_RGB10A2_UINT:
        *bpe_out      = 4u;
        *cb_fmt_out   = GFX11_CB_FMT_2_10_10_10;
        *cb_num_out   = GFX11_CB_NUM_UINT;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_2_10_10_10_UINT;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_Z;
        *sel_w_out    = GFX11_SQ_SEL_W;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_R8_SRGB:
        *bpe_out      = 1u;
        *cb_fmt_out   = GFX11_CB_FMT_8;
        *cb_num_out   = GFX11_CB_NUM_SRGB;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_SRGB;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_0;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

    case GFX11_FMT_RG8_SRGB:
        *bpe_out      = 2u;
        *cb_fmt_out   = GFX11_CB_FMT_8_8;
        *cb_num_out   = GFX11_CB_NUM_SRGB;
        *cb_swap_out  = GFX11_CB_SWAP_STD;
        *img_fmt_out  = GFX11_IMG_FORMAT_8_8_SRGB;
        *sel_x_out    = GFX11_SQ_SEL_X;
        *sel_y_out    = GFX11_SQ_SEL_Y;
        *sel_z_out    = GFX11_SQ_SEL_0;
        *sel_w_out    = GFX11_SQ_SEL_1;
        *bc_swz_out   = GFX11_BC_SWIZZLE_XYZW;
        *is_float_out = false;
        return true;

#define GFX_FMT_R(name, bpe, cbf, cbn, imgf) \
    case name: \
        *bpe_out = (bpe); *cb_fmt_out = (cbf); *cb_num_out = (cbn); \
        *cb_swap_out = GFX11_CB_SWAP_STD; *img_fmt_out = (imgf); \
        *sel_x_out = GFX11_SQ_SEL_X; *sel_y_out = GFX11_SQ_SEL_0; \
        *sel_z_out = GFX11_SQ_SEL_0; *sel_w_out = GFX11_SQ_SEL_1; \
        *bc_swz_out = GFX11_BC_SWIZZLE_XYZW; *is_float_out = false; \
        return true

#define GFX_FMT_RG(name, bpe, cbf, cbn, imgf) \
    case name: \
        *bpe_out = (bpe); *cb_fmt_out = (cbf); *cb_num_out = (cbn); \
        *cb_swap_out = GFX11_CB_SWAP_STD; *img_fmt_out = (imgf); \
        *sel_x_out = GFX11_SQ_SEL_X; *sel_y_out = GFX11_SQ_SEL_Y; \
        *sel_z_out = GFX11_SQ_SEL_0; *sel_w_out = GFX11_SQ_SEL_1; \
        *bc_swz_out = GFX11_BC_SWIZZLE_XYZW; *is_float_out = false; \
        return true

#define GFX_FMT_RGBA(name, bpe, cbf, cbn, imgf) \
    case name: \
        *bpe_out = (bpe); *cb_fmt_out = (cbf); *cb_num_out = (cbn); \
        *cb_swap_out = GFX11_CB_SWAP_STD; *img_fmt_out = (imgf); \
        *sel_x_out = GFX11_SQ_SEL_X; *sel_y_out = GFX11_SQ_SEL_Y; \
        *sel_z_out = GFX11_SQ_SEL_Z; *sel_w_out = GFX11_SQ_SEL_W; \
        *bc_swz_out = GFX11_BC_SWIZZLE_XYZW; *is_float_out = false; \
        return true

    GFX_FMT_R   (GFX11_FMT_R8_SNORM,     1u,  GFX11_CB_FMT_8,           GFX11_CB_NUM_SNORM, GFX11_IMG_FORMAT_8_SNORM);
    GFX_FMT_R   (GFX11_FMT_R8_UINT,      1u,  GFX11_CB_FMT_8,           GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_8_UINT);
    GFX_FMT_R   (GFX11_FMT_R8_SINT,      1u,  GFX11_CB_FMT_8,           GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_8_SINT);
    GFX_FMT_RG  (GFX11_FMT_RG8_SNORM,    2u,  GFX11_CB_FMT_8_8,         GFX11_CB_NUM_SNORM, GFX11_IMG_FORMAT_8_8_SNORM);
    GFX_FMT_RG  (GFX11_FMT_RG8_UINT,     2u,  GFX11_CB_FMT_8_8,         GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_8_8_UINT);
    GFX_FMT_RG  (GFX11_FMT_RG8_SINT,     2u,  GFX11_CB_FMT_8_8,         GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_8_8_SINT);
    GFX_FMT_RGBA(GFX11_FMT_RGBA8_SNORM,  4u,  GFX11_CB_FMT_8_8_8_8,     GFX11_CB_NUM_SNORM, GFX11_IMG_FORMAT_8_8_8_8_SNORM);
    GFX_FMT_RGBA(GFX11_FMT_RGBA8_UINT,   4u,  GFX11_CB_FMT_8_8_8_8,     GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_8_8_8_8_UINT);
    GFX_FMT_RGBA(GFX11_FMT_RGBA8_SINT,   4u,  GFX11_CB_FMT_8_8_8_8,     GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_8_8_8_8_SINT);
    GFX_FMT_R   (GFX11_FMT_R16_SNORM,    2u,  GFX11_CB_FMT_16,          GFX11_CB_NUM_SNORM, GFX11_IMG_FORMAT_16_SNORM);
    GFX_FMT_R   (GFX11_FMT_R16_UINT,     2u,  GFX11_CB_FMT_16,          GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_16_UINT);
    GFX_FMT_R   (GFX11_FMT_R16_SINT,     2u,  GFX11_CB_FMT_16,          GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_16_SINT);
    GFX_FMT_RG  (GFX11_FMT_RG16_SNORM,   4u,  GFX11_CB_FMT_16_16,       GFX11_CB_NUM_SNORM, GFX11_IMG_FORMAT_16_16_SNORM);
    GFX_FMT_RG  (GFX11_FMT_RG16_UINT,    4u,  GFX11_CB_FMT_16_16,       GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_16_16_UINT);
    GFX_FMT_RG  (GFX11_FMT_RG16_SINT,    4u,  GFX11_CB_FMT_16_16,       GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_16_16_SINT);
    GFX_FMT_RGBA(GFX11_FMT_RGBA16_SNORM, 8u,  GFX11_CB_FMT_16_16_16_16, GFX11_CB_NUM_SNORM, GFX11_IMG_FORMAT_16_16_16_16_SNORM);
    GFX_FMT_RGBA(GFX11_FMT_RGBA16_UINT,  8u,  GFX11_CB_FMT_16_16_16_16, GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_16_16_16_16_UINT);
    GFX_FMT_RGBA(GFX11_FMT_RGBA16_SINT,  8u,  GFX11_CB_FMT_16_16_16_16, GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_16_16_16_16_SINT);
    GFX_FMT_R   (GFX11_FMT_R32_SINT,     4u,  GFX11_CB_FMT_32,          GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_32_SINT);
    GFX_FMT_RG  (GFX11_FMT_RG32_UINT,    8u,  GFX11_CB_FMT_32_32,       GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_32_32_UINT);
    GFX_FMT_RG  (GFX11_FMT_RG32_SINT,    8u,  GFX11_CB_FMT_32_32,       GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_32_32_SINT);
    GFX_FMT_RGBA(GFX11_FMT_RGBA32_UINT,  16u, GFX11_CB_FMT_32_32_32_32, GFX11_CB_NUM_UINT,  GFX11_IMG_FORMAT_32_32_32_32_UINT);
    GFX_FMT_RGBA(GFX11_FMT_RGBA32_SINT,  16u, GFX11_CB_FMT_32_32_32_32, GFX11_CB_NUM_SINT,  GFX11_IMG_FORMAT_32_32_32_32_SINT);

    /* M8A: BC1-BC7 4x4 block-compressed formats (bpe = bytes per 4x4 block; cb_fmt = 0 non-renderable) */
#define GFX_FMT_BC(name, bpe, imgf, sx, sy, sz, sw, isf) \
    case name: \
        *bpe_out = (bpe); *cb_fmt_out = 0u; *cb_num_out = 0u; \
        *cb_swap_out = GFX11_CB_SWAP_STD; *img_fmt_out = (imgf); \
        *sel_x_out = (sx); *sel_y_out = (sy); \
        *sel_z_out = (sz); *sel_w_out = (sw); \
        *bc_swz_out = GFX11_BC_SWIZZLE_XYZW; *is_float_out = (isf); \
        return true

    GFX_FMT_BC(GFX11_FMT_BC1_RGBA,        8u,  GFX11_IMG_FORMAT_BC1_UNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC1_RGBA_SRGB,   8u,  GFX11_IMG_FORMAT_BC1_SRGB,   GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC2_RGBA,        16u, GFX11_IMG_FORMAT_BC2_UNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC2_RGBA_SRGB,   16u, GFX11_IMG_FORMAT_BC2_SRGB,   GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC3_RGBA,        16u, GFX11_IMG_FORMAT_BC3_UNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC3_RGBA_SRGB,   16u, GFX11_IMG_FORMAT_BC3_SRGB,   GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC4_R_UNORM,     8u,  GFX11_IMG_FORMAT_BC4_UNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1, false);
    GFX_FMT_BC(GFX11_FMT_BC4_R_SNORM,     8u,  GFX11_IMG_FORMAT_BC4_SNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_0, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1, false);
    GFX_FMT_BC(GFX11_FMT_BC5_RG_UNORM,    16u, GFX11_IMG_FORMAT_BC5_UNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1, false);
    GFX_FMT_BC(GFX11_FMT_BC5_RG_SNORM,    16u, GFX11_IMG_FORMAT_BC5_SNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_0, GFX11_SQ_SEL_1, false);
    GFX_FMT_BC(GFX11_FMT_BC6H_RGB_FLOAT,  16u, GFX11_IMG_FORMAT_BC6_SFLOAT, GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_1, true);
    GFX_FMT_BC(GFX11_FMT_BC6H_RGB_UFLOAT, 16u, GFX11_IMG_FORMAT_BC6_UFLOAT, GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_1, true);
    GFX_FMT_BC(GFX11_FMT_BC7_RGBA_UNORM,  16u, GFX11_IMG_FORMAT_BC7_UNORM,  GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);
    GFX_FMT_BC(GFX11_FMT_BC7_RGBA_SRGB,   16u, GFX11_IMG_FORMAT_BC7_SRGB,   GFX11_SQ_SEL_X, GFX11_SQ_SEL_Y, GFX11_SQ_SEL_Z, GFX11_SQ_SEL_W, false);

#undef GFX_FMT_BC
#undef GFX_FMT_R
#undef GFX_FMT_RG
#undef GFX_FMT_RGBA
    }
    return false;
}

static bool gfx_format_is_bc(gfx11_color_format_t fmt)
{
    return fmt >= GFX11_FMT_BC1_RGBA && fmt <= GFX11_FMT_BC7_RGBA_SRGB;
}

static bool gfx_va_aligned_256(uint64_t va)
{
    if (va == 0u || (va & 0xFFu) != 0u) {
        return false;
    }
    const uint64_t cva = gfx11_canonical_va(va);
    return cva == va || ((va >> 48) == 0u);
}

static bool gfx_samples_to_log2(uint32_t samples, uint32_t *log2_out)
{
    switch (samples) {
    case 0u:
    case 1u:
        *log2_out = 0u;
        return true;
    case 2u:
        *log2_out = 1u;
        return true;
    case 4u:
        *log2_out = 2u;
        return true;
    case 8u:
        *log2_out = 3u;
        return true;
    default:
        return false;
    }
}

static bool gfx_va_canonical_ok(uint64_t va)
{
    if (va == 0u) {
        return false;
    }
    const uint64_t cva = gfx11_canonical_va(va);
    return cva == va || ((va >> 48) == 0u);
}

static bool gfx_va_range_ok(uint64_t va, uint64_t bytes)
{
    if (!gfx_va_canonical_ok(va) || bytes == 0u) {
        return false;
    }
    if ((UINT64_MAX - va) < (bytes - 1u)) {
        return false;
    }
    const uint64_t end = va + (bytes - 1u);
    if (!gfx_va_canonical_ok(end)) {
        return false;
    }
    return ((va >> 47) == (end >> 47));
}

static int gfx_emit_set_reg_range(pm4_cmdbuf_t *cb, uint32_t opcode,
                                  uint32_t base, uint32_t end,
                                  uint32_t reg_byte_off,
                                  const uint32_t *vals, uint32_t count)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (vals == NULL || count == 0u || count > GFX11_PKT3_COUNT_MAX) {
        return gfx_fail(cb, EINVAL);
    }
    if (reg_byte_off < base || reg_byte_off >= end || (reg_byte_off & 3u) != 0u) {
        return gfx_fail(cb, EINVAL);
    }
    const uint32_t dw_off = (reg_byte_off - base) >> 2;
    const uint32_t max_dw = (end - base) >> 2;
    if (count > (max_dw - dw_off)) {
        return gfx_fail(cb, EINVAL);
    }
    rc = gfx_reserve(cb, 2u + count);
    if (rc != 0) {
        return rc;
    }
    gfx_put(cb, GFX11_PKT3(opcode, count, 0u));
    gfx_put(cb, dw_off);
    memcpy(&cb->buf[cb->len_dw], vals, (size_t)count * sizeof(uint32_t));
    cb->len_dw += count;
    return 0;
}

/* --------------------------------------------------------------------------
 * Low-level packet emitters
 * -------------------------------------------------------------------------- */
int pm4_emit_set_context_reg(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                             const uint32_t *vals, uint32_t count)
{
    return gfx_emit_set_reg_range(cb, GFX11_PKT3_SET_CONTEXT_REG,
                                  GFX11_CONTEXT_REG_OFFSET,
                                  GFX11_CONTEXT_REG_END,
                                  reg_byte_off, vals, count);
}

int pm4_emit_set_context_reg_1(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                               uint32_t val)
{
    return pm4_emit_set_context_reg(cb, reg_byte_off, &val, 1u);
}

int pm4_emit_set_uconfig_reg(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                             const uint32_t *vals, uint32_t count)
{
    return gfx_emit_set_reg_range(cb, GFX11_PKT3_SET_UCONFIG_REG,
                                  GFX11_UCONFIG_REG_OFFSET,
                                  GFX11_UCONFIG_REG_END,
                                  reg_byte_off, vals, count);
}

int pm4_emit_set_uconfig_reg_1(pm4_cmdbuf_t *cb, uint32_t reg_byte_off,
                               uint32_t val)
{
    return pm4_emit_set_uconfig_reg(cb, reg_byte_off, &val, 1u);
}

int pm4_emit_context_control(pm4_cmdbuf_t *cb, bool load_enable,
                             bool shadow_enable)
{
    int rc = gfx_reserve(cb, 3u);
    if (rc != 0) {
        return rc;
    }
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_CONTEXT_CONTROL, 1u, 0u));
    gfx_put(cb, load_enable ? GFX11_CTX_CTRL_UPDATE_LOAD_ENABLES : 0u);
    gfx_put(cb, shadow_enable ? GFX11_CTX_CTRL_UPDATE_SHADOW_ENABLES : 0u);
    return 0;
}

int pm4_emit_clear_state(pm4_cmdbuf_t *cb)
{
    int rc = gfx_reserve(cb, 2u);
    if (rc != 0) {
        return rc;
    }
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_CLEAR_STATE, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

int pm4_emit_event_write(pm4_cmdbuf_t *cb, uint32_t event_type,
                         uint32_t event_index)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (event_type > 0x3Fu || event_index > 0xFu) {
        return gfx_fail(cb, EINVAL);
    }
    rc = gfx_reserve(cb, 2u);
    if (rc != 0) {
        return rc;
    }
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_EVENT_WRITE, 0u, 0u));
    gfx_put(cb, GFX11_EVENT_WRITE_TYPE(event_type) |
                GFX11_EVENT_WRITE_INDEX(event_index));
    return 0;
}

int pm4_emit_pfp_sync_me(pm4_cmdbuf_t *cb)
{
    int rc = gfx_reserve(cb, 2u);
    if (rc != 0) {
        return rc;
    }
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

/* Authoritative Mesa 26.2 GFX11 PWS CB+DB+DCC+L1+L2 flush & wait sequence
 * (radv_cs.c:130-218, ac_cmdbuf_cp.c:148-235; 20 dwords total):
 *   EVENT_WRITE(FLUSH_AND_INV_CB_META)(2) +
 *   RELEASE_MEM(CACHE_FLUSH_AND_INV_TS_EVENT | SEQ_FORWARD | GLM/GLV/GL1/GL2/GLK | PWS)(8) +
 *   ACQUIRE_MEM(PWS CP_PFP | TS_SELECT | PWS_ENA2 | PWS_ENA)(8) +
 *   PFP_SYNC_ME(2). */
int pm4_emit_gfx_flush_cb_db(pm4_cmdbuf_t *cb)
{
    int rc = gfx_reserve(cb, 20u);
    if (rc != 0) {
        return rc;
    }

    (void)pm4_emit_event_write(cb, GFX11_EVENT_FLUSH_AND_INV_CB_META, 0u);

    const uint32_t rel_op =
        (GFX11_EVENT_CACHE_FLUSH_AND_INV_TS & 0x3Fu) |
        (5u << 8) | /* EVENT_INDEX = EOP TS */
        GFX11_REL_GCR_GLM_WB |
        GFX11_REL_GCR_GLM_INV |
        GFX11_REL_GCR_GLV_INV |
        GFX11_REL_GCR_GL1_INV |
        GFX11_REL_GCR_GL2_INV |
        GFX11_REL_GCR_GL2_WB |
        GFX11_REL_GCR_SEQ(GFX11_GCR_SEQ_FORWARD) |
        GFX11_REL_GCR_GLK_WB |
        GFX11_REL_GCR_GLK_INV |
        GFX11_REL_PWS_ENABLE;
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    gfx_put(cb, rel_op);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);

    const uint32_t acq_pws =
        GFX11_ACQ_PWS_STAGE_SEL(GFX11_ACQ_PWS_STAGE_CP_PFP) |
        GFX11_ACQ_PWS_COUNTER_SEL(GFX11_ACQ_PWS_COUNTER_TS) |
        GFX11_ACQ_PWS_ENA2 |
        GFX11_ACQ_PWS_COUNT(0u);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_ACQUIRE_MEM, 6u, 0u));
    gfx_put(cb, acq_pws);
    gfx_put(cb, 0xFFFFFFFFu);
    gfx_put(cb, 0x01FFFFFFu);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, GFX11_ACQ_POLL_PWS_ENA);
    gfx_put(cb, 0u);

    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

/* Intra-IB Hot-GL2 CB+DB+DCC->GL2 + L0/L1/GLK/GLM flush & PWS wait (20 dwords):
 * omits GL2_WB | GL2_INV so render-to-texture / multi-pass / MSAA resolve reads
 * hit unified GL2 directly without DRAM round-trip. Caller MUST still perform a
 * full GL2 writeback before returning to CPU/DCN or CP_DMA. */
int pm4_emit_gfx_flush_cb_db_hot_gl2(pm4_cmdbuf_t *cb)
{
    int rc = gfx_reserve(cb, 20u);
    if (rc != 0) {
        return rc;
    }

    (void)pm4_emit_event_write(cb, GFX11_EVENT_FLUSH_AND_INV_CB_META, 0u);

    const uint32_t rel_op =
        (GFX11_EVENT_CACHE_FLUSH_AND_INV_TS & 0x3Fu) |
        (5u << 8) | /* EVENT_INDEX = EOP TS */
        GFX11_REL_GCR_GLM_WB |
        GFX11_REL_GCR_GLM_INV |
        GFX11_REL_GCR_GLV_INV |
        GFX11_REL_GCR_GL1_INV |
        GFX11_REL_GCR_SEQ(GFX11_GCR_SEQ_FORWARD) |
        GFX11_REL_GCR_GLK_WB |
        GFX11_REL_GCR_GLK_INV |
        GFX11_REL_PWS_ENABLE;
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    gfx_put(cb, rel_op);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);

    const uint32_t acq_pws =
        GFX11_ACQ_PWS_STAGE_SEL(GFX11_ACQ_PWS_STAGE_CP_PFP) |
        GFX11_ACQ_PWS_COUNTER_SEL(GFX11_ACQ_PWS_COUNTER_TS) |
        GFX11_ACQ_PWS_ENA2 |
        GFX11_ACQ_PWS_COUNT(0u);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_ACQUIRE_MEM, 6u, 0u));
    gfx_put(cb, acq_pws);
    gfx_put(cb, 0xFFFFFFFFu);
    gfx_put(cb, 0x01FFFFFFu);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);
    gfx_put(cb, GFX11_ACQ_POLL_PWS_ENA);
    gfx_put(cb, 0u);

    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

/* Non-PWS memory-fence CB+DB+DCC+L1+L2 flush & wait sequence (19 dwords total):
 *   EVENT_WRITE(FLUSH_AND_INV_CB_META)(2) +
 *   RELEASE_MEM(CACHE_FLUSH_AND_INV_TS_EVENT | SEQ_FORWARD | GCR | VALUE_32BIT)(8) +
 *   WAIT_REG_MEM(PFP, MEM_SPACE, EQUAL)(7) +
 *   PFP_SYNC_ME(2). */
int pm4_emit_gfx_flush_cb_db_mem(pm4_cmdbuf_t *cb, uint64_t fence_va,
                                 uint32_t fence_val)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (!gfx_va_range_ok(fence_va, 4u) || (fence_va & 3u) != 0u) {
        return gfx_fail(cb, EINVAL);
    }
    rc = gfx_reserve(cb, 19u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(fence_va);

    (void)pm4_emit_event_write(cb, GFX11_EVENT_FLUSH_AND_INV_CB_META, 0u);

    const uint32_t rel_op =
        (GFX11_EVENT_CACHE_FLUSH_AND_INV_TS & 0x3Fu) |
        (5u << 8) | /* EVENT_INDEX = EOP TS */
        GFX11_REL_GCR_GLM_WB |
        GFX11_REL_GCR_GLM_INV |
        GFX11_REL_GCR_GLV_INV |
        GFX11_REL_GCR_GL1_INV |
        GFX11_REL_GCR_GL2_INV |
        GFX11_REL_GCR_GL2_WB |
        GFX11_REL_GCR_SEQ(GFX11_GCR_SEQ_FORWARD) |
        GFX11_REL_GCR_GLK_WB |
        GFX11_REL_GCR_GLK_INV;
    const uint32_t rel_sel =
        GFX11_REL_DST_SEL(0u) |  /* EOP_DST_SEL_MEM */
        GFX11_REL_INT_SEL(3u) |  /* EOP_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM */
        GFX11_REL_DATA_SEL(1u);  /* EOP_DATA_SEL_VALUE_32BIT */
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    gfx_put(cb, rel_op);
    gfx_put(cb, rel_sel);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, fence_val);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);

    /* WAIT_REG_MEM: PFP(1<<8) | MEM_SPACE(1<<4) | EQUAL(3) = 0x113 */
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_WAIT_REG_MEM, 5u, 0u));
    gfx_put(cb, 0x00000113u);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, fence_val);
    gfx_put(cb, 0xFFFFFFFFu);
    gfx_put(cb, 4u);

    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

/* Intra-IB Hot-GL2 non-PWS memory-fence CB+DB+DCC->GL2 + L0/L1/GLK/GLM flush (19 dwords):
 * omits GL2_WB | GL2_INV so render-to-texture / multi-pass / MSAA resolve reads hit hot GL2
 * while preserving per-process EOP memory-fence isolation (zero global PWS counter stall). */
int pm4_emit_gfx_flush_cb_db_mem_hot_gl2(pm4_cmdbuf_t *cb, uint64_t fence_va,
                                         uint32_t fence_val)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (!gfx_va_range_ok(fence_va, 4u) || (fence_va & 3u) != 0u) {
        return gfx_fail(cb, EINVAL);
    }
    rc = gfx_reserve(cb, 19u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(fence_va);

    (void)pm4_emit_event_write(cb, GFX11_EVENT_FLUSH_AND_INV_CB_META, 0u);

    const uint32_t rel_op =
        (GFX11_EVENT_CACHE_FLUSH_AND_INV_TS & 0x3Fu) |
        (5u << 8) | /* EVENT_INDEX = EOP TS */
        GFX11_REL_GCR_GLM_WB |
        GFX11_REL_GCR_GLM_INV |
        GFX11_REL_GCR_GLV_INV |
        GFX11_REL_GCR_GL1_INV |
        GFX11_REL_GCR_SEQ(GFX11_GCR_SEQ_FORWARD) |
        GFX11_REL_GCR_GLK_WB |
        GFX11_REL_GCR_GLK_INV;
    const uint32_t rel_sel =
        GFX11_REL_DST_SEL(0u) |  /* EOP_DST_SEL_MEM */
        GFX11_REL_INT_SEL(3u) |  /* EOP_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM */
        GFX11_REL_DATA_SEL(1u);  /* EOP_DATA_SEL_VALUE_32BIT */
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    gfx_put(cb, rel_op);
    gfx_put(cb, rel_sel);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, fence_val);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);

    /* WAIT_REG_MEM: PFP(1<<8) | MEM_SPACE(1<<4) | EQUAL(3) = 0x113 */
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_WAIT_REG_MEM, 5u, 0u));
    gfx_put(cb, 0x00000113u);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, fence_val);
    gfx_put(cb, 0xFFFFFFFFu);
    gfx_put(cb, 4u);

    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

/* GFX11 GE Attribute Ring setup with mandatory BOTTOM_OF_PIPE_TS EOP idle wait
 * before reprogramming 0x31110..0x3111C (Mesa radv_queue.c:616-624; 23 dwords):
 *   RELEASE_MEM(BOTTOM_OF_PIPE_TS, VALUE_32BIT -> fence_va)(8) +
 *   WAIT_REG_MEM(PFP, MEM_SPACE, EQUAL)(7) +
 *   SET_UCONFIG_REG(0x31110..0x3111C)(6) +
 *   PFP_SYNC_ME(2). */
int pm4_emit_gfx11_attr_ring_eop(pm4_cmdbuf_t *cb, uint64_t attr_va,
                                 uint32_t attr_size, uint64_t fence_va,
                                 uint32_t fence_val)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if ((attr_va & 0xFFFFu) != 0u || (attr_va >> 32) != 0u ||
        attr_size < 65536u || attr_size > 16u * 1024u * 1024u ||
        (attr_size & 0xFFFFu) != 0u) {
        return gfx_fail(cb, EINVAL);
    }
    if (!gfx_va_range_ok(fence_va, 4u) || (fence_va & 3u) != 0u) {
        return gfx_fail(cb, EINVAL);
    }
    rc = gfx_reserve(cb, 23u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t cva = gfx11_canonical_va(fence_va);

    const uint32_t rel_op =
        (GFX11_EVENT_BOTTOM_OF_PIPE_TS & 0x3Fu) |
        (5u << 8); /* EVENT_INDEX = EOP TS */
    const uint32_t rel_sel =
        GFX11_REL_DST_SEL(0u) |  /* EOP_DST_SEL_MEM */
        GFX11_REL_INT_SEL(3u) |  /* EOP_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM */
        GFX11_REL_DATA_SEL(1u);  /* EOP_DATA_SEL_VALUE_32BIT */
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_RELEASE_MEM, 6u, 0u));
    gfx_put(cb, rel_op);
    gfx_put(cb, rel_sel);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, fence_val);
    gfx_put(cb, 0u);
    gfx_put(cb, 0u);

    /* Wait at PFP until EOP fence lands so ME/GE/SPI are 100% idle before 0x31110..0x3111C write. */
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_WAIT_REG_MEM, 5u, 0u));
    gfx_put(cb, 0x00000113u);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, fence_val);
    gfx_put(cb, 0xFFFFFFFFu);
    gfx_put(cb, 4u);

    const uint32_t regs[4] = {
        0x12355123u,                           /* 0x31110 SPI_GS_THROTTLE_CNTL1 */
        0x0001544Du,                           /* 0x31114 SPI_GS_THROTTLE_CNTL2 */
        (uint32_t)(attr_va >> 16),             /* 0x31118 SPI_ATTRIBUTE_RING_BASE */
        ((attr_size >> 16) - 1u) | (1u << 17), /* 0x3111C SPI_ATTRIBUTE_RING_SIZE (L1_POLICY=1) */
    };
    (void)pm4_emit_set_uconfig_reg(cb, 0x31110u, regs, 4u);

    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_PFP_SYNC_ME, 0u, 0u));
    gfx_put(cb, 0u);
    return 0;
}

int pm4_pad_ib_8dw(pm4_cmdbuf_t *cb)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    const uint32_t rem = cb->len_dw & 7u;
    if (rem == 0u) {
        return 0;
    }
    const uint32_t pad = 8u - rem;
    rc = gfx_reserve(cb, pad);
    if (rc != 0) {
        return rc;
    }
    for (uint32_t i = 0u; i < pad; ++i) {
        rc = pm4_emit_nop(cb, 0u);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * High-level GFX11.0.3 preamble (Phoenix: 1 SE, 2 SA, 12 CU, 4 RBs mask 0xf)
 * Matches Mesa ac_cmdbuf.c:438-626, radv_queue.c:698-828, radv_cmd_buffer.c.
 * -------------------------------------------------------------------------- */
static uint32_t       s_gfx11_preamble_buf[512];
static uint32_t       s_gfx11_preamble_len = 0u;
static pthread_once_t s_gfx11_preamble_once = PTHREAD_ONCE_INIT;

static int pm4_emit_gfx11_preamble_build(pm4_cmdbuf_t *cb)
{
    /* Upfront dword accounting:
     *   CONTEXT_CONTROL: 3 (NO CLEAR_STATE on GFX11; has_clear_state == false)
     *   SH regs:
     *     PGM_RSRC3_PS(3), REQ_CTRL_PS(3), USER_ACCUM_PS[4](6),
     *     USER_ACCUM_ESGS[4](6), PGM_HI_ES(3),
     *     PGM_RSRC3_HS(3), USER_ACCUM_LSHS[4](6), PGM_HI_LS(3) = 33
     *   Context regs (single-reg = 3 dw each, seq of k = 2 + k dw):
     *     SCREEN_SCISSOR_TL/BR(4), WINDOW_OFFSET(3), WINDOW_SCISSOR_TL/BR(4),
     *     CLIPRECT_RULE(3), EDGERULE(3), SU_HW_SCREEN_OFFSET(3),
     *     GENERIC_SCISSOR_TL/BR(4), TILE_STEERING_OVERRIDE(3),
     *     VRS_RATE_CACHE_CNTL(3), DB_RENDER_CONTROL(3), DB_COUNT_CONTROL(3),
     *     DB_RENDER_OVERRIDE2(3), DB_Z_INFO/STENCIL_INFO(4),
     *     DB_RMI_L2_CACHE_CTRL(3), TA_BC_BASE_ADDR/HI(4),
     *     DB_STENCIL_CONTROL(3),
     *     DB_STENCILREFMASK/BF(4), DB_DEPTH_CONTROL(3), DB_EQAA(3),
     *     DB_SHADER_CONTROL(3), DB_ALPHA_TO_MASK(3),
     *     CB_TARGET_MASK/SHADER_MASK(4), CB_RMI_GL2_CACHE_CTRL(3),
     *     CB_FDCC_CONTROL(3), CB_COVERAGE_OUT_CTRL(3), CB_BLEND0_CONTROL(3),
     *     CB_COLOR_CONTROL(3), SX_PS_DOWNCONVERT_CTRL(3),
     *     SX_PS_DOWNCONVERT(3), SX_BLEND_OPT_EPS/CTRL(4),
     *     SPI_INTERP_CONTROL_0(3), SPI_BARYC_CNTL(3),
     *     SPI_SHADER_Z_FORMAT(3), SPI_TMPRING_SIZE(3),
     *     PA_CL_POINT[4](6), PA_CL_CLIP_CNTL(3), PA_SU_SC_MODE_CNTL(3),
     *     PA_CL_VTE_CNTL(3), PA_CL_NANINF_CNTL(3),
     *     PA_SU_LINE_STIPPLE_CNTL/SCALE(4), PA_SU_SMALL_PRIM_FILTER(3),
     *     PA_CL_NGG_CNTL(3), PA_SU_OVER_RAST_CNTL(3), PA_STEREO_CNTL(3),
     *     PA_CL_VRS_CNTL(3), PA_SU_POINT_SIZE/MINMAX/LINE_CNTL(5),
     *     PA_SC_LINE_STIPPLE(3), PA_SC_MODE_CNTL_0/1(4),
     *     PA_SC_LINE_CNTL(3), PA_SC_AA_CONFIG(3), PA_SU_VTX_CNTL(3),
     *     PA_CL_GB[4](6), PA_SC_AA_MASK[2](4), PA_SC_SHADER_CONTROL(3),
     *     PA_SC_BINNER_CNTL_0/1(4), PA_SC_CONSERVATIVE_RAST(3),
     *     PA_SC_NGG_MODE_CNTL(3), PA_SC_BINNER_CNTL_2(3),
     *     VGT_HOS_MAX/MIN_TESS(4), VGT_ENHANCE(3), VGT_PRIMITIVEID_EN(3),
     *     VGT_PRIMITIVEID_RESET(3), VGT_DRAW_PAYLOAD_CNTL(3),
     *     VGT_ESGS_RING_ITEMSIZE(3), VGT_REUSE_OFF(3),
     *     VGT_TESS_DISTRIBUTION(3), VGT_LS_HS_CONFIG(3),
     *     VGT_TF_PARAM(3), VGT_GS_INSTANCE_CNT(3)
     *   UCONFIG regs:
     *     GE_MIN_VTX_INDX/INDX_OFFSET/MULTI_PRIM_IB_RESET_EN(5),
     *     GE_MAX_VTX_INDX/INSTANCE_BASE_ID(4), GE_STEREO_CNTL(3),
     *     GE_USER_VGPR_EN(3), PA_SU_LINE_STIPPLE_VALUE/STATE(4) = 19
     *   PIXEL_PIPE_STAT_CONTROL: 4
     */
    const uint32_t zero4[4] = { 0u, 0u, 0u, 0u };
    const uint32_t zero8[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    const uint32_t sx_mrt_blend_disabled[8] = {
        GFX11_SX_MRT_BLEND_OPT_DISABLED, GFX11_SX_MRT_BLEND_OPT_DISABLED,
        GFX11_SX_MRT_BLEND_OPT_DISABLED, GFX11_SX_MRT_BLEND_OPT_DISABLED,
        GFX11_SX_MRT_BLEND_OPT_DISABLED, GFX11_SX_MRT_BLEND_OPT_DISABLED,
        GFX11_SX_MRT_BLEND_OPT_DISABLED, GFX11_SX_MRT_BLEND_OPT_DISABLED,
    };
    const uint32_t gb_ones[4] = {
        0x3F800000u, /* 1.0f VERT_CLIP_ADJ */
        0x3F800000u, /* 1.0f VERT_DISC_ADJ */
        0x3F800000u, /* 1.0f HORZ_CLIP_ADJ */
        0x3F800000u, /* 1.0f HORZ_DISC_ADJ */
    };
    const uint32_t aa_mask_all[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    const uint32_t screen_scissor[2] = {
        0u,
        GFX11_SCISSOR_BR_X(GFX11_MAX_DIM) | GFX11_SCISSOR_BR_Y(GFX11_MAX_DIM),
    };
    const uint32_t generic_scissor[2] = {
        GFX11_SCISSOR_WINDOW_OFFSET_DISABLE,
        GFX11_SCISSOR_BR_X(GFX11_MAX_DIM) | GFX11_SCISSOR_BR_Y(GFX11_MAX_DIM),
    };
    const uint32_t db_z_stencil_zero[2] = { 0u, 0u };
    const uint32_t stencil_ref_default[2] = { 0x01000000u, 0x01000000u };
    const uint32_t cb_masks_full[2] = { 0xFu, 0xFu }; /* MRT0 RGBA */
    const uint32_t sx_blend_opt_zero[2] = { 0u, 0u };
    const uint32_t stipple_zero[2] = { 0u, 0x3F800000u };
    const uint32_t pt_regs[3] = {
        GFX11_POINT_SIZE_H(8u) | GFX11_POINT_SIZE_W(8u),          /* 1.0 px in 12.3 */
        GFX11_POINT_MINMAX_MIN(0u) | GFX11_POINT_MINMAX_MAX(0xFFFFu),
        8u,                                                        /* PA_SU_LINE_CNTL: 1.0 px in 12.3 */
    };
    const uint32_t mode_cntl_01[2] = {
        GFX11_SC_MODE0_ALTERNATE_RBS_PER_TILE |
            GFX11_SC_MODE0_VPORT_SCISSOR_ENABLE,
        GFX11_SC_MODE1_WALK_FENCE_ENABLE |
            GFX11_SC_MODE1_WALK_FENCE_SIZE(3u) |
            GFX11_SC_MODE1_OUT_OF_ORDER_WATER_MARK(7u) |
            GFX11_SC_MODE1_SUPERTILE_WALK_ORDER_EN |
            GFX11_SC_MODE1_TILE_WALK_ORDER_EN |
            GFX11_SC_MODE1_MULTI_SE_PRIM_DISCARD_EN |
            GFX11_SC_MODE1_FORCE_EOV_CNTDWN_ENABLE |
            GFX11_SC_MODE1_FORCE_EOV_REZ_ENABLE |
            GFX11_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST,
    };
    const uint32_t binner_01[2] = {
        GFX11_BINNER0_BINNING_MODE(GFX11_BINNING_ALLOWED) |
            GFX11_BINNER0_BIN_SIZE_X_EXTEND(2u) | /* 128 px */
            GFX11_BINNER0_BIN_SIZE_Y_EXTEND(2u) | /* 128 px */
            GFX11_BINNER0_CONTEXT_STATES_PER_BIN(0u) | /* mandatory 0 (=1) on GFX10+ */
            GFX11_BINNER0_PERSISTENT_STATES_PER_BIN(0u) | /* mandatory 0 (=1) on GFX10+ */
            GFX11_BINNER0_DISABLE_START_OF_PRIM |
            GFX11_BINNER0_FPOVS_PER_BATCH(63u) |
            GFX11_BINNER0_OPTIMAL_BIN_SELECTION |
            GFX11_BINNER0_FLUSH_ON_TRANSITION,
        GFX11_BINNER1_MAX_ALLOC_COUNT(16u) | /* ac_gpu_info.c:1315 GFX11 */
            GFX11_BINNER1_MAX_PRIM_PER_BATCH(1023u),
    };
    const uint32_t hos_tess[2] = { gfx_fui(64.0f), gfx_fui(0.0f) };
    const uint32_t ucfg_idx_reset[3] = {
        0u,                                    /* GE_MIN_VTX_INDX */
        0u,                                    /* GE_INDX_OFFSET */
        GFX11_GE_RESET_EN |
            GFX11_GE_RESET_DISABLE_FOR_AUTO_INDEX, /* GE_MULTI_PRIM_IB_RESET_EN */
    };
    const uint32_t ucfg_max_inst[2] = { 0xFFFFFFFFu, 0u };
    const uint32_t ucfg_stipple[2] = { 0u, 0u };

    const uint32_t need_dw =
        3u +                            /* CONTEXT_CONTROL (no CLEAR_STATE on GFX11) */
        33u +                           /* SH regs */
        (4u + 3u + 4u + 3u + 3u + 3u + 4u + 3u + 3u + 3u) + /* SC/scissor/vrs (+VRS_OVERRIDE) */
        (3u + 3u + 3u + 3u + 4u + 3u + 4u + 3u + 4u + 3u + 3u + 3u + 3u) + /* DB (+RENDER_OVERRIDE) + TA_BC */
        (4u + 3u + 3u + 3u + 10u + 3u + 3u + 3u + 4u + 10u) + /* CB/SX (BLEND0..7 + SX_MRT0..7_BLEND_OPT) */
        (3u + 3u + 3u + 3u) +           /* SPI */
        (6u + 3u + 3u + 3u + 3u + 4u + 3u + 3u + 3u + 3u + 3u + 5u + 3u + 4u +
         3u + 3u + 3u + 3u + 4u + 12u + 6u + 4u + 3u + 4u + 3u + 3u + 3u) + /* PA (+POLY_OFFSET +CENTROID +SAMPLE_LOCS) */
        (3u + 4u + 3u + 3u + 3u + 3u + 3u + 3u + 3u + 3u + 3u + 3u) + /* VGT (+RESET_INDX) */
        (5u + 4u + 3u + 3u + 3u + 4u) + /* UCONFIG (+GE_VRS_RATE) */
        4u;                             /* PIXEL_PIPE_STAT_CONTROL */

    int rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    (void)pm4_emit_context_control(cb, true, true);
    /* GFX11 has_clear_state == false (Mesa ac_gpu_info.c:1096, radv_queue.c:703).
     * Do NOT emit PKT3_CLEAR_STATE here. */

    /* Graphics SH defaults (Phoenix: all CUs enabled in mask; HW masks to 12 CU) */
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_RSRC3_PS,
                                GFX11_RSRC3_PS_CU_EN(0xFFFFu) |
                                GFX11_RSRC3_PS_WAVE_LIMIT(0x3Fu) |
                                GFX11_RSRC3_PS_LDS_GROUP_SIZE(1u));
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_REQ_CTRL_PS,
                                GFX11_REQ_CTRL_PS_SOFT_GROUPING_EN |
                                GFX11_REQ_CTRL_PS_NUM_REQ_PER_CU(3u));
    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_ACCUM_PS_0, zero4, 4u);
    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_ACCUM_ESGS_0, zero4, 4u);
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_HI_ES, 0u);
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_RSRC3_HS,
                                GFX11_RSRC3_HS_CU_EN(0xFFFFu) |
                                GFX11_RSRC3_HS_WAVE_LIMIT(0x3Fu));
    (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_ACCUM_LSHS_0, zero4, 4u);
    (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_HI_LS, 0u);

    /* Scissors & screen setup */
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_SCREEN_SCISSOR_TL, screen_scissor, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_WINDOW_OFFSET, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_WINDOW_SCISSOR_TL, generic_scissor, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_CLIPRECT_RULE, 0xFFFFu);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_EDGERULE, 0xAAAAAAAAu);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_HARDWARE_SCREEN_OFFSET, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_GENERIC_SCISSOR_TL, generic_scissor, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_TILE_STEERING_OVERRIDE, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_VRS_OVERRIDE_CNTL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_VRS_RATE_CACHE_CNTL, 0u);

    /* DB defaults (depth/stencil disabled) */
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RENDER_CONTROL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_COUNT_CONTROL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RENDER_OVERRIDE, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RENDER_OVERRIDE2, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_Z_INFO, db_z_stencil_zero, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RMI_L2_CACHE_CONTROL,
                                     GFX11_DB_L2_Z_WR_POLICY(GFX11_CACHE_LRU_WR) |
                                     GFX11_DB_L2_S_WR_POLICY(GFX11_CACHE_LRU_WR) |
                                     GFX11_DB_L2_HTILE_WR_POLICY(GFX11_CACHE_LRU_WR) |
                                     GFX11_DB_L2_ZPCPSD_WR_POLICY(GFX11_CACHE_STREAM_WR) |
                                     GFX11_DB_L2_Z_RD_POLICY(GFX11_CACHE_LRU_RD) |
                                     GFX11_DB_L2_S_RD_POLICY(GFX11_CACHE_LRU_RD) |
                                     GFX11_DB_L2_HTILE_RD_POLICY(GFX11_CACHE_LRU_RD));
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_TA_BC_BASE_ADDR, db_z_stencil_zero, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_STENCIL_CONTROL, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_STENCILREFMASK, stencil_ref_default, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_DEPTH_CONTROL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_EQAA, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_SHADER_CONTROL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_ALPHA_TO_MASK, 0u);

    /* CB / SX defaults (normal mode, ROP3 COPY, no blend, MRT0 RGBA enabled) */
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_CB_TARGET_MASK, cb_masks_full, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_RMI_GL2_CACHE_CONTROL,
                                     GFX11_CB_GL2_DCC_WR_POLICY(GFX11_CACHE_LRU_WR) |
                                     GFX11_CB_GL2_COLOR_WR_POLICY(GFX11_CACHE_LRU_WR) |
                                     GFX11_CB_GL2_DCC_RD_POLICY(GFX11_CACHE_LRU_RD) |
                                     GFX11_CB_GL2_COLOR_RD_POLICY(GFX11_CACHE_LRU_RD));
    /* GFX11 hardware workaround (radv_queue.c:824-828) */
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_FDCC_CONTROL,
                                     GFX11_CB_FDCC_DISABLE_CONST_SINGLE);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COVERAGE_OUT_CONTROL, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_CB_BLEND0_CONTROL, zero8, 8u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_CONTROL,
                                     GFX11_CB_CTRL_MODE(GFX11_CB_MODE_NORMAL) |
                                     GFX11_CB_CTRL_ROP3(GFX11_CB_ROP3_COPY));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SX_PS_DOWNCONVERT_CONTROL, 0xFFu);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SX_PS_DOWNCONVERT, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_SX_BLEND_OPT_EPSILON, sx_blend_opt_zero, 2u);
    /* Reset RB+ SX_MRT0..7_BLEND_OPT to OPT_COMB_BLEND_DISABLED so WindowServer/NinpiaMTL
     * blended layers sharing gq[1] can never discard our unblended draws. */
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_SX_MRT0_BLEND_OPT, sx_mrt_blend_disabled, 8u);

    /* SPI defaults */
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SPI_INTERP_CONTROL_0,
                                     GFX11_INTERP_FLAT_SHADE_ENA |
                                     GFX11_INTERP_PNT_SPRITE_ENA |
                                     GFX11_INTERP_PNT_SPRITE_OVRD_X(GFX11_PNT_SPRITE_SEL_S) |
                                     GFX11_INTERP_PNT_SPRITE_OVRD_Y(GFX11_PNT_SPRITE_SEL_T) |
                                     GFX11_INTERP_PNT_SPRITE_OVRD_Z(GFX11_PNT_SPRITE_SEL_0) |
                                     GFX11_INTERP_PNT_SPRITE_OVRD_W(GFX11_PNT_SPRITE_SEL_1));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SPI_BARYC_CNTL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SPI_SHADER_Z_FORMAT, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SPI_TMPRING_SIZE, 0u);

    /* PA / CL / SU / SC defaults (culling disabled for smoke tests) */
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_CL_POINT_X_RAD, zero4, 4u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_CL_CLIP_CNTL,
                                     GFX11_CLIP_CNTL_DX_CLIP_SPACE_DEF |
                                     GFX11_CLIP_CNTL_DX_LINEAR_ATTR_CLIP_ENA);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_SC_MODE_CNTL,
                                     GFX11_SU_SC_PROVOKING_VTX_LAST);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_CL_VTE_CNTL,
                                     GFX11_VTE_VTX_W0_FMT |
                                     GFX11_VTE_VPORT_X_SCALE_ENA |
                                     GFX11_VTE_VPORT_X_OFFSET_ENA |
                                     GFX11_VTE_VPORT_Y_SCALE_ENA |
                                     GFX11_VTE_VPORT_Y_OFFSET_ENA |
                                     GFX11_VTE_VPORT_Z_SCALE_ENA |
                                     GFX11_VTE_VPORT_Z_OFFSET_ENA);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_CL_NANINF_CNTL, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SU_LINE_STIPPLE_CNTL, stipple_zero, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_SMALL_PRIM_FILTER_CNTL,
                                     GFX11_SMALL_PRIM_FILTER_ENABLE);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_CL_NGG_CNTL,
                                     GFX11_CL_NGG_VERTEX_REUSE_DEPTH(30u));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_OVER_RASTERIZATION_CNTL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_STEREO_CNTL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_CL_VRS_CNTL,
                                     GFX11_CL_VRS_SAMPLE_ITER_COMB_MODE(GFX11_VRS_COMB_MODE_OVERRIDE));
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SU_POINT_SIZE, pt_regs, 3u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_LINE_STIPPLE, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_MODE_CNTL_0, mode_cntl_01, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_LINE_CNTL, 0x1000u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_CONFIG, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_VTX_CNTL,
                                     GFX11_SU_VTX_PIX_CENTER |
                                     GFX11_SU_VTX_ROUND_MODE(GFX11_SU_VTX_ROUND_TO_EVEN) |
                                     GFX11_SU_VTX_QUANT_MODE(GFX11_SU_VTX_QUANT_1_256TH));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_POLY_OFFSET_DB_FMT_CNTL, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_CENTROID_PRIORITY_0, zero4, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0_0, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y0_0, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y1_0, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y1_0, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_CL_GB_VERT_CLIP_ADJ, gb_ones, 4u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_AA_MASK_X0Y0_X1Y0, aa_mask_all, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_SHADER_CONTROL, 0u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_BINNER_CNTL_0, binner_01, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_CONSERVATIVE_RAST_CNTL, 0x00100000u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_NGG_MODE_CNTL,
                                     GFX11_NGG_MODE_MAX_DEALLOCS_IN_WAVE(16u));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_BINNER_CNTL_2, 0u);

    /* VGT defaults */
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX, 0xFFFFFFFFu);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_VGT_HOS_MAX_TESS_LEVEL, hos_tess, 2u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_ENHANCE, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_PRIMITIVEID_EN, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_PRIMITIVEID_RESET, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_DRAW_PAYLOAD_CNTL, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_ESGS_RING_ITEMSIZE, 1u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_REUSE_OFF, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_TESS_DISTRIBUTION,
                                     GFX11_TESS_DIST_ACCUM_ISOLINE(128u) |
                                     GFX11_TESS_DIST_ACCUM_TRI(128u) |
                                     GFX11_TESS_DIST_ACCUM_QUAD(128u) |
                                     GFX11_TESS_DIST_DONUT_SPLIT(24u) |
                                     GFX11_TESS_DIST_TRAP_SPLIT(6u));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_LS_HS_CONFIG, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_TF_PARAM, 0u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_GS_INSTANCE_CNT, 0u);

    /* UCONFIG defaults (ac_cmdbuf.c:599-614) */
    (void)pm4_emit_set_uconfig_reg(cb, GFX11_REG_GE_MIN_VTX_INDX, ucfg_idx_reset, 3u);
    (void)pm4_emit_set_uconfig_reg(cb, GFX11_REG_GE_MAX_VTX_INDX, ucfg_max_inst, 2u);
    (void)pm4_emit_set_uconfig_reg_1(cb, GFX11_REG_GE_STEREO_CNTL, 0u);
    (void)pm4_emit_set_uconfig_reg_1(cb, GFX11_REG_GE_USER_VGPR_EN, 0u);
    (void)pm4_emit_set_uconfig_reg_1(cb, GFX11_REG_GE_VRS_RATE, 0u);
    (void)pm4_emit_set_uconfig_reg(cb, GFX11_REG_PA_SU_LINE_STIPPLE_VALUE, ucfg_stipple, 2u);

    /* PIXEL_PIPE_STAT_CONTROL for Phoenix (4 render backends -> rb_mask = 0xF,
     * verified via live topology and ac_shadowed_regs.c:2992). */
    const uint32_t rb_mask = 0xFu;
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_EVENT_WRITE, 2u, 0u));
    gfx_put(cb, GFX11_EVENT_WRITE_TYPE(GFX11_EVENT_PIXEL_PIPE_STAT_CONTROL) |
                GFX11_EVENT_WRITE_INDEX(1u));
    gfx_put(cb, GFX11_PPS_CNTL_COUNTER_ID(0u) |
                GFX11_PPS_CNTL_STRIDE(2u) |
                GFX11_PPS_CNTL_INSTANCE_EN_LO(rb_mask));
    gfx_put(cb, GFX11_PPS_CNTL_INSTANCE_EN_HI(rb_mask));
    return 0;
}

static void pm4_build_gfx11_preamble_once(void)
{
    pm4_cmdbuf_t tmp;
    pm4_init(&tmp, s_gfx11_preamble_buf,
             (uint32_t)(sizeof(s_gfx11_preamble_buf) / sizeof(s_gfx11_preamble_buf[0])));
    if (pm4_emit_gfx11_preamble_build(&tmp) == 0 && tmp.err == 0) {
        s_gfx11_preamble_len = tmp.len_dw;
    }
}

int pm4_emit_gfx11_preamble(pm4_cmdbuf_t *cb)
{
    pthread_once(&s_gfx11_preamble_once, pm4_build_gfx11_preamble_once);
    if (s_gfx11_preamble_len == 0u) {
        return gfx_fail(cb, EIO);
    }
    int rc = gfx_reserve(cb, s_gfx11_preamble_len);
    if (rc != 0) {
        return rc;
    }
    memcpy(cb->buf + cb->len_dw, s_gfx11_preamble_buf,
           (size_t)s_gfx11_preamble_len * sizeof(uint32_t));
    cb->len_dw += s_gfx11_preamble_len;
    return 0;
}

/* --------------------------------------------------------------------------
 * Viewport & Scissor (exclusive BR on GFX11)
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_viewport_scissor(pm4_cmdbuf_t *cb, uint32_t width,
                                    uint32_t height, bool flip_y)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (width == 0u || height == 0u ||
        width > GFX11_MAX_DIM || height > GFX11_MAX_DIM) {
        return gfx_fail(cb, EINVAL);
    }

    /* VPORT_XSCALE..ZOFFSET(8) + ZMIN/ZMAX(4) + VPORT_SCISSOR(4) +
     * GENERIC_SCISSOR(4) + WINDOW_SCISSOR(4) + SCREEN_SCISSOR(4) = 28 dw */
    rc = gfx_reserve(cb, 28u);
    if (rc != 0) {
        return rc;
    }

    const float half_w = (float)width * 0.5f;
    const float half_h = (float)height * 0.5f;
    const uint32_t vport[6] = {
        gfx_fui(half_w),
        gfx_fui(half_w),
        gfx_fui(flip_y ? -half_h : half_h),
        gfx_fui(half_h),
        gfx_fui(1.0f),
        gfx_fui(0.0f),
    };
    const uint32_t zrange[2] = { gfx_fui(0.0f), gfx_fui(1.0f) };
    const uint32_t sc_tl_nodis[2] = {
        GFX11_SCISSOR_WINDOW_OFFSET_DISABLE,
        GFX11_SCISSOR_BR_X(width) | GFX11_SCISSOR_BR_Y(height),
    };
    const uint32_t sc_screen[2] = {
        0u,
        GFX11_SCISSOR_BR_X(width) | GFX11_SCISSOR_BR_Y(height),
    };

    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_CL_VPORT_XSCALE, vport, 6u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_VPORT_ZMIN_0, zrange, 2u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_VPORT_SCISSOR_0_TL, sc_tl_nodis, 2u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_GENERIC_SCISSOR_TL, sc_tl_nodis, 2u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_WINDOW_SCISSOR_TL, sc_tl_nodis, 2u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_SCREEN_SCISSOR_TL, sc_screen, 2u);
    return 0;
}

/* --------------------------------------------------------------------------
 * Color Target MRT 0..7 (GFX11, linear or tiled, optional DCC/MSAA/mip/slice)
 * Verified against ac_descriptors.c:1305-1459 & radv_cmd_buffer.c:4598-4622.
 * Note: CB_COLOR*_CMASK/FMASK were removed on GFX11 and are NOT emitted.
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_color_target_mrt(pm4_cmdbuf_t *cb, uint32_t mrt_idx,
                                    const gfx11_color_target_t *ct)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (ct == NULL || mrt_idx >= 8u) {
        return gfx_fail(cb, EINVAL);
    }

    uint32_t bpe = 0u, cb_fmt = 0u, cb_num = 0u, cb_swap = 0u;
    uint32_t img_fmt = 0u, sx = 0u, sy = 0u, sz = 0u, sw = 0u, bc = 0u;
    bool is_float = false;
    if (!gfx_format_info(ct->format, &bpe, &cb_fmt, &cb_num, &cb_swap,
                         &img_fmt, &sx, &sy, &sz, &sw, &bc, &is_float) ||
        cb_fmt == GFX11_CB_FMT_INVALID) {
        return gfx_fail(cb, EINVAL);
    }
    if (!gfx_va_aligned_256(ct->base_va)) {
        return gfx_fail(cb, EINVAL);
    }
    if (ct->width == 0u || ct->height == 0u ||
        ct->width > GFX11_MAX_DIM || ct->height > GFX11_MAX_DIM) {
        return gfx_fail(cb, EINVAL);
    }
    if (ct->swizzle_mode > 31u) {
        return gfx_fail(cb, EINVAL);
    }
    uint32_t log_samples = 0u;
    if (!gfx_samples_to_log2(ct->num_samples, &log_samples)) {
        return gfx_fail(cb, EINVAL);
    }
    if (ct->mip_level > 14u || ct->slice_start > 0x1FFFu) {
        return gfx_fail(cb, EINVAL);
    }
    const uint32_t eff_max_mip = (ct->max_mip != 0u) ? ct->max_mip : ct->mip_level;
    if (eff_max_mip < ct->mip_level || eff_max_mip > 14u) {
        return gfx_fail(cb, EINVAL);
    }
    const uint32_t eff_slice_max = (ct->slice_max != 0u) ? ct->slice_max : ct->slice_start;
    if (eff_slice_max < ct->slice_start || eff_slice_max > 0x1FFFu) {
        return gfx_fail(cb, EINVAL);
    }
    const uint64_t cva = gfx11_canonical_va(ct->base_va);
    const bool is_linear = (ct->swizzle_mode == GFX11_SW_LINEAR);
    if (log_samples > 0u && (is_linear || ct->dcc_enabled)) {
        return gfx_fail(cb, EINVAL);
    }
    uint32_t mip0_width_m1 = 0u;
    if (is_linear) {
        if (ct->tile_swizzle != 0u) {
            return gfx_fail(cb, EINVAL);
        }
        if (ct->pitch_pixels < ct->width || ct->pitch_pixels > GFX11_MAX_DIM) {
            return gfx_fail(cb, EINVAL);
        }
        /* GFX11 linear pitch bytes must be a multiple of 256 (ac_descriptors.c:1411). */
        const uint64_t pitch_bytes = (uint64_t)ct->pitch_pixels * (uint64_t)bpe;
        if ((pitch_bytes & 0xFFu) != 0u) {
            return gfx_fail(cb, EINVAL);
        }
        mip0_width_m1 = ct->pitch_pixels - 1u;
    } else {
        /* Tiled GFX11 surface: custom pitch is linear-only (ac_descriptors.c:1411-1413).
         * GFX11 tile_swizzle is pipeBankXor << 2 (ac_surface.c:2443-2444) and fits in uint16_t. */
        if (ct->pitch_pixels > GFX11_MAX_DIM) {
            return gfx_fail(cb, EINVAL);
        }
        if (ct->tile_swizzle > 0xFFFFu || (ct->tile_swizzle & 0x3u) != 0u) {
            return gfx_fail(cb, EINVAL);
        }
        if (((cva >> 8) & (uint64_t)ct->tile_swizzle) != 0u) {
            return gfx_fail(cb, EINVAL);
        }
        mip0_width_m1 = ct->width - 1u;
    }

    uint32_t dcc_ctrl = GFX11_CB_FDCC_CTRL_MAX_UNCOMP_256B |
                        GFX11_CB_FDCC_CTRL_COMPRESS_DISABLE;
    uint32_t dcc_base = 0u;
    uint32_t dcc_base_ext = 0u;
    uint32_t dcc_pipe_aligned_bit = 0u;

    if (ct->dcc_enabled) {
        if (is_linear ||
            eff_max_mip > 0u ||
            ct->slice_start > 0u ||
            eff_slice_max > 0u ||
            !gfx_va_aligned_256(ct->dcc_meta_va) ||
            ct->dcc_meta_alignment < 256ull ||
            (ct->dcc_meta_alignment & (ct->dcc_meta_alignment - 1ull)) != 0ull ||
            ct->dcc_max_comp_block > 3u) {
            return gfx_fail(cb, EINVAL);
        }
        const uint64_t meta_cva = gfx11_canonical_va(ct->dcc_meta_va);
        const uint64_t dcc_align_mask_256 = (ct->dcc_meta_alignment - 1ull) >> 8;
        const uint32_t dcc_tile_swizzle =
            ct->tile_swizzle & (uint32_t)(dcc_align_mask_256 & 0xFFFFFFFFull);
        if (((meta_cva >> 8) & (uint64_t)dcc_tile_swizzle) != 0ull) {
            return gfx_fail(cb, EINVAL);
        }
        dcc_ctrl = GFX11_CB_DCC_CTRL_MAX_UNCOMP(2u) |
                   GFX11_CB_DCC_CTRL_MIN_COMP(1u) |
                   GFX11_CB_DCC_CTRL_MAX_COMP(ct->dcc_max_comp_block) |
                   (ct->dcc_independent_64b ? GFX11_CB_DCC_CTRL_INDEP_64B : 0u) |
                   (ct->dcc_independent_128b ? GFX11_CB_DCC_CTRL_INDEP_128B_GFX11 : 0u) |
                   GFX11_CB_DCC_CTRL_DISABLE_CONST_ENC_REG |
                   GFX11_CB_DCC_CTRL_FDCC_ENABLE;
        dcc_base = (uint32_t)(meta_cva >> 8) | dcc_tile_swizzle;
        dcc_base_ext = GFX11_CB_BASE_EXT_256B((uint32_t)(meta_cva >> 40));
        dcc_pipe_aligned_bit = ct->dcc_pipe_aligned ? GFX11_CB_ATTRIB3_DCC_PIPE_ALIGNED : 0u;
    }

    /* VIEW..DCC_CONTROL(6) + BASE(3) + BASE_EXT(3) + DCC_BASE(3) +
     * DCC_BASE_EXT(3) + ATTRIB2(3) + ATTRIB3(3) = 24 dw */
    rc = gfx_reserve(cb, 24u);
    if (rc != 0) {
        return rc;
    }

    const uint32_t blend_flags =
        (cb_num == GFX11_CB_NUM_UINT || cb_num == GFX11_CB_NUM_SINT) ? GFX11_CB_INFO_BLEND_BYPASS :
        (is_float ? GFX11_CB_INFO_ROUND_MODE : GFX11_CB_INFO_BLEND_CLAMP);
    const uint32_t cb_info =
        GFX11_CB_INFO_FORMAT(cb_fmt) |
        GFX11_CB_INFO_NUMBER_TYPE(cb_num) |
        GFX11_CB_INFO_COMP_SWAP(cb_swap) |
        GFX11_CB_INFO_SIMPLE_FLOAT |
        blend_flags;

    const uint32_t view_info_attr_dcc[4] = {
        GFX11_CB_VIEW_SLICE_START(ct->slice_start) |
            GFX11_CB_VIEW_SLICE_MAX(eff_slice_max) |
            GFX11_CB_VIEW_MIP_LEVEL(ct->mip_level),
        cb_info,
        GFX11_CB_ATTRIB_NUM_FRAGMENTS(log_samples) |
            ((sw == GFX11_SQ_SEL_1) ? GFX11_CB_ATTRIB_FORCE_DST_ALPHA_1 : 0u),
        dcc_ctrl,
    };
    const uint32_t attrib2 =
        GFX11_CB_ATTRIB2_MIP0_HEIGHT(ct->height - 1u) |
        GFX11_CB_ATTRIB2_MIP0_WIDTH(mip0_width_m1) |
        GFX11_CB_ATTRIB2_MAX_MIP(eff_max_mip);
    const uint32_t attrib3 =
        GFX11_CB_ATTRIB3_MIP0_DEPTH(0u) |
        GFX11_CB_ATTRIB3_COLOR_SW_MODE(ct->swizzle_mode) |
        GFX11_CB_ATTRIB3_RESOURCE_TYPE(GFX11_RSRC_TYPE_2D) |
        dcc_pipe_aligned_bit;

    /* ac_descriptors.c:1481,1489: CB_COLOR*_BASE = (va >> 8) | tile_swizzle.
     * Note: ct->epitch is GFX9-only (0x287A0 absent on GFX11, ac_descriptors.c:1540). */
    const uint32_t cb_base = (uint32_t)(cva >> 8) | ct->tile_swizzle;

    (void)pm4_emit_set_context_reg(cb, GFX11_REG_CB_COLOR_VIEW(mrt_idx), view_info_attr_dcc, 4u);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_BASE(mrt_idx), cb_base);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_BASE_EXT(mrt_idx),
                                     GFX11_CB_BASE_EXT_256B((uint32_t)(cva >> 40)));
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_DCC_BASE(mrt_idx), dcc_base);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_DCC_BASE_EXT(mrt_idx), dcc_base_ext);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_ATTRIB2(mrt_idx), attrib2);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_COLOR_ATTRIB3(mrt_idx), attrib3);
    return 0;
}

int pm4_emit_gfx11_color_target0(pm4_cmdbuf_t *cb,
                                 const gfx11_color_target_t *ct)
{
    return pm4_emit_gfx11_color_target_mrt(cb, 0u, ct);
}

/* --------------------------------------------------------------------------
 * NGG Vertex-as-GS state (GFX11)
 * Verified against radv_cmd_buffer.c:3061-3180, 3815-3840 & radv_shader.c:1818-1871.
 * Note: VGT_GS_ONCHIP_CNTL & VGT_GS_MODE were removed on GFX11;
 *       VGT_GS_OUT_PRIM_TYPE lives in UCONFIG space (0x30998) on GFX11.
 * -------------------------------------------------------------------------- */
static uint32_t gfx11_ngg_encode_rsrc3(const gfx11_ngg_state_t *gs)
{
    return (gs->pgm_rsrc3 != 0u)
               ? gs->pgm_rsrc3
               : (GFX11_RSRC3_GS_CU_EN(0xFFFFu) |
                  GFX11_RSRC3_GS_WAVE_LIMIT(0x3Fu));
}

static uint32_t gfx11_ngg_encode_stages(const gfx11_ngg_state_t *gs)
{
    return gs->is_mesh
        ? (GFX11_VGT_STAGES_GS_EN |
           GFX11_VGT_STAGES_GS_FAST_LAUNCH(2u) |
           GFX11_VGT_STAGES_PRIMGEN_EN |
           GFX11_VGT_STAGES_MAX_PRIMGRP_IN_WAVE(2u) |
           (gs->wave32 ? GFX11_VGT_STAGES_GS_W32_EN : 0u))
        : (GFX11_VGT_STAGES_ES_EN(GFX11_VGT_ES_STAGE_REAL) |
           GFX11_VGT_STAGES_PRIMGEN_EN |
           GFX11_VGT_STAGES_MAX_PRIMGRP_IN_WAVE(2u) |
           (gs->wave32 ? GFX11_VGT_STAGES_GS_W32_EN : 0u) |
           (gs->passthrough ? GFX11_VGT_STAGES_PRIMGEN_PASSTHRU_EN : 0u) |
           (gs->passthrough_no_msg ? GFX11_VGT_STAGES_PRIMGEN_PASSTHRU_NOMSG : 0u));
}

static void gfx11_ngg_encode_idx_pos(const gfx11_ngg_state_t *gs, uint32_t out[2])
{
    out[0] = (gs->spi_shader_idx_format != 0u) ? gs->spi_shader_idx_format
                                               : GFX11_SPI_IDX0_1COMP;
    out[1] = (gs->spi_shader_pos_format != 0u) ? gs->spi_shader_pos_format
                                               : GFX11_SPI_POS0_4COMP;
}

int pm4_emit_gfx11_ngg_state_diff(pm4_cmdbuf_t *cb, const gfx11_ngg_state_t *gs,
                                  const gfx11_ngg_state_t *prev)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (gs == NULL || !gfx_va_aligned_256(gs->pgm_va) ||
        gs->num_user_data > 16u || gs->max_vert_out > 0x7FFu ||
        gs->vgt_gs_out_prim_type > 0x3Fu) {
        return gfx_fail(cb, EINVAL);
    }

    const uint64_t pgm_cva = gfx11_canonical_va(gs->pgm_va);
    const uint32_t es_pgm[2] = {
        (uint32_t)(pgm_cva >> 8),
        (uint32_t)((pgm_cva >> 40) & 0xFFu),
    };
    const uint32_t gs_rsrc12[2] = { gs->pgm_rsrc1, gs->pgm_rsrc2 };
    const uint32_t rsrc3 = gfx11_ngg_encode_rsrc3(gs);
    const uint32_t stages = gfx11_ngg_encode_stages(gs);
    uint32_t idx_pos_fmt[2];
    gfx11_ngg_encode_idx_pos(gs, idx_pos_fmt);
    const uint32_t inst_cnt = gs->is_mesh ? GFX11_VGT_GS_INSTANCE_CNT_CNT(1u) : 0u;
    const uint32_t draw_payload =
        (gs->is_mesh && idx_pos_fmt[0] == GFX11_SPI_IDX0_2COMP)
            ? GFX11_VGT_DRAW_PAYLOAD_EN_PRIM
            : 0u;
    const uint32_t max_vert_out_reg = GFX11_VGT_GS_MAX_VERT_OUT(gs->max_vert_out);

    bool emit_pgm = true, emit_rsrc12 = true, emit_rsrc3 = true, emit_rsrc4 = true;
    bool emit_meshlet = gs->is_mesh;
    bool emit_ud = (gs->num_user_data > 0u);
    bool emit_stages = true, emit_mvo = true, emit_inst = true, emit_primid = true;
    bool emit_payload = true, emit_vs_out = true, emit_spi_vs = true, emit_idx_pos = true;
    bool emit_ge_max = true, emit_ge_sub = true;
    bool emit_ge_cntl = true, emit_ge_pc = true, emit_outprim = true;

    if (prev != NULL) {
        const uint64_t p_cva = gfx11_canonical_va(prev->pgm_va);
        const uint32_t p_rsrc3 = gfx11_ngg_encode_rsrc3(prev);
        const uint32_t p_stages = gfx11_ngg_encode_stages(prev);
        uint32_t p_idx_pos[2];
        gfx11_ngg_encode_idx_pos(prev, p_idx_pos);
        const uint32_t p_inst = prev->is_mesh ? GFX11_VGT_GS_INSTANCE_CNT_CNT(1u) : 0u;
        const uint32_t p_payload =
            (prev->is_mesh && p_idx_pos[0] == GFX11_SPI_IDX0_2COMP)
                ? GFX11_VGT_DRAW_PAYLOAD_EN_PRIM
                : 0u;

        emit_pgm = (p_cva != pgm_cva);
        emit_rsrc12 = (prev->pgm_rsrc1 != gs->pgm_rsrc1 || prev->pgm_rsrc2 != gs->pgm_rsrc2);
        emit_rsrc3 = (p_rsrc3 != rsrc3);
        emit_rsrc4 = (prev->pgm_rsrc4 != gs->pgm_rsrc4);
        emit_meshlet = gs->is_mesh &&
                       (!prev->is_mesh ||
                        prev->spi_shader_gs_meshlet_dim != gs->spi_shader_gs_meshlet_dim ||
                        prev->spi_shader_gs_meshlet_exp_alloc != gs->spi_shader_gs_meshlet_exp_alloc);
        emit_ud = (gs->num_user_data > 0u) &&
                  (prev->num_user_data != gs->num_user_data ||
                   memcmp(prev->user_data, gs->user_data,
                          (size_t)gs->num_user_data * sizeof(uint32_t)) != 0);

        emit_stages = (p_stages != stages);
        emit_mvo = (GFX11_VGT_GS_MAX_VERT_OUT(prev->max_vert_out) != max_vert_out_reg);
        emit_inst = (p_inst != inst_cnt);
        emit_primid = (prev->vgt_primitiveid_en != gs->vgt_primitiveid_en);
        emit_payload = (p_payload != draw_payload);
        emit_vs_out = (prev->pa_cl_vs_out_cntl != gs->pa_cl_vs_out_cntl);
        emit_spi_vs = (prev->spi_vs_out_config != gs->spi_vs_out_config);
        emit_idx_pos = (p_idx_pos[0] != idx_pos_fmt[0] || p_idx_pos[1] != idx_pos_fmt[1]);
        emit_ge_max = (prev->ge_max_output_per_subgroup != gs->ge_max_output_per_subgroup);
        emit_ge_sub = (prev->ge_ngg_subgrp_cntl != gs->ge_ngg_subgrp_cntl);

        emit_ge_cntl = (prev->ge_cntl != gs->ge_cntl);
        emit_ge_pc = (prev->ge_pc_alloc != gs->ge_pc_alloc);
        emit_outprim = (prev->vgt_gs_out_prim_type != gs->vgt_gs_out_prim_type);
    }

    const uint32_t need_dw =
        (emit_pgm ? 4u : 0u) + (emit_rsrc12 ? 4u : 0u) +
        (emit_rsrc3 ? 3u : 0u) + (emit_rsrc4 ? 3u : 0u) +
        (emit_meshlet ? 4u : 0u) + (emit_ud ? (2u + gs->num_user_data) : 0u) +
        (emit_stages ? 3u : 0u) + (emit_mvo ? 3u : 0u) +
        (emit_inst ? 3u : 0u) + (emit_primid ? 3u : 0u) +
        (emit_payload ? 3u : 0u) + (emit_vs_out ? 3u : 0u) +
        (emit_spi_vs ? 3u : 0u) + (emit_idx_pos ? 4u : 0u) +
        (emit_ge_max ? 3u : 0u) + (emit_ge_sub ? 3u : 0u) +
        (emit_ge_cntl ? 3u : 0u) + (emit_ge_pc ? 3u : 0u) +
        (emit_outprim ? 3u : 0u);
    if (need_dw == 0u) {
        return 0;
    }
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    /* On GFX10/GFX11 merged ES/GS (NGG) & Mesh (Fast-Launch-2), shader PC lives at
     * SPI_SHADER_PGM_LO/HI_ES (0xB320/0xB324), NOT 0xB220/0xB224 (radv_shader.c:2065). */
    if (emit_pgm) (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_PGM_LO_ES, es_pgm, 2u);
    if (emit_rsrc12) (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_PGM_RSRC1_GS, gs_rsrc12, 2u);
    if (emit_rsrc3) (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_RSRC3_GS, rsrc3);
    if (emit_rsrc4) (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_RSRC4_GS, gs->pgm_rsrc4);
    if (emit_meshlet) {
        const uint32_t meshlet_regs[2] = {
            gs->spi_shader_gs_meshlet_dim,
            gs->spi_shader_gs_meshlet_exp_alloc,
        };
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_GS_MESHLET_DIM, meshlet_regs, 2u);
    }
    if (emit_ud) {
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_DATA_GS_0,
                                  gs->user_data, gs->num_user_data);
    }

    if (emit_stages) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_SHADER_STAGES_EN, stages);
    if (emit_mvo) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_GS_MAX_VERT_OUT, max_vert_out_reg);
    if (emit_inst) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_GS_INSTANCE_CNT, inst_cnt);
    if (emit_primid) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_PRIMITIVEID_EN, gs->vgt_primitiveid_en);
    if (emit_payload) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_DRAW_PAYLOAD_CNTL, draw_payload);
    if (emit_vs_out) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_CL_VS_OUT_CNTL, gs->pa_cl_vs_out_cntl);
    if (emit_spi_vs) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SPI_VS_OUT_CONFIG, gs->spi_vs_out_config);
    if (emit_idx_pos) (void)pm4_emit_set_context_reg(cb, GFX11_REG_SPI_SHADER_IDX_FORMAT, idx_pos_fmt, 2u);
    if (emit_ge_max) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_GE_MAX_OUTPUT_PER_SUBGROUP, gs->ge_max_output_per_subgroup);
    if (emit_ge_sub) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_GE_NGG_SUBGRP_CNTL, gs->ge_ngg_subgrp_cntl);

    if (emit_ge_cntl) (void)pm4_emit_set_uconfig_reg_1(cb, GFX11_REG_GE_CNTL, gs->ge_cntl);
    if (emit_ge_pc) (void)pm4_emit_set_uconfig_reg_1(cb, GFX11_REG_GE_PC_ALLOC, gs->ge_pc_alloc);
    if (emit_outprim) (void)pm4_emit_set_uconfig_reg_1(cb, GFX11_REG_VGT_GS_OUT_PRIM_TYPE, gs->vgt_gs_out_prim_type);
    return 0;
}

int pm4_emit_gfx11_ngg_state(pm4_cmdbuf_t *cb, const gfx11_ngg_state_t *gs)
{
    return pm4_emit_gfx11_ngg_state_diff(cb, gs, NULL);
}

static uint32_t gfx11_compact_spi_shader_col_format(uint32_t col_fmt)
{
    /* Match Mesa radv_compact_spi_shader_col_format (radv_cmd_buffer.c:12320):
     * ac_nir_lower_ps_late compacts non-zero color exports into contiguous
     * SQ_EXP_MRT+0..N slots, so SPI_SHADER_COL_FORMAT must remove ZERO holes
     * while CB_SHADER_MASK preserves the uncompacted MRT attachment mapping. */
    uint32_t compacted = 0u;
    uint32_t out_idx = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        const uint32_t fmt = (col_fmt >> (i * 4u)) & 0xFu;
        if (fmt != 0u) {
            compacted |= fmt << (out_idx * 4u);
            out_idx++;
        }
    }
    return compacted;
}

/* --------------------------------------------------------------------------
 * Pixel Shader state (GFX11)
 * Verified against radv_cmd_buffer.c:3648-3735.
 * -------------------------------------------------------------------------- */
static uint32_t gfx11_ps_encode_rsrc3(const gfx11_ps_state_t *ps)
{
    return (ps->pgm_rsrc3 != 0u)
               ? ps->pgm_rsrc3
               : (GFX11_RSRC3_PS_CU_EN(0xFFFFu) |
                  GFX11_RSRC3_PS_WAVE_LIMIT(0x3Fu) |
                  GFX11_RSRC3_PS_LDS_GROUP_SIZE(1u));
}

int pm4_emit_gfx11_ps_state_diff(pm4_cmdbuf_t *cb, const gfx11_ps_state_t *ps,
                                 const gfx11_ps_state_t *prev)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (ps == NULL || !gfx_va_aligned_256(ps->pgm_va) ||
        ps->num_user_data > 16u || ps->num_ps_inputs > 32u ||
        ps->spi_shader_z_format > 15u) {
        return gfx_fail(cb, EINVAL);
    }

    const uint64_t pgm_cva = gfx11_canonical_va(ps->pgm_va);
    const uint32_t pgm_seq[4] = {
        (uint32_t)(pgm_cva >> 8),
        (uint32_t)((pgm_cva >> 40) & 0xFFu),
        ps->pgm_rsrc1,
        ps->pgm_rsrc2,
    };
    const uint32_t rsrc3 = gfx11_ps_encode_rsrc3(ps);
    const uint32_t input_ena_addr[2] = {
        ps->spi_ps_input_ena,
        ps->spi_ps_input_addr,
    };
    const uint32_t compacted_col_fmt =
        gfx11_compact_spi_shader_col_format(ps->spi_shader_col_format);
    const uint32_t z_col_fmt[2] = {
        ps->spi_shader_z_format,
        compacted_col_fmt,
    };

    bool emit_pgm = true, emit_rsrc3 = true, emit_rsrc4 = true;
    bool emit_ud = (ps->num_user_data > 0u);
    bool emit_ena_addr = true, emit_in_ctrl = true;
    bool emit_inputs = (ps->num_ps_inputs > 0u);
    bool emit_z_col = true, emit_cb_mask = true, emit_db_ctrl = true;
    bool emit_pa_sh = true, emit_pa_aa = true;

    if (prev != NULL) {
        const uint64_t p_cva = gfx11_canonical_va(prev->pgm_va);
        const uint32_t p_rsrc3 = gfx11_ps_encode_rsrc3(prev);
        const uint32_t p_compacted_col =
            gfx11_compact_spi_shader_col_format(prev->spi_shader_col_format);

        emit_pgm = (p_cva != pgm_cva ||
                    prev->pgm_rsrc1 != ps->pgm_rsrc1 ||
                    prev->pgm_rsrc2 != ps->pgm_rsrc2);
        emit_rsrc3 = (p_rsrc3 != rsrc3);
        emit_rsrc4 = (prev->pgm_rsrc4 != ps->pgm_rsrc4);
        emit_ud = (ps->num_user_data > 0u) &&
                  (prev->num_user_data != ps->num_user_data ||
                   memcmp(prev->user_data, ps->user_data,
                          (size_t)ps->num_user_data * sizeof(uint32_t)) != 0);

        emit_ena_addr = (prev->spi_ps_input_ena != ps->spi_ps_input_ena ||
                         prev->spi_ps_input_addr != ps->spi_ps_input_addr);
        emit_in_ctrl = (prev->spi_ps_in_control != ps->spi_ps_in_control);
        emit_inputs = (ps->num_ps_inputs > 0u) &&
                      (prev->num_ps_inputs < ps->num_ps_inputs ||
                       memcmp(prev->ps_input_cntl, ps->ps_input_cntl,
                              (size_t)ps->num_ps_inputs * sizeof(uint32_t)) != 0);
        emit_z_col = (prev->spi_shader_z_format != ps->spi_shader_z_format ||
                      p_compacted_col != compacted_col_fmt);
        emit_cb_mask = (prev->cb_shader_mask != ps->cb_shader_mask);
        emit_db_ctrl = (prev->db_shader_control != ps->db_shader_control);
        emit_pa_sh = (prev->pa_sc_shader_control != ps->pa_sc_shader_control);
        emit_pa_aa = (prev->pa_sc_aa_config != ps->pa_sc_aa_config);
    }

    const uint32_t need_dw =
        (emit_pgm ? 6u : 0u) + (emit_rsrc3 ? 3u : 0u) + (emit_rsrc4 ? 3u : 0u) +
        (emit_ud ? (2u + ps->num_user_data) : 0u) +
        (emit_ena_addr ? 4u : 0u) + (emit_in_ctrl ? 3u : 0u) +
        (emit_inputs ? (2u + ps->num_ps_inputs) : 0u) +
        (emit_z_col ? 4u : 0u) + (emit_cb_mask ? 3u : 0u) +
        (emit_db_ctrl ? 3u : 0u) + (emit_pa_sh ? 3u : 0u) +
        (emit_pa_aa ? 3u : 0u);
    if (need_dw == 0u) {
        return 0;
    }
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    if (emit_pgm) (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_PGM_LO_PS, pgm_seq, 4u);
    if (emit_rsrc3) (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_RSRC3_PS, rsrc3);
    if (emit_rsrc4) (void)pm4_emit_set_sh_reg_1(cb, GFX11_REG_SPI_SHADER_PGM_RSRC4_PS, ps->pgm_rsrc4);
    if (emit_ud) {
        (void)pm4_emit_set_sh_reg(cb, GFX11_REG_SPI_SHADER_USER_DATA_PS_0,
                                  ps->user_data, ps->num_user_data);
    }

    if (emit_ena_addr) (void)pm4_emit_set_context_reg(cb, GFX11_REG_SPI_PS_INPUT_ENA, input_ena_addr, 2u);
    if (emit_in_ctrl) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_SPI_PS_IN_CONTROL, ps->spi_ps_in_control);
    if (emit_inputs) {
        (void)pm4_emit_set_context_reg(cb, GFX11_REG_SPI_PS_INPUT_CNTL_0,
                                       ps->ps_input_cntl, ps->num_ps_inputs);
    }
    if (emit_z_col) (void)pm4_emit_set_context_reg(cb, GFX11_REG_SPI_SHADER_Z_FORMAT, z_col_fmt, 2u);
    if (emit_cb_mask) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_SHADER_MASK, ps->cb_shader_mask);
    if (emit_db_ctrl) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_SHADER_CONTROL, ps->db_shader_control);
    if (emit_pa_sh) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_SHADER_CONTROL, ps->pa_sc_shader_control);
    if (emit_pa_aa) (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_CONFIG, ps->pa_sc_aa_config);
    return 0;
}

int pm4_emit_gfx11_ps_state(pm4_cmdbuf_t *cb, const gfx11_ps_state_t *ps)
{
    return pm4_emit_gfx11_ps_state_diff(cb, ps, NULL);
}

/* On GFX9-GFX11, VGT_PRIMITIVE_TYPE (0x30908) MUST be written via
 * PKT3_SET_UCONFIG_REG_INDEX (0x7A) with index=1 so PFP executes it in lockstep
 * with DRAW_INDEX_AUTO / DRAW_INDEX_2 / DRAW_INDIRECT / DISPATCH_MESH
 * (Mesa radv_cmd_buffer.c:3496, 4342). Using PKT3_SET_UCONFIG_REG (0x79) routes
 * the write through ME asynchronously behind PFP and causes PFP/GE deadlocks
 * when primitive topologies change across draws or concurrent processes. */
static inline void gfx_put_vgt_primitive_type(pm4_cmdbuf_t *cb, uint32_t prim_type)
{
    const uint32_t prim_reg_dw =
        ((GFX11_REG_VGT_PRIMITIVE_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2) | (1u << 28);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_SET_UCONFIG_REG_INDEX, 1u, 0u));
    gfx_put(cb, prim_reg_dw);
    gfx_put(cb, prim_type);
}

/* --------------------------------------------------------------------------
 * Draw call (M13D: deduplicated *_ex emitters eliminate redundant context
 * rolls on VGT_MULTI_PRIM_IB_RESET_INDX and redundant PFP uconfig writes).
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_draw_index_auto_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                      uint32_t vertex_count,
                                      uint32_t instance_count,
                                      bool emit_prim_type,
                                      bool emit_num_instances)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (prim_type == 0u || prim_type > 28u ||
        vertex_count == 0u || instance_count == 0u) {
        return gfx_fail(cb, EINVAL);
    }

    const uint32_t need_dw =
        (emit_prim_type ? 3u : 0u) +
        (emit_num_instances ? 2u : 0u) +
        3u;
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }
    if (emit_prim_type) {
        gfx_put_vgt_primitive_type(cb, prim_type);
    }
    if (emit_num_instances) {
        gfx_put(cb, GFX11_PKT3(GFX11_PKT3_NUM_INSTANCES, 0u, 0u));
        gfx_put(cb, instance_count);
    }
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_DRAW_INDEX_AUTO, 1u, 0u));
    gfx_put(cb, vertex_count);
    gfx_put(cb, GFX11_DI_SRC_SEL_AUTO_INDEX);
    return 0;
}

int pm4_emit_gfx11_draw_index_auto(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                   uint32_t vertex_count,
                                   uint32_t instance_count)
{
    return pm4_emit_gfx11_draw_index_auto_ex(cb, prim_type, vertex_count,
                                             instance_count, true, true);
}

int pm4_emit_gfx11_draw_indexed_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                   bool is_u32, uint64_t index_va,
                                   uint32_t max_index_count,
                                   uint32_t index_count,
                                   uint32_t instance_count,
                                   bool emit_reset_indx,
                                   bool emit_prim_type,
                                   bool emit_index_type,
                                   bool emit_num_instances)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (prim_type == 0u || prim_type > 28u ||
        index_va == 0u ||
        index_count == 0u || instance_count == 0u ||
        max_index_count < index_count) {
        return gfx_fail(cb, EINVAL);
    }
    const uint64_t cva = gfx11_canonical_va(index_va);
    if (cva != index_va && (index_va >> 48) != 0u) {
        return gfx_fail(cb, EINVAL);
    }
    const uint64_t align_mask = is_u32 ? 3u : 1u;
    if ((cva & align_mask) != 0u) {
        return gfx_fail(cb, EINVAL);
    }

    const uint32_t need_dw =
        (emit_reset_indx ? 3u : 0u) +
        (emit_prim_type ? 3u : 0u) +
        (emit_index_type ? 3u : 0u) +
        (emit_num_instances ? 2u : 0u) +
        6u;
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    if (emit_reset_indx) {
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX,
                                         is_u32 ? 0xFFFFFFFFu : 0xFFFFu);
    }
    if (emit_prim_type) {
        gfx_put_vgt_primitive_type(cb, prim_type);
    }
    if (emit_index_type) {
        const uint32_t idx_reg_dw =
            ((GFX11_REG_VGT_INDEX_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2) | (2u << 28);
        gfx_put(cb, GFX11_PKT3(GFX11_PKT3_SET_UCONFIG_REG_INDEX, 1u, 0u));
        gfx_put(cb, idx_reg_dw);
        gfx_put(cb, is_u32 ? GFX11_VGT_INDEX_32 : GFX11_VGT_INDEX_16);
    }
    if (emit_num_instances) {
        gfx_put(cb, GFX11_PKT3(GFX11_PKT3_NUM_INSTANCES, 0u, 0u));
        gfx_put(cb, instance_count);
    }
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_DRAW_INDEX_2, 4u, 0u));
    gfx_put(cb, max_index_count);
    gfx_put(cb, (uint32_t)cva);
    gfx_put(cb, (uint32_t)(cva >> 32));
    gfx_put(cb, index_count);
    gfx_put(cb, GFX11_DI_SRC_SEL_DMA);
    return 0;
}

int pm4_emit_gfx11_draw_indexed(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                bool is_u32, uint64_t index_va,
                                uint32_t max_index_count,
                                uint32_t index_count,
                                uint32_t instance_count)
{
    return pm4_emit_gfx11_draw_indexed_ex(cb, prim_type, is_u32, index_va,
                                          max_index_count, index_count,
                                          instance_count,
                                          true, true, true, true);
}

static bool gfx_validate_base_sgpr_reg(uint32_t reg, uint32_t *off_out)
{
    if (reg == 0u) {
        *off_out = 0u;
        return true;
    }
    if (reg < GFX11_SH_REG_OFFSET || reg >= GFX11_SH_REG_END || (reg & 3u) != 0u) {
        return false;
    }
    *off_out = (reg - GFX11_SH_REG_OFFSET) >> 2;
    return true;
}

static bool gfx_resolve_legacy_base_sgprs(uint32_t vtx_base_sgpr_reg,
                                          bool has_base_instance,
                                          uint32_t *inst_base_sgpr_reg_out)
{
    *inst_base_sgpr_reg_out = 0u;
    if (vtx_base_sgpr_reg == 0u || !has_base_instance) {
        return true;
    }
    if (vtx_base_sgpr_reg < GFX11_SH_REG_OFFSET ||
        vtx_base_sgpr_reg >= (GFX11_SH_REG_END - 4u) ||
        (vtx_base_sgpr_reg & 3u) != 0u) {
        return false;
    }
    *inst_base_sgpr_reg_out = vtx_base_sgpr_reg + 4u;
    return true;
}

/* Indirect draw emitters (Mesa radv_cmd_buffer.c:5930-5938, 10946-10972, 11470-11478) */
int pm4_emit_gfx11_draw_indirect_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                    uint64_t indirect_va,
                                    uint32_t vtx_base_sgpr_reg,
                                    uint32_t inst_base_sgpr_reg)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    uint32_t vtx_off = 0u, inst_off = 0u;
    if (prim_type == 0u || prim_type > 28u ||
        !gfx_va_range_ok(indirect_va, 16u) || (indirect_va & 3u) != 0u ||
        !gfx_validate_base_sgpr_reg(vtx_base_sgpr_reg, &vtx_off) ||
        !gfx_validate_base_sgpr_reg(inst_base_sgpr_reg, &inst_off)) {
        return gfx_fail(cb, EINVAL);
    }

    /* SET_UCONFIG_REG_INDEX(VGT_PRIMITIVE_TYPE)(3) + PKT3_SET_BASE(4) + PKT3_DRAW_INDIRECT(5) = 12 dw */
    rc = gfx_reserve(cb, 12u);
    if (rc != 0) {
        return rc;
    }

    const uint64_t ind_cva = gfx11_canonical_va(indirect_va);
    gfx_put_vgt_primitive_type(cb, prim_type);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_SET_BASE, 2u, 0u));
    gfx_put(cb, 1u);
    gfx_put(cb, (uint32_t)ind_cva);
    gfx_put(cb, (uint32_t)(ind_cva >> 32));
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_DRAW_INDIRECT, 3u, 0u));
    gfx_put(cb, 0u);
    gfx_put(cb, vtx_off);
    gfx_put(cb, inst_off);
    gfx_put(cb, GFX11_DI_SRC_SEL_AUTO_INDEX);
    return 0;
}

int pm4_emit_gfx11_draw_indexed_indirect_ex(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                            bool is_u32, uint64_t index_va,
                                            uint32_t max_index_count,
                                            uint64_t indirect_va,
                                            uint32_t vtx_base_sgpr_reg,
                                            uint32_t inst_base_sgpr_reg)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    uint32_t vtx_off = 0u, inst_off = 0u;
    const uint64_t idx_align_mask = is_u32 ? 3u : 1u;
    if (prim_type == 0u || prim_type > 28u ||
        !gfx_va_canonical_ok(index_va) || (index_va & idx_align_mask) != 0u ||
        !gfx_va_range_ok(indirect_va, 20u) || (indirect_va & 3u) != 0u ||
        !gfx_validate_base_sgpr_reg(vtx_base_sgpr_reg, &vtx_off) ||
        !gfx_validate_base_sgpr_reg(inst_base_sgpr_reg, &inst_off)) {
        return gfx_fail(cb, EINVAL);
    }

    /* VGT_MULTI_PRIM_IB_RESET_INDX(3) + VGT_PRIMITIVE_TYPE(3) +
     * SET_UCONFIG_REG_INDEX(VGT_INDEX_TYPE)(3) + PKT3_INDEX_BASE(3) +
     * PKT3_INDEX_BUFFER_SIZE(2) + PKT3_SET_BASE(4) + PKT3_DRAW_INDEX_INDIRECT(5) = 23 dw */
    rc = gfx_reserve(cb, 23u);
    if (rc != 0) {
        return rc;
    }

    const uint64_t idx_cva = gfx11_canonical_va(index_va);
    const uint64_t ind_cva = gfx11_canonical_va(indirect_va);
    const uint32_t idx_reg_dw =
        ((GFX11_REG_VGT_INDEX_TYPE - GFX11_UCONFIG_REG_OFFSET) >> 2) | (2u << 28);

    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX,
                                     is_u32 ? 0xFFFFFFFFu : 0xFFFFu);
    gfx_put_vgt_primitive_type(cb, prim_type);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_SET_UCONFIG_REG_INDEX, 1u, 0u));
    gfx_put(cb, idx_reg_dw);
    gfx_put(cb, is_u32 ? GFX11_VGT_INDEX_32 : GFX11_VGT_INDEX_16);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_INDEX_BASE, 1u, 0u));
    gfx_put(cb, (uint32_t)idx_cva);
    gfx_put(cb, (uint32_t)(idx_cva >> 32));
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_INDEX_BUFFER_SIZE, 0u, 0u));
    gfx_put(cb, max_index_count);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_SET_BASE, 2u, 0u));
    gfx_put(cb, 1u);
    gfx_put(cb, (uint32_t)ind_cva);
    gfx_put(cb, (uint32_t)(ind_cva >> 32));
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_DRAW_INDEX_INDIRECT, 3u, 0u));
    gfx_put(cb, 0u);
    gfx_put(cb, vtx_off);
    gfx_put(cb, inst_off);
    gfx_put(cb, GFX11_DI_SRC_SEL_DMA);
    return 0;
}

int pm4_emit_gfx11_dispatch_mesh_direct(pm4_cmdbuf_t *cb,
                                        uint32_t grid_x,
                                        uint32_t grid_y,
                                        uint32_t grid_z)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (grid_x == 0u || grid_y == 0u || grid_z == 0u) {
        return 0;
    }
    /* SET_UCONFIG_REG_INDEX(VGT_PRIMITIVE_TYPE)(3) + PKT3_DISPATCH_MESH_DIRECT(5) = 8 dw */
    rc = gfx_reserve(cb, 8u);
    if (rc != 0) {
        return rc;
    }
    gfx_put_vgt_primitive_type(cb, GFX11_PRIM_POINTLIST);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_DISPATCH_MESH_DIRECT, 3u, 0u));
    gfx_put(cb, grid_x);
    gfx_put(cb, grid_y);
    gfx_put(cb, grid_z);
    gfx_put(cb, GFX11_DI_SRC_SEL_AUTO_INDEX);
    return 0;
}

int pm4_emit_gfx11_dispatch_mesh_indirect(pm4_cmdbuf_t *cb,
                                          uint64_t indirect_va,
                                          uint32_t xyz_dim_sgpr_reg)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    uint32_t xyz_off = 0u;
    if (!gfx_va_range_ok(indirect_va, 12u) || (indirect_va & 3u) != 0u ||
        !gfx_validate_base_sgpr_reg(xyz_dim_sgpr_reg, &xyz_off)) {
        return gfx_fail(cb, EINVAL);
    }
    /* SET_UCONFIG_REG_INDEX(VGT_PRIMITIVE_TYPE)(3) + PKT3_SET_BASE(4) + PKT3_DISPATCH_MESH_INDIRECT_MULTI(9) = 16 dw */
    rc = gfx_reserve(cb, 16u);
    if (rc != 0) {
        return rc;
    }
    const uint64_t ind_cva = gfx11_canonical_va(indirect_va);
    const uint32_t xyz_en = (xyz_dim_sgpr_reg != 0u) ? 1u : 0u;
    gfx_put_vgt_primitive_type(cb, GFX11_PRIM_POINTLIST);
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_SET_BASE, 2u, 0u));
    gfx_put(cb, 1u);
    gfx_put(cb, (uint32_t)ind_cva);
    gfx_put(cb, (uint32_t)(ind_cva >> 32));
    gfx_put(cb, GFX11_PKT3(GFX11_PKT3_DISPATCH_MESH_INDIRECT_MULTI, 7u, 0u) | (1u << 2));
    gfx_put(cb, 0u); /* data_offset */
    gfx_put(cb, xyz_off & 0xFFFFu); /* XYZ_DIM_REG */
    gfx_put(cb, (xyz_en << 28)); /* XYZ_DIM_ENABLE, MODE1_ENABLE=0 (GFX11 fast_launch=2) */
    gfx_put(cb, 1u); /* draw_count */
    gfx_put(cb, 0u); /* count_va lo */
    gfx_put(cb, 0u); /* count_va hi */
    gfx_put(cb, 12u); /* stride */
    gfx_put(cb, GFX11_DI_SRC_SEL_AUTO_INDEX);
    return 0;
}

int pm4_emit_gfx11_draw_indirect(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                 uint64_t indirect_va,
                                 uint32_t vtx_base_sgpr_reg,
                                 bool has_base_instance)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    uint32_t inst_base_sgpr_reg = 0u;
    if (!gfx_resolve_legacy_base_sgprs(vtx_base_sgpr_reg, has_base_instance,
                                       &inst_base_sgpr_reg)) {
        return gfx_fail(cb, EINVAL);
    }
    return pm4_emit_gfx11_draw_indirect_ex(cb, prim_type, indirect_va,
                                           vtx_base_sgpr_reg,
                                           inst_base_sgpr_reg);
}

int pm4_emit_gfx11_draw_indexed_indirect(pm4_cmdbuf_t *cb, uint32_t prim_type,
                                         bool is_u32, uint64_t index_va,
                                         uint32_t max_index_count,
                                         uint64_t indirect_va,
                                         uint32_t vtx_base_sgpr_reg,
                                         bool has_base_instance)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    uint32_t inst_base_sgpr_reg = 0u;
    if (!gfx_resolve_legacy_base_sgprs(vtx_base_sgpr_reg, has_base_instance,
                                       &inst_base_sgpr_reg)) {
        return gfx_fail(cb, EINVAL);
    }
    return pm4_emit_gfx11_draw_indexed_indirect_ex(cb, prim_type, is_u32,
                                                   index_va, max_index_count,
                                                   indirect_va,
                                                   vtx_base_sgpr_reg,
                                                   inst_base_sgpr_reg);
}

/* --------------------------------------------------------------------------
 * Blend state (MRT0)
 * -------------------------------------------------------------------------- */
static bool gfx_blend_valid(const gfx11_blend_state_t *bs)
{
    if (!bs->enable) {
        return true;
    }
    return bs->src_rgb <= GFX11_BLEND_INV_CONSTANT_ALPHA &&
           bs->dst_rgb <= GFX11_BLEND_INV_CONSTANT_ALPHA &&
           bs->src_a   <= GFX11_BLEND_INV_CONSTANT_ALPHA &&
           bs->dst_a   <= GFX11_BLEND_INV_CONSTANT_ALPHA &&
           bs->op_rgb  <= GFX11_COMB_REVSUB &&
           bs->op_a    <= GFX11_COMB_REVSUB;
}

static uint32_t gfx_blend_ctrl_word(const gfx11_blend_state_t *bs)
{
    if (!bs->enable) {
        return 0u;
    }
    return GFX11_CB_BLEND_COLOR_SRCBLEND(bs->src_rgb) |
           GFX11_CB_BLEND_COLOR_COMB_FCN(bs->op_rgb) |
           GFX11_CB_BLEND_COLOR_DESTBLEND(bs->dst_rgb) |
           GFX11_CB_BLEND_ALPHA_SRCBLEND(bs->src_a) |
           GFX11_CB_BLEND_ALPHA_COMB_FCN(bs->op_a) |
           GFX11_CB_BLEND_ALPHA_DESTBLEND(bs->dst_a) |
           GFX11_CB_BLEND_SEPARATE_ALPHA_BLEND |
           GFX11_CB_BLEND_ENABLE |
           GFX11_CB_BLEND_DISABLE_ROP3;
}

int pm4_emit_gfx11_blend_state_mrt(pm4_cmdbuf_t *cb,
                                   const gfx11_blend_state_t *bs,
                                   uint32_t num_mrts)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (bs == NULL || num_mrts == 0u || num_mrts > 8u) {
        return gfx_fail(cb, EINVAL);
    }

    uint32_t target_mask = 0u;
    uint32_t blend_ctrl[8] = { 0u };
    uint32_t blend_opt[8] = { 0u };
    int const_idx = -1;

    for (uint32_t i = 0u; i < num_mrts; ++i) {
        if (!gfx_blend_valid(&bs[i])) {
            return gfx_fail(cb, EINVAL);
        }
        target_mask |= (uint32_t)(bs[i].write_mask & 0xFu) << (i * 4u);
        blend_ctrl[i] = gfx_blend_ctrl_word(&bs[i]);
        blend_opt[i] = (bs[i].enable || bs[i].force_opt_none)
                           ? GFX11_SX_MRT_BLEND_OPT_NONE
                           : GFX11_SX_MRT_BLEND_OPT_DISABLED;
        if (const_idx < 0 && bs[i].emit_const_color) {
            const_idx = (int)i;
        }
    }

    /* CB_TARGET_MASK(3) + CB_BLEND0..N-1(2+N) + SX_MRT0..N-1_BLEND_OPT(2+N) + optional const(6) */
    const uint32_t need_dw = 3u + (2u + num_mrts) + (2u + num_mrts) +
                             ((const_idx >= 0) ? 6u : 0u);
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_CB_TARGET_MASK, target_mask);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_CB_BLEND0_CONTROL, blend_ctrl, num_mrts);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_SX_MRT0_BLEND_OPT, blend_opt, num_mrts);
    if (const_idx >= 0) {
        const uint32_t rgba[4] = {
            gfx_fui(bs[const_idx].const_color[0]),
            gfx_fui(bs[const_idx].const_color[1]),
            gfx_fui(bs[const_idx].const_color[2]),
            gfx_fui(bs[const_idx].const_color[3]),
        };
        (void)pm4_emit_set_context_reg(cb, GFX11_REG_CB_BLEND_RED, rgba, 4u);
    }
    return 0;
}

int pm4_emit_gfx11_blend_state(pm4_cmdbuf_t *cb,
                               const gfx11_blend_state_t *bs)
{
    return pm4_emit_gfx11_blend_state_mrt(cb, bs, 1u);
}

/* --------------------------------------------------------------------------
 * RB+ SX downconvert & blend-opt state (MRT 0..7)
 * Matches Mesa ac_set_sx_downconvert_state_for_mrt (ac_formats.c:805-933).
 * Note: V_028714_SPI_SHADER_FP16_ABGR is 4u (GFX11_SPI_COL0_FP16_ABGR).
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_rbplus_state_mrt(pm4_cmdbuf_t *cb,
                                    const gfx11_rbplus_mrt_t *mrts,
                                    uint32_t num_mrts,
                                    uint32_t spi_col_fmt)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (mrts == NULL || num_mrts == 0u || num_mrts > 8u) {
        return gfx_fail(cb, EINVAL);
    }

    uint32_t sx_downconvert = 0u;
    uint32_t sx_eps = 0u;
    uint32_t sx_ctrl = 0u;

    /* Dual-source blending (MRT0 + MRT1 export on single color target, Mesa ac_formats.c:835). */
    const bool dual_src = (num_mrts == 1u && mrts[0].has_rt && ((spi_col_fmt >> 4) & 0xFu) != 0u);
    const uint32_t eff_mrts = dual_src ? 2u : num_mrts;

    for (uint32_t i = 0u; i < eff_mrts; ++i) {
        const gfx11_rbplus_mrt_t *m = &mrts[dual_src ? 0u : i];
        uint32_t dc = GFX11_SX_RT_EXPORT_NO_CONVERSION;
        uint32_t eps = GFX11_SX_EPSILON_EXACT;
        uint32_t ctrl = 0u;

        if (!m->has_rt) {
            dc = GFX11_SX_RT_EXPORT_32_R;
        } else {
            uint32_t bpe = 0u, cb_fmt = 0u, cb_num = 0u, cb_swap = 0u;
            uint32_t img_fmt = 0u, sx = 0u, sy = 0u, sz = 0u, sw = 0u, bc = 0u;
            bool is_float = false;
            if (!gfx_format_info(m->format, &bpe, &cb_fmt, &cb_num, &cb_swap,
                                 &img_fmt, &sx, &sy, &sz, &sw, &bc, &is_float) ||
                cb_fmt == GFX11_CB_FMT_INVALID) {
                return gfx_fail(cb, EINVAL);
            }

            const uint32_t spi_mrt = (spi_col_fmt >> (i * 4u)) & 0xFu;
            if (spi_mrt == GFX11_SPI_COL0_FP16_ABGR) {
                switch (cb_fmt) {
                case GFX11_CB_FMT_8:
                case GFX11_CB_FMT_8_8:
                case GFX11_CB_FMT_8_8_8_8:
                    dc = GFX11_SX_RT_EXPORT_8_8_8_8;
                    if (cb_num != GFX11_CB_NUM_SRGB) {
                        eps = GFX11_SX_EPSILON_8BIT_0_5;
                    }
                    break;
                case GFX11_CB_FMT_10_11_11:
                    dc = GFX11_SX_RT_EXPORT_10_11_11;
                    break;
                case GFX11_CB_FMT_2_10_10_10:
                    dc = GFX11_SX_RT_EXPORT_2_10_10_10;
                    eps = GFX11_SX_EPSILON_10BIT_0_5;
                    break;
                case GFX11_CB_FMT_16:
                case GFX11_CB_FMT_16_16:
                    dc = GFX11_SX_RT_EXPORT_16_16_GR;
                    break;
                case GFX11_CB_FMT_16_16_16_16:
                    dc = GFX11_SX_RT_EXPORT_NO_CONVERSION;
                    break;
                default:
                    break;
                }
            }

            if (spi_mrt == GFX11_SPI_COL0_ZERO) {
                ctrl = GFX11_SX_OPT_CTRL_MRT_COLOR_DISABLE(i) |
                       GFX11_SX_OPT_CTRL_MRT_ALPHA_DISABLE(i);
            } else {
                if ((m->write_mask & 0x7u) == 0u) {
                    ctrl |= GFX11_SX_OPT_CTRL_MRT_COLOR_DISABLE(i);
                }
                if ((m->write_mask & 0x8u) == 0u) {
                    ctrl |= GFX11_SX_OPT_CTRL_MRT_ALPHA_DISABLE(i);
                }
            }
        }

        sx_downconvert |= GFX11_SX_RT_EXPORT_MRT(i, dc);
        sx_eps |= GFX11_SX_EPSILON_MRT(i, eps);
        sx_ctrl |= ctrl;
    }

    if (sx_downconvert == 0u) {
        sx_downconvert = GFX11_SX_RT_EXPORT_32_R;
    }

    /* SX_PS_DOWNCONVERT(0x28754), SX_BLEND_OPT_EPSILON(0x28758),
     * SX_BLEND_OPT_CONTROL(0x2875C) = 3 consecutive regs = 5 dw. */
    rc = gfx_reserve(cb, 5u);
    if (rc != 0) {
        return rc;
    }

    const uint32_t vals[3] = { sx_downconvert, sx_eps, sx_ctrl };
    return pm4_emit_set_context_reg(cb, GFX11_REG_SX_PS_DOWNCONVERT, vals, 3u);
}

int pm4_emit_gfx11_rbplus_state(pm4_cmdbuf_t *cb, bool has_rt,
                                gfx11_color_format_t fmt,
                                uint32_t spi_col_fmt, uint8_t write_mask)
{
    const gfx11_rbplus_mrt_t mrt0 = {
        .has_rt     = has_rt,
        .format     = fmt,
        .write_mask = write_mask,
    };
    return pm4_emit_gfx11_rbplus_state_mrt(cb, &mrt0, 1u, spi_col_fmt & 0xFu);
}

/* --------------------------------------------------------------------------
 * MSAA rasterizer / sample locations state (1x / 2x / 4x)
 * Verified against Mesa radv_device.c:949-1060 & radv_cmd_buffer.c:12726-12831.
 * -------------------------------------------------------------------------- */
uint32_t gfx11_pa_sc_aa_config_for_samples_ex(uint32_t samples,
                                              const ninpia_custom_msaa_t *custom)
{
    uint32_t log_s = 0u;
    uint32_t max_dist = 0u;
    switch (samples) {
    case 2u:
        log_s = 1u;
        max_dist = 4u;
        break;
    case 4u:
        log_s = 2u;
        max_dist = 6u;
        break;
    case 8u:
        log_s = 3u;
        max_dist = 7u;
        break;
    case 1u:
        if (custom && custom->sample_count == 1u && custom->max_sample_dist > 0u) {
            return GFX11_PA_SC_AA_MAX_SAMPLE_DIST(custom->max_sample_dist) |
                   GFX11_PA_SC_AA_COVERED_CENTROID_IS_CENTER;
        }
        return 0u;
    default:
        return 0u;
    }
    if (custom && custom->sample_count == samples) {
        max_dist = custom->max_sample_dist;
    }
    return GFX11_PA_SC_AA_MSAA_NUM_SAMPLES(log_s) |
           GFX11_PA_SC_AA_MSAA_EXPOSED_SAMPLES(log_s) |
           GFX11_PA_SC_AA_MAX_SAMPLE_DIST(max_dist) |
           GFX11_PA_SC_AA_COVERED_CENTROID_IS_CENTER;
}

uint32_t gfx11_pa_sc_aa_config_for_samples(uint32_t samples)
{
    return gfx11_pa_sc_aa_config_for_samples_ex(samples, NULL);
}

int pm4_emit_gfx11_msaa_state_ex(pm4_cmdbuf_t *cb,
                                 uint32_t samples,
                                 const ninpia_custom_msaa_t *custom)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }

    uint32_t log_s = 0u;
    uint32_t sample_locs0 = GFX11_SAMPLE_LOCS_1X;
    uint32_t sample_locs1 = 0u;
    uint64_t centroid_prio = GFX11_CENTROID_PRIORITY_1X;

    switch (samples) {
    case 1u:
        log_s = 0u;
        sample_locs0 = GFX11_SAMPLE_LOCS_1X;
        centroid_prio = GFX11_CENTROID_PRIORITY_1X;
        break;
    case 2u:
        log_s = 1u;
        sample_locs0 = GFX11_SAMPLE_LOCS_2X;
        centroid_prio = GFX11_CENTROID_PRIORITY_2X;
        break;
    case 4u:
        log_s = 2u;
        sample_locs0 = GFX11_SAMPLE_LOCS_4X;
        centroid_prio = GFX11_CENTROID_PRIORITY_4X;
        break;
    case 8u:
        log_s = 3u;
        sample_locs0 = GFX11_SAMPLE_LOCS_8X_0;
        sample_locs1 = GFX11_SAMPLE_LOCS_8X_1;
        centroid_prio = GFX11_CENTROID_PRIORITY_8X;
        break;
    default:
        return gfx_fail(cb, EINVAL);
    }

    const bool use_custom = (custom != NULL && custom->sample_count == samples);
    if (use_custom) {
        sample_locs0 = custom->sample_locs[0];
        sample_locs1 = custom->sample_locs[1];
        centroid_prio = custom->centroid_prio;
    }

    const bool msaa_en = (samples > 1u) || (use_custom && custom->max_sample_dist > 0u);
    const uint32_t pa_sc_mode_cntl_0 =
        GFX11_SC_MODE0_ALTERNATE_RBS_PER_TILE |
        GFX11_SC_MODE0_VPORT_SCISSOR_ENABLE |
        (msaa_en ? GFX11_SC_MODE0_MSAA_ENABLE : 0u);
    const uint32_t pa_sc_aa_config = gfx11_pa_sc_aa_config_for_samples_ex(samples, use_custom ? custom : NULL);
    const uint32_t db_eqaa = (samples > 1u) ?
        (GFX11_DB_EQAA_MAX_ANCHOR_SAMPLES(log_s) |
         GFX11_DB_EQAA_MASK_EXPORT_NUM_SAMPLES(log_s) |
         GFX11_DB_EQAA_ALPHA_TO_MASK_NUM_SAMPLES(log_s)) : 0u;
    const uint32_t prim_filter =
        GFX11_PRIM_FILTER_XMAX_RIGHT_EXCLUSION |
        GFX11_PRIM_FILTER_YMAX_BOTTOM_EXCLUSION;
    const uint32_t centroid_seq[2] = {
        (uint32_t)centroid_prio,
        (uint32_t)(centroid_prio >> 32),
    };

    const uint32_t need_dw = (samples == 8u) ? 32u : 28u;
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_MODE_CNTL_0, pa_sc_mode_cntl_0);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_CONFIG, pa_sc_aa_config);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_EQAA, db_eqaa);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SU_PRIM_FILTER_CNTL, prim_filter);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_CENTROID_PRIORITY_0, centroid_seq, 2u);
    if (samples == 8u) {
        const uint32_t locs8[14] = {
            sample_locs0, sample_locs1, 0u, 0u,
            sample_locs0, sample_locs1, 0u, 0u,
            sample_locs0, sample_locs1, 0u, 0u,
            sample_locs0, sample_locs1,
        };
        (void)pm4_emit_set_context_reg(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0_0, locs8, 14u);
    } else {
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0_0, sample_locs0);
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y0_0, sample_locs0);
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y1_0, sample_locs0);
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y1_0, sample_locs0);
    }
    return 0;
}

int pm4_emit_gfx11_msaa_state(pm4_cmdbuf_t *cb, uint32_t samples)
{
    return pm4_emit_gfx11_msaa_state_ex(cb, samples, NULL);
}

/* --------------------------------------------------------------------------
 * Depth/Stencil target (GFX11, no HTILE)
 * Verified against ac_descriptors.c:1013-1051 & radv_cmd_buffer.c:4847-4876.
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_depth_target(pm4_cmdbuf_t *cb,
                                const gfx11_depth_target_t *dt)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (dt == NULL) {
        return gfx_fail(cb, EINVAL);
    }

    const uint32_t rc_no_compress =
        GFX11_DB_RC_STENCIL_COMPRESS_DISABLE | GFX11_DB_RC_DEPTH_COMPRESS_DISABLE;

    if (dt->z_format == GFX11_DB_Z_INVALID &&
        dt->s_format == GFX11_DB_STENCIL_INVALID) {
        /* Unbind: DB_RENDER_CONTROL(3) + DB_Z_INFO/DB_STENCIL_INFO(4) = 7 dw */
        rc = gfx_reserve(cb, 7u);
        if (rc != 0) {
            return rc;
        }
        const uint32_t zeros[2] = { 0u, 0u };
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RENDER_CONTROL,
                                         rc_no_compress);
        (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_Z_INFO, zeros, 2u);
        return 0;
    }

    if (dt->z_format > GFX11_DB_Z_32_FLOAT ||
        dt->s_format > GFX11_DB_STENCIL_8 ||
        dt->z_swizzle_mode > 31u || dt->s_swizzle_mode > 31u) {
        return gfx_fail(cb, EINVAL);
    }
    if (dt->width == 0u || dt->height == 0u ||
        dt->width > GFX11_MAX_DIM || dt->height > GFX11_MAX_DIM) {
        return gfx_fail(cb, EINVAL);
    }
    uint32_t log_samples = 0u;
    if (!gfx_samples_to_log2(dt->num_samples, &log_samples)) {
        return gfx_fail(cb, EINVAL);
    }
    if (dt->mip_level > 14u || dt->slice_start > 0x1FFFu) {
        return gfx_fail(cb, EINVAL);
    }
    const uint32_t eff_max_mip = (dt->max_mip != 0u) ? dt->max_mip : dt->mip_level;
    if (eff_max_mip < dt->mip_level || eff_max_mip > 14u) {
        return gfx_fail(cb, EINVAL);
    }
    const uint32_t eff_slice_max = (dt->slice_max != 0u) ? dt->slice_max : dt->slice_start;
    if (eff_slice_max < dt->slice_start || eff_slice_max > 0x1FFFu) {
        return gfx_fail(cb, EINVAL);
    }

    uint32_t z_lo = 0u, z_hi = 0u;
    if (dt->z_format != GFX11_DB_Z_INVALID) {
        if (!gfx_va_aligned_256(dt->z_va)) {
            return gfx_fail(cb, EINVAL);
        }
        const uint64_t z_cva = gfx11_canonical_va(dt->z_va);
        z_lo = (uint32_t)(z_cva >> 8);
        z_hi = GFX11_DB_BASE_HI((uint32_t)(z_cva >> 40));
    }

    uint32_t s_lo = 0u, s_hi = 0u;
    if (dt->s_format != GFX11_DB_STENCIL_INVALID) {
        if (!gfx_va_aligned_256(dt->s_va)) {
            return gfx_fail(cb, EINVAL);
        }
        const uint64_t s_cva = gfx11_canonical_va(dt->s_va);
        s_lo = (uint32_t)(s_cva >> 8);
        s_hi = GFX11_DB_BASE_HI((uint32_t)(s_cva >> 40));
    }

    uint32_t htile_lo = 0u, htile_hi = 0u;
    if (dt->htile_enabled) {
        if (dt->z_format == GFX11_DB_Z_INVALID || !gfx_va_aligned_256(dt->htile_va)) {
            return gfx_fail(cb, EINVAL);
        }
        const uint64_t h_cva = gfx11_canonical_va(dt->htile_va);
        htile_lo = (uint32_t)(h_cva >> 8);
        htile_hi = GFX11_DB_BASE_HI((uint32_t)(h_cva >> 40));
    }

    /* Base: DB_RENDER_CONTROL(3) + DB_DEPTH_VIEW(3) + DB_HTILE_DATA_BASE(3) +
     *       DB_DEPTH_SIZE_XY(3) + DB_HTILE_SURFACE(3) +
     *       DB_Z_INFO..DB_STENCIL_WRITE_BASE(8) +
     *       DB_Z_READ_BASE_HI..DB_HTILE_DATA_BASE_HI(7) = 30 dw.
     * With HTILE: + DB_RENDER_OVERRIDE2(3) + DB_STENCIL_CLEAR..DB_DEPTH_CLEAR(4) = 37 dw. */
    const uint32_t need_dw = dt->htile_enabled ? 37u : 30u;
    rc = gfx_reserve(cb, need_dw);
    if (rc != 0) {
        return rc;
    }

    uint32_t db_rc = rc_no_compress;
    uint32_t z_info =
        GFX11_DB_Z_INFO_FORMAT(dt->z_format) |
        GFX11_DB_Z_INFO_NUM_SAMPLES(log_samples) |
        GFX11_DB_Z_INFO_SW_MODE(dt->z_swizzle_mode) |
        GFX11_DB_Z_INFO_MAXMIP(eff_max_mip) |
        GFX11_DB_Z_INFO_ITERATE_256(1u);
    uint32_t s_info =
        GFX11_DB_S_INFO_FORMAT(dt->s_format) |
        GFX11_DB_S_INFO_SW_MODE(dt->s_swizzle_mode) |
        GFX11_DB_S_INFO_ITERATE_256(1u);
    uint32_t htile_surf = 0u;

    if (dt->htile_enabled) {
        const uint32_t eff_samples = (dt->num_samples == 0u) ? 1u : dt->num_samples;
        db_rc = GFX11_DB_RC_STENCIL_COMPRESS_DISABLE |
                GFX11_DB_RC_MAX_ALLOWED_TILES_IN_WAVE(ninpia_htile_max_tiles_in_wave(eff_samples));
        if (dt->htile_decompress) {
            db_rc |= GFX11_DB_RC_DEPTH_COMPRESS_DISABLE;
        }
        z_info |= GFX11_DB_Z_INFO_TILE_SURFACE_ENABLE |
                  GFX11_DB_Z_INFO_ZRANGE_PRECISION |
                  GFX11_DB_Z_INFO_ALLOW_EXPCLEAR |
                  GFX11_DB_Z_INFO_DECOMPRESS_ON_N_ZPLANES(15u);
        s_info |= GFX11_DB_S_INFO_TILE_STENCIL_DISABLE;
        htile_surf = GFX11_DB_HTILE_SURFACE_DEFAULT;
    }

    const uint32_t db_view =
        GFX11_DB_VIEW_SLICE_START(dt->slice_start) |
        GFX11_DB_VIEW_SLICE_START_HI(dt->slice_start >> 11) |
        GFX11_DB_VIEW_SLICE_MAX(eff_slice_max) |
        GFX11_DB_VIEW_SLICE_MAX_HI(eff_slice_max >> 11) |
        GFX11_DB_VIEW_MIPID(dt->mip_level) |
        (dt->z_read_only ? GFX11_DB_VIEW_Z_READ_ONLY : 0u) |
        (dt->s_read_only ? GFX11_DB_VIEW_STENCIL_READ_ONLY : 0u);
    const uint32_t db_size_xy =
        GFX11_DB_SIZE_X_MAX(dt->width - 1u) |
        GFX11_DB_SIZE_Y_MAX(dt->height - 1u);
    const uint32_t info_and_bases[6] = {
        z_info, s_info, z_lo, s_lo, z_lo, s_lo,
    };
    const uint32_t hi_bases[5] = {
        z_hi, s_hi, z_hi, s_hi, htile_hi,
    };

    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RENDER_CONTROL, db_rc);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_DEPTH_VIEW, db_view);
    if (dt->htile_enabled) {
        const uint32_t eff_samples = (dt->num_samples == 0u) ? 1u : dt->num_samples;
        (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_RENDER_OVERRIDE2,
                                         ninpia_htile_db_render_override2(eff_samples));
    }
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_HTILE_DATA_BASE, htile_lo);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_DEPTH_SIZE_XY, db_size_xy);
    if (dt->htile_enabled) {
        const uint32_t clears[2] = {
            (uint32_t)dt->clear_stencil,
            gfx_fui(dt->clear_depth),
        };
        (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_STENCIL_CLEAR, clears, 2u);
    }
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_HTILE_SURFACE, htile_surf);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_Z_INFO, info_and_bases, 6u);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_Z_READ_BASE_HI, hi_bases, 5u);
    return 0;
}

/* --------------------------------------------------------------------------
 * Depth/Stencil test state (GFX11)
 * -------------------------------------------------------------------------- */
int pm4_emit_gfx11_depth_stencil_state(pm4_cmdbuf_t *cb,
                                       const gfx11_depth_stencil_state_t *ds)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (ds == NULL) {
        return gfx_fail(cb, EINVAL);
    }
    if (ds->z_func > 7u || ds->s_func_f > 7u || ds->s_func_b > 7u ||
        ds->s_fail_f > 15u || ds->s_zpass_f > 15u || ds->s_zfail_f > 15u ||
        ds->s_fail_b > 15u || ds->s_zpass_b > 15u || ds->s_zfail_b > 15u) {
        return gfx_fail(cb, EINVAL);
    }

    /* DB_DEPTH_CONTROL(3) + DB_STENCIL_CONTROL(3) +
     * DB_STENCILREFMASK/BF(4) = 10 dw */
    rc = gfx_reserve(cb, 10u);
    if (rc != 0) {
        return rc;
    }

    const uint32_t db_depth_ctrl =
        (ds->stencil_enable ? GFX11_DB_CTRL_STENCIL_ENABLE : 0u) |
        (ds->z_test_enable ? GFX11_DB_CTRL_Z_ENABLE : 0u) |
        (ds->z_write_enable ? GFX11_DB_CTRL_Z_WRITE_ENABLE : 0u) |
        GFX11_DB_CTRL_ZFUNC(ds->z_func) |
        (ds->backface_enable ? GFX11_DB_CTRL_BACKFACE_ENABLE : 0u) |
        GFX11_DB_CTRL_STENCILFUNC(ds->s_func_f) |
        GFX11_DB_CTRL_STENCILFUNC_BF(ds->s_func_b);
    const uint32_t db_stencil_ctrl =
        GFX11_DB_STENCIL_FAIL(ds->s_fail_f) |
        GFX11_DB_STENCIL_ZPASS(ds->s_zpass_f) |
        GFX11_DB_STENCIL_ZFAIL(ds->s_zfail_f) |
        GFX11_DB_STENCIL_FAIL_BF(ds->s_fail_b) |
        GFX11_DB_STENCIL_ZPASS_BF(ds->s_zpass_b) |
        GFX11_DB_STENCIL_ZFAIL_BF(ds->s_zfail_b);
    const uint8_t s_rm_b = ds->has_back_masks ? ds->s_read_mask_b : ds->s_read_mask;
    const uint8_t s_wm_b = ds->has_back_masks ? ds->s_write_mask_b : ds->s_write_mask;
    /* Mesa radv_cmd_buffer.c:12436/12456: STENCILOPVAL is the operand for
     * ADD/SUB_{CLAMP,WRAP} and MUST always be 1 (REPLACE_TEST uses STENCILTESTVAL). */
    const uint32_t srm[2] = {
        GFX11_DB_SRM_TESTVAL(ds->s_ref_f) |
            GFX11_DB_SRM_MASK(ds->s_read_mask) |
            GFX11_DB_SRM_WRITEMASK(ds->s_write_mask) |
            GFX11_DB_SRM_OPVAL(1u),
        GFX11_DB_SRM_TESTVAL(ds->s_ref_b) |
            GFX11_DB_SRM_MASK(s_rm_b) |
            GFX11_DB_SRM_WRITEMASK(s_wm_b) |
            GFX11_DB_SRM_OPVAL(1u),
    };

    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_DEPTH_CONTROL, db_depth_ctrl);
    (void)pm4_emit_set_context_reg_1(cb, GFX11_REG_DB_STENCIL_CONTROL, db_stencil_ctrl);
    (void)pm4_emit_set_context_reg(cb, GFX11_REG_DB_STENCILREFMASK, srm, 2u);
    return 0;
}

/* --------------------------------------------------------------------------
 * GFX11 256-bit Image SRD (ac_descriptors.c:506-566, 666-714;
 * radv_image_view.c:26-48, 129-175)
 * Supports 1D/1DArray/2D/2DArray/3D/Cube/CubeArray/2D_MSAA, mipmaps,
 * BASE_ARRAY/DEPTH, UAV 3D ARRAY_PITCH, and MSAA (LAST_LEVEL=MAX_MIP=log2(N)).
 * -------------------------------------------------------------------------- */
int gfx11_make_image2d_srd(uint32_t srd[8], const gfx11_image2d_desc_t *desc)
{
    if (srd == NULL || desc == NULL) {
        return -EINVAL;
    }

    uint32_t bpe = 0u, cb_fmt = 0u, cb_num = 0u, cb_swap = 0u;
    uint32_t img_fmt = 0u, sx = 0u, sy = 0u, sz = 0u, sw = 0u, bc = 0u;
    bool is_float = false;
    if (!gfx_format_info(desc->format, &bpe, &cb_fmt, &cb_num, &cb_swap,
                         &img_fmt, &sx, &sy, &sz, &sw, &bc, &is_float)) {
        return -EINVAL;
    }
    if (!gfx_va_aligned_256(desc->base_va)) {
        return -EINVAL;
    }
    if (desc->width == 0u || desc->height == 0u ||
        desc->width > GFX11_MAX_DIM || desc->height > GFX11_MAX_DIM) {
        return -EINVAL;
    }
    if (desc->swizzle_mode > 31u || desc->base_array > 0x3FFFu) {
        return -EINVAL;
    }

    uint32_t log_samples = 0u;
    if (!gfx_samples_to_log2(desc->num_samples, &log_samples)) {
        return -EINVAL;
    }

    const uint64_t cva = gfx11_canonical_va(desc->base_va);
    const bool is_linear = (desc->swizzle_mode == GFX11_SW_LINEAR);

    /* Resolve effective dimension (GFX11_IMG_DIM_DEFAULT preserves legacy is_array behavior). */
    gfx11_img_dim_t eff_dim = desc->dim;
    if (eff_dim == GFX11_IMG_DIM_DEFAULT) {
        eff_dim = desc->is_array ? GFX11_IMG_DIM_2D_ARRAY : GFX11_IMG_DIM_2D;
    }
    if (desc->uav3d && eff_dim != GFX11_IMG_DIM_3D) {
        return -EINVAL;
    }

    uint32_t img_type = GFX11_SQ_RSRC_IMG_2D;
    bool use_array_layers = false;
    bool is_3d = false;
    uint32_t eff_layers = desc->array_layers;
    uint32_t eff_depth = (desc->depth == 0u) ? 1u : desc->depth;

    switch (eff_dim) {
    case GFX11_IMG_DIM_1D:
        if (desc->height != 1u || eff_depth != 1u || eff_layers > 1u || log_samples > 0u) {
            return -EINVAL;
        }
        img_type = GFX11_SQ_RSRC_IMG_1D;
        eff_layers = 1u;
        break;
    case GFX11_IMG_DIM_1D_ARRAY:
        if (desc->height != 1u || eff_depth != 1u ||
            eff_layers == 0u || eff_layers > 2048u || log_samples > 0u) {
            return -EINVAL;
        }
        img_type = GFX11_SQ_RSRC_IMG_1D_ARRAY;
        use_array_layers = true;
        break;
    case GFX11_IMG_DIM_2D:
        if (eff_depth != 1u || eff_layers > 1u || log_samples > 0u) {
            return -EINVAL;
        }
        img_type = GFX11_SQ_RSRC_IMG_2D;
        eff_layers = 1u;
        break;
    case GFX11_IMG_DIM_2D_ARRAY:
        if (eff_depth != 1u || eff_layers == 0u || eff_layers > 2048u || log_samples > 0u) {
            return -EINVAL;
        }
        img_type = GFX11_SQ_RSRC_IMG_2D_ARRAY;
        use_array_layers = true;
        break;
    case GFX11_IMG_DIM_3D:
        if (is_linear || desc->depth == 0u || desc->depth > 2048u ||
            eff_layers > 1u || log_samples > 0u) {
            return -EINVAL;
        }
        img_type = GFX11_SQ_RSRC_IMG_3D;
        is_3d = true;
        break;
    case GFX11_IMG_DIM_CUBE:
        if (is_linear || desc->height != desc->width || eff_depth != 1u || log_samples > 0u) {
            return -EINVAL;
        }
        if (eff_layers == 0u || eff_layers == 1u) {
            eff_layers = 6u;
        } else if (eff_layers != 6u) {
            return -EINVAL;
        }
        img_type = desc->is_storage ? GFX11_SQ_RSRC_IMG_2D_ARRAY : GFX11_SQ_RSRC_IMG_CUBE;
        use_array_layers = true;
        break;
    case GFX11_IMG_DIM_CUBE_ARRAY:
        if (is_linear || desc->height != desc->width || eff_depth != 1u || log_samples > 0u ||
            eff_layers < 6u || eff_layers > 2046u || (eff_layers % 6u) != 0u) {
            return -EINVAL;
        }
        img_type = desc->is_storage ? GFX11_SQ_RSRC_IMG_2D_ARRAY : GFX11_SQ_RSRC_IMG_CUBE;
        use_array_layers = true;
        break;
    case GFX11_IMG_DIM_2D_MSAA:
        if (is_linear || eff_depth != 1u || eff_layers > 2048u) {
            return -EINVAL;
        }
        if (desc->num_levels > 1u || desc->base_level != 0u || desc->last_level != 0u) {
            return -EINVAL;
        }
        if (eff_layers > 1u) {
            img_type = GFX11_SQ_RSRC_IMG_2D_MSAA_ARRAY;
            use_array_layers = true;
        } else {
            img_type = GFX11_SQ_RSRC_IMG_2D_MSAA;
            eff_layers = 1u;
        }
        break;
    default:
        return -EINVAL;
    }

    /* Mip / MSAA level fields (ac_descriptors.c:516-553). */
    uint32_t field_base_level = 0u;
    uint32_t field_last_level = 0u;
    uint32_t field_max_mip = 0u;
    if (log_samples > 0u) {
        field_base_level = 0u;
        field_last_level = log_samples;
        field_max_mip = log_samples;
    } else {
        const uint32_t eff_num_levels = (desc->num_levels == 0u) ? 1u : desc->num_levels;
        if (eff_num_levels > 15u || desc->base_level >= eff_num_levels) {
            return -EINVAL;
        }
        field_base_level = desc->base_level;
        field_last_level = (desc->last_level != 0u) ? desc->last_level : (eff_num_levels - 1u);
        if (field_last_level < field_base_level || field_last_level >= eff_num_levels) {
            return -EINVAL;
        }
        field_max_mip = eff_num_levels - 1u;
    }

    uint32_t word4 = 0u;
    const bool is_bc = gfx_format_is_bc(desc->format);
    if (is_linear) {
        if (desc->tile_swizzle != 0u) {
            return -EINVAL;
        }
        const uint32_t min_pitch_elems = is_bc ? ((desc->width + 3u) / 4u) : desc->width;
        if (desc->pitch_pixels < min_pitch_elems || desc->pitch_pixels > GFX11_MAX_DIM) {
            return -EINVAL;
        }
        const uint64_t pitch_bytes = (uint64_t)desc->pitch_pixels * (uint64_t)bpe;
        if ((pitch_bytes & 0xFFu) != 0u) {
            return -EINVAL;
        }

        if (use_array_layers) {
            /* GFX11 linear array uses Word 4 for DEPTH (last layer), so hardware
             * expects natural 256B-aligned linear row pitch. */
            const uint64_t raw_row = (uint64_t)min_pitch_elems * (uint64_t)bpe;
            const uint64_t nat_pitch_bytes = (raw_row + 255ull) & ~255ull;
            const uint64_t nat_pitch_px = nat_pitch_bytes / (uint64_t)bpe;
            if ((uint64_t)desc->pitch_pixels != nat_pitch_px) {
                return -EINVAL;
            }
            const uint32_t last_layer = desc->base_array + eff_layers - 1u;
            if (last_layer > 0x1FFFu) {
                return -EINVAL;
            }
            word4 = GFX11_IMG_W4_DEPTH_OR_PITCH_LO(last_layer) |
                    GFX11_IMG_W4_BASE_ARRAY(desc->base_array);
        } else {
            /* GFX11 linear custom pitch in pixels (or 4x4 blocks for BC): low 13 bits in DEPTH, bit 13 in PITCH_MSB */
            const uint32_t p_m1 = desc->pitch_pixels - 1u;
            word4 = GFX11_IMG_W4_DEPTH_OR_PITCH_LO(p_m1) |
                    GFX11_IMG_W4_PITCH_MSB(p_m1 >> 13) |
                    GFX11_IMG_W4_BASE_ARRAY(desc->base_array);
        }
    } else {
        /* Tiled GFX11 image: custom pitch is linear-only (ac_descriptors.c:693-707),
         * so Word 4 carries DEPTH (last accessible slice/layer) and BASE_ARRAY. */
        if (desc->pitch_pixels > GFX11_MAX_DIM) {
            return -EINVAL;
        }
        if (desc->tile_swizzle > 0xFFFFu) {
            return -EINVAL;
        }
        if (((cva >> 8) & (uint64_t)desc->tile_swizzle) != 0u) {
            return -EINVAL;
        }

        if (is_3d) {
            const uint32_t w4_base = desc->uav3d ? desc->base_array : 0u;
            const uint32_t last_slice = w4_base + eff_depth - 1u;
            if (last_slice > 0x1FFFu) {
                return -EINVAL;
            }
            word4 = GFX11_IMG_W4_DEPTH_OR_PITCH_LO(last_slice) |
                    GFX11_IMG_W4_BASE_ARRAY(w4_base);
        } else if (use_array_layers) {
            const uint32_t last_layer = desc->base_array + eff_layers - 1u;
            if (last_layer > 0x1FFFu) {
                return -EINVAL;
            }
            word4 = GFX11_IMG_W4_DEPTH_OR_PITCH_LO(last_layer) |
                    GFX11_IMG_W4_BASE_ARRAY(desc->base_array);
        } else {
            word4 = GFX11_IMG_W4_DEPTH_OR_PITCH_LO(0u) |
                    GFX11_IMG_W4_BASE_ARRAY(desc->base_array);
        }
    }

    uint32_t word6 = GFX11_IMG_W6_MIN_LOD_HI(0u);
    uint32_t word7 = 0u;
    if (desc->dcc_enabled) {
        /* GFX11 single-slice 2D_ARRAY views/blits (base_array=0, eff_layers=1, max_mip=0)
         * share identical Word 4 and DCC metadata addressing with IMG_2D (Mesa ac_descriptors.c). */
        const bool dcc_array_ok = (eff_dim == GFX11_IMG_DIM_2D_ARRAY &&
                                   desc->base_array == 0u && eff_layers == 1u);
        if (is_linear || log_samples > 0u || is_3d || field_max_mip > 0u ||
            (use_array_layers && !dcc_array_ok) || eff_dim == GFX11_IMG_DIM_1D ||
            !gfx_va_aligned_256(desc->dcc_meta_va) ||
            desc->dcc_meta_alignment < 256ull ||
            (desc->dcc_meta_alignment & (desc->dcc_meta_alignment - 1ull)) != 0ull ||
            desc->dcc_max_comp_block > 3u) {
            return -EINVAL;
        }
        const uint64_t meta_cva = gfx11_canonical_va(desc->dcc_meta_va);
        const uint64_t dcc_align_mask_256 = (desc->dcc_meta_alignment - 1ull) >> 8;
        const uint32_t dcc_tile_swizzle =
            desc->tile_swizzle & (uint32_t)(dcc_align_mask_256 & 0xFFFFFFFFull);
        if (((meta_cva >> 8) & (uint64_t)dcc_tile_swizzle) != 0ull) {
            return -EINVAL;
        }
        const uint64_t meta_swz = meta_cva | ((uint64_t)dcc_tile_swizzle << 8);
        /* ALPHA_IS_ON_MSB is 0 on GFX11 (ac_formats.c:755). */
        word6 |= GFX11_IMG_W6_MAX_UNCOMP(2u) |
                 GFX11_IMG_W6_MAX_COMP(desc->dcc_max_comp_block) |
                 (desc->dcc_pipe_aligned ? GFX11_IMG_W6_META_PIPE_ALIGNED : 0u) |
                 (desc->dcc_write_compress_enable ? GFX11_IMG_W6_WRITE_COMPRESS_EN : 0u) |
                 GFX11_IMG_W6_COMPRESSION_EN |
                 GFX11_IMG_W6_META_ADDR_LO((uint32_t)(meta_swz >> 8));
        word7 = (uint32_t)(meta_swz >> 16);
    }

    if (desc->has_swizzle) {
        const uint32_t nat[4] = { sx, sy, sz, sw };
        uint32_t out_sel[4] = { sx, sy, sz, sw };
        for (uint32_t c = 0u; c < 4u; ++c) {
            switch (desc->swizzle[c]) {
            case GFX11_SQ_SEL_0: out_sel[c] = GFX11_SQ_SEL_0; break;
            case GFX11_SQ_SEL_1: out_sel[c] = GFX11_SQ_SEL_1; break;
            case GFX11_SQ_SEL_X: out_sel[c] = nat[0]; break;
            case GFX11_SQ_SEL_Y: out_sel[c] = nat[1]; break;
            case GFX11_SQ_SEL_Z: out_sel[c] = nat[2]; break;
            case GFX11_SQ_SEL_W: out_sel[c] = nat[3]; break;
            default:
                return -EINVAL;
            }
        }
        sx = out_sel[0];
        sy = out_sel[1];
        sz = out_sel[2];
        sw = out_sel[3];
    }

    const uint32_t w_m1 = desc->width - 1u;
    const uint32_t h_m1 = desc->height - 1u;

    /* ac_descriptors.c:767,770: desc[0] = (va >> 8) | tile_swizzle.
     * Note: desc->epitch is GFX9-only (ac_descriptors.c:774). */
    srd[0] = (uint32_t)(cva >> 8) | desc->tile_swizzle;
    srd[1] = GFX11_IMG_W1_BASE_HI((uint32_t)(cva >> 40)) |
             GFX11_IMG_W1_MAX_MIP(field_max_mip) |
             GFX11_IMG_W1_FORMAT(img_fmt) |
             GFX11_IMG_W1_WIDTH_LO(w_m1);
    /* has_desc_resource_level is 0 on Phoenix (GFX11.0.3), ac_gpu_info.c:435 */
    srd[2] = GFX11_IMG_W2_WIDTH_HI(w_m1 >> 2) |
             GFX11_IMG_W2_HEIGHT(h_m1) |
             GFX11_IMG_W2_RESOURCE_LEVEL(0u);
    srd[3] = GFX11_IMG_W3_DST_SEL_X(sx) |
             GFX11_IMG_W3_DST_SEL_Y(sy) |
             GFX11_IMG_W3_DST_SEL_Z(sz) |
             GFX11_IMG_W3_DST_SEL_W(sw) |
             GFX11_IMG_W3_BASE_LEVEL(field_base_level) |
             GFX11_IMG_W3_LAST_LEVEL(field_last_level) |
             GFX11_IMG_W3_SW_MODE(desc->swizzle_mode) |
             GFX11_IMG_W3_BC_SWIZZLE(bc) |
             GFX11_IMG_W3_TYPE(img_type);
    srd[4] = word4;
    srd[5] = GFX11_IMG_W5_ARRAY_PITCH(desc->uav3d ? 1u : 0u) |
             GFX11_IMG_W5_PERF_MOD(4u) |
             GFX11_IMG_W5_MIN_LOD_LO(0u);
    srd[6] = word6;
    srd[7] = word7;
    return 0;
}

/* --------------------------------------------------------------------------
 * GFX11 128-bit Sampler SRD (ac_descriptors.c:110-159)
 * -------------------------------------------------------------------------- */
static bool gfx_map_filter(gfx11_sampler_filter_t f, uint32_t *out)
{
    switch (f) {
    case GFX11_FILTER_NEAREST:
        *out = GFX11_TEX_XY_FILTER_POINT;
        return true;
    case GFX11_FILTER_LINEAR:
        *out = GFX11_TEX_XY_FILTER_BILINEAR;
        return true;
    }
    return false;
}

static bool gfx_map_wrap(gfx11_sampler_wrap_t w, uint32_t *out)
{
    switch (w) {
    case GFX11_WRAP_CLAMP_TO_EDGE:
        *out = GFX11_TEX_CLAMP_LAST_TEXEL;
        return true;
    case GFX11_WRAP_REPEAT:
        *out = GFX11_TEX_WRAP;
        return true;
    case GFX11_WRAP_MIRROR_REPEAT:
        *out = GFX11_TEX_MIRROR;
        return true;
    case GFX11_WRAP_MIRROR_CLAMP_TO_EDGE:
        *out = GFX11_TEX_MIRROR_ONCE_LAST_TEXEL;
        return true;
    case GFX11_WRAP_CLAMP_TO_BORDER:
        *out = GFX11_TEX_CLAMP_BORDER;
        return true;
    }
    return false;
}

static bool gfx_map_border(gfx11_sampler_border_t b, uint32_t *out)
{
    switch (b) {
    case GFX11_BORDER_TRANS_BLACK:
        *out = GFX11_TEX_BORDER_TRANS_BLACK;
        return true;
    case GFX11_BORDER_OPAQUE_BLACK:
        *out = GFX11_TEX_BORDER_OPAQUE_BLACK;
        return true;
    case GFX11_BORDER_OPAQUE_WHITE:
        *out = GFX11_TEX_BORDER_OPAQUE_WHITE;
        return true;
    case GFX11_BORDER_CUSTOM:
        *out = GFX11_TEX_BORDER_REGISTER;
        return true;
    }
    return false;
}

static uint32_t gfx_encode_lod_u4_8(float v)
{
    if (!(v > 0.0f)) {
        return 0u;
    }
    if (v >= 15.0f) {
        return 15u * 256u;
    }
    return (uint32_t)(v * 256.0f + 0.5f);
}

int gfx11_make_sampler_srd(uint32_t srd[4], const gfx11_sampler_desc_t *desc)
{
    if (srd == NULL || desc == NULL) {
        return -EINVAL;
    }
    if (desc->mip_filter > GFX11_TEX_MIP_FILTER_LINEAR) {
        return -EINVAL;
    }
    uint32_t min_f = 0u, mag_f = 0u, clamp_u = 0u, clamp_v = 0u, border_type = 0u;
    uint32_t clamp_w = GFX11_TEX_CLAMP_LAST_TEXEL;
    if (!gfx_map_filter(desc->min_filter, &min_f) ||
        !gfx_map_filter(desc->mag_filter, &mag_f) ||
        !gfx_map_wrap(desc->wrap_u, &clamp_u) ||
        !gfx_map_wrap(desc->wrap_v, &clamp_v) ||
        (desc->has_wrap_w && !gfx_map_wrap(desc->wrap_w, &clamp_w)) ||
        !gfx_map_border(desc->border_color, &border_type)) {
        return -EINVAL;
    }

    const float min_lod = desc->has_lod_clamp ? desc->min_lod : 0.0f;
    const float max_lod = desc->has_lod_clamp
                              ? desc->max_lod
                              : ((desc->mip_filter != 0u) ? 15.0f : 0.0f);

    if (desc->compare_enable && desc->compare_func > 7u) {
        return -EINVAL;
    }
    uint32_t aniso_ratio = 0u;
    if (desc->max_anisotropy >= 16u) {
        aniso_ratio = 4u;
    } else if (desc->max_anisotropy >= 8u) {
        aniso_ratio = 3u;
    } else if (desc->max_anisotropy >= 4u) {
        aniso_ratio = 2u;
    } else if (desc->max_anisotropy >= 2u) {
        aniso_ratio = 1u;
    }
    if (aniso_ratio > 0u) {
        min_f = (desc->min_filter == GFX11_FILTER_LINEAR)
                    ? GFX11_TEX_XY_FILTER_ANISO_BILINEAR
                    : GFX11_TEX_XY_FILTER_ANISO_POINT;
        mag_f = (desc->mag_filter == GFX11_FILTER_LINEAR)
                    ? GFX11_TEX_XY_FILTER_ANISO_BILINEAR
                    : GFX11_TEX_XY_FILTER_ANISO_POINT;
    }
    const uint32_t perf_mip = aniso_ratio ? (aniso_ratio + 6u) : 0u;
    const uint32_t cmp_func = desc->compare_enable ? (uint32_t)desc->compare_func : 0u;

    srd[0] = GFX11_SAMP_W0_CLAMP_X(clamp_u) |
             GFX11_SAMP_W0_CLAMP_Y(clamp_v) |
             GFX11_SAMP_W0_CLAMP_Z(clamp_w) |
             GFX11_SAMP_W0_MAX_ANISO_RATIO(aniso_ratio) |
             GFX11_SAMP_W0_DEPTH_COMPARE_FUNC(cmp_func) |
             (desc->unnormalized_coords ? GFX11_SAMP_W0_FORCE_UNNORMALIZED : 0u) |
             GFX11_SAMP_W0_ANISO_THRESHOLD(aniso_ratio >> 1) |
             GFX11_SAMP_W0_ANISO_BIAS(aniso_ratio) |
             GFX11_SAMP_W0_TRUNC_COORD |
             (desc->enable_cube_wrap ? 0u : GFX11_SAMP_W0_DISABLE_CUBE_WRAP);
    srd[1] = GFX11_SAMP_W1_MIN_LOD(gfx_encode_lod_u4_8(min_lod)) |
             GFX11_SAMP_W1_MAX_LOD(gfx_encode_lod_u4_8(max_lod)) |
             GFX11_SAMP_W1_PERF_MIP(perf_mip);
    srd[2] = GFX11_SAMP_W2_XY_MAG_FILTER(mag_f) |
             GFX11_SAMP_W2_XY_MIN_FILTER(min_f) |
             GFX11_SAMP_W2_MIP_FILTER(desc->mip_filter) |
             (aniso_ratio ? 0u : GFX11_SAMP_W2_ANISO_OVERRIDE);
    srd[3] = GFX11_SAMP_W3_BORDER_COLOR_TYPE(border_type) |
             ((border_type == GFX11_TEX_BORDER_REGISTER)
                  ? GFX11_SAMP_W3_BORDER_COLOR_PTR(desc->border_color_ptr)
                  : 0u);
    return 0;
}

int pm4_emit_gfx11_border_color_base(pm4_cmdbuf_t *cb, uint64_t border_color_va)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (border_color_va != 0ull && !gfx_va_aligned_256(border_color_va)) {
        return gfx_fail(cb, EINVAL);
    }
    const uint64_t cva = (border_color_va != 0ull) ? gfx11_canonical_va(border_color_va) : 0ull;
    const uint32_t regs[2] = {
        (uint32_t)(cva >> 8),
        (uint32_t)((cva >> 40) & 0xFFu),
    };
    return pm4_emit_set_context_reg(cb, GFX11_REG_TA_BC_BASE_ADDR, regs, 2u);
}

int pm4_emit_compute_border_color_base(pm4_cmdbuf_t *cb, uint64_t border_color_va)
{
    int rc = gfx_check_cb(cb);
    if (rc != 0) {
        return rc;
    }
    if (border_color_va != 0ull && !gfx_va_aligned_256(border_color_va)) {
        return gfx_fail(cb, EINVAL);
    }
    const uint64_t cva = (border_color_va != 0ull) ? gfx11_canonical_va(border_color_va) : 0ull;
    const uint32_t regs[2] = {
        (uint32_t)(cva >> 8),
        (uint32_t)((cva >> 40) & 0xFFu),
    };
    return pm4_emit_set_uconfig_reg(cb, GFX11_REG_TA_CS_BC_BASE_ADDR, regs, 2u);
}
