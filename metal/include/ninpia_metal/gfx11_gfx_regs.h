/*
 * gfx11_gfx_regs.h — Authoritative AMD GFX11.0.3 (RDNA3 / Phoenix) graphics
 *                    PM4 opcodes, Context/UCONFIG/SH register offsets, event
 *                    types, and Image/Sampler SRD bitfield definitions.
 *
 * Every offset, shift, mask, and enum in this header is verified against
 * AMD public GFX11 register headers (Mesa 26.2, commit 85fda3b36405bcaea8bffc64aa4f2651dc90770d):
 *   - src/amd/common/amdgfxregs.h
 *   - src/amd/common/amd_cp_packets_gfx11.h
 *   - src/amd/common/sid.h
 *   - src/amd/common/ac_cmdbuf.c / ac_cmdbuf.h / ac_cmdbuf_cp.c
 *   - src/amd/common/ac_descriptors.c / ac_formats.c / ac_gpu_info.c / ac_surface.h
 *   - src/amd/addrlib/inc/addrtypes.h
 *   - src/amd/registers/gfx11.json
 *
 * Phoenix (GFX11.0.3) is an APU (1 SE, 2 SA, 12 CU): use SET_CONTEXT_REG /
 * SET_SH_REG / SET_UCONFIG_REG (NOT dGPU-only *_PAIRS_PACKED packets).
 *
 * Notable GFX11 hardware differences vs GFX10 (verified in amdgfxregs.h):
 *   - VGT_GS_OUT_PRIM_TYPE moved from context 0x28A6C to uconfig 0x30998.
 *   - VGT_GS_ONCHIP_CNTL (0x28A44), VGT_GS_MODE (0x28A40), and
 *     VGT_OUT_DEALLOC_CNTL (0x28C5C) were removed on GFX11.
 *   - CB_COLOR0_CMASK (0x28C7C) and CB_COLOR0_FMASK (0x28C84) were removed.
 *   - CB_COLOR0_DCC_CONTROL (0x28C78) is CB_COLOR0_FDCC_CONTROL on GFX11.
 *   - has_desc_resource_level is 0 on Phoenix (GFX11.0.3).
 *   - has_clear_state is false in Mesa on GFX11, though PKT3_CLEAR_STATE (0x12)
 *     is safe when RLC CSB (csb_gfx11.h) is loaded by NinpiaKMD/mesboot.
 */

#ifndef NINPIA_METAL_GFX11_GFX_REGS_H
#define NINPIA_METAL_GFX11_GFX_REGS_H

#include <stdint.h>

#include "gfx11_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * Graphics PM4 IT opcodes (Mesa sid.h)
 * -------------------------------------------------------------------------- */
#define GFX11_PKT3_CLEAR_STATE          0x12u
#ifndef GFX11_PKT3_SET_BASE
#define GFX11_PKT3_SET_BASE             0x11u
#endif
#define GFX11_PKT3_INDEX_BUFFER_SIZE    0x13u
#define GFX11_PKT3_DRAW_INDIRECT        0x24u
#define GFX11_PKT3_DRAW_INDEX_INDIRECT  0x25u
#define GFX11_PKT3_INDEX_BASE           0x26u
#define GFX11_PKT3_DRAW_INDEX_2         0x27u
#define GFX11_PKT3_CONTEXT_CONTROL      0x28u
#define GFX11_PKT3_DRAW_INDEX_AUTO      0x2Du
#define GFX11_PKT3_NUM_INSTANCES        0x2Fu
#ifndef GFX11_PKT3_WAIT_REG_MEM
#define GFX11_PKT3_WAIT_REG_MEM         0x3Cu
#endif
#ifndef GFX11_PKT3_PFP_SYNC_ME
#define GFX11_PKT3_PFP_SYNC_ME          0x42u
#endif
#define GFX11_PKT3_EVENT_WRITE          0x46u
#define GFX11_PKT3_DISPATCH_MESH_INDIRECT_MULTI 0x4Cu
#define GFX11_PKT3_DISPATCH_MESH_DIRECT 0x4Eu
#define GFX11_PKT3_SET_CONTEXT_REG      0x69u
#define GFX11_PKT3_SET_UCONFIG_REG      0x79u
#define GFX11_PKT3_SET_UCONFIG_REG_INDEX 0x7Au

/* --------------------------------------------------------------------------
 * Register space byte ranges (Mesa sid.h)
 * -------------------------------------------------------------------------- */
#define GFX11_CONTEXT_REG_OFFSET        0x28000u
#define GFX11_CONTEXT_REG_END           0x30000u
#define GFX11_UCONFIG_REG_OFFSET        0x30000u
#define GFX11_UCONFIG_REG_END           0x40000u

/* --------------------------------------------------------------------------
 * PKT3_CONTEXT_CONTROL (0x28) (amd_cp_packets_gfx11.h:319,338)
 * -------------------------------------------------------------------------- */
#define GFX11_CTX_CTRL_UPDATE_LOAD_ENABLES      (1u << 31)
#define GFX11_CTX_CTRL_UPDATE_SHADOW_ENABLES    (1u << 31)

/* --------------------------------------------------------------------------
 * PKT3_EVENT_WRITE (0x46) (amd_cp_packets_gfx11.h:765,768; ac_cmdbuf.h:372)
 * -------------------------------------------------------------------------- */
#define GFX11_EVENT_WRITE_TYPE(x)       ((uint32_t)(x) & 0x3Fu)
#define GFX11_EVENT_WRITE_INDEX(x)      (((uint32_t)(x) & 0xFu) << 8)

/* Event types V_028A90_* (amdgfxregs.h) */
#define GFX11_EVENT_CACHE_FLUSH_TS              4u
#define GFX11_EVENT_CS_PARTIAL_FLUSH            7u
#define GFX11_EVENT_VS_PARTIAL_FLUSH            15u
#define GFX11_EVENT_PS_PARTIAL_FLUSH            16u
#define GFX11_EVENT_CACHE_FLUSH_AND_INV_TS      20u
#define GFX11_EVENT_CACHE_FLUSH_AND_INV         22u
#define GFX11_EVENT_VGT_FLUSH                   36u
#define GFX11_EVENT_BOTTOM_OF_PIPE_TS           40u
#define GFX11_EVENT_FLUSH_AND_INV_DB_DATA_TS    43u
#define GFX11_EVENT_FLUSH_AND_INV_CB_DATA_TS    45u
#define GFX11_EVENT_FLUSH_AND_INV_CB_META       46u
#define GFX11_EVENT_CS_DONE                     47u
#define GFX11_EVENT_PS_DONE                     48u
#define GFX11_EVENT_PIXEL_PIPE_STAT_CONTROL     56u

/* PIXEL_PIPE_STAT_CONTROL payload (sid.h:138-146) */
#define GFX11_PPS_CNTL_COUNTER_ID(x)            (((uint32_t)(x)) << 3)
#define GFX11_PPS_CNTL_STRIDE(x)                (((uint32_t)(x)) << 9)
#define GFX11_PPS_CNTL_INSTANCE_EN_LO(x)        (((uint32_t)(x)) << 11)
#define GFX11_PPS_CNTL_INSTANCE_EN_HI(x)        (((uint32_t)(x)) >> 21)

/* --------------------------------------------------------------------------
 * GCR_SEQ values & GFX11 PWS RELEASE_MEM / ACQUIRE_MEM fields
 * (amd_cp_packets_gfx11.h:41-89, 1390-1393; amdgfxregs.h V_587_SEQ_*)
 * Note: GFX11_REL_GCR_{GLM_WB,GLM_INV,GLV_INV,GL1_INV,GL2_INV,GL2_WB,
 *       SEQ,GLK_WB} are already defined in gfx11_regs.h.
 * -------------------------------------------------------------------------- */
#define GFX11_GCR_SEQ_PARALLEL          0u
#define GFX11_GCR_SEQ_FORWARD           1u
#define GFX11_GCR_SEQ_REVERSE           2u

#define GFX11_REL_GCR_GLK_INV           (1u << 30) /* S_491_GLK_INV */
#define GFX11_REL_PWS_ENABLE            (1u << 31) /* S_491_PWS_ENABLE */

#define GFX11_ACQ_ENGINE_SEL_PFP        (0u << 31) /* V_581A_PREFETCH_PARSER */
#define GFX11_ACQ_ENGINE_SEL_ME         (1u << 31) /* V_581A_MICRO_ENGINE */

#define GFX11_ACQ_PWS_STAGE_SEL(x)      (((uint32_t)(x) & 0x7u) << 11)
#define   GFX11_ACQ_PWS_STAGE_CP_PFP    4u /* V_581B_CP_PFP */
#define   GFX11_ACQ_PWS_STAGE_CP_ME     5u /* V_581B_CP_ME */
#define GFX11_ACQ_PWS_COUNTER_SEL(x)    (((uint32_t)(x) & 0x3u) << 14)
#define   GFX11_ACQ_PWS_COUNTER_TS      0u /* V_581B_TS_SELECT */
#define   GFX11_ACQ_PWS_COUNTER_PS      1u /* V_581B_PS_SELECT */
#define   GFX11_ACQ_PWS_COUNTER_CS      2u /* V_581B_CS_SELECT */
#define GFX11_ACQ_PWS_ENA2              (1u << 17)
#define GFX11_ACQ_PWS_COUNT(x)          (((uint32_t)(x) & 0x3Fu) << 18)
#define GFX11_ACQ_POLL_PWS_ENA          (1u << 31) /* S_586B_PWS_ENA(1) */

/* --------------------------------------------------------------------------
 * PKT3_DRAW_INDEX_AUTO (0x2D), PKT3_DRAW_INDEX_2 (0x27),
 * VGT_PRIMITIVE_TYPE (0x30908), VGT_INDEX_TYPE (0x3090C)
 * -------------------------------------------------------------------------- */
#define GFX11_DI_SRC_SEL_DMA            0u /* V_0287F0_DI_SRC_SEL_DMA */
#define GFX11_DI_SRC_SEL_AUTO_INDEX     2u /* V_0287F0_DI_SRC_SEL_AUTO_INDEX */

#define GFX11_VGT_INDEX_16              0u /* V_03090C_VGT_INDEX_16 */
#define GFX11_VGT_INDEX_32              1u /* V_03090C_VGT_INDEX_32 */

/* V_008958_DI_PT_* (amdgfxregs.h) */
#define GFX11_PRIM_POINTLIST            1u
#define GFX11_PRIM_LINELIST             2u
#define GFX11_PRIM_LINESTRIP            3u
#define GFX11_PRIM_TRILIST              4u
#define GFX11_PRIM_TRIFAN               5u
#define GFX11_PRIM_TRISTRIP             6u

/* V_028A6C_* for VGT_GS_OUT_PRIM_TYPE (uconfig 0x30998 on GFX11) */
#define GFX11_OUTPRIM_POINTLIST         0u
#define GFX11_OUTPRIM_LINESTRIP         1u
#define GFX11_OUTPRIM_TRISTRIP          2u

/* --------------------------------------------------------------------------
 * SH Registers — Graphics (byte offsets, amdgfxregs.h)
 * -------------------------------------------------------------------------- */
/* Pixel Shader (PS) */
#define GFX11_REG_SPI_SHADER_PGM_RSRC4_PS       0xB004u
#define GFX11_REG_SPI_SHADER_PGM_RSRC3_PS       0xB01Cu
#define GFX11_REG_SPI_SHADER_PGM_LO_PS          0xB020u
#define GFX11_REG_SPI_SHADER_PGM_HI_PS          0xB024u
#define GFX11_REG_SPI_SHADER_PGM_RSRC1_PS       0xB028u
#define GFX11_REG_SPI_SHADER_PGM_RSRC2_PS       0xB02Cu
#define GFX11_REG_SPI_SHADER_USER_DATA_PS_0     0xB030u
#define GFX11_REG_SPI_SHADER_REQ_CTRL_PS        0xB0C0u
#define GFX11_REG_SPI_SHADER_USER_ACCUM_PS_0    0xB0C8u

