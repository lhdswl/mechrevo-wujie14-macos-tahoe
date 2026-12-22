// WUJIE 14 (2880x1800 eDP, DCN 3.1.4) plane scaling register tables.
// Adapted from QiRanChenk/nullarc scaled-modes + Linux amdgpu DCN 3.1.4 4-tap filter_4tap_64p_116.
#pragma once
#include <stdint.h>
struct PhxRegVal { uint16_t reg; uint32_t val; };

// 3360x2100 -> 2880x1800: DSCL0 + HUBP0 viewport (DCN 3.1.4 BAR5 dword offsets)
static const PhxRegVal kScale3360[] = {
    { 0x41d7, 0x00000000 },   // DSCL0_DSCL_MEM_PWR_CTRL
    { 0x41cc, 0x00000000 },   // DSCL0_DSCL_AUTOCAL
    { 0x41bd, 0x00000000 },   // DSCL0_DSCL_CONTROL
    { 0x41d1, 0x00000000 },   // DSCL0_RECOUT_START
    { 0x41d2, 0x07080b40 },   // DSCL0_RECOUT_SIZE
    { 0x41d3, 0x07080b40 },   // DSCL0_MPC_SIZE
    { 0x41d4, 0x00000000 },   // DSCL0_LB_DATA_FORMAT
    { 0x41d5, 0x00003f00 },   // DSCL0_LB_MEMORY_CTRL
    { 0x41c0, 0x012aaaa0 },   // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO
    { 0x41c4, 0x012aaaa0 },   // DSCL0_SCL_VERT_FILTER_SCALE_RATIO
    { 0x41c2, 0x012aaaa0 },   // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO_C
    { 0x41c7, 0x012aaaa0 },   // DSCL0_SCL_VERT_FILTER_SCALE_RATIO_C
    { 0x41c1, 0x03155540 },   // DSCL0_SCL_HORZ_FILTER_INIT
    { 0x41c3, 0x03155540 },   // DSCL0_SCL_HORZ_FILTER_INIT_C
    { 0x41c5, 0x02955540 },   // DSCL0_SCL_VERT_FILTER_INIT
    { 0x41c8, 0x02955540 },   // DSCL0_SCL_VERT_FILTER_INIT_C
    { 0x41bc, 0x00003232 },   // DSCL0_SCL_TAP_CONTROL (4-tap H, 3-tap V)
    { 0x41be, 0x00000000 },   // DSCL0_DSCL_2TAP_CONTROL
    { 0x3aaa, 0x08340d20 },   // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION
    { 0x3aa9, 0x00000000 },   // HUBP0_DCSURF_PRI_VIEWPORT_START
    { 0x3aae, 0x08340d20 },   // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION
    { 0x3aad, 0x00000000 },   // HUBP0_DCSURF_SEC_VIEWPORT_START
    { 0x3aac, 0x08340d20 },   // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION_C
    { 0x3aab, 0x00000000 },   // HUBP0_DCSURF_PRI_VIEWPORT_START_C
    { 0x3ab0, 0x08340d20 },   // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION_C
    { 0x3aaf, 0x00000000 },   // HUBP0_DCSURF_SEC_VIEWPORT_START_C
};