/* Geometry / NGG Vertex Shader (GS) */
#define GFX11_REG_SPI_SHADER_PGM_RSRC4_GS       0xB204u
#define GFX11_REG_SPI_SHADER_PGM_RSRC3_GS       0xB21Cu
/* Legacy GS PC regs — DO NOT use for GFX11 NGG merged ES/GS (use 0xB320/0xB324). */
#define GFX11_REG_SPI_SHADER_PGM_LO_GS          0xB220u
#define GFX11_REG_SPI_SHADER_PGM_HI_GS          0xB224u
#define GFX11_REG_SPI_SHADER_PGM_RSRC1_GS       0xB228u
#define GFX11_REG_SPI_SHADER_PGM_RSRC2_GS       0xB22Cu
#define GFX11_REG_SPI_SHADER_USER_DATA_GS_0     0xB230u
#define GFX11_REG_SPI_SHADER_GS_MESHLET_DIM     0xB2B0u
#define GFX11_REG_SPI_SHADER_GS_MESHLET_EXP_ALLOC 0xB2B4u
#define GFX11_REG_SPI_SHADER_USER_ACCUM_ESGS_0  0xB2C8u
#define GFX11_REG_SPI_SHADER_PGM_LO_ES          0xB320u
#define GFX11_REG_SPI_SHADER_PGM_HI_ES          0xB324u

/* Hull / Local Shader (HS / LS) defaults for preamble */
#define GFX11_REG_SPI_SHADER_PGM_RSRC3_HS       0xB41Cu
#define GFX11_REG_SPI_SHADER_USER_ACCUM_LSHS_0  0xB4C8u
#define GFX11_REG_SPI_SHADER_PGM_HI_LS          0xB524u

/* SPI_SHADER_PGM_RSRC3_PS (0xB01C) */
#define GFX11_RSRC3_PS_CU_EN(x)                 (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_RSRC3_PS_WAVE_LIMIT(x)            (((uint32_t)(x) & 0x3Fu) << 16)
#define GFX11_RSRC3_PS_LDS_GROUP_SIZE(x)        (((uint32_t)(x) & 0x3u) << 22)

/* SPI_SHADER_PGM_RSRC4_PS (0xB004) */
#define GFX11_RSRC4_PS_CU_EN(x)                 (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_RSRC4_PS_INST_PREF_SIZE(x)        (((uint32_t)(x) & 0x3Fu) << 16)

/* SPI_SHADER_REQ_CTRL_PS (0xB0C0) */
#define GFX11_REQ_CTRL_PS_SOFT_GROUPING_EN      (1u << 0)
#define GFX11_REQ_CTRL_PS_NUM_REQ_PER_CU(x)     (((uint32_t)(x) & 0xFu) << 1)

/* SPI_SHADER_PGM_RSRC3_GS (0xB21C) */
#define GFX11_RSRC3_GS_CU_EN(x)                 (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_RSRC3_GS_WAVE_LIMIT(x)            (((uint32_t)(x) & 0x3Fu) << 16)

/* SPI_SHADER_PGM_RSRC4_GS (0xB204) */
#define GFX11_RSRC4_GS_CU_EN(x)                 (((uint32_t)(x) & 0x1u) << 0)
#define GFX11_RSRC4_GS_LATE_ALLOC(x)            (((uint32_t)(x) & 0x7Fu) << 16)
#define GFX11_RSRC4_GS_INST_PREF_SIZE(x)        (((uint32_t)(x) & 0x3Fu) << 23)

/* SPI_SHADER_PGM_RSRC3_HS (0xB41C) */
#define GFX11_RSRC3_HS_CU_EN(x)                 (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_RSRC3_HS_WAVE_LIMIT(x)            (((uint32_t)(x) & 0x3Fu) << 16)

/* --------------------------------------------------------------------------
 * Context Registers (byte offsets, amdgfxregs.h)
 * -------------------------------------------------------------------------- */
/* DB */
#define GFX11_REG_DB_RENDER_CONTROL             0x28000u
#define GFX11_REG_DB_COUNT_CONTROL              0x28004u
#define GFX11_REG_DB_DEPTH_VIEW                 0x28008u
#define GFX11_REG_DB_RENDER_OVERRIDE            0x2800Cu
#define GFX11_REG_DB_RENDER_OVERRIDE2           0x28010u
#define GFX11_REG_DB_HTILE_DATA_BASE            0x28014u
#define GFX11_REG_DB_DEPTH_SIZE_XY              0x2801Cu
#define GFX11_REG_DB_STENCIL_CLEAR              0x28028u
#define GFX11_REG_DB_DEPTH_CLEAR                0x2802Cu
#define GFX11_REG_DB_Z_INFO                     0x28040u
#define GFX11_REG_DB_STENCIL_INFO               0x28044u
#define GFX11_REG_DB_Z_READ_BASE                0x28048u
#define GFX11_REG_DB_STENCIL_READ_BASE          0x2804Cu
#define GFX11_REG_DB_Z_WRITE_BASE               0x28050u
#define GFX11_REG_DB_STENCIL_WRITE_BASE         0x28054u
#define GFX11_REG_DB_Z_READ_BASE_HI             0x28068u
#define GFX11_REG_DB_STENCIL_READ_BASE_HI       0x2806Cu
#define GFX11_REG_DB_Z_WRITE_BASE_HI            0x28070u
#define GFX11_REG_DB_STENCIL_WRITE_BASE_HI      0x28074u
#define GFX11_REG_DB_HTILE_DATA_BASE_HI         0x28078u
#define GFX11_REG_DB_RMI_L2_CACHE_CONTROL       0x2807Cu
#define GFX11_REG_TA_BC_BASE_ADDR               0x28080u
#define GFX11_REG_TA_BC_BASE_ADDR_HI            0x28084u
#define GFX11_REG_DB_STENCIL_CONTROL            0x2842Cu
#define GFX11_REG_DB_STENCILREFMASK             0x28430u
#define GFX11_REG_DB_STENCILREFMASK_BF          0x28434u
#define GFX11_REG_DB_DEPTH_CONTROL              0x28800u
#define GFX11_REG_DB_EQAA                       0x28804u
#define GFX11_REG_DB_SHADER_CONTROL             0x2880Cu
#define GFX11_REG_DB_HTILE_SURFACE              0x28ABCu
#define GFX11_REG_DB_ALPHA_TO_MASK              0x28B70u

/* PA / SC / CL / SU */
#define GFX11_REG_PA_SC_SCREEN_SCISSOR_TL       0x28030u
#define GFX11_REG_PA_SC_SCREEN_SCISSOR_BR       0x28034u
#define GFX11_REG_PA_SC_WINDOW_OFFSET           0x28200u
#define GFX11_REG_PA_SC_WINDOW_SCISSOR_TL       0x28204u
#define GFX11_REG_PA_SC_WINDOW_SCISSOR_BR       0x28208u
#define GFX11_REG_PA_SC_CLIPRECT_RULE           0x2820Cu
#define GFX11_REG_PA_SC_EDGERULE                0x28230u
#define GFX11_REG_PA_SU_HARDWARE_SCREEN_OFFSET  0x28234u
#define GFX11_REG_PA_SC_GENERIC_SCISSOR_TL      0x28240u
#define GFX11_REG_PA_SC_GENERIC_SCISSOR_BR      0x28244u
#define GFX11_REG_PA_SC_VPORT_SCISSOR_0_TL      0x28250u
#define GFX11_REG_PA_SC_VPORT_SCISSOR_0_BR      0x28254u
#define GFX11_REG_PA_SC_VPORT_ZMIN_0            0x282D0u
#define GFX11_REG_PA_SC_VPORT_ZMAX_0            0x282D4u
#define GFX11_REG_PA_SC_TILE_STEERING_OVERRIDE  0x2835Cu
#define GFX11_REG_PA_SC_VRS_OVERRIDE_CNTL       0x283D0u
#define GFX11_REG_PA_SC_VRS_RATE_CACHE_CNTL     0x283E4u
#define GFX11_REG_PA_CL_VPORT_XSCALE            0x2843Cu
#define GFX11_REG_PA_CL_VPORT_XOFFSET           0x28440u
#define GFX11_REG_PA_CL_VPORT_YSCALE            0x28444u
#define GFX11_REG_PA_CL_VPORT_YOFFSET           0x28448u
#define GFX11_REG_PA_CL_VPORT_ZSCALE            0x2844Cu
#define GFX11_REG_PA_CL_VPORT_ZOFFSET           0x28450u
#define GFX11_REG_PA_CL_POINT_X_RAD             0x287D4u
#define GFX11_REG_PA_CL_POINT_Y_RAD             0x287D8u
#define GFX11_REG_PA_CL_POINT_SIZE              0x287DCu
#define GFX11_REG_PA_CL_POINT_CULL_RAD          0x287E0u
#define GFX11_REG_PA_CL_CLIP_CNTL               0x28810u
#define GFX11_REG_PA_SU_SC_MODE_CNTL            0x28814u
#define GFX11_REG_PA_CL_VTE_CNTL                0x28818u
#define GFX11_REG_PA_CL_VS_OUT_CNTL             0x2881Cu
#define GFX11_REG_PA_CL_NANINF_CNTL             0x28820u
#define GFX11_REG_PA_SU_LINE_STIPPLE_CNTL       0x28824u
#define GFX11_REG_PA_SU_LINE_STIPPLE_SCALE      0x28828u
#define GFX11_REG_PA_SU_PRIM_FILTER_CNTL        0x2882Cu
#define   GFX11_PRIM_FILTER_XMAX_RIGHT_EXCLUSION  (1u << 30)
#define   GFX11_PRIM_FILTER_YMAX_BOTTOM_EXCLUSION (1u << 31)
#define GFX11_REG_PA_SU_SMALL_PRIM_FILTER_CNTL  0x28830u
#define GFX11_REG_PA_CL_NGG_CNTL                0x28838u
#define GFX11_REG_PA_SU_OVER_RASTERIZATION_CNTL 0x2883Cu
#define GFX11_REG_PA_STEREO_CNTL                0x28840u
#define GFX11_REG_PA_CL_VRS_CNTL                0x28848u
#define GFX11_REG_PA_SU_POINT_SIZE              0x28A00u
#define GFX11_REG_PA_SU_POINT_MINMAX            0x28A04u
#define GFX11_REG_PA_SU_LINE_CNTL               0x28A08u
#define GFX11_REG_PA_SC_LINE_STIPPLE            0x28A0Cu
#define GFX11_REG_PA_SC_MODE_CNTL_0             0x28A48u
#define GFX11_REG_PA_SC_MODE_CNTL_1             0x28A4Cu
#define GFX11_REG_PA_SC_LINE_CNTL               0x28BDCu
#define GFX11_REG_PA_SC_AA_CONFIG               0x28BE0u
#define GFX11_REG_PA_SU_VTX_CNTL                0x28BE4u
#define GFX11_REG_PA_SC_CENTROID_PRIORITY_0     0x28BD4u
#define GFX11_REG_PA_SC_CENTROID_PRIORITY_1     0x28BD8u
#define GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y0_0   0x28BF8u
#define GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y0_0   0x28C08u
#define GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X0Y1_0   0x28C18u
#define GFX11_REG_PA_SC_AA_SAMPLE_LOCS_X1Y1_0   0x28C28u
#define GFX11_REG_PA_SU_POLY_OFFSET_DB_FMT_CNTL 0x28B78u
#define GFX11_REG_PA_SU_POLY_OFFSET_CLAMP       0x28B7Cu
#define GFX11_REG_PA_SU_POLY_OFFSET_FRONT_SCALE 0x28B80u
#define GFX11_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET 0x28B84u
#define GFX11_REG_PA_SU_POLY_OFFSET_BACK_SCALE  0x28B88u
#define GFX11_REG_PA_SU_POLY_OFFSET_BACK_OFFSET 0x28B8Cu
#define GFX11_REG_PA_CL_GB_VERT_CLIP_ADJ        0x28BE8u
#define GFX11_REG_PA_CL_GB_VERT_DISC_ADJ        0x28BECu
#define GFX11_REG_PA_CL_GB_HORZ_CLIP_ADJ        0x28BF0u
#define GFX11_REG_PA_CL_GB_HORZ_DISC_ADJ        0x28BF4u
#define GFX11_REG_PA_SC_AA_MASK_X0Y0_X1Y0       0x28C38u
#define GFX11_REG_PA_SC_AA_MASK_X0Y1_X1Y1       0x28C3Cu
#define GFX11_REG_PA_SC_SHADER_CONTROL          0x28C40u
#define GFX11_REG_PA_SC_BINNER_CNTL_0           0x28C44u
#define GFX11_REG_PA_SC_BINNER_CNTL_1           0x28C48u
#define GFX11_REG_PA_SC_CONSERVATIVE_RAST_CNTL  0x28C4Cu
#define GFX11_REG_PA_SC_NGG_MODE_CNTL           0x28C50u
#define GFX11_REG_PA_SC_BINNER_CNTL_2           0x28C54u

/* CB / SX / TA */
#define GFX11_REG_CB_TARGET_MASK                0x28238u
#define GFX11_REG_CB_SHADER_MASK                0x2823Cu
#define GFX11_REG_CB_RMI_GL2_CACHE_CONTROL      0x28410u
#define GFX11_REG_CB_BLEND_RED                  0x28414u
#define GFX11_REG_CB_BLEND_GREEN                0x28418u
#define GFX11_REG_CB_BLEND_BLUE                 0x2841Cu
#define GFX11_REG_CB_BLEND_ALPHA                0x28420u
#define GFX11_REG_CB_FDCC_CONTROL               0x28424u
#define GFX11_REG_CB_COVERAGE_OUT_CONTROL       0x28428u
#define GFX11_REG_SX_PS_DOWNCONVERT_CONTROL     0x28750u
#define GFX11_REG_SX_PS_DOWNCONVERT             0x28754u
#define GFX11_REG_SX_BLEND_OPT_EPSILON          0x28758u
#define GFX11_REG_SX_BLEND_OPT_CONTROL          0x2875Cu
#define GFX11_REG_SX_MRT0_BLEND_OPT             0x28760u
#define   GFX11_SX_MRT_BLEND_OPT_NONE           0u /* OPT_COMB_NONE */
#define   GFX11_SX_MRT_BLEND_OPT_DISABLED       ((6u << 8) | (6u << 24)) /* OPT_COMB_BLEND_DISABLED */
#define GFX11_REG_CB_BLEND0_CONTROL             0x28780u
#define GFX11_REG_CB_COLOR_CONTROL              0x28808u
#define GFX11_REG_CB_COLOR0_BASE                0x28C60u
#define GFX11_REG_CB_COLOR0_VIEW                0x28C6Cu
#define GFX11_REG_CB_COLOR0_INFO                0x28C70u
#define GFX11_REG_CB_COLOR0_ATTRIB              0x28C74u
#define GFX11_REG_CB_COLOR0_DCC_CONTROL         0x28C78u
#define GFX11_REG_CB_COLOR0_DCC_BASE            0x28C94u
#define GFX11_REG_CB_COLOR0_BASE_EXT            0x28E40u
#define GFX11_REG_CB_COLOR0_DCC_BASE_EXT        0x28EA0u
#define GFX11_REG_CB_COLOR0_ATTRIB2             0x28EC0u
#define GFX11_REG_CB_COLOR0_ATTRIB3             0x28EE0u

/* MRT register indexed helpers (amdgfxregs.h, radv_cmd_buffer.c:4598-4622) */
#define GFX11_CB_COLOR_STRIDE                   0x3Cu
#define GFX11_REG_CB_COLOR_BASE(i)              (GFX11_REG_CB_COLOR0_BASE + ((uint32_t)(i) * GFX11_CB_COLOR_STRIDE))
#define GFX11_REG_CB_COLOR_VIEW(i)              (GFX11_REG_CB_COLOR0_VIEW + ((uint32_t)(i) * GFX11_CB_COLOR_STRIDE))
#define GFX11_REG_CB_COLOR_INFO(i)              (GFX11_REG_CB_COLOR0_INFO + ((uint32_t)(i) * GFX11_CB_COLOR_STRIDE))
#define GFX11_REG_CB_COLOR_ATTRIB(i)            (GFX11_REG_CB_COLOR0_ATTRIB + ((uint32_t)(i) * GFX11_CB_COLOR_STRIDE))
#define GFX11_REG_CB_COLOR_DCC_CONTROL(i)       (GFX11_REG_CB_COLOR0_DCC_CONTROL + ((uint32_t)(i) * GFX11_CB_COLOR_STRIDE))
#define GFX11_REG_CB_COLOR_DCC_BASE(i)          (GFX11_REG_CB_COLOR0_DCC_BASE + ((uint32_t)(i) * GFX11_CB_COLOR_STRIDE))
#define GFX11_REG_CB_COLOR_BASE_EXT(i)          (GFX11_REG_CB_COLOR0_BASE_EXT + ((uint32_t)(i) * 4u))
#define GFX11_REG_CB_COLOR_DCC_BASE_EXT(i)      (GFX11_REG_CB_COLOR0_DCC_BASE_EXT + ((uint32_t)(i) * 4u))
#define GFX11_REG_CB_COLOR_ATTRIB2(i)           (GFX11_REG_CB_COLOR0_ATTRIB2 + ((uint32_t)(i) * 4u))
#define GFX11_REG_CB_COLOR_ATTRIB3(i)           (GFX11_REG_CB_COLOR0_ATTRIB3 + ((uint32_t)(i) * 4u))
#define GFX11_REG_CB_BLEND_CONTROL(i)           (GFX11_REG_CB_BLEND0_CONTROL + ((uint32_t)(i) * 4u))
#define GFX11_REG_SX_MRT_BLEND_OPT(i)           (GFX11_REG_SX_MRT0_BLEND_OPT + ((uint32_t)(i) * 4u))

/* DB_EQAA (0x28804) & PA_SC_AA_CONFIG (0x28BE0) (amdgfxregs.h:12916-12950, 15157-15183) */
#define GFX11_DB_EQAA_MAX_ANCHOR_SAMPLES(x)        (((uint32_t)(x) & 0x7u) << 0)
#define GFX11_DB_EQAA_PS_ITER_SAMPLES(x)           (((uint32_t)(x) & 0x7u) << 4)
#define GFX11_DB_EQAA_MASK_EXPORT_NUM_SAMPLES(x)   (((uint32_t)(x) & 0x7u) << 8)
#define GFX11_DB_EQAA_ALPHA_TO_MASK_NUM_SAMPLES(x) (((uint32_t)(x) & 0x7u) << 12)

#define GFX11_PA_SC_AA_MSAA_NUM_SAMPLES(x)         (((uint32_t)(x) & 0x7u) << 0)
#define GFX11_PA_SC_AA_MAX_SAMPLE_DIST(x)          (((uint32_t)(x) & 0xFu) << 13)
#define GFX11_PA_SC_AA_MSAA_EXPOSED_SAMPLES(x)     (((uint32_t)(x) & 0x7u) << 20)
#define GFX11_PA_SC_AA_COVERED_CENTROID_IS_CENTER  (1u << 29)

/* Standard MSAA sample locations & centroid priorities (radv_device.c:949-972) */
#define GFX11_FILL_SREG(s0x, s0y, s1x, s1y, s2x, s2y, s3x, s3y)                 \
    ((((uint32_t)(s0x) & 0xFu) << 0)  | (((uint32_t)(s0y) & 0xFu) << 4)  |      \
     (((uint32_t)(s1x) & 0xFu) << 8)  | (((uint32_t)(s1y) & 0xFu) << 12) |      \
     (((uint32_t)(s2x) & 0xFu) << 16) | (((uint32_t)(s2y) & 0xFu) << 20) |      \
     (((uint32_t)(s3x) & 0xFu) << 24) | (((uint32_t)(s3y) & 0xFu) << 28))
#define GFX11_SAMPLE_LOCS_1X                    GFX11_FILL_SREG(0, 0, 0, 0, 0, 0, 0, 0)
#define GFX11_SAMPLE_LOCS_2X                    GFX11_FILL_SREG(4, 4, -4, -4, 0, 0, 0, 0)
#define GFX11_SAMPLE_LOCS_4X                    GFX11_FILL_SREG(-2, -6, 6, -2, -6, 2, 2, 6)
#define GFX11_SAMPLE_LOCS_8X_0                  GFX11_FILL_SREG(1, -3, -1, 3, 5, 1, -3, -5)
#define GFX11_SAMPLE_LOCS_8X_1                  GFX11_FILL_SREG(-5, 5, -7, -1, 3, 7, 7, -7)
#define GFX11_CENTROID_PRIORITY_1X              0x0000000000000000ULL
#define GFX11_CENTROID_PRIORITY_2X              0x1010101010101010ULL
#define GFX11_CENTROID_PRIORITY_4X              0x3210321032103210ULL
#define GFX11_CENTROID_PRIORITY_8X              0x7654321076543210ULL

/* SPI */
#define GFX11_REG_SPI_PS_INPUT_CNTL_0           0x28644u
#define GFX11_REG_SPI_VS_OUT_CONFIG             0x286C4u
#define GFX11_REG_SPI_PS_INPUT_ENA              0x286CCu
#define GFX11_REG_SPI_PS_INPUT_ADDR             0x286D0u
#define GFX11_REG_SPI_INTERP_CONTROL_0          0x286D4u
#define GFX11_REG_SPI_PS_IN_CONTROL             0x286D8u
/* Note: 0x286DC (SPI_BARYC_SSAA_CNTL) is GFX11.5-only; absent from gfx11.json. */
#define GFX11_REG_SPI_BARYC_CNTL                0x286E0u
#define GFX11_REG_SPI_TMPRING_SIZE              0x286E8u
#define GFX11_REG_SPI_GFX_SCRATCH_BASE_LO       0x286ECu
#define GFX11_REG_SPI_GFX_SCRATCH_BASE_HI       0x286F0u
#define GFX11_REG_SPI_SHADER_IDX_FORMAT         0x28708u
#define GFX11_REG_SPI_SHADER_POS_FORMAT         0x2870Cu
#define GFX11_REG_SPI_SHADER_Z_FORMAT           0x28710u
#define GFX11_REG_SPI_SHADER_COL_FORMAT         0x28714u