// 3840x2400 -> 2880x1800: DSCL0 + HUBP0 viewport (DCN 3.1.4 BAR5 dword offsets)
static const PhxRegVal kScale3840[] = {
    { 0x41d7, 0x00000000 },   // DSCL0_DSCL_MEM_PWR_CTRL
    { 0x41cc, 0x00000000 },   // DSCL0_DSCL_AUTOCAL
    { 0x41bd, 0x00000000 },   // DSCL0_DSCL_CONTROL
    { 0x41d1, 0x00000000 },   // DSCL0_RECOUT_START
    { 0x41d2, 0x07080b40 },   // DSCL0_RECOUT_SIZE
    { 0x41d3, 0x07080b40 },   // DSCL0_MPC_SIZE
    { 0x41d4, 0x00000000 },   // DSCL0_LB_DATA_FORMAT
    { 0x41d5, 0x00003f00 },   // DSCL0_LB_MEMORY_CTRL
    { 0x41c0, 0x01555540 },   // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO
    { 0x41c4, 0x01555540 },   // DSCL0_SCL_VERT_FILTER_SCALE_RATIO
    { 0x41c2, 0x01555540 },   // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO_C
    { 0x41c7, 0x01555540 },   // DSCL0_SCL_VERT_FILTER_SCALE_RATIO_C
    { 0x41c1, 0x032aaaa0 },   // DSCL0_SCL_HORZ_FILTER_INIT
    { 0x41c3, 0x032aaaa0 },   // DSCL0_SCL_HORZ_FILTER_INIT_C
    { 0x41c5, 0x02aaaaa0 },   // DSCL0_SCL_VERT_FILTER_INIT
    { 0x41c8, 0x02aaaaa0 },   // DSCL0_SCL_VERT_FILTER_INIT_C
    { 0x41bc, 0x00003232 },   // DSCL0_SCL_TAP_CONTROL (4-tap H, 3-tap V)
    { 0x41be, 0x00000000 },   // DSCL0_DSCL_2TAP_CONTROL
    { 0x3aaa, 0x09600f00 },   // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION
    { 0x3aa9, 0x00000000 },   // HUBP0_DCSURF_PRI_VIEWPORT_START
    { 0x3aae, 0x09600f00 },   // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION
    { 0x3aad, 0x00000000 },   // HUBP0_DCSURF_SEC_VIEWPORT_START
    { 0x3aac, 0x09600f00 },   // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION_C
    { 0x3aab, 0x00000000 },   // HUBP0_DCSURF_PRI_VIEWPORT_START_C
    { 0x3ab0, 0x09600f00 },   // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION_C
    { 0x3aaf, 0x00000000 },   // HUBP0_DCSURF_SEC_VIEWPORT_START_C
};

// 2560x1600 -> 2880x1800: DSCL0 + HUBP0 viewport (DCN 3.1.4 BAR5 dword offsets)
static const PhxRegVal kScale2560[] = {
    { 0x41d7, 0x00000000 },   // DSCL0_DSCL_MEM_PWR_CTRL
    { 0x41cc, 0x00000000 },   // DSCL0_DSCL_AUTOCAL
    { 0x41bd, 0x00000000 },   // DSCL0_DSCL_CONTROL
    { 0x41d1, 0x00000000 },   // DSCL0_RECOUT_START
    { 0x41d2, 0x07080b40 },   // DSCL0_RECOUT_SIZE
    { 0x41d3, 0x07080b40 },   // DSCL0_MPC_SIZE
    { 0x41d4, 0x00000000 },   // DSCL0_LB_DATA_FORMAT
    { 0x41d5, 0x00003f00 },   // DSCL0_LB_MEMORY_CTRL
    { 0x41c0, 0x00e38e20 },   // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO
    { 0x41c4, 0x00e38e20 },   // DSCL0_SCL_VERT_FILTER_SCALE_RATIO
    { 0x41c2, 0x00e38e20 },   // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO_C
    { 0x41c7, 0x00e38e20 },   // DSCL0_SCL_VERT_FILTER_SCALE_RATIO_C
    { 0x41c1, 0x02f1c700 },   // DSCL0_SCL_HORZ_FILTER_INIT
    { 0x41c3, 0x02f1c700 },   // DSCL0_SCL_HORZ_FILTER_INIT_C
    { 0x41c5, 0x0271c700 },   // DSCL0_SCL_VERT_FILTER_INIT
    { 0x41c8, 0x0271c700 },   // DSCL0_SCL_VERT_FILTER_INIT_C
    { 0x41bc, 0x00003232 },   // DSCL0_SCL_TAP_CONTROL (4-tap H, 3-tap V)
    { 0x41be, 0x00000000 },   // DSCL0_DSCL_2TAP_CONTROL
    { 0x3aaa, 0x06400a00 },   // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION
    { 0x3aa9, 0x00000000 },   // HUBP0_DCSURF_PRI_VIEWPORT_START
    { 0x3aae, 0x06400a00 },   // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION
    { 0x3aad, 0x00000000 },   // HUBP0_DCSURF_SEC_VIEWPORT_START
    { 0x3aac, 0x06400a00 },   // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION_C
    { 0x3aab, 0x00000000 },   // HUBP0_DCSURF_PRI_VIEWPORT_START_C
    { 0x3ab0, 0x06400a00 },   // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION_C
    { 0x3aaf, 0x00000000 },   // HUBP0_DCSURF_SEC_VIEWPORT_START_C
};