/* GE / VGT (context) */
#define GFX11_REG_VGT_MULTI_PRIM_IB_RESET_INDX  0x2840Cu
#define GFX11_REG_GE_MAX_OUTPUT_PER_SUBGROUP    0x287FCu
#define GFX11_REG_VGT_HOS_MAX_TESS_LEVEL        0x28A18u
#define GFX11_REG_VGT_HOS_MIN_TESS_LEVEL        0x28A1Cu
#define GFX11_REG_VGT_ENHANCE                   0x28A50u
#define GFX11_REG_VGT_PRIMITIVEID_EN            0x28A84u
#define GFX11_REG_VGT_PRIMITIVEID_RESET         0x28A8Cu
#define GFX11_REG_VGT_DRAW_PAYLOAD_CNTL         0x28A98u
#define GFX11_VGT_DRAW_PAYLOAD_EN_PRIM          (1u << 3)
#define GFX11_REG_VGT_ESGS_RING_ITEMSIZE        0x28AACu
#define GFX11_REG_VGT_REUSE_OFF                 0x28AB4u
#define GFX11_REG_VGT_GS_MAX_VERT_OUT           0x28B38u
#define GFX11_REG_GE_NGG_SUBGRP_CNTL            0x28B4Cu
#define GFX11_REG_VGT_TESS_DISTRIBUTION         0x28B50u
#define GFX11_REG_VGT_SHADER_STAGES_EN          0x28B54u
#define GFX11_REG_VGT_LS_HS_CONFIG              0x28B58u
#define GFX11_REG_VGT_TF_PARAM                  0x28B6Cu
#define GFX11_REG_VGT_GS_INSTANCE_CNT           0x28B90u
#define GFX11_VGT_GS_INSTANCE_CNT_CNT(x)        (((uint32_t)(x) & 0x7Fu) << 2)

/* --------------------------------------------------------------------------
 * UCONFIG Registers (byte offsets, amdgfxregs.h)
 * -------------------------------------------------------------------------- */
#define GFX11_REG_VGT_PRIMITIVE_TYPE            0x30908u
#define GFX11_REG_VGT_INDEX_TYPE                0x3090Cu
#define GFX11_REG_GE_MIN_VTX_INDX               0x30924u
#define GFX11_REG_GE_INDX_OFFSET                0x30928u
#define GFX11_REG_GE_MULTI_PRIM_IB_RESET_EN     0x3092Cu
#define GFX11_REG_GE_MAX_VTX_INDX               0x30964u
#define GFX11_REG_VGT_INSTANCE_BASE_ID          0x30968u
#define GFX11_REG_GE_CNTL                       0x3096Cu
#define GFX11_REG_GE_STEREO_CNTL                0x3097Cu
#define GFX11_REG_GE_PC_ALLOC                   0x30980u
#define GFX11_REG_GE_USER_VGPR_EN               0x30988u
#define GFX11_REG_GE_VRS_RATE                   0x3098Cu
#define GFX11_REG_VGT_GS_OUT_PRIM_TYPE          0x30998u
#define GFX11_REG_PA_SU_LINE_STIPPLE_VALUE      0x30A00u
#define GFX11_REG_PA_SC_LINE_STIPPLE_STATE      0x30A04u

/* --------------------------------------------------------------------------
 * Key Context / UCONFIG bitfield macros (amdgfxregs.h)
 * -------------------------------------------------------------------------- */
/* PA_SC_*_SCISSOR_TL / BR */
#define GFX11_SCISSOR_TL_X(x)                   (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_SCISSOR_TL_Y(x)                   (((uint32_t)(x) & 0x7FFFu) << 16)
#define GFX11_SCISSOR_WINDOW_OFFSET_DISABLE     (1u << 31)
#define GFX11_SCISSOR_BR_X(x)                   (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_SCISSOR_BR_Y(x)                   (((uint32_t)(x) & 0xFFFFu) << 16)

/* PA_CL_CLIP_CNTL (0x28810) */
#define GFX11_CLIP_CNTL_DX_CLIP_SPACE_DEF       (1u << 19)
#define GFX11_CLIP_CNTL_DX_RASTERIZATION_KILL   (1u << 22)
#define GFX11_CLIP_CNTL_DX_LINEAR_ATTR_CLIP_ENA (1u << 24)
#define GFX11_CLIP_CNTL_ZCLIP_NEAR_DISABLE      (1u << 26)
#define GFX11_CLIP_CNTL_ZCLIP_FAR_DISABLE       (1u << 27)

/* PA_CL_VTE_CNTL (0x28818) */
#define GFX11_VTE_VPORT_X_SCALE_ENA             (1u << 0)
#define GFX11_VTE_VPORT_X_OFFSET_ENA            (1u << 1)
#define GFX11_VTE_VPORT_Y_SCALE_ENA             (1u << 2)
#define GFX11_VTE_VPORT_Y_OFFSET_ENA            (1u << 3)
#define GFX11_VTE_VPORT_Z_SCALE_ENA             (1u << 4)
#define GFX11_VTE_VPORT_Z_OFFSET_ENA            (1u << 5)
#define GFX11_VTE_VTX_W0_FMT                    (1u << 10)

/* PA_SU_SC_MODE_CNTL (0x28814) */
#define GFX11_SU_SC_CULL_FRONT                  (1u << 0)
#define GFX11_SU_SC_CULL_BACK                   (1u << 1)
#define GFX11_SU_SC_FACE_CW                     (1u << 2)
#define GFX11_SU_SC_POLY_MODE(x)                (((uint32_t)(x) & 0x3u) << 3)
#define GFX11_SU_SC_POLYMODE_FRONT_PTYPE(x)     (((uint32_t)(x) & 0x7u) << 5)
#define GFX11_SU_SC_POLYMODE_BACK_PTYPE(x)      (((uint32_t)(x) & 0x7u) << 8)
#define   GFX11_POLYMODE_PTYPE_POINTS           0u
#define   GFX11_POLYMODE_PTYPE_LINES            1u
#define   GFX11_POLYMODE_PTYPE_TRIANGLES        2u
#define GFX11_SU_SC_POLY_OFFSET_FRONT_ENABLE    (1u << 11)
#define GFX11_SU_SC_POLY_OFFSET_BACK_ENABLE     (1u << 12)
#define GFX11_SU_SC_PROVOKING_VTX_LAST          (1u << 19)

/* PA_SU_POLY_OFFSET_DB_FMT_CNTL (0x28B78) */
#define GFX11_POLY_OFFSET_DB_NEG_NUM_BITS(x)    ((uint32_t)(x) & 0xFFu)
#define GFX11_POLY_OFFSET_DB_IS_FLOAT_FMT       (1u << 8)

/* DB_ALPHA_TO_MASK (0x28B70) */
#define GFX11_DB_ALPHA_TO_MASK_ENABLE           (1u << 0)
#define GFX11_DB_ALPHA_TO_MASK_OFFSET0(x)       (((uint32_t)(x) & 0x3u) << 8)
#define GFX11_DB_ALPHA_TO_MASK_OFFSET1(x)       (((uint32_t)(x) & 0x3u) << 10)
#define GFX11_DB_ALPHA_TO_MASK_OFFSET2(x)       (((uint32_t)(x) & 0x3u) << 12)
#define GFX11_DB_ALPHA_TO_MASK_OFFSET3(x)       (((uint32_t)(x) & 0x3u) << 14)
#define GFX11_DB_ALPHA_TO_MASK_OFFSET_ROUND     (1u << 16)

/* DB_SHADER_CONTROL (0x2880C) — GFX11 has_export_conflict_bug WA (radv_cmd_buffer.c:12259) */
#define GFX11_DB_SHADER_OVERRIDE_INTRINSIC_RATE_ENABLE (1u << 25)
#define GFX11_DB_SHADER_OVERRIDE_INTRINSIC_RATE(x)     (((uint32_t)(x) & 0x7u) << 26)

/* PA_SU_VTX_CNTL (0x28BE4) */
#define GFX11_SU_VTX_PIX_CENTER                 (1u << 0)
#define GFX11_SU_VTX_ROUND_MODE(x)              (((uint32_t)(x) & 0x3u) << 1)
#define   GFX11_SU_VTX_ROUND_TO_EVEN            2u
#define GFX11_SU_VTX_QUANT_MODE(x)              (((uint32_t)(x) & 0x7u) << 3)
#define   GFX11_SU_VTX_QUANT_1_256TH            5u

/* PA_SU_POINT_SIZE (0x28A00) & PA_SU_POINT_MINMAX (0x28A04) */
#define GFX11_POINT_SIZE_H(x)                   (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_POINT_SIZE_W(x)                   (((uint32_t)(x) & 0xFFFFu) << 16)
#define GFX11_POINT_MINMAX_MIN(x)               (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_POINT_MINMAX_MAX(x)               (((uint32_t)(x) & 0xFFFFu) << 16)

/* PA_SU_SMALL_PRIM_FILTER_CNTL (0x28830) */
#define GFX11_SMALL_PRIM_FILTER_ENABLE          (1u << 0)

/* PA_CL_NGG_CNTL (0x28838) */
#define GFX11_CL_NGG_VERTEX_REUSE_DEPTH(x)      (((uint32_t)(x) & 0xFFu) << 2)

/* PA_CL_VRS_CNTL (0x28848) */
#define GFX11_CL_VRS_SAMPLE_ITER_COMB_MODE(x)   (((uint32_t)(x) & 0x7u) << 9)
#define   GFX11_VRS_COMB_MODE_OVERRIDE          1u

/* PA_SC_MODE_CNTL_0 (0x28A48) */
#define GFX11_SC_MODE0_MSAA_ENABLE              (1u << 0)
#define GFX11_SC_MODE0_VPORT_SCISSOR_ENABLE     (1u << 1)
#define GFX11_SC_MODE0_LINE_STIPPLE_ENABLE      (1u << 2)
#define GFX11_SC_MODE0_ALTERNATE_RBS_PER_TILE   (1u << 5)

/* PA_SC_MODE_CNTL_1 (0x28A4C) */
#define GFX11_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST (1u << 2)
#define GFX11_SC_MODE1_WALK_FENCE_ENABLE        (1u << 3)
#define GFX11_SC_MODE1_WALK_FENCE_SIZE(x)       (((uint32_t)(x) & 0x7u) << 4)
#define GFX11_SC_MODE1_SUPERTILE_WALK_ORDER_EN  (1u << 7)
#define GFX11_SC_MODE1_TILE_WALK_ORDER_EN       (1u << 8)
#define GFX11_SC_MODE1_MULTI_SE_PRIM_DISCARD_EN (1u << 17)
#define GFX11_SC_MODE1_FORCE_EOV_CNTDWN_ENABLE  (1u << 25)
#define GFX11_SC_MODE1_FORCE_EOV_REZ_ENABLE     (1u << 26)
#define GFX11_SC_MODE1_OUT_OF_ORDER_WATER_MARK(x) (((uint32_t)(x) & 0x7u) << 28)

/* PA_SC_BINNER_CNTL_0/1 (0x28C44/0x28C48) */
#define GFX11_BINNER0_BINNING_MODE(x)              (((uint32_t)(x) & 0x3u) << 0)
#define   GFX11_BINNING_ALLOWED                    0u /* V_028C44_BINNING_ALLOWED */
#define   GFX11_BINNING_DISABLED                   3u /* V_028C44_BINNING_DISABLED */
#define GFX11_BINNER0_BIN_SIZE_X_EXTEND(x)         (((uint32_t)(x) & 0x7u) << 4)
#define GFX11_BINNER0_BIN_SIZE_Y_EXTEND(x)         (((uint32_t)(x) & 0x7u) << 7)
#define GFX11_BINNER0_CONTEXT_STATES_PER_BIN(x)    (((uint32_t)(x) & 0x7u) << 10)
#define GFX11_BINNER0_PERSISTENT_STATES_PER_BIN(x) (((uint32_t)(x) & 0x1Fu) << 13)
#define GFX11_BINNER0_DISABLE_START_OF_PRIM        (1u << 18)
#define GFX11_BINNER0_FPOVS_PER_BATCH(x)           (((uint32_t)(x) & 0xFFu) << 19)
#define GFX11_BINNER0_OPTIMAL_BIN_SELECTION        (1u << 27)
#define GFX11_BINNER0_FLUSH_ON_TRANSITION          (1u << 28)
#define GFX11_BINNER1_MAX_ALLOC_COUNT(x)        (((uint32_t)(x) & 0xFFFFu) << 0)
#define GFX11_BINNER1_MAX_PRIM_PER_BATCH(x)     (((uint32_t)(x) & 0xFFFFu) << 16)

/* PA_SC_NGG_MODE_CNTL (0x28C50) */
#define GFX11_NGG_MODE_MAX_DEALLOCS_IN_WAVE(x)  (((uint32_t)(x) & 0x7FFu) << 0)

/* CB_BLEND0_CONTROL (0x28780) — GFX11 renumbered blend factors & fields */
#define GFX11_CB_BLEND_COLOR_SRCBLEND(x)        (((uint32_t)(x) & 0x1Fu) << 0)
#define GFX11_CB_BLEND_COLOR_COMB_FCN(x)        (((uint32_t)(x) & 0x7u) << 5)
#define GFX11_CB_BLEND_COLOR_DESTBLEND(x)       (((uint32_t)(x) & 0x1Fu) << 8)
#define GFX11_CB_BLEND_ALPHA_SRCBLEND(x)        (((uint32_t)(x) & 0x1Fu) << 16)
#define GFX11_CB_BLEND_ALPHA_COMB_FCN(x)        (((uint32_t)(x) & 0x7u) << 21)
#define GFX11_CB_BLEND_ALPHA_DESTBLEND(x)       (((uint32_t)(x) & 0x1Fu) << 24)
#define GFX11_CB_BLEND_SEPARATE_ALPHA_BLEND     (1u << 29)
#define GFX11_CB_BLEND_ENABLE                   (1u << 30)
#define GFX11_CB_BLEND_DISABLE_ROP3             (1u << 31)

/* V_028780_BLEND_* (GFX11+ numbering, verified in amdgfxregs.h) */
#define GFX11_BLEND_ZERO                        0u
#define GFX11_BLEND_ONE                         1u
#define GFX11_BLEND_SRC_COLOR                   2u
#define GFX11_BLEND_INV_SRC_COLOR               3u
#define GFX11_BLEND_SRC_ALPHA                   4u
#define GFX11_BLEND_INV_SRC_ALPHA               5u
#define GFX11_BLEND_DST_ALPHA                   6u
#define GFX11_BLEND_INV_DST_ALPHA               7u
#define GFX11_BLEND_DST_COLOR                   8u
#define GFX11_BLEND_INV_DST_COLOR               9u
#define GFX11_BLEND_SRC_ALPHA_SAT               10u
#define GFX11_BLEND_CONSTANT_COLOR              11u
#define GFX11_BLEND_INV_CONSTANT_COLOR          12u
#define GFX11_BLEND_SRC1_COLOR                  13u
#define GFX11_BLEND_INV_SRC1_COLOR              14u
#define GFX11_BLEND_SRC1_ALPHA                  15u
#define GFX11_BLEND_INV_SRC1_ALPHA              16u
#define GFX11_BLEND_CONSTANT_ALPHA              17u
#define GFX11_BLEND_INV_CONSTANT_ALPHA          18u

/* V_028780_COMB_* */
#define GFX11_COMB_ADD                          0u
#define GFX11_COMB_SUB                          1u
#define GFX11_COMB_MIN                          2u
#define GFX11_COMB_MAX                          3u
#define GFX11_COMB_REVSUB                       4u

/* DB_RENDER_CONTROL (0x28000) */
#define GFX11_DB_RC_STENCIL_COMPRESS_DISABLE    (1u << 5)
#define GFX11_DB_RC_DEPTH_COMPRESS_DISABLE      (1u << 6)
#define GFX11_DB_RC_DECOMPRESS_ENABLE           (1u << 12)
#define GFX11_DB_RC_MAX_ALLOWED_TILES_IN_WAVE(x) (((uint32_t)(x) & 0xFu) << 20)

/* DB_RENDER_OVERRIDE2 (0x28010) */
#define GFX11_DB_OVR2_DECOMPRESS_Z_ON_FLUSH     (1u << 8)
#define GFX11_DB_OVR2_CENTROID_COMPUTATION_MODE(x) (((uint32_t)(x) & 0x3u) << 27)

/* DB_HTILE_SURFACE (0x28ABC) */
#define GFX11_DB_HTILE_SURFACE_FULL_CACHE       (1u << 1)
#define GFX11_DB_HTILE_SURFACE_PIPE_ALIGNED     (1u << 18)
#define GFX11_DB_HTILE_SURFACE_DEFAULT          (GFX11_DB_HTILE_SURFACE_FULL_CACHE | GFX11_DB_HTILE_SURFACE_PIPE_ALIGNED)

/* DB_DEPTH_VIEW (0x28008) */
#define GFX11_DB_VIEW_SLICE_START(x)            (((uint32_t)(x) & 0x7FFu) << 0)
#define GFX11_DB_VIEW_SLICE_START_HI(x)         (((uint32_t)(x) & 0x3u) << 11)
#define GFX11_DB_VIEW_SLICE_MAX(x)              (((uint32_t)(x) & 0x7FFu) << 13)
#define GFX11_DB_VIEW_Z_READ_ONLY               (1u << 24)
#define GFX11_DB_VIEW_STENCIL_READ_ONLY         (1u << 25)
#define GFX11_DB_VIEW_MIPID(x)                  (((uint32_t)(x) & 0xFu) << 26)
#define GFX11_DB_VIEW_SLICE_MAX_HI(x)           (((uint32_t)(x) & 0x3u) << 30)

/* DB_DEPTH_SIZE_XY (0x2801C) */
#define GFX11_DB_SIZE_X_MAX(x)                  (((uint32_t)(x) & 0x3FFFu) << 0)
#define GFX11_DB_SIZE_Y_MAX(x)                  (((uint32_t)(x) & 0x3FFFu) << 16)

/* DB_Z_INFO (0x28040) */
#define GFX11_DB_Z_INFO_FORMAT(x)               (((uint32_t)(x) & 0x3u) << 0)
#define   GFX11_DB_Z_INVALID                    0u
#define   GFX11_DB_Z_16                         1u
#define   GFX11_DB_Z_24                         2u
#define   GFX11_DB_Z_32_FLOAT                   3u
#define GFX11_DB_Z_INFO_NUM_SAMPLES(x)          (((uint32_t)(x) & 0x3u) << 2)
#define GFX11_DB_Z_INFO_SW_MODE(x)              (((uint32_t)(x) & 0x1Fu) << 4)
#define GFX11_DB_Z_INFO_MAXMIP(x)               (((uint32_t)(x) & 0xFu) << 16)
#define GFX11_DB_Z_INFO_ITERATE_256(x)          (((uint32_t)(x) & 0x1u) << 20)
#define GFX11_DB_Z_INFO_DECOMPRESS_ON_N_ZPLANES(x) (((uint32_t)(x) & 0xFu) << 23)
#define GFX11_DB_Z_INFO_ALLOW_EXPCLEAR          (1u << 27)
#define GFX11_DB_Z_INFO_TILE_SURFACE_ENABLE     (1u << 29)
#define GFX11_DB_Z_INFO_ZRANGE_PRECISION        (1u << 31)

/* DB_STENCIL_INFO (0x28044) */
#define GFX11_DB_S_INFO_FORMAT(x)               (((uint32_t)(x) & 0x1u) << 0)
#define   GFX11_DB_STENCIL_INVALID              0u
#define   GFX11_DB_STENCIL_8                    1u
#define GFX11_DB_S_INFO_SW_MODE(x)              (((uint32_t)(x) & 0x1Fu) << 4)
#define GFX11_DB_S_INFO_ITERATE_256(x)          (((uint32_t)(x) & 0x1u) << 20)
#define GFX11_DB_S_INFO_TILE_STENCIL_DISABLE    (1u << 29)

/* DB_*_BASE_HI (0x28068..0x28078) */
#define GFX11_DB_BASE_HI(x)                     ((uint32_t)(x) & 0xFFu)

/* DB_DEPTH_CONTROL (0x28800) */
#define GFX11_DB_CTRL_STENCIL_ENABLE            (1u << 0)
#define GFX11_DB_CTRL_Z_ENABLE                  (1u << 1)
#define GFX11_DB_CTRL_Z_WRITE_ENABLE            (1u << 2)
#define GFX11_DB_CTRL_ZFUNC(x)                  (((uint32_t)(x) & 0x7u) << 4)
#define GFX11_DB_CTRL_BACKFACE_ENABLE           (1u << 7)
#define GFX11_DB_CTRL_STENCILFUNC(x)            (((uint32_t)(x) & 0x7u) << 8)
#define GFX11_DB_CTRL_STENCILFUNC_BF(x)         (((uint32_t)(x) & 0x7u) << 20)

/* DB_STENCIL_CONTROL (0x2842C) */
#define GFX11_DB_STENCIL_FAIL(x)                (((uint32_t)(x) & 0xFu) << 0)
#define GFX11_DB_STENCIL_ZPASS(x)               (((uint32_t)(x) & 0xFu) << 4)
#define GFX11_DB_STENCIL_ZFAIL(x)               (((uint32_t)(x) & 0xFu) << 8)
#define GFX11_DB_STENCIL_FAIL_BF(x)             (((uint32_t)(x) & 0xFu) << 12)
#define GFX11_DB_STENCIL_ZPASS_BF(x)            (((uint32_t)(x) & 0xFu) << 16)
#define GFX11_DB_STENCIL_ZFAIL_BF(x)            (((uint32_t)(x) & 0xFu) << 20)

/* DB_STENCILREFMASK (0x28430) & DB_STENCILREFMASK_BF (0x28434) */
#define GFX11_DB_SRM_TESTVAL(x)                 (((uint32_t)(x) & 0xFFu) << 0)
#define GFX11_DB_SRM_MASK(x)                    (((uint32_t)(x) & 0xFFu) << 8)
#define GFX11_DB_SRM_WRITEMASK(x)               (((uint32_t)(x) & 0xFFu) << 16)
#define GFX11_DB_SRM_OPVAL(x)                   (((uint32_t)(x) & 0xFFu) << 24)

/* CB_COLOR_CONTROL (0x28808) */
#define GFX11_CB_CTRL_DISABLE_DUAL_QUAD         (1u << 0)
#define GFX11_CB_CTRL_MODE(x)                   (((uint32_t)(x) & 0x7u) << 4)
#define   GFX11_CB_MODE_DISABLE                 0u
#define   GFX11_CB_MODE_NORMAL                  1u
#define GFX11_CB_CTRL_ROP3(x)                   (((uint32_t)(x) & 0xFFu) << 16)
#define   GFX11_CB_ROP3_COPY                    0xCCu /* 204 */

/* CB_FDCC_CONTROL (0x28424) */
#define GFX11_CB_FDCC_DISABLE_CONST_SINGLE      (1u << 9)