// Coefficient RAM, ratios up to 4/3 (Linux filter_4tap_64p_116): SCL_COEF_RAM_TAP_SELECT, then auto-incrementing data
static const PhxRegVal kCoef116[] = {
    { 0x41b9, 0x00010000 },
    { 0x41ba, 0x8cb481a8 },
    { 0x41ba, 0x800081a4 },
    { 0x41ba, 0x8cb8817c },
    { 0x41ba, 0xbffc81d0 },
    { 0x41ba, 0x8cb88158 },
    { 0x41ba, 0xbff881f8 },
    { 0x41ba, 0x8cb48130 },
    { 0x41ba, 0xbff48228 },
    { 0x41ba, 0x8cb08110 },
    { 0x41ba, 0xbfec8254 },
    { 0x41ba, 0x8ca880ec },
    { 0x41ba, 0xbfe88284 },
    { 0x41ba, 0x8c9c80cc },
    { 0x41ba, 0xbfe482b4 },
    { 0x41ba, 0x8c9080ac },
    { 0x41ba, 0xbfdc82e8 },
    { 0x41ba, 0x8c808090 },
    { 0x41ba, 0xbfd4831c },
    { 0x41ba, 0x8c708070 },
    { 0x41ba, 0xbfd08350 },
    { 0x41ba, 0x8c5c8058 },
    { 0x41ba, 0xbfc88384 },
    { 0x41ba, 0x8c48803c },
    { 0x41ba, 0xbfc083bc },
    { 0x41ba, 0x8c2c8024 },
    { 0x41ba, 0xbfbc83f4 },
    { 0x41ba, 0x8c108010 },
    { 0x41ba, 0xbfb4842c },
    { 0x41ba, 0x8bf4bffc },
    { 0x41ba, 0xbfac8464 },
    { 0x41ba, 0x8bd4bfe8 },
    { 0x41ba, 0xbfa484a0 },
    { 0x41ba, 0x8bacbfd8 },
    { 0x41ba, 0xbfa084dc },
    { 0x41ba, 0x8b8cbfc4 },
    { 0x41ba, 0xbf988518 },
    { 0x41ba, 0x8b68bfb4 },
    { 0x41ba, 0xbf908554 },
    { 0x41ba, 0x8b40bfa8 },
    { 0x41ba, 0xbf888590 },
    { 0x41ba, 0x8b14bf9c },
    { 0x41ba, 0xbf8485cc },
    { 0x41ba, 0x8aecbf90 },
    { 0x41ba, 0xbf7c8608 },
    { 0x41ba, 0x8abcbf84 },
    { 0x41ba, 0xbf788648 },
    { 0x41ba, 0x8a90bf7c },
    { 0x41ba, 0xbf708684 },
    { 0x41ba, 0x8a60bf70 },
    { 0x41ba, 0xbf6c86c4 },
    { 0x41ba, 0x8a2cbf6c },
    { 0x41ba, 0xbf688700 },
    { 0x41ba, 0x89f8bf64 },
    { 0x41ba, 0xbf648740 },
    { 0x41ba, 0x89c4bf60 },
    { 0x41ba, 0xbf60877c },
    { 0x41ba, 0x898cbf5c },
    { 0x41ba, 0xbf5c87bc },
    { 0x41ba, 0x8958bf58 },
    { 0x41ba, 0xbf5887f8 },
    { 0x41ba, 0x891cbf58 },
    { 0x41ba, 0xbf588834 },
    { 0x41ba, 0x88e4bf54 },
    { 0x41ba, 0xbf588870 },
    { 0x41ba, 0x88acbf54 },
    { 0x41ba, 0xbf5488ac },
    { 0x41b9, 0x00000000 },
    { 0x41ba, 0x87fc8804 },
    { 0x41ba, 0x80008000 },
    { 0x41ba, 0x884487c0 },
    { 0x41ba, 0x8000bffc },
    { 0x41ba, 0x88888780 },
    { 0x41ba, 0x8000bff8 },
    { 0x41ba, 0x88d08740 },
    { 0x41ba, 0x8000bff0 },
    { 0x41ba, 0x89148700 },
    { 0x41ba, 0x8000bfec },
    { 0x41ba, 0x895886c0 },
    { 0x41ba, 0x8000bfe8 },
    { 0x41ba, 0x89988684 },
    { 0x41ba, 0x8000bfe4 },
    { 0x41ba, 0x89dc8644 },
    { 0x41ba, 0x8000bfe0 },
    { 0x41ba, 0x8a1c8604 },
    { 0x41ba, 0x8000bfe0 },
    { 0x41ba, 0x8a5c85c4 },
    { 0x41ba, 0x8000bfe0 },
    { 0x41ba, 0x8a9c8588 },
    { 0x41ba, 0x8000bfdc },
    { 0x41ba, 0x8adc8548 },
    { 0x41ba, 0x8000bfdc },
    { 0x41ba, 0x8b14850c },
    { 0x41ba, 0x8000bfe0 },
    { 0x41ba, 0x8b5484cc },
    { 0x41ba, 0x8000bfe0 },
    { 0x41ba, 0x8b8c8490 },
    { 0x41ba, 0x8000bfe4 },
    { 0x41ba, 0x8bc08458 },
    { 0x41ba, 0x8000bfe8 },
    { 0x41ba, 0x8bf4841c },
    { 0x41ba, 0x8000bff0 },
    { 0x41ba, 0x8c2883e0 },
    { 0x41ba, 0x8000bff8 },
    { 0x41ba, 0x8c5883a8 },
    { 0x41ba, 0x80008000 },
    { 0x41ba, 0x8c888374 },
    { 0x41ba, 0x80008004 },
    { 0x41ba, 0x8cb08340 },
    { 0x41ba, 0x80008010 },
    { 0x41ba, 0x8cd88308 },
    { 0x41ba, 0x80008020 },
    { 0x41ba, 0x8cfc82d8 },
    { 0x41ba, 0x8000802c },
    { 0x41ba, 0x8d2082a0 },
    { 0x41ba, 0x80008040 },
    { 0x41ba, 0x8d3c8274 },
    { 0x41ba, 0x80008050 },
    { 0x41ba, 0x8d588244 },
    { 0x41ba, 0x80008064 },
    { 0x41ba, 0x8d708214 },
    { 0x41ba, 0x8000807c },
    { 0x41ba, 0x8d8481e8 },
    { 0x41ba, 0x80008094 },
    { 0x41ba, 0x8d9481c0 },
    { 0x41ba, 0x800080ac },
    { 0x41ba, 0x8da08198 },
    { 0x41ba, 0x800080c8 },
    { 0x41ba, 0x8dac8170 },
    { 0x41ba, 0x800080e4 },
    { 0x41ba, 0x8db0814c },
    { 0x41ba, 0x80008104 },
    { 0x41ba, 0x8db48128 },
    { 0x41ba, 0x80008124 },
};