/* CB_RMI_GL2_CACHE_CONTROL (0x28410) & DB_RMI_L2_CACHE_CONTROL (0x2807C) */
#define GFX11_CB_GL2_DCC_WR_POLICY(x)           (((uint32_t)(x) & 0x3u) << 0)
#define GFX11_CB_GL2_COLOR_WR_POLICY(x)         (((uint32_t)(x) & 0x3u) << 2)
#define GFX11_CB_GL2_DCC_RD_POLICY(x)           (((uint32_t)(x) & 0x3u) << 20)
#define GFX11_CB_GL2_COLOR_RD_POLICY(x)         (((uint32_t)(x) & 0x3u) << 22)
#define GFX11_DB_L2_Z_WR_POLICY(x)              (((uint32_t)(x) & 0x3u) << 0)
#define GFX11_DB_L2_S_WR_POLICY(x)              (((uint32_t)(x) & 0x3u) << 2)
#define GFX11_DB_L2_HTILE_WR_POLICY(x)          (((uint32_t)(x) & 0x3u) << 4)
#define GFX11_DB_L2_ZPCPSD_WR_POLICY(x)         (((uint32_t)(x) & 0x3u) << 6)
#define GFX11_DB_L2_Z_RD_POLICY(x)              (((uint32_t)(x) & 0x3u) << 16)
#define GFX11_DB_L2_S_RD_POLICY(x)              (((uint32_t)(x) & 0x3u) << 18)
#define GFX11_DB_L2_HTILE_RD_POLICY(x)          (((uint32_t)(x) & 0x3u) << 20)
#define GFX11_CACHE_LRU_WR                      0u
#define GFX11_CACHE_STREAM_WR                   1u
#define GFX11_CACHE_LRU_RD                      0u
#define GFX11_CACHE_NOA_RD_GFX11                2u

/* CB_COLOR0_* (0x28C6C..0x28EE0) — GFX11 encodings */
#define GFX11_CB_VIEW_SLICE_START(x)            (((uint32_t)(x) & 0x1FFFu) << 0)
#define GFX11_CB_VIEW_SLICE_MAX(x)              (((uint32_t)(x) & 0x1FFFu) << 13)
#define GFX11_CB_VIEW_MIP_LEVEL(x)              (((uint32_t)(x) & 0xFu) << 26)

#define GFX11_CB_INFO_FORMAT(x)                 (((uint32_t)(x) & 0x1Fu) << 0)
#define   GFX11_CB_FMT_INVALID                  0u
#define   GFX11_CB_FMT_8                        1u
#define   GFX11_CB_FMT_16                       2u
#define   GFX11_CB_FMT_8_8                      3u
#define   GFX11_CB_FMT_32                       4u
#define   GFX11_CB_FMT_16_16                    5u
#define   GFX11_CB_FMT_10_11_11                 6u  /* V_028C70_COLOR_10_11_11 */
#define   GFX11_CB_FMT_8_8_8_8                  10u
#define   GFX11_CB_FMT_2_10_10_10               9u  /* V_028C70_COLOR_2_10_10_10 */
#define   GFX11_CB_FMT_32_32                    11u
#define   GFX11_CB_FMT_16_16_16_16              12u
#define   GFX11_CB_FMT_32_32_32_32              14u
#define GFX11_CB_INFO_LINEAR_GENERAL            (1u << 7)
#define GFX11_CB_INFO_NUMBER_TYPE(x)            (((uint32_t)(x) & 0x7u) << 8)
#define   GFX11_CB_NUM_UNORM                    0u
#define   GFX11_CB_NUM_SNORM                    1u  /* V_028C70_NUMBER_SNORM */
#define   GFX11_CB_NUM_UINT                     4u  /* V_028C70_NUMBER_UINT */
#define   GFX11_CB_NUM_SINT                     5u  /* V_028C70_NUMBER_SINT */
#define   GFX11_CB_NUM_SRGB                     6u  /* V_028C70_NUMBER_SRGB */
#define   GFX11_CB_NUM_FLOAT                    7u
#define GFX11_CB_INFO_COMP_SWAP(x)              (((uint32_t)(x) & 0x3u) << 11)
#define   GFX11_CB_SWAP_STD                     0u /* RGBA */
#define   GFX11_CB_SWAP_ALT                     1u /* BGRA */
#define   GFX11_CB_SWAP_STD_REV                 2u /* ABGR */
#define   GFX11_CB_SWAP_ALT_REV                 3u /* A8 (___X) / ARGB */
#define GFX11_CB_INFO_BLEND_CLAMP               (1u << 15)
#define GFX11_CB_INFO_BLEND_BYPASS              (1u << 16)
#define GFX11_CB_INFO_SIMPLE_FLOAT              (1u << 17)
#define GFX11_CB_INFO_ROUND_MODE                (1u << 18)

#define GFX11_CB_ATTRIB_NUM_FRAGMENTS(x)        (((uint32_t)(x) & 0x3u) << 0)
#define GFX11_CB_ATTRIB_FORCE_DST_ALPHA_1       (1u << 2)

#define GFX11_CB_ATTRIB2_MIP0_HEIGHT(x)         (((uint32_t)(x) & 0x3FFFu) << 0)
#define GFX11_CB_ATTRIB2_MIP0_WIDTH(x)          (((uint32_t)(x) & 0x3FFFu) << 14)
#define GFX11_CB_ATTRIB2_MAX_MIP(x)             (((uint32_t)(x) & 0xFu) << 28)

#define GFX11_CB_ATTRIB3_MIP0_DEPTH(x)          (((uint32_t)(x) & 0x1FFFu) << 0)
#define GFX11_CB_ATTRIB3_COLOR_SW_MODE(x)       (((uint32_t)(x) & 0x1Fu) << 14)
#define GFX11_CB_ATTRIB3_RESOURCE_TYPE(x)       (((uint32_t)(x) & 0x3u) << 24)
#define   GFX11_RSRC_TYPE_2D                    1u /* RADEON_RESOURCE_2D */
#define GFX11_CB_ATTRIB3_DCC_PIPE_ALIGNED       (1u << 30) /* S_028EE0_DCC_PIPE_ALIGNED */

/* CB_COLOR0_DCC_CONTROL (0x28C78) — GFX11 DCC fields (amdgfxregs.h:16024-16078) */
#define GFX11_CB_DCC_CTRL_MAX_UNCOMP(x)         (((uint32_t)(x) & 0x3u) << 2) /* 2 = 256B */
#define GFX11_CB_DCC_CTRL_MIN_COMP(x)           (((uint32_t)(x) & 0x1u) << 4) /* 1 = 64B (APU) */
#define GFX11_CB_DCC_CTRL_MAX_COMP(x)           (((uint32_t)(x) & 0x3u) << 5) /* 1 = 128B */
#define GFX11_CB_DCC_CTRL_INDEP_64B             (1u << 9)
#define GFX11_CB_DCC_CTRL_INDEP_128B_GFX11      (1u << 10)
#define GFX11_CB_DCC_CTRL_DISABLE_CONST_ENC_REG (1u << 18)
#define GFX11_CB_DCC_CTRL_FDCC_ENABLE           (1u << 22)
#define GFX11_CB_DCC_CTRL_COMPRESS_DISABLE      (1u << 23)

#define GFX11_CB_FDCC_CTRL_MAX_UNCOMP_256B      (2u << 2) /* MAX_BLOCK_SIZE_256B */
#define GFX11_CB_FDCC_CTRL_COMPRESS_DISABLE     (1u << 23)

/* GFX11 DCC metadata clear codes (ac_descriptors.h:29-50) */
#define GFX11_DCC_CLEAR_0000                    0x00000000u
#define GFX11_DCC_CLEAR_1111_UNORM              0x02020202u
#define GFX11_DCC_CLEAR_1111_FP16               0x04040404u
#define GFX11_DCC_CLEAR_1111_FP32               0x06060606u
#define GFX11_DCC_CLEAR_0001_UNORM              0x08080808u
#define GFX11_DCC_CLEAR_1110_UNORM              0x0A0A0A0Au
#define GFX11_DCC_UNCOMPRESSED                  0xFFFFFFFFu

/* GFX11 RB+ SX_PS_DOWNCONVERT (0x28754), SX_BLEND_OPT_EPSILON (0x28758),
 * SX_BLEND_OPT_CONTROL (0x2875C) (amdgfxregs.h:12575-12650) */
#define GFX11_SX_RT_EXPORT_NO_CONVERSION        0u
#define GFX11_SX_RT_EXPORT_32_R                 1u
#define GFX11_SX_RT_EXPORT_10_11_11             3u
#define GFX11_SX_RT_EXPORT_2_10_10_10           4u
#define GFX11_SX_RT_EXPORT_8_8_8_8              5u
#define GFX11_SX_RT_EXPORT_16_16_GR             9u

#define GFX11_SX_EPSILON_EXACT                  0u
#define GFX11_SX_EPSILON_10BIT_0_5              2u
#define GFX11_SX_EPSILON_8BIT_0_5               6u

#define GFX11_SX_OPT_CTRL_MRT0_COLOR_DISABLE    (1u << 0)
#define GFX11_SX_OPT_CTRL_MRT0_ALPHA_DISABLE    (1u << 1)
#define GFX11_SX_RT_EXPORT_MRT(i, v)            (((uint32_t)(v) & 0xFu) << ((uint32_t)(i) * 4u))
#define GFX11_SX_EPSILON_MRT(i, v)              (((uint32_t)(v) & 0xFu) << ((uint32_t)(i) * 4u))
#define GFX11_SX_OPT_CTRL_MRT_COLOR_DISABLE(i)  (1u << ((uint32_t)(i) * 4u))
#define GFX11_SX_OPT_CTRL_MRT_ALPHA_DISABLE(i)  (1u << (((uint32_t)(i) * 4u) + 1u))

#define GFX11_CB_BASE_EXT_256B(x)               ((uint32_t)(x) & 0xFFu)

/* SPI_INTERP_CONTROL_0 (0x286D4) */
#define GFX11_INTERP_FLAT_SHADE_ENA             (1u << 0)
#define GFX11_INTERP_PNT_SPRITE_ENA             (1u << 1)
#define GFX11_INTERP_PNT_SPRITE_OVRD_X(x)       (((uint32_t)(x) & 0x7u) << 2)
#define GFX11_INTERP_PNT_SPRITE_OVRD_Y(x)       (((uint32_t)(x) & 0x7u) << 5)
#define GFX11_INTERP_PNT_SPRITE_OVRD_Z(x)       (((uint32_t)(x) & 0x7u) << 8)
#define GFX11_INTERP_PNT_SPRITE_OVRD_W(x)       (((uint32_t)(x) & 0x7u) << 11)
#define   GFX11_PNT_SPRITE_SEL_0                0u
#define   GFX11_PNT_SPRITE_SEL_1                1u
#define   GFX11_PNT_SPRITE_SEL_S                2u
#define   GFX11_PNT_SPRITE_SEL_T                3u

/* SPI_PS_IN_CONTROL (0x286D8) */
#define GFX11_PS_IN_NUM_INTERP(x)               (((uint32_t)(x) & 0x3Fu) << 0)
#define GFX11_PS_IN_NUM_PRIM_INTERP(x)          (((uint32_t)(x) & 0x1Fu) << 9)
#define GFX11_PS_IN_PS_W32_EN                   (1u << 15)

/* SPI_SHADER_IDX_FORMAT (0x28708) */
#define GFX11_SPI_IDX0_1COMP                    1u
#define GFX11_SPI_IDX0_2COMP                    2u

/* SPI_PS_INPUT_CNTL_i (0x28644) */
#define GFX11_PS_IN_PRIM_ATTR                   (1u << 12)

/* SPI_SHADER_POS_FORMAT (0x2870C) */
#define GFX11_SPI_POS0_4COMP                    4u

/* SPI_SHADER_COL_FORMAT (0x28714) */
#define GFX11_SPI_COL0_ZERO                     0u
#define GFX11_SPI_COL0_32_R                     1u
#define GFX11_SPI_COL0_32_GR                    2u
#define GFX11_SPI_COL0_32_AR                    3u
#define GFX11_SPI_COL0_FP16_ABGR                4u
#define GFX11_SPI_COL0_UNORM16_ABGR             5u
#define GFX11_SPI_COL0_SNORM16_ABGR             6u
#define GFX11_SPI_COL0_UINT16_ABGR              7u
#define GFX11_SPI_COL0_SINT16_ABGR              8u
#define GFX11_SPI_COL0_32_ABGR                  9u

/* SPI_VS_OUT_CONFIG (0x286C4) */
#define GFX11_VS_OUT_EXPORT_COUNT(x)            (((uint32_t)(x) & 0x1Fu) << 1)
#define GFX11_VS_OUT_NO_PC_EXPORT               (1u << 7)
#define GFX11_VS_OUT_PRIM_EXPORT_COUNT(x)       (((uint32_t)(x) & 0x1Fu) << 8)

/* VGT_SHADER_STAGES_EN (0x28B54) */
#define GFX11_VGT_STAGES_ES_EN(x)               (((uint32_t)(x) & 0x3u) << 3)
#define   GFX11_VGT_ES_STAGE_REAL               2u
#define GFX11_VGT_STAGES_GS_EN                  (1u << 5)
#define GFX11_VGT_STAGES_PRIMGEN_EN             (1u << 13)
#define GFX11_VGT_STAGES_MAX_PRIMGRP_IN_WAVE(x) (((uint32_t)(x) & 0xFu) << 15)
#define GFX11_VGT_STAGES_GS_FAST_LAUNCH(x)      (((uint32_t)(x) & 0x3u) << 19)
#define GFX11_VGT_STAGES_GS_W32_EN              (1u << 22)
#define GFX11_VGT_STAGES_NGG_WAVE_ID_EN         (1u << 24)
#define GFX11_VGT_STAGES_PRIMGEN_PASSTHRU_EN    (1u << 25)
#define GFX11_VGT_STAGES_PRIMGEN_PASSTHRU_NOMSG (1u << 26)

/* VGT_GS_MAX_VERT_OUT (0x28B38) */
#define GFX11_VGT_GS_MAX_VERT_OUT(x)            ((uint32_t)(x) & 0x7FFu)

/* GE_MAX_OUTPUT_PER_SUBGROUP (0x287FC) */
#define GFX11_GE_MAX_VERTS_PER_SUBGROUP(x)      ((uint32_t)(x) & 0x3FFu)

/* GE_NGG_SUBGRP_CNTL (0x28B4C) */
#define GFX11_GE_NGG_PRIM_AMP_FACTOR(x)         (((uint32_t)(x) & 0x1FFu) << 0)
#define GFX11_GE_NGG_THDS_PER_SUBGRP(x)         (((uint32_t)(x) & 0x1FFu) << 9)

/* GE_CNTL (0x3096C) — GFX11 layout */
#define GFX11_GE_CNTL_PRIMS_PER_SUBGRP(x)       (((uint32_t)(x) & 0x1FFu) << 0)
#define GFX11_GE_CNTL_VERTS_PER_SUBGRP(x)       (((uint32_t)(x) & 0x1FFu) << 9)
#define GFX11_GE_CNTL_BREAK_SUBGRP_AT_EOI       (1u << 18)
#define GFX11_GE_CNTL_BREAK_PRIMGRP_AT_EOI      (1u << 20)
#define GFX11_GE_CNTL_PRIM_GRP_SIZE(x)          (((uint32_t)(x) & 0x1FFu) << 21)

/* GE_PC_ALLOC (0x30980) */
#define GFX11_GE_PC_ALLOC_OVERSUB_EN            (1u << 0)
#define GFX11_GE_PC_ALLOC_NUM_PC_LINES(x)       (((uint32_t)(x) & 0x3FFu) << 1)

/* GE_MULTI_PRIM_IB_RESET_EN (0x3092C) */
#define GFX11_GE_RESET_EN                       (1u << 0)
#define GFX11_GE_RESET_DISABLE_FOR_AUTO_INDEX   (1u << 2)

/* VGT_TESS_DISTRIBUTION (0x28B50) */
#define GFX11_TESS_DIST_ACCUM_ISOLINE(x)        (((uint32_t)(x) & 0xFFu) << 0)
#define GFX11_TESS_DIST_ACCUM_TRI(x)            (((uint32_t)(x) & 0xFFu) << 8)
#define GFX11_TESS_DIST_ACCUM_QUAD(x)           (((uint32_t)(x) & 0xFFu) << 16)
#define GFX11_TESS_DIST_DONUT_SPLIT(x)          (((uint32_t)(x) & 0x1Fu) << 24)
#define GFX11_TESS_DIST_TRAP_SPLIT(x)           (((uint32_t)(x) & 0x7u) << 29)

/* --------------------------------------------------------------------------
 * GFX11 256-bit Image 2D SRD (SQ_IMG_RSRC_WORD0..7, amdgfxregs.h 0xA004..0xA018)
 * -------------------------------------------------------------------------- */
#define GFX11_IMG_FORMAT_8_UNORM                1u  /* V_00A004_GFX11_FORMAT_8_UNORM */
#define GFX11_IMG_FORMAT_8_SNORM                2u  /* V_00A004_GFX11_FORMAT_8_SNORM */
#define GFX11_IMG_FORMAT_8_UINT                 5u  /* V_00A004_GFX11_FORMAT_8_UINT */
#define GFX11_IMG_FORMAT_8_SINT                 6u  /* V_00A004_GFX11_FORMAT_8_SINT */
#define GFX11_IMG_FORMAT_16_UNORM               7u  /* V_00A004_GFX11_FORMAT_16_UNORM */
#define GFX11_IMG_FORMAT_16_SNORM               8u  /* V_00A004_GFX11_FORMAT_16_SNORM */
#define GFX11_IMG_FORMAT_16_UINT                11u /* V_00A004_GFX11_FORMAT_16_UINT */
#define GFX11_IMG_FORMAT_16_SINT                12u /* V_00A004_GFX11_FORMAT_16_SINT */
#define GFX11_IMG_FORMAT_16_FLOAT               13u /* V_00A004_GFX11_FORMAT_16_FLOAT */
#define GFX11_IMG_FORMAT_8_8_UNORM              14u /* V_00A004_GFX11_FORMAT_8_8_UNORM */
#define GFX11_IMG_FORMAT_8_8_SNORM              15u /* V_00A004_GFX11_FORMAT_8_8_SNORM */
#define GFX11_IMG_FORMAT_8_8_UINT               18u /* V_00A004_GFX11_FORMAT_8_8_UINT */
#define GFX11_IMG_FORMAT_8_8_SINT               19u /* V_00A004_GFX11_FORMAT_8_8_SINT */
#define GFX11_IMG_FORMAT_32_UINT                20u /* V_00A004_GFX11_FORMAT_32_UINT */
#define GFX11_IMG_FORMAT_32_SINT                21u /* V_00A004_GFX11_FORMAT_32_SINT */
#define GFX11_IMG_FORMAT_32_FLOAT               22u /* V_00A004_GFX11_FORMAT_32_FLOAT */
#define GFX11_IMG_FORMAT_16_16_UNORM            23u /* V_00A004_GFX11_FORMAT_16_16_UNORM */
#define GFX11_IMG_FORMAT_16_16_SNORM            24u /* V_00A004_GFX11_FORMAT_16_16_SNORM */
#define GFX11_IMG_FORMAT_16_16_UINT             27u /* V_00A004_GFX11_FORMAT_16_16_UINT */
#define GFX11_IMG_FORMAT_16_16_SINT             28u /* V_00A004_GFX11_FORMAT_16_16_SINT */
#define GFX11_IMG_FORMAT_16_16_FLOAT            29u /* V_00A004_GFX11_FORMAT_16_16_FLOAT */
#define GFX11_IMG_FORMAT_10_11_11_FLOAT         30u /* V_00A004_GFX11_FORMAT_10_11_11_FLOAT */
#define GFX11_IMG_FORMAT_2_10_10_10_UNORM       36u /* V_00A004_GFX11_FORMAT_2_10_10_10_UNORM */
#define GFX11_IMG_FORMAT_2_10_10_10_UINT        40u /* V_00A004_GFX11_FORMAT_2_10_10_10_UINT */
#define GFX11_IMG_FORMAT_8_8_8_8_UNORM          42u /* V_00A004_GFX11_FORMAT_8_8_8_8_UNORM */
#define GFX11_IMG_FORMAT_8_8_8_8_SNORM          43u /* V_00A004_GFX11_FORMAT_8_8_8_8_SNORM */
#define GFX11_IMG_FORMAT_8_8_8_8_UINT           46u /* V_00A004_GFX11_FORMAT_8_8_8_8_UINT */
#define GFX11_IMG_FORMAT_8_8_8_8_SINT           47u /* V_00A004_GFX11_FORMAT_8_8_8_8_SINT */
#define GFX11_IMG_FORMAT_32_32_UINT             48u /* V_00A004_GFX11_FORMAT_32_32_UINT */
#define GFX11_IMG_FORMAT_32_32_SINT             49u /* V_00A004_GFX11_FORMAT_32_32_SINT */
#define GFX11_IMG_FORMAT_32_32_FLOAT            50u /* V_00A004_GFX11_FORMAT_32_32_FLOAT */
#define GFX11_IMG_FORMAT_16_16_16_16_UNORM      51u /* V_00A004_GFX11_FORMAT_16_16_16_16_UNORM */
#define GFX11_IMG_FORMAT_16_16_16_16_SNORM      52u /* V_00A004_GFX11_FORMAT_16_16_16_16_SNORM */
#define GFX11_IMG_FORMAT_16_16_16_16_UINT       55u /* V_00A004_GFX11_FORMAT_16_16_16_16_UINT */
#define GFX11_IMG_FORMAT_16_16_16_16_SINT       56u /* V_00A004_GFX11_FORMAT_16_16_16_16_SINT */
#define GFX11_IMG_FORMAT_16_16_16_16_FLOAT      57u /* V_00A004_GFX11_FORMAT_16_16_16_16_FLOAT */
#define GFX11_IMG_FORMAT_32_32_32_32_UINT       61u /* V_00A004_GFX11_FORMAT_32_32_32_32_UINT */
#define GFX11_IMG_FORMAT_32_32_32_32_SINT       62u /* V_00A004_GFX11_FORMAT_32_32_32_32_SINT */
#define GFX11_IMG_FORMAT_32_32_32_32_FLOAT      63u /* V_00A004_GFX11_FORMAT_32_32_32_32_FLOAT */
#define GFX11_IMG_FORMAT_8_SRGB                 64u /* V_00A004_GFX11_FORMAT_8_SRGB */
#define GFX11_IMG_FORMAT_8_8_SRGB               65u /* V_00A004_GFX11_FORMAT_8_8_SRGB */
#define GFX11_IMG_FORMAT_8_8_8_8_SRGB           66u /* V_00A004_GFX11_FORMAT_8_8_8_8_SRGB */
#define GFX11_IMG_FORMAT_5_9_9_9_FLOAT          67u /* V_00A004_GFX11_FORMAT_5_9_9_9_FLOAT */
#define GFX11_IMG_FORMAT_BC1_UNORM              109u /* V_00A004_GFX11_FORMAT_BC1_UNORM */
#define GFX11_IMG_FORMAT_BC1_SRGB               110u /* V_00A004_GFX11_FORMAT_BC1_SRGB */
#define GFX11_IMG_FORMAT_BC2_UNORM              111u /* V_00A004_GFX11_FORMAT_BC2_UNORM */
#define GFX11_IMG_FORMAT_BC2_SRGB               112u /* V_00A004_GFX11_FORMAT_BC2_SRGB */
#define GFX11_IMG_FORMAT_BC3_UNORM              113u /* V_00A004_GFX11_FORMAT_BC3_UNORM */
#define GFX11_IMG_FORMAT_BC3_SRGB               114u /* V_00A004_GFX11_FORMAT_BC3_SRGB */
#define GFX11_IMG_FORMAT_BC4_UNORM              115u /* V_00A004_GFX11_FORMAT_BC4_UNORM */
#define GFX11_IMG_FORMAT_BC4_SNORM              116u /* V_00A004_GFX11_FORMAT_BC4_SNORM */
#define GFX11_IMG_FORMAT_BC5_UNORM              117u /* V_00A004_GFX11_FORMAT_BC5_UNORM */
#define GFX11_IMG_FORMAT_BC5_SNORM              118u /* V_00A004_GFX11_FORMAT_BC5_SNORM */
#define GFX11_IMG_FORMAT_BC6_UFLOAT             119u /* V_00A004_GFX11_FORMAT_BC6_UFLOAT */
#define GFX11_IMG_FORMAT_BC6_SFLOAT             120u /* V_00A004_GFX11_FORMAT_BC6_SFLOAT */
#define GFX11_IMG_FORMAT_BC7_UNORM              121u /* V_00A004_GFX11_FORMAT_BC7_UNORM */
#define GFX11_IMG_FORMAT_BC7_SRGB               122u /* V_00A004_GFX11_FORMAT_BC7_SRGB */
#define GFX11_SQ_RSRC_IMG_1D                    8u  /* V_008F1C_SQ_RSRC_IMG_1D */
#define GFX11_SQ_RSRC_IMG_2D                    9u  /* V_008F1C_SQ_RSRC_IMG_2D */
#define GFX11_SQ_RSRC_IMG_3D                    10u /* V_008F1C_SQ_RSRC_IMG_3D */
#define GFX11_SQ_RSRC_IMG_CUBE                  11u /* V_008F1C_SQ_RSRC_IMG_CUBE */
#define GFX11_SQ_RSRC_IMG_1D_ARRAY              12u /* V_008F1C_SQ_RSRC_IMG_1D_ARRAY */
#define GFX11_SQ_RSRC_IMG_2D_ARRAY              13u /* V_008F1C_SQ_RSRC_IMG_2D_ARRAY */
#define GFX11_SQ_RSRC_IMG_2D_MSAA               14u /* V_008F1C_SQ_RSRC_IMG_2D_MSAA */
#define GFX11_SQ_RSRC_IMG_2D_MSAA_ARRAY         15u /* V_008F1C_SQ_RSRC_IMG_2D_MSAA_ARRAY */
#define GFX11_SW_LINEAR                         0u  /* ADDR_SW_LINEAR */

#define GFX11_IMG_W1_BASE_HI(x)                 (((uint32_t)(x) & 0xFFu) << 0)
#define GFX11_IMG_W1_MAX_MIP(x)                 (((uint32_t)(x) & 0xFu) << 16)
#define GFX11_IMG_W1_FORMAT(x)                  (((uint32_t)(x) & 0x1FFu) << 20)
#define GFX11_IMG_W1_WIDTH_LO(x)                (((uint32_t)(x) & 0x3u) << 30)

#define GFX11_IMG_W2_WIDTH_HI(x)                (((uint32_t)(x) & 0x3FFFu) << 0)
#define GFX11_IMG_W2_HEIGHT(x)                  (((uint32_t)(x) & 0xFFFFu) << 14)
#define GFX11_IMG_W2_RESOURCE_LEVEL(x)          (((uint32_t)(x) & 0x1u) << 31)

#define GFX11_IMG_W3_DST_SEL_X(x)               (((uint32_t)(x) & 0x7u) << 0)
#define GFX11_IMG_W3_DST_SEL_Y(x)               (((uint32_t)(x) & 0x7u) << 3)
#define GFX11_IMG_W3_DST_SEL_Z(x)               (((uint32_t)(x) & 0x7u) << 6)
#define GFX11_IMG_W3_DST_SEL_W(x)               (((uint32_t)(x) & 0x7u) << 9)
#define GFX11_IMG_W3_BASE_LEVEL(x)              (((uint32_t)(x) & 0xFu) << 12)
#define GFX11_IMG_W3_LAST_LEVEL(x)              (((uint32_t)(x) & 0xFu) << 16)
#define GFX11_IMG_W3_SW_MODE(x)                 (((uint32_t)(x) & 0x1Fu) << 20)
#define GFX11_IMG_W3_BC_SWIZZLE(x)              (((uint32_t)(x) & 0x7u) << 25)
#define   GFX11_BC_SWIZZLE_XYZW                 0u
#define   GFX11_BC_SWIZZLE_ZYXW                 4u
#define GFX11_IMG_W3_TYPE(x)                    (((uint32_t)(x) & 0xFu) << 28)

/* For linear 2D non-array images on GFX10.3/GFX11, word 4 holds (pitch_px - 1). */
#define GFX11_IMG_W4_DEPTH_OR_PITCH_LO(x)       (((uint32_t)(x) & 0x1FFFu) << 0)
#define GFX11_IMG_W4_PITCH_MSB(x)               (((uint32_t)(x) & 0x1u) << 13)
#define GFX11_IMG_W4_BASE_ARRAY(x)              (((uint32_t)(x) & 0x3FFFu) << 16)

#define GFX11_IMG_W5_ARRAY_PITCH(x)             (((uint32_t)(x) & 0xFu) << 0)
#define GFX11_IMG_W5_PERF_MOD(x)                (((uint32_t)(x) & 0x7u) << 20)
#define GFX11_IMG_W5_MIN_LOD_LO(x)              (((uint32_t)(x) & 0x1Fu) << 27)
#define GFX11_IMG_W6_MIN_LOD_HI(x)              (((uint32_t)(x) & 0x7Fu) << 0)
#define GFX11_IMG_W6_MAX_UNCOMP(x)              (((uint32_t)(x) & 0x3u) << 15)
#define GFX11_IMG_W6_MAX_COMP(x)                (((uint32_t)(x) & 0x3u) << 17)
#define GFX11_IMG_W6_META_PIPE_ALIGNED          (1u << 19)
#define GFX11_IMG_W6_WRITE_COMPRESS_EN          (1u << 20)
#define GFX11_IMG_W6_COMPRESSION_EN             (1u << 21)
#define GFX11_IMG_W6_META_ADDR_LO(x)            (((uint32_t)(x) & 0xFFu) << 24)

/* --------------------------------------------------------------------------
 * GFX11 128-bit Sampler SRD (SQ_IMG_SAMP_WORD0..3, amdgfxregs.h 0x8F30..0x8F3C)
 * -------------------------------------------------------------------------- */
#define GFX11_SAMP_W0_CLAMP_X(x)                (((uint32_t)(x) & 0x7u) << 0)
#define GFX11_SAMP_W0_CLAMP_Y(x)                (((uint32_t)(x) & 0x7u) << 3)
#define GFX11_SAMP_W0_CLAMP_Z(x)                (((uint32_t)(x) & 0x7u) << 6)
#define   GFX11_TEX_WRAP                        0u /* V_008F30_SQ_TEX_WRAP */
#define   GFX11_TEX_MIRROR                      1u /* V_008F30_SQ_TEX_MIRROR */
#define   GFX11_TEX_CLAMP_LAST_TEXEL            2u /* V_008F30_SQ_TEX_CLAMP_LAST_TEXEL */
#define   GFX11_TEX_MIRROR_ONCE_LAST_TEXEL      3u /* V_008F30_SQ_TEX_MIRROR_ONCE_LAST_TEXEL */
#define   GFX11_TEX_CLAMP_BORDER                6u /* V_008F30_SQ_TEX_CLAMP_BORDER */
#define GFX11_SAMP_W0_MAX_ANISO_RATIO(x)        (((uint32_t)(x) & 0x7u) << 9)
#define GFX11_SAMP_W0_DEPTH_COMPARE_FUNC(x)     (((uint32_t)(x) & 0x7u) << 12)
#define GFX11_SAMP_W0_FORCE_UNNORMALIZED        (1u << 15) /* S_008F30_FORCE_UNNORMALIZED(1) */
#define GFX11_SAMP_W0_ANISO_THRESHOLD(x)        (((uint32_t)(x) & 0x7u) << 16)
#define GFX11_SAMP_W0_ANISO_BIAS(x)             (((uint32_t)(x) & 0x3Fu) << 21)
#define GFX11_SAMP_W0_TRUNC_COORD               (1u << 27) /* S_008F30_TRUNC_COORD(1): GFX11 conformant floor */
#define GFX11_SAMP_W0_DISABLE_CUBE_WRAP         (1u << 28)

#define GFX11_SAMP_W1_MIN_LOD(x)                (((uint32_t)(x) & 0xFFFu) << 0)
#define GFX11_SAMP_W1_MAX_LOD(x)                (((uint32_t)(x) & 0xFFFu) << 12)
#define GFX11_SAMP_W1_PERF_MIP(x)               (((uint32_t)(x) & 0xFu) << 24)

#define GFX11_SAMP_W2_XY_MAG_FILTER(x)          (((uint32_t)(x) & 0x3u) << 20)
#define GFX11_SAMP_W2_XY_MIN_FILTER(x)          (((uint32_t)(x) & 0x3u) << 22)
#define GFX11_SAMP_W2_MIP_FILTER(x)             (((uint32_t)(x) & 0x3u) << 26)
#define   GFX11_TEX_XY_FILTER_POINT             0u
#define   GFX11_TEX_XY_FILTER_BILINEAR          1u
#define   GFX11_TEX_XY_FILTER_ANISO_POINT       2u
#define   GFX11_TEX_XY_FILTER_ANISO_BILINEAR    3u
#define   GFX11_TEX_MIP_FILTER_NONE             0u /* V_008F38_SQ_TEX_MIP_FILTER_NONE */
#define   GFX11_TEX_MIP_FILTER_POINT            1u /* V_008F38_SQ_TEX_MIP_FILTER_POINT */
#define   GFX11_TEX_MIP_FILTER_LINEAR           2u /* V_008F38_SQ_TEX_MIP_FILTER_LINEAR */
#define GFX11_SAMP_W2_ANISO_OVERRIDE            (1u << 29)

#define GFX11_SAMP_W3_BORDER_COLOR_PTR(x)       (((uint32_t)(x) & 0xFFFu) << 18) /* S_008F3C_BORDER_COLOR_PTR_GFX11 */
#define GFX11_SAMP_W3_BORDER_COLOR_TYPE(x)      (((uint32_t)(x) & 0x3u) << 30)
#define   GFX11_TEX_BORDER_TRANS_BLACK          0u
#define   GFX11_TEX_BORDER_OPAQUE_BLACK         1u /* V_008F3C_SQ_TEX_BORDER_COLOR_OPAQUE_BLACK */
#define   GFX11_TEX_BORDER_OPAQUE_WHITE         2u /* V_008F3C_SQ_TEX_BORDER_COLOR_OPAQUE_WHITE */
#define   GFX11_TEX_BORDER_REGISTER             3u /* V_008F3C_SQ_TEX_BORDER_COLOR_REGISTER (custom table) */

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_GFX11_GFX_REGS_H */
