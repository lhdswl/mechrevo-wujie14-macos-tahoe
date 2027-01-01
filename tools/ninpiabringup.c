/*
 * ninpiabringup.c — Clean-room AMD Phoenix (GC 11.0.1 / PSP 13.0.4 / SMU 13.0.4 /
 *                   GFXHUB 3.0.3 / MMHUB 3.0.1 / MES 11.0 / VCN 4.0.2) cold-boot
 *                   hardware bringup utility talking strictly to NinpiaKMD ('NPGA').
 *
 * All register offsets, bitfields, MQD layouts, doorbell ranges, and firmware
 * load steps are derived strictly from MIT-licensed AMD asic_reg / amdgpu headers.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ninpia/NinpiaKmdAbi.h"
#include "ninpia_ucode_hdr.h"
#include "amd_mit/mes_v11_api_def.h"
#include "amd_mit/v11_structs.h"
#include "amd_mit/clearstate_defs.h"
#include "amd_mit/clearstate_gfx11.h"

/* Exact AMD Phoenix IP Discovery BAR5 MMIO dword offsets (MIT amdgpu asic_reg) */
#define REG_NBIO_DOORBELL_APER_EN       0x0DE0u
#define REG_NBIO_DB_SELFRING_BASE_HI    0x0E13u /* 0x0D20 + 0x00F3 */
#define REG_NBIO_DB_SELFRING_BASE_LO    0x0E14u /* 0x0D20 + 0x00F4 */
#define REG_NBIO_DB_SELFRING_CNTL       0x0E15u /* 0x0D20 + 0x00F5 */
#define REG_NBIO_HDP_FLUSH              0x0E17u /* 0x0D20 + 0x00F7 */
#define REG_NBIO_HDP_INVAL              0x0E1Au /* 0x0D20 + 0x00FA */
#define REG_GC_SDMA0_CNTL               0x127Cu /* 0x1260 + 0x001C */
#define REG_GC_SDMA0_F32_CNTL           0xF89Au /* 0xA000 + 0x589A */
#define REG_GC_GRBM_CNTL                0x2000u /* 0x1260 + 0x0DA0 */
#define REG_GC_GRBM_STATUS              0x2004u
#define REG_GC_CP_STAT                  0x21A0u
#define REG_GC_CP_RB_WPTR_POLL_CNTL     0x21C2u
#define REG_GC_PA_CL_ENHANCE            0x2285u /* 0x1260 + 0x1025 */
#define REG_GC_TA_CNTL_AUX              0x2542u /* 0x1260 + 0x12E2 */
#define REG_GC_DB_RING_CONTROL          0x261Bu /* 0x1260 + 0x13BB */
#define REG_GC_GB_ADDR_CONFIG           0x263Eu
#define REG_GC_CP_DEVICE_ID             0x304Bu
#define REG_GC_CP_RB_DB_RANGE_LO        0x305Au /* gc_11_0_0: 0x1260 + 0x1DFA */
#define REG_GC_CP_RB_DB_RANGE_HI        0x305Bu /* gc_11_0_0: 0x1260 + 0x1DFB */
#define REG_GC_CP_MEC_DB_RANGE_LO       0x305Cu /* gc_11_0_0: 0x1260 + 0x1DFC */
#define REG_GC_CP_MEC_DB_RANGE_HI       0x305Du /* gc_11_0_0: 0x1260 + 0x1DFD */
#define REG_GC_CP_DEBUG                 0x307Fu /* gc_11_0_0: 0x1260 + 0x1E1F (bit15 = CPG_UTCL1_ERROR_HALT_DISABLE) */
#define REG_GC_CP_PQ_WPTR_POLL_CNTL     0x3083u
#define REG_GC_CP_MAX_CONTEXT           0x30AEu
#define REG_GC_CP_PQ_STATUS             0x30B8u /* gc_11_0_0: 0x1260 + 0x1E58 */
#define REG_GC_CP_GFX_HQD_ACTIVE        0x30E0u /* gc_11_0_0: 0x1260 + 0x1E80 */
#define REG_GC_CP_GFX_HQD_RPTR          0x30E8u /* gc_11_0_0: 0x1260 + 0x1E88 */
#define REG_GC_CP_RB_DOORBELL_CNTL      0x30EDu /* gc_11_0_0: 0x1260 + 0x1E8D */
#define REG_GC_CP_GFX_HQD_CNTL          0x30EFu /* gc_11_0_0: 0x1260 + 0x1E8F */
#define REG_GC_CP_GFX_HQD_WPTR          0x30F1u /* gc_11_0_0: 0x1260 + 0x1E91 */
#define REG_GC_CPF_GCR_CNTL             0x31B3u /* 0x1260 + 0x1F53 */
#define REG_GC_CP_MEC_CNTL              0xA802u
#define REG_GC_CP_ME_CNTL               0xA803u
#define REG_GC_GRBM_GFX_CNTL            0xA900u
#define REG_GC_PA_SC_ENHANCE_3          0xA944u /* 0xA000 + 0x0944 */
#define REG_GC_PA_SC_VRS_SURF_CNTL_1    0xA960u /* 0xA000 + 0x0960 */
#define REG_GC_RLC_CSIB_ADDR_LO         0xA987u /* 0xA000 + 0x0987 */
#define REG_GC_RLC_CSIB_ADDR_HI         0xA988u /* 0xA000 + 0x0988 */
#define REG_GC_RLC_CSIB_LENGTH          0xA989u /* 0xA000 + 0x0989 */
#define REG_GC_RLC_CP_SCHEDULERS        0xA98Au
#define REG_GC_SH_MEM_BASES             0xA9E3u /* 0xA000 + 0x09E3 */
#define REG_GC_SH_MEM_CONFIG            0xA9E4u /* 0xA000 + 0x09E4 */
#define REG_GC_TCP_CNTL                 0xB9A2u /* 0xA000 + 0x19A2 */
#define REG_GC_TCP_CNTL2                0xB9A3u /* 0xA000 + 0x19A3 */
#define REG_GC_CP_MES_PRGRM_CNTR_LO     0xC800u /* gc_11_0_0: 0xA000 + 0x2800 */
#define REG_GC_CP_MES_CNTL              0xC807u /* gc_11_0_0: 0xA000 + 0x2807 */
#define REG_GC_CP_MES_GP3_LO            0xC849u /* gc_11_0_0: 0xA000 + 0x2849 */
#define REG_GC_CP_MES_PRGRM_CNTR_HI     0xC89Du /* gc_11_0_0: 0xA000 + 0x289D */
#define REG_GC_GL2C_CTRL3               0xCE0Cu /* 0xA000 + 0x2E0C */
#define REG_GC_RLC_SRM_CNTL             0xEC80u /* 0xA000 + 0x4C80 */
#define REG_GC_CGTT_GS_NGG_CLK_CTRL     0xF087u /* 0xA000 + 0x5087 */

/* GC 11.0.1 HQD / MQD registers (seg0 = 0x1260) */
#define REG_CP_MQD_BASE_ADDR            0x3209u
#define REG_CP_MQD_BASE_ADDR_HI         0x320Au
#define REG_CP_HQD_ACTIVE               0x320Bu
#define REG_CP_HQD_VMID                 0x320Cu
#define REG_CP_HQD_PERSISTENT_STATE     0x320Du
#define REG_CP_HQD_PQ_BASE              0x3211u
#define REG_CP_HQD_PQ_BASE_HI           0x3212u
#define REG_CP_HQD_PQ_RPTR              0x3213u
#define REG_CP_HQD_PQ_RPTR_REPORT_LO    0x3214u
#define REG_CP_HQD_PQ_RPTR_REPORT_HI    0x3215u
#define REG_CP_HQD_PQ_WPTR_POLL_LO      0x3216u
#define REG_CP_HQD_PQ_WPTR_POLL_HI      0x3217u
#define REG_CP_HQD_PQ_DOORBELL_CNTL     0x3218u
#define REG_CP_HQD_PQ_CONTROL           0x321Au
#define REG_CP_HQD_DEQUEUE_REQ          0x3221u
#define REG_CP_MQD_CONTROL              0x322Bu
#define REG_CP_HQD_EOP_BASE_LO          0x322Eu
#define REG_CP_HQD_EOP_BASE_HI          0x322Fu
#define REG_CP_HQD_EOP_CONTROL          0x3230u
#define REG_CP_HQD_PQ_WPTR_LO           0x323Fu
#define REG_CP_HQD_PQ_WPTR_HI           0x3240u

/* GFXHUB 3.0.3 GART / Aperture / TLB (seg0 = 0x1260) */
#define REG_GCMC_VM_FB_OFFSET           0x2807u
#define REG_GCMC_VM_SYS_AP_DEF_LSB      0x2808u
#define REG_GCMC_VM_SYS_AP_DEF_MSB      0x2809u
#define REG_GCVM_L2_CNTL                0x281Cu
#define REG_GCVM_L2_CNTL2               0x281Du
#define REG_GCVM_L2_CNTL3               0x281Eu
#define REG_GCVM_L2_CNTL4               0x2834u
#define REG_GCVM_L2_CNTL5               0x283Au
#define REG_GCVM_L2_FAULT_STATUS        0x2828u
#define REG_GCVM_L2_FAULT_ADDR_LO       0x2829u
#define REG_GCVM_L2_FAULT_ADDR_HI       0x282Au
#define REG_GCVM_ID_AP_LOW_LO           0x282Eu
#define REG_GCVM_ID_AP_LOW_HI           0x282Fu
#define REG_GCVM_ID_AP_HIGH_LO          0x2830u
#define REG_GCVM_ID_AP_HIGH_HI          0x2831u
#define REG_GCVM_ID_PHYS_OFF_LO         0x2832u
#define REG_GCVM_ID_PHYS_OFF_HI         0x2833u
#define REG_GCMC_VM_FB_LOC_BASE         0x28D8u
#define REG_GCMC_VM_FB_LOC_TOP          0x28D9u
#define REG_GCMC_VM_AGP_TOP             0x28DAu
#define REG_GCMC_VM_AGP_BOT             0x28DBu
#define REG_GCMC_VM_AGP_BASE            0x28DCu
#define REG_GCMC_VM_SYS_AP_LOW          0x28DDu
#define REG_GCMC_VM_SYS_AP_HIGH         0x28DEu
#define REG_GCMC_VM_MX_L1_TLB_CNTL      0x28DFu
#define REG_GCVM_CTX0_CNTL              0x28E8u
#define REG_GCVM_INV_ENG17_REQ          0x291Cu
#define REG_GCVM_INV_ENG17_ACK          0x292Eu
#define REG_GCVM_INV_ENG0_RANGE_LO      0x292Fu /* 0x1260 + 0x16CF, stride 2 */
#define REG_GCVM_CTX0_BASE_LO           0x2953u
#define REG_GCVM_CTX0_BASE_HI           0x2954u
#define REG_GCVM_CTX0_START_LO          0x2973u
#define REG_GCVM_CTX0_START_HI          0x2974u
#define REG_GCVM_CTX0_END_LO            0x2993u
#define REG_GCVM_CTX0_END_HI            0x2994u

/* MMHUB 3.0.1 GART / Aperture / TLB (seg1 = 0x1A000) */
#define REG_MMVM_L2_CNTL                0x1A700u
#define REG_MMVM_L2_CNTL2               0x1A701u
#define REG_MMVM_L2_CNTL3               0x1A702u
#define REG_MMVM_ID_AP_LOW_LO           0x1A712u
#define REG_MMVM_ID_AP_LOW_HI           0x1A713u
#define REG_MMVM_ID_AP_HIGH_LO          0x1A714u
#define REG_MMVM_ID_AP_HIGH_HI          0x1A715u
#define REG_MMVM_ID_PHYS_OFF_LO         0x1A716u
#define REG_MMVM_ID_PHYS_OFF_HI         0x1A717u
#define REG_MMVM_L2_CNTL4               0x1A718u
#define REG_MMVM_L2_CNTL5               0x1A71Eu
#define REG_MMVM_CTX0_CNTL              0x1A740u
#define REG_MMVM_INV_ENG17_REQ          0x1A774u
#define REG_MMVM_INV_ENG17_ACK          0x1A786u
#define REG_MMVM_INV_ENG0_RANGE_LO      0x1A787u /* 0x1A000 + 0x0787, stride 2 */
#define REG_MMVM_CTX0_BASE_LO           0x1A7ABu
#define REG_MMVM_CTX0_BASE_HI           0x1A7ACu
#define REG_MMVM_CTX0_START_LO          0x1A7CBu
#define REG_MMVM_CTX0_START_HI          0x1A7CCu
#define REG_MMVM_CTX0_END_LO            0x1A7EBu
#define REG_MMVM_CTX0_END_HI            0x1A7ECu
#define REG_MMMC_VM_SYS_AP_DEF_LSB      0x1A8D8u
#define REG_MMMC_VM_SYS_AP_DEF_MSB      0x1A8D9u
#define REG_MMMC_VM_AGP_TOP             0x1A8EEu
#define REG_MMMC_VM_AGP_BOT             0x1A8EFu
#define REG_MMMC_VM_AGP_BASE            0x1A8F0u
#define REG_MMMC_VM_SYS_AP_LOW          0x1A8F1u
#define REG_MMMC_VM_SYS_AP_HIGH         0x1A8F2u
#define REG_MMMC_VM_MX_L1_TLB_CNTL      0x1A8F3u

/* VCN 4.0.2 (seg1 = 0x7E00, verified from vcn_4_0_0_offset.h & vcn_4_0_0_sh_mask.h) */
#define REG_VCN_PGFSM_CONFIG            0x7E00u /* 0x7E00 + 0x0000 */
#define REG_VCN_PGFSM_STATUS            0x7E01u /* 0x7E00 + 0x0001 */
#define REG_VCN_POWER_STATUS            0x7E02u
#define REG_VCN_DPG_LMA_CTL             0x7E11u /* 0x7E00 + 0x0011 */
#define REG_VCN_DPG_LMA_DATA            0x7E12u /* 0x7E00 + 0x0012 */
#define REG_VCN_DPG_LMA_MASK            0x7E13u /* 0x7E00 + 0x0013 */
#define REG_VCN_DPG_PAUSE               0x7E14u /* 0x7E00 + 0x0014 */
#define REG_VCN_GFX10_ADDR_CONFIG       0x7E42u /* 0x7E00 + 0x0042 */
#define REG_VCN_RB1_DB_CTRL             0x7E72u
#define REG_VCN_RB_ENABLE               0x7E85u /* RB1_EN = bit 2 (0x4) */
#define REG_VCN_RB_RPTR                 0x7EACu
#define REG_VCN_RB_WPTR                 0x7EADu
#define REG_VCN_CGC_GATE                0x7EC1u /* 0x7E00 + 0x00C1 */
#define REG_VCN_CGC_CTRL                0x7EC2u /* 0x7E00 + 0x00C2 */
#define REG_VCN_SUVD_CGC_GATE           0x7EC4u /* 0x7E00 + 0x00C4 */
#define REG_VCN_SUVD_CGC_CTRL           0x7EC6u /* 0x7E00 + 0x00C6 */
#define REG_VCN_MASTINT_EN              0x7EE1u /* VCPU_EN = bit 1 (0x2) */
#define REG_VCN_RB_BASE_LO              0x7EEAu
#define REG_VCN_RB_BASE_HI              0x7EEBu
#define REG_VCN_RB_SIZE                 0x7EECu
#define REG_VCN_RB_ARB_CTRL             0x7F06u /* VCPU_DIS = bit 3 (0x8) */
#define REG_VCN_STATUS                  0x7F43u /* VCPU_REPORT = bit 1 (0x2) */
#define REG_VCN_SOFT_RESET              0x7F47u
#define REG_VCN_CACHE_OFF0              0x7F80u
#define REG_VCN_CACHE_SZ0               0x7F81u
#define REG_VCN_CACHE_OFF1              0x7F82u
#define REG_VCN_CACHE_SZ1               0x7F83u
#define REG_VCN_CACHE_OFF2              0x7F84u
#define REG_VCN_CACHE_SZ2               0x7F85u
#define REG_VCN_NONCACHE_OFF0           0x7F92u /* 0x7E00 + 0x0192 */
#define REG_VCN_NONCACHE_SZ0            0x7F93u /* 0x7E00 + 0x0193 */
#define REG_VCN_VCPU_CNTL               0x7F96u /* CLK_EN=bit9, PRB_TO=<<20, BLK_RST=bit28 */
#define REG_VCN_MPC_CNTL                0x7FD4u /* 0x7E00 + 0x01D4 */
#define REG_VCN_MPC_SET_MUXA0           0x7FD6u /* 0x7E00 + 0x01D6 */
#define REG_VCN_MPC_SET_MUXB0           0x7FD8u /* 0x7E00 + 0x01D8 */
#define REG_VCN_MPC_SET_MUX             0x7FDAu /* 0x7E00 + 0x01DA */
#define REG_VCN_LMI_NC0_BAR_LO          0x8040u /* 0x7E00 + 0x0240 */
#define REG_VCN_LMI_NC0_BAR_HI          0x8041u /* 0x7E00 + 0x0241 */
#define REG_VCN_LMI_BAR0_LO             0x8044u
#define REG_VCN_LMI_BAR0_HI             0x8045u
#define REG_VCN_LMI_BAR1_LO             0x8070u
#define REG_VCN_LMI_BAR1_HI             0x8071u
#define REG_VCN_LMI_BAR2_LO             0x8074u
#define REG_VCN_LMI_BAR2_HI             0x8075u
#define REG_VCN_LMI_CTRL2               0x80AEu /* STALL_ARB_UMC = bit 8 */
#define REG_VCN_LMI_CTRL                0x80B0u

/* Non-overlapping BAR0 VRAM layout (strictly >= 32 MiB, completely clear of Head 0 FB [0..32 MiB) up to 4K!) */
#define VRAM_PSP_RING_OFF               0x02010000ull
#define VRAM_FW_BUF_OFF                 0x04000000ull
#define VRAM_TMR_PRIMARY_OFF            0x10000000ull
#define VRAM_TMR_FALLBACK_OFF           0x08000000ull
#define VRAM_TMR_SIZE                   0x04A00000ull

#define VRAM_GART_PT_OFF                0x02100000ull
#define VRAM_SCRATCH_OFF                0x021F0000ull

#define VRAM_KIQ_RING_OFF               0x02200000ull
#define VRAM_KIQ_MQD_OFF                0x02204000ull
#define VRAM_KIQ_EOP_OFF                0x02206000ull
#define VRAM_KIQ_WB_OFF                 0x02208000ull

#define VRAM_MES_RING_OFF               0x02210000ull
#define VRAM_MES_MQD_OFF                0x02214000ull
#define VRAM_MES_EOP_OFF                0x02216000ull
#define VRAM_MES_WB_OFF                 0x02218000ull
#define VRAM_MES_SCH_CTX_OFF            0x02220000ull
#define VRAM_MES_RSRC1_OFF              0x02228000ull

#define VRAM_COMP_RING_OFF              0x02240000ull
#define VRAM_COMP_RING_DW               4096u         /* 16 KiB ring (QUEUE_SIZE=11, 16x 256-dw MEC chunks) */
#define VRAM_COMP_MQD_OFF               0x02244000ull
#define VRAM_COMP_EOP_OFF               0x02246000ull
#define VRAM_COMP_WB_OFF                0x02248000ull /* rptr@+0, wptr@+16, fence@+256 */

#define VRAM_GFX_RING_OFF               0x02260000ull
#define VRAM_GFX_RING_DW                2048u         /* 8 KiB ring for CSB + Metal render IBs */
#define VRAM_GFX_MQD_OFF                0x02264000ull
#define VRAM_GFX_CSA_OFF                0x02268000ull
#define VRAM_GFX_WB_OFF                 0x02278000ull /* rptr@+0, wptr@+16, fence@+256 */
#define VRAM_RLC_CSB_OFF                0x02280000ull /* 16 KiB GFX11 Clear State Buffer */

#define VRAM_VCN_STACK_OFF              0x02300000ull /* 128 KiB (AMDGPU_VCN_STACK_SIZE) */
#define VRAM_VCN_CTX_OFF                0x02320000ull /* 512 KiB (AMDGPU_VCN_CONTEXT_SIZE = 0x80000) */
#define VRAM_VCN_SHARED_OFF             0x023A0000ull /*   4 KiB (amdgpu_vcn4_fw_shared) */
#define VRAM_VCN_RING_OFF               0x023B0000ull /*   4 KiB ring + 4 KiB fence */

/* Official SOC21 Navi10 32-bit dword doorbell indices (= 64-bit assignment << 1) */
#define DB_IDX_COMP0                    0x006u /* AMDGPU_NAVI10_DOORBELL_MEC_RING0 (0x003) << 1 */
#define DB_IDX_MES_SCHED                0x016u /* AMDGPU_NAVI10_DOORBELL_MES_RING0 (0x00B) << 1 */
#define DB_IDX_MES_KIQ                  0x018u /* AMDGPU_NAVI10_DOORBELL_MES_RING1 (0x00C) << 1 */
#define DB_IDX_GFX0                     0x116u /* AMDGPU_NAVI10_DOORBELL_GFX_RING0 (0x08B) << 1 */

/* Exact MIT amdgpu_vcn.h amdgpu_vcn4_fw_shared layout */
struct NinpiaVcn4FwShared {
    uint32_t present_flag_0;   /* +0  */
    uint8_t  pad[12];          /* +4  */
    uint8_t  sq_is_enabled;    /* +16 */
    uint8_t  sq_queue_mode;    /* +17 */
    uint8_t  sq_queue_status;  /* +18 */
    uint8_t  sq_pad[5];        /* +19 */
    uint8_t  pad1[8];          /* +24 */
    uint8_t  fw_log[16];       /* +32 */
    uint8_t  pad2[20];         /* +48 */
    uint32_t rb_setup[13];     /* +68..119 (52 bytes) */
    uint8_t  smu_if_type;      /* +120 (1 = APU) */
    uint8_t  smu_pad[3];       /* +121 */
    uint8_t  drm_key_method;   /* +124 (2 = VCNFW_ASD_HANDSHAKING) */
    uint8_t  drm_key_resv[3];  /* +125 */
    uint8_t  pad3[9];          /* +128 */
    uint8_t  decouple[8];      /* +137 */
    uint8_t  tail_pad[3];      /* align to 148B */
};

typedef struct {
    io_connect_t conn;
    uint64_t fb_mc;
    uint64_t fb_phys;
    uint64_t fb_size;
    uint64_t bar0_len;
    uint64_t db_phys;
    uint64_t vcn_fw_mc;
    uint32_t vcn_fw_sz;
    uint64_t mes_start[2]; /* pipe 0 (sched), pipe 1 (KIQ) */
} BringupCtx;

static uint32_t rreg(const BringupCtx *c, uint32_t dw) {
    uint64_t in[2] = { dw, 1ull };
    uint32_t out = 0;
    size_t sz = sizeof(out);
    if (IOConnectCallMethod(c->conn, NINPIA_SEL_READ_REGS, in, 2, NULL, 0, NULL, NULL, &out, &sz) != KERN_SUCCESS)
        return 0xFFFFFFFFu;
    return out;
}

static void wreg(const BringupCtx *c, uint32_t dw, uint32_t val) {
    uint64_t in[3] = { dw, val, 1ull };
    uint64_t out = 0;
    uint32_t cnt = 1;
    (void)IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_WRITE_REG, in, 3, &out, &cnt);
}

static void ring_db64(const BringupCtx *c, uint32_t db_idx, uint64_t val) {
    uint64_t in[3] = { (uint64_t)db_idx * 4ull, val & 0xFFFFFFFFull, val >> 32 };
    (void)IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_DOORBELL, in, 3, NULL, NULL);
}

static int vram_write_buf(const BringupCtx *c, uint64_t off, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        size_t chunk = (len - done > 4096u) ? 4096u : (len - done);
        uint64_t in[3] = { 2ull, off + done, chunk };
        kern_return_t kr = IOConnectCallMethod(c->conn, NINPIA_SEL_PRIV_VRAM_RW, in, 3,
                                               p + done, chunk, NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) return -1;
        done += chunk;
    }
    return 0;
}

static int vram_zero(const BringupCtx *c, uint64_t off, size_t len) {
    static uint8_t zeros[4096];
    size_t done = 0;
    while (done < len) {
        size_t chunk = (len - done > sizeof(zeros)) ? sizeof(zeros) : (len - done);
        if (vram_write_buf(c, off + done, zeros, chunk) != 0) return -1;
        done += chunk;
    }
    return 0;
}

static uint32_t vram_read32(const BringupCtx *c, uint64_t off) {
    /* Invalidate HDP read cache before reading GPU-written VRAM fences over BAR0 */
    wreg(c, REG_NBIO_HDP_INVAL, 0u);
    wreg(c, REG_NBIO_HDP_FLUSH, 0u);
    uint64_t in[3] = { 0ull, off, 1ull };
    uint32_t v = 0;
    size_t sz = sizeof(v);
    (void)IOConnectCallMethod(c->conn, NINPIA_SEL_PRIV_VRAM_RW, in, 3, NULL, 0, NULL, NULL, &v, &sz);
    return v;
}

static uint64_t vram_read64(const BringupCtx *c, uint64_t off) {
    uint64_t lo = vram_read32(c, off);
    uint64_t hi = vram_read32(c, off + 4ull);
    return (hi << 32) | lo;
}

static int smu_msg(const BringupCtx *c, uint32_t msg, uint32_t arg, uint32_t *out_arg) {
    uint64_t in[2] = { msg, arg };
    uint64_t out[2] = { 0, 0 };
    uint32_t cnt = 2;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_SMU_MSG, in, 2, out, &cnt);
    if (out_arg) *out_arg = (uint32_t)out[1];
    return (kr == KERN_SUCCESS && out[0] == 1ull) ? 0 : -1;
}

static int psp_ctl(const BringupCtx *c, const uint64_t *in, uint32_t nin, uint64_t out[4]) {
    uint32_t cnt = 4;
    memset(out, 0, sizeof(uint64_t) * 4);
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_PSP_CTL, in, nin, out, &cnt);
    return (kr == KERN_SUCCESS) ? 0 : -1;
}

static uint64_t read_mes_start_addr(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0xFFFFFFFFF0005000ull;
    uint32_t hdr[16] = {};
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    if (n < (ssize_t)sizeof(hdr)) return 0xFFFFFFFFF0005000ull;
    /* mes_firmware_header_v1_0: mes_uc_start_addr_lo at +56 (dw 14), hi at +60 (dw 15) */
    uint64_t start = ((uint64_t)hdr[15] << 32) | hdr[14];
    return start ? start : 0xFFFFFFFFF0005000ull;
}

static int stage_fw_slice(const BringupCtx *c, const char *path, size_t file_off, size_t size, uint64_t fw_buf_off) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "ninpiabringup: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (lseek(fd, (off_t)file_off, SEEK_SET) < 0) { close(fd); return -1; }
    uint8_t buf[4096];
    size_t done = 0;
    while (done < size) {
        size_t want = (size - done > sizeof(buf)) ? sizeof(buf) : (size - done);
        ssize_t n = read(fd, buf, want);
        if (n <= 0) { close(fd); return -1; }
        uint64_t sin[1] = { fw_buf_off + done };
        kern_return_t kr = IOConnectCallMethod(c->conn, NINPIA_SEL_PRIV_FW_STAGE, sin, 1,
                                               buf, (size_t)n, NULL, NULL, NULL, NULL);
        if (kr != KERN_SUCCESS) { close(fd); return -1; }
        done += (size_t)n;
    }
    close(fd);
    return 0;
}

static int load_ip_fw(const BringupCtx *c, const char *fw_dir, const char *file,
                      size_t skip, size_t size, uint32_t fw_type, uint64_t buf_off, uint64_t *out_mc) {
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", fw_dir, file);
    if (stage_fw_slice(c, full, skip, size, buf_off) != 0) return -1;
    uint64_t in[4] = { 4ull, fw_type, buf_off, size };
    uint64_t out[4] = {};
    if (psp_ctl(c, in, 4, out) != 0 || out[0] != 0ull) {
        fprintf(stderr, "ninpiabringup: loadfw %s type=%u failed (status=0x%llx)\n",
                file, fw_type, (unsigned long long)out[0]);
        return -1;
    }
    if (out_mc) *out_mc = ((out[3] << 32) | (out[2] & 0xFFFFFFFFull));
    return 0;
}

static bool query_fb_layout(BringupCtx *c) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(NINPIA_SERVICE_NAME));
    if (!svc) return false;
    CFTypeRef pMc = IORegistryEntryCreateCFProperty(svc, CFSTR("ninpia-fb-mc-base"), kCFAllocatorDefault, 0);
    CFTypeRef pPh = IORegistryEntryCreateCFProperty(svc, CFSTR("ninpia-fb-phys"), kCFAllocatorDefault, 0);
    CFTypeRef pSz = IORegistryEntryCreateCFProperty(svc, CFSTR("ninpia-fb-size"), kCFAllocatorDefault, 0);
    CFTypeRef pAp = IORegistryEntryCreateCFProperty(svc, CFSTR("ninpia-fb-aper-len"), kCFAllocatorDefault, 0);
    CFTypeRef pDb = IORegistryEntryCreateCFProperty(svc, CFSTR("ninpia-db-phys"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    bool ok = pMc && pPh && pSz && pAp;
    if (ok) {
        CFNumberGetValue((CFNumberRef)pMc, kCFNumberSInt64Type, &c->fb_mc);
        CFNumberGetValue((CFNumberRef)pPh, kCFNumberSInt64Type, &c->fb_phys);
        CFNumberGetValue((CFNumberRef)pSz, kCFNumberSInt64Type, &c->fb_size);
        CFNumberGetValue((CFNumberRef)pAp, kCFNumberSInt64Type, &c->bar0_len);
        if (pDb) CFNumberGetValue((CFNumberRef)pDb, kCFNumberSInt64Type, &c->db_phys);
    }
    if (pMc) CFRelease(pMc);
    if (pPh) CFRelease(pPh);
    if (pSz) CFRelease(pSz);
    if (pAp) CFRelease(pAp);
    if (pDb) CFRelease(pDb);
    return ok && c->fb_mc != 0 && c->fb_phys != 0 && c->fb_size >= 0x10000000ull;
}

static int read_fw_header(const char *path, uint8_t hdr[256], size_t *out_len) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 256) {
        fprintf(stderr, "ninpiabringup: missing or truncated firmware %s\n", path);
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "ninpiabringup: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    ssize_t n = read(fd, hdr, 256);
    close(fd);
    if (n != 256) return -1;
    *out_len = (size_t)st.st_size;
    return 0;
}

static int load_fw_slices(const BringupCtx *c, const char *fw_dir, const char *file,
                          const ninpia_fw_slice_t *slices, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (load_ip_fw(c, fw_dir, file, slices[i].off, slices[i].size,
                       slices[i].fw_type, slices[i].stage_off, NULL) != 0) {
            return -1;
        }
    }
    return 0;
}

static uint16_t query_pci_device_id(void) {
    uint16_t dev_id = 0x15BFu;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(NINPIA_SERVICE_NAME));
    if (!svc) return dev_id;
    io_registry_entry_t parent = MACH_PORT_NULL;
    if (IORegistryEntryGetParentEntry(svc, kIOServicePlane, &parent) == KERN_SUCCESS && parent) {
        CFTypeRef pDid = IORegistryEntryCreateCFProperty(parent, CFSTR("device-id"), kCFAllocatorDefault, 0);
        if (pDid && CFGetTypeID(pDid) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)pDid) >= 2) {
            const uint8_t *b = CFDataGetBytePtr((CFDataRef)pDid);
            dev_id = (uint16_t)b[0] | ((uint16_t)b[1] << 8);
        }
        if (pDid) CFRelease(pDid);
        IOObjectRelease(parent);
    }
    IOObjectRelease(svc);
    return dev_id;
}

typedef struct {
    const char *label;
    const char *psp_toc;
    const char *gc_pfp;
    const char *gc_me;
    const char *gc_mec;
    const char *sdma;
    const char *gc_mes_2;
    const char *gc_mes1;
    const char *gc_imu;
    const char *gc_rlc;
    const char *vcn;
} FwSet;

static const FwSet *select_fw_set(uint16_t pci_dev_id) {
    static const FwSet kPhoenix1 = {
        "Phoenix1/HawkPoint (GC 11.0.1 / PSP 13.0.4)",
        "psp_13_0_4_toc.bin",
        "gc_11_0_1_pfp.bin", "gc_11_0_1_me.bin", "gc_11_0_1_mec.bin",
        "sdma_6_0_1.bin",
        "gc_11_0_1_mes_2.bin", "gc_11_0_1_mes1.bin",
        "gc_11_0_1_imu.bin", "gc_11_0_1_rlc.bin",
        "vcn_4_0_2.bin",
    };
    static const FwSet kPhoenix2 = {
        "Phoenix2 740M (GC 11.0.4 / PSP 13.0.11)",
        "psp_13_0_11_toc.bin",
        "gc_11_0_4_pfp.bin", "gc_11_0_4_me.bin", "gc_11_0_4_mec.bin",
        "sdma_6_0_1.bin",
        "gc_11_0_4_mes_2.bin", "gc_11_0_4_mes1.bin",
        "gc_11_0_4_imu.bin", "gc_11_0_4_rlc.bin",
        "vcn_4_0_2.bin",
    };
    return (pci_dev_id == 0x15C8u) ? &kPhoenix2 : &kPhoenix1;
}

static int step_psp(BringupCtx *c, const char *fw_dir) {
    const uint16_t dev_id = query_pci_device_id();
    const FwSet *fw = select_fw_set(dev_id);
    printf("[1/4] PSP firmware load (%s, pci=1002:%04x) & SMU EnableGfxImu...\n", fw->label, dev_id);
    fflush(stdout);

    char path[512];
    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->gc_mes_2);
    c->mes_start[0] = read_mes_start_addr(path);
    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->gc_mes1);
    c->mes_start[1] = read_mes_start_addr(path);

    /* SAFETY GUARD: Never re-run SETUP_TMR / AUTOLOAD_RLC / SMU EnableGfxImu when GC/MES
     * is already booted — re-issuing SMU 0x16 1 on live RLC/IMU hard-locks AMD Phoenix fabric! */
    const uint32_t cur_gb   = rreg(c, REG_GC_GB_ADDR_CONFIG);
    const uint32_t cur_grbm = rreg(c, REG_GC_GRBM_STATUS);
    const uint32_t cur_mes  = rreg(c, REG_GC_CP_MES_CNTL);
    if (cur_gb != 0u && cur_gb != 0xFFFFFFFFu && cur_grbm != 0xFFFFFFFFu &&
        (cur_mes & ((1u << 26) | (1u << 27))) != 0u) {
        printf("  PSP+SMU already active (GRBM=0x%x GB=0x%x MES_CNTL=0x%x) — skipping re-init!\n",
               cur_grbm, cur_gb, cur_mes);
        fflush(stdout);
        return 0;
    }

    uint64_t out[4] = {};
    uint64_t destroy_in[2] = { 2ull, 0ull };
    (void)psp_ctl(c, destroy_in, 2, out);

    uint64_t create_in[2] = { 1ull, VRAM_PSP_RING_OFF };
    if (psp_ctl(c, create_in, 2, out) != 0) {
        fprintf(stderr, "ninpiabringup: PSP KM ring create failed\n");
        return -1;
    }

    uint8_t hdr[256];
    size_t flen = 0, uoff = 0, usz = 0;

    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->psp_toc);
    if (read_fw_header(path, hdr, &flen) != 0 || !ninpia_ucode_parse_common(hdr, sizeof(hdr), flen, &uoff, &usz)) {
        fprintf(stderr, "ninpiabringup: invalid %s header\n", fw->psp_toc);
        return -1;
    }
    if (stage_fw_slice(c, path, uoff, usz, 0) != 0) return -1;
    const uint64_t toc_mc = c->fb_mc + VRAM_FW_BUF_OFF;
    uint64_t toc_in[8] = { 7ull, 0x20ull, toc_mc & 0xFFFFFFFFull, toc_mc >> 32, usz, 0ull, 0ull, 0ull };
    (void)psp_ctl(c, toc_in, 8, out);
    uint64_t tmr_size = (out[0] == 0 && out[2] >= 0x1000000ull && out[2] <= 0x05000000ull) ? out[2] : VRAM_TMR_SIZE;
    tmr_size = (tmr_size + 0xFFFFFull) & ~0xFFFFFull;

    uint64_t tmr_off = (c->fb_size >= VRAM_TMR_PRIMARY_OFF + tmr_size) ? VRAM_TMR_PRIMARY_OFF : VRAM_TMR_FALLBACK_OFF;
    uint64_t tmr_mc = c->fb_mc + tmr_off;
    uint64_t tmr_phys = c->fb_phys + tmr_off;
    uint64_t tmr_in[8] = { 7ull, 0x5ull, tmr_mc & 0xFFFFFFFFull, tmr_mc >> 32, tmr_size, 0x2ull,
                           tmr_phys & 0xFFFFFFFFull, tmr_phys >> 32 };
    if (psp_ctl(c, tmr_in, 8, out) != 0 || out[0] != 0ull) {
        tmr_off = VRAM_TMR_FALLBACK_OFF;
        tmr_mc = c->fb_mc + tmr_off;
        tmr_phys = c->fb_phys + tmr_off;
        tmr_in[2] = tmr_mc & 0xFFFFFFFFull;
        tmr_in[3] = tmr_mc >> 32;
        tmr_in[6] = tmr_phys & 0xFFFFFFFFull;
        tmr_in[7] = tmr_phys >> 32;
        if (psp_ctl(c, tmr_in, 8, out) != 0 || out[0] != 0ull) {
            fprintf(stderr, "ninpiabringup: SETUP_TMR failed (status=0x%llx)\n", (unsigned long long)out[0]);
            return -1;
        }
    }

    /* Header-driven IP firmware loading (supports Phoenix1/HawkPoint & Phoenix2 740M) */
    const struct { const char *f; uint32_t ty; uint64_t boff; } flat_fws[] = {
        { fw->gc_pfp, 2u, 0x000000ull },
        { fw->gc_me,  1u, 0x100000ull },
        { fw->gc_mec, 4u, 0x200000ull },
    };
    for (size_t i = 0; i < sizeof(flat_fws) / sizeof(flat_fws[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", fw_dir, flat_fws[i].f);
        if (read_fw_header(path, hdr, &flen) != 0 || !ninpia_ucode_parse_common(hdr, sizeof(hdr), flen, &uoff, &usz)) {
            fprintf(stderr, "ninpiabringup: invalid %s header\n", flat_fws[i].f);
            return -1;
        }
        if (load_ip_fw(c, fw_dir, flat_fws[i].f, uoff, usz, flat_fws[i].ty, flat_fws[i].boff, NULL) != 0)
            return -1;
    }

    ninpia_fw_slice_t pair[2];
    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->sdma);
    if (read_fw_header(path, hdr, &flen) != 0 || !ninpia_ucode_parse_sdma(hdr, sizeof(hdr), flen, pair) ||
        load_fw_slices(c, fw_dir, fw->sdma, pair, 2) != 0) return -1;

    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->gc_mes_2);
    if (read_fw_header(path, hdr, &flen) != 0 ||
        !ninpia_ucode_parse_mes(hdr, sizeof(hdr), flen, 33u, 0x400000ull, 34u, 0x440000ull, pair) ||
        load_fw_slices(c, fw_dir, fw->gc_mes_2, pair, 2) != 0) return -1;

    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->gc_mes1);
    if (read_fw_header(path, hdr, &flen) != 0 ||
        !ninpia_ucode_parse_mes(hdr, sizeof(hdr), flen, 81u, 0x480000ull, 82u, 0x4C0000ull, pair) ||
        load_fw_slices(c, fw_dir, fw->gc_mes1, pair, 2) != 0) return -1;

    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->gc_imu);
    if (read_fw_header(path, hdr, &flen) != 0 || !ninpia_ucode_parse_imu(hdr, sizeof(hdr), flen, pair) ||
        load_fw_slices(c, fw_dir, fw->gc_imu, pair, 2) != 0) return -1;

    ninpia_fw_slice_t rlc[6];
    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->gc_rlc);
    if (read_fw_header(path, hdr, &flen) != 0 || !ninpia_ucode_parse_rlc(hdr, sizeof(hdr), flen, rlc) ||
        load_fw_slices(c, fw_dir, fw->gc_rlc, rlc, 6) != 0) return -1;

    /* VCN 4.0.2 firmware load (GFX_FW_TYPE_VCN = 13 per psp_gfx_if.h) */
    snprintf(path, sizeof(path), "%s/%s", fw_dir, fw->vcn);
    if (read_fw_header(path, hdr, &flen) == 0 && ninpia_ucode_parse_common(hdr, sizeof(hdr), flen, &uoff, &usz)) {
        c->vcn_fw_sz = (uint32_t)usz;
        if (load_ip_fw(c, fw_dir, fw->vcn, uoff, usz, 13u, 0x900000ull, &c->vcn_fw_mc) == 0) {
            printf("  VCN 4.0.2 FW loaded to TMR mc=0x%llx (%u B)\n",
                   (unsigned long long)c->vcn_fw_mc, c->vcn_fw_sz);
        }
    }

    uint64_t auto_in[2] = { 6ull, 0ull };
    if (psp_ctl(c, auto_in, 2, out) != 0) {
        fprintf(stderr, "ninpiabringup: AUTOLOAD_RLC failed\n");
        return -1;
    }

    uint32_t if_ver = 0, pmfw = 0;
    (void)smu_msg(c, 0x3u, 0u, &if_ver);
    (void)smu_msg(c, 0x2u, 0u, &pmfw);
    if (smu_msg(c, 0x16u, 1u, NULL) != 0) {
        fprintf(stderr, "ninpiabringup: SMU EnableGfxImu failed\n");
        return -1;
    }
    usleep(500000);

    wreg(c, REG_NBIO_DOORBELL_APER_EN, rreg(c, REG_NBIO_DOORBELL_APER_EN) | 1u);
    if (c->db_phys) {
        wreg(c, REG_NBIO_DB_SELFRING_BASE_LO, (uint32_t)c->db_phys);
        wreg(c, REG_NBIO_DB_SELFRING_BASE_HI, (uint32_t)(c->db_phys >> 32));
        wreg(c, REG_NBIO_DB_SELFRING_CNTL, (1u << 0) | (1u << 1)); /* EN=1 | MODE=1 | SIZE=0 */
    }
    /* Program GC 11.0.1 doorbell ranges per gfx_v11_0_cp_set_doorbell_range */
    wreg(c, REG_GC_CP_RB_DB_RANGE_LO,  (0x08Bu * 2u) << 2); /* 0x458 */
    wreg(c, REG_GC_CP_RB_DB_RANGE_HI,  (0x0FFu * 2u) << 2); /* 0x7F8 */
    wreg(c, REG_GC_CP_MEC_DB_RANGE_LO, (0x000u * 2u) << 2); /* 0x000 */
    wreg(c, REG_GC_CP_MEC_DB_RANGE_HI, (0x08Au * 2u) << 2); /* 0x450 */

    /* Unhalt CP MEC ME1 (bit 30) & CP GFX ME/PFP (bits 28 & 26) */
    uint32_t mec_cntl = rreg(c, REG_GC_CP_MEC_CNTL);
    mec_cntl &= ~(1u << 30);
    wreg(c, REG_GC_CP_MEC_CNTL, mec_cntl);
    uint32_t me_cntl = rreg(c, REG_GC_CP_ME_CNTL);
    me_cntl &= ~((1u << 28) | (1u << 26));
    wreg(c, REG_GC_CP_ME_CNTL, me_cntl);

    /* Unhalt SDMA 6.0.1 F32 (HALT=0, TH1_RESET=0) & arm CTXEMPTY_INT_ENABLE (bit 28) per
     * MIT sdma_v6_0_gfx_resume_instance / sdma_v6_0_ctxempty_int_enable so SDMA0 asserts
     * CGCG_FENCE and RLC/SMU can drop GfxActivity from 99% -> 0% and enter hardware PG/GFXOFF. */
    wreg(c, REG_GC_SDMA0_F32_CNTL, rreg(c, REG_GC_SDMA0_F32_CNTL) & ~((1u << 0) | (1u << 13)));
    wreg(c, REG_GC_SDMA0_CNTL, rreg(c, REG_GC_SDMA0_CNTL) | (1u << 28));
    usleep(1000);

    printf("  PSP+SMU OK (if=%u pmfw=0x%x GRBM=0x%x CP=0x%x GB=0x%x)\n",
           if_ver, pmfw, rreg(c, REG_GC_GRBM_STATUS), rreg(c, REG_GC_CP_STAT), rreg(c, REG_GC_GB_ADDR_CONFIG));
    return 0;
}

static void grbm_select(const BringupCtx *c, uint32_t me, uint32_t pipe, uint32_t q, uint32_t vmid);

static void wreg_rmw(const BringupCtx *c, uint32_t reg, uint32_t mask, uint32_t val) {
    wreg(c, reg, (rreg(c, reg) & ~mask) | (val & mask));
}

static uint32_t build_gfx11_csb(uint32_t *buf, uint32_t cap) {
    uint32_t n = 0;
    if (cap < 1024u) return 0u;
    /* Exact gfx_v11_0_cp_gfx_start / gfx_v11_0_get_csb_buffer packet sequence */
    buf[n++] = 0xC0004A00u; /* PACKET3_PREAMBLE_CNTL (0) */
    buf[n++] = 0x20000000u; /* PACKET3_PREAMBLE_BEGIN_CLEAR_STATE */
    buf[n++] = 0xC0012800u; /* PACKET3_CONTEXT_CONTROL (1) */
    buf[n++] = 0x80000000u;
    buf[n++] = 0x80000000u;
    for (const struct cs_section_def *sect = gfx11_cs_data; sect->section != NULL; ++sect) {
        if (sect->id != SECT_CONTEXT) continue;
        for (const struct cs_extent_def *ext = sect->section; ext->extent != NULL; ++ext) {
            if (n + 2u + ext->reg_count + 16u > cap) return 0u;
            buf[n++] = 0xC0006900u | ((ext->reg_count & 0x3FFFu) << 16); /* PACKET3_SET_CONTEXT_REG */
            buf[n++] = ext->reg_index - 0x0000A000u;
            for (unsigned i = 0; i < ext->reg_count; i++)
                buf[n++] = ext->extent[i];
        }
    }
    /* PA_SC_TILE_STEERING_OVERRIDE (0xA0D7 - 0xA000 = 0xD7) = 0 */
    buf[n++] = 0xC0016900u; /* PACKET3_SET_CONTEXT_REG (1) */
    buf[n++] = 0x000000D7u;
    buf[n++] = 0x00000000u;
    buf[n++] = 0xC0004A00u; /* PACKET3_PREAMBLE_CNTL (0) */
    buf[n++] = 0x30000000u; /* PACKET3_PREAMBLE_END_CLEAR_STATE */
    buf[n++] = 0xC0001200u; /* PACKET3_CLEAR_STATE (0) */
    buf[n++] = 0x00000000u;
    return n;
}

static int init_gfx11_pipeline(BringupCtx *c) {
    /* 1. GC 11.0 / 11.0.1 golden registers (exact MIT gfx_v11_0.c) */
    wreg_rmw(c, REG_GC_TCP_CNTL,              0x20000000u, 0x20000000u);
    wreg_rmw(c, REG_GC_CGTT_GS_NGG_CLK_CTRL,  0x9FFF8FFFu, 0x00000010u);
    wreg_rmw(c, REG_GC_CPF_GCR_CNTL,          0x0007FFFFu, 0x0000C200u);
    wreg_rmw(c, REG_GC_GL2C_CTRL3,            0xFFFF001Bu, 0x00F01988u);
    wreg_rmw(c, REG_GC_PA_CL_ENHANCE,         0xF0FFFFFFu, 0x00880007u);
    wreg_rmw(c, REG_GC_PA_SC_ENHANCE_3,       0xFFFFFFFDu, 0x00000008u);
    wreg_rmw(c, REG_GC_PA_SC_VRS_SURF_CNTL_1, 0xFFF891FFu, 0x55480100u);
    wreg_rmw(c, REG_GC_TA_CNTL_AUX,           0xF7F7FFFFu, 0x01030000u);
    wreg_rmw(c, REG_GC_TCP_CNTL2,             0xFCFFFFFFu, 0x0000000Au);

    /* 2. gfx_v11_0_constants_init: GRBM timeout, DB_RING_CONTROL, SH_MEM_CONFIG/BASES */
    wreg_rmw(c, REG_GC_GRBM_CNTL, 0x000000FFu, 0x000000FFu);
    wreg_rmw(c, REG_GC_DB_RING_CONTROL, 0x00000003u, 0x00000001u);
    for (uint32_t vmid = 0; vmid < 16u; vmid++) {
        grbm_select(c, 0u, 0u, 0u, vmid);
        /* ADDRESS_MODE_64(0) | ALIGNMENT_MODE_UNALIGNED(3<<2) | INITIAL_INST_PREFETCH(3<<14) */
        wreg(c, REG_GC_SH_MEM_CONFIG, 0x0000C00Cu);
        if (vmid != 0u)
            wreg(c, REG_GC_SH_MEM_BASES, (0x2000u << 16) | 0x1000u);
    }
    grbm_select(c, 0u, 0u, 0u, 0u);

    /* Arm CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (bit 15 = 0x8000, MIT gfx_v11_0_cp_gfx_enable)
     * so a transient CPF/CPG UTCL1 page fault never permanently halts the GFX Command Processor. */
    wreg(c, REG_GC_CP_DEBUG, rreg(c, REG_GC_CP_DEBUG) | 0x8000u);

    /* 3. gfx_v11_0_rlc_resume: upload Clear State Buffer (CSB) to VRAM & enable RLC SRM */
    static uint32_t csb[1280];
    uint32_t csb_dw = build_gfx11_csb(csb, 1280u);
    if (csb_dw == 0u || vram_write_buf(c, VRAM_RLC_CSB_OFF, csb, (size_t)csb_dw * 4u) != 0)
        return -1;
    const uint64_t csb_mc = c->fb_mc + VRAM_RLC_CSB_OFF;
    wreg(c, REG_GC_RLC_CSIB_ADDR_HI, (uint32_t)(csb_mc >> 32));
    wreg(c, REG_GC_RLC_CSIB_ADDR_LO, (uint32_t)(csb_mc & 0xFFFFFFFCull));
    wreg(c, REG_GC_RLC_CSIB_LENGTH, csb_dw);
    wreg(c, REG_GC_RLC_SRM_CNTL, rreg(c, REG_GC_RLC_SRM_CNTL) | 3u);
    printf("  GFX11 golden/SH_MEM/RLC CSB (%u dw) & SRM initialized\n", csb_dw);
    return 0;
}

static int step_gart(BringupCtx *c) {
    printf("[2/4] GFXHUB 3.0.3 & MMHUB 3.0.1 VMID0 GART & System Aperture...\n");
    /* Place VMID0 GART strictly OUTSIDE VRAM [fb_mc..fb_mc+fb_size-1] on a 4 GiB boundary
     * (matching amdgpu_gmc_gart_location) so VRAM ring/MQD accesses bypass GART translation! */
    const uint64_t gart_start = (c->fb_mc + c->fb_size + 0xFFFFFFFFull) & ~0xFFFFFFFFull;
    const uint64_t gart_end   = gart_start + 0x20000000ull - 1ull; /* 512 MiB GART window */
    const uint64_t pt_pa      = c->fb_phys + VRAM_GART_PT_OFF;
    const uint64_t scr_pa     = c->fb_phys + VRAM_SCRATCH_OFF;
    if (vram_zero(c, VRAM_GART_PT_OFF, 0x40000u) != 0) return -1;
    if (vram_zero(c, VRAM_SCRATCH_OFF, 0x1000u) != 0) return -1;

    /* GFXHUB 3.0.3 (exact gfxhub_v3_0.c register values & gc_11_0_0_sh_mask.h bitfields) */
    wreg(c, REG_GCMC_VM_FB_LOC_BASE, (uint32_t)(c->fb_mc >> 24));
    wreg(c, REG_GCMC_VM_FB_LOC_TOP, (uint32_t)((c->fb_mc + c->fb_size - 1ull) >> 24));
    wreg(c, REG_GCMC_VM_FB_OFFSET, (uint32_t)(c->fb_phys >> 24));
    /* Disable AGP (BOT > TOP per amdgpu_gmc_set_agp_default) */
    wreg(c, REG_GCMC_VM_AGP_BASE, 0u);
    wreg(c, REG_GCMC_VM_AGP_BOT, 0x00FFFFFFu);
    wreg(c, REG_GCMC_VM_AGP_TOP, 0u);
    wreg(c, REG_GCMC_VM_SYS_AP_LOW, (uint32_t)(c->fb_mc >> 18));
    wreg(c, REG_GCMC_VM_SYS_AP_HIGH, (uint32_t)((c->fb_mc + c->fb_size - 1ull) >> 18));
    wreg(c, REG_GCMC_VM_SYS_AP_DEF_LSB, (uint32_t)(scr_pa >> 12));
    wreg(c, REG_GCMC_VM_SYS_AP_DEF_MSB, (uint32_t)(scr_pa >> 44));

    wreg(c, REG_GCVM_ID_AP_LOW_LO, 0xFFFFFFFFu);
    wreg(c, REG_GCVM_ID_AP_LOW_HI, 0x0000000Fu);
    wreg(c, REG_GCVM_ID_AP_HIGH_LO, 0u);
    wreg(c, REG_GCVM_ID_AP_HIGH_HI, 0u);
    wreg(c, REG_GCVM_ID_PHYS_OFF_LO, 0u);
    wreg(c, REG_GCVM_ID_PHYS_OFF_HI, 0u);

    wreg(c, REG_GCVM_L2_CNTL, (1u << 0) | (1u << 11) | (1u << 19));
    wreg(c, REG_GCVM_L2_CNTL2, 0x00000003u);
    wreg(c, REG_GCVM_L2_CNTL3, 0x80130009u); /* BANK_SELECT=9, BIGK=6 */
    wreg(c, REG_GCVM_L2_CNTL4, 0x00000001u); /* VMC_TAP_PDE/PTE_REQUEST_PHYSICAL=0 per gfxhub_v3_0 */
    wreg(c, REG_GCVM_L2_CNTL5, 0x00003FE0u);
    wreg(c, REG_GCMC_VM_MX_L1_TLB_CNTL, 0x00001859u); /* L1_EN|SYS_MODE=3|ADV_DRV|MTYPE_UC */

    wreg(c, REG_GCVM_CTX0_BASE_LO, (uint32_t)(pt_pa | 1ull));
    wreg(c, REG_GCVM_CTX0_BASE_HI, (uint32_t)(pt_pa >> 32));
    wreg(c, REG_GCVM_CTX0_START_LO, (uint32_t)(gart_start >> 12));
    wreg(c, REG_GCVM_CTX0_START_HI, (uint32_t)(gart_start >> 44));
    wreg(c, REG_GCVM_CTX0_END_LO, (uint32_t)(gart_end >> 12));
    wreg(c, REG_GCVM_CTX0_END_HI, (uint32_t)(gart_end >> 44));
    wreg(c, REG_GCVM_CTX0_CNTL, 1u);

    for (uint32_t e = 0; e < 18u; e++) {
        wreg(c, REG_GCVM_INV_ENG0_RANGE_LO + e * 2u, 0xFFFFFFFFu);
        wreg(c, REG_GCVM_INV_ENG0_RANGE_LO + e * 2u + 1u, 0x1Fu);
    }
    wreg(c, REG_GCVM_INV_ENG17_REQ, 0x00F8FFFFu); /* ALL VMIDs | L2_PTES|PDE0|PDE1|PDE2|L1_PTES */
    for (int i = 0; i < 200; i++) {
        if ((rreg(c, REG_GCVM_INV_ENG17_ACK) & 0xFFFFu) == 0xFFFFu) break;
        usleep(100);
    }

    /* MMHUB 3.0.1 (for VCN 4.0.2 VMID0 & VMID8..15; disjoint GART keeps VRAM & SMU intact) */
    wreg(c, REG_MMMC_VM_AGP_BASE, 0u);
    wreg(c, REG_MMMC_VM_AGP_BOT, 0x00FFFFFFu);
    wreg(c, REG_MMMC_VM_AGP_TOP, 0u);
    wreg(c, REG_MMMC_VM_SYS_AP_LOW, (uint32_t)(c->fb_mc >> 18));
    wreg(c, REG_MMMC_VM_SYS_AP_HIGH, (uint32_t)((c->fb_mc + c->fb_size - 1ull) >> 18));
    wreg(c, REG_MMMC_VM_SYS_AP_DEF_LSB, (uint32_t)(scr_pa >> 12));
    wreg(c, REG_MMMC_VM_SYS_AP_DEF_MSB, (uint32_t)(scr_pa >> 44));
    wreg(c, REG_MMVM_ID_AP_LOW_LO, 0xFFFFFFFFu);
    wreg(c, REG_MMVM_ID_AP_LOW_HI, 0x0000000Fu);
    wreg(c, REG_MMVM_ID_AP_HIGH_LO, 0u);
    wreg(c, REG_MMVM_ID_AP_HIGH_HI, 0u);
    wreg(c, REG_MMVM_ID_PHYS_OFF_LO, 0u);
    wreg(c, REG_MMVM_ID_PHYS_OFF_HI, 0u);
    wreg(c, REG_MMVM_L2_CNTL, (1u << 0) | (1u << 11) | (1u << 19));
    wreg(c, REG_MMVM_L2_CNTL2, 0x00000003u);
    wreg(c, REG_MMVM_L2_CNTL3, 0x80130009u);
    wreg(c, REG_MMVM_L2_CNTL4, 0x00000001u); /* VMC_TAP_PDE/PTE_REQUEST_PHYSICAL=0 per mmhub_v3_0_1 */
    wreg(c, REG_MMVM_L2_CNTL5, 0x00003FE0u);
    wreg(c, REG_MMMC_VM_MX_L1_TLB_CNTL, 0x00001859u);
    wreg(c, REG_MMVM_CTX0_BASE_LO, (uint32_t)(pt_pa | 1ull));
    wreg(c, REG_MMVM_CTX0_BASE_HI, (uint32_t)(pt_pa >> 32));
    wreg(c, REG_MMVM_CTX0_START_LO, (uint32_t)(gart_start >> 12));
    wreg(c, REG_MMVM_CTX0_START_HI, (uint32_t)(gart_start >> 44));
    wreg(c, REG_MMVM_CTX0_END_LO, (uint32_t)(gart_end >> 12));
    wreg(c, REG_MMVM_CTX0_END_HI, (uint32_t)(gart_end >> 44));
    wreg(c, REG_MMVM_CTX0_CNTL, 1u);
    for (uint32_t e = 0; e < 18u; e++) {
        wreg(c, REG_MMVM_INV_ENG0_RANGE_LO + e * 2u, 0xFFFFFFFFu);
        wreg(c, REG_MMVM_INV_ENG0_RANGE_LO + e * 2u + 1u, 0x1Fu);
    }
    wreg(c, REG_MMVM_INV_ENG17_REQ, 0x00F8FFFFu); /* ALL VMIDs | L2_PTES|PDE0|PDE1|PDE2|L1_PTES */
    for (int i = 0; i < 200; i++) {
        if ((rreg(c, REG_MMVM_INV_ENG17_ACK) & 0xFFFFu) == 0xFFFFu) break;
        usleep(100);
    }
    printf("  GFXHUB+MMHUB VMID0 GART active (gart=0x%llx..0x%llx pt_pa=0x%llx)\n",
           (unsigned long long)gart_start, (unsigned long long)gart_end, (unsigned long long)pt_pa);
    return init_gfx11_pipeline(c);
}

static void grbm_select(const BringupCtx *c, uint32_t me, uint32_t pipe, uint32_t q, uint32_t vmid) {
    wreg(c, REG_GC_GRBM_GFX_CNTL, (pipe & 3u) | ((me & 3u) << 2) | ((vmid & 15u) << 4) | ((q & 7u) << 8));
}

static void init_compute_mqd(struct v11_compute_mqd *m, uint64_t mqd_mc, uint64_t ring_mc,
                             uint32_t ring_dw, uint64_t eop_mc, uint64_t wb_mc, uint32_t db_idx, bool is_mes) {
    memset(m, 0, sizeof(*m));
    m->header = 0xC0310800u;
    m->compute_pipelinestat_enable = 1u;
    m->compute_static_thread_mgmt_se0 = 0xFFFFFFFFu;
    m->compute_static_thread_mgmt_se1 = 0xFFFFFFFFu;
    m->compute_static_thread_mgmt_se2 = 0xFFFFFFFFu;
    m->compute_static_thread_mgmt_se3 = 0xFFFFFFFFu;
    m->compute_misc_reserved = 0x7u;
    m->cp_hqd_eop_base_addr_lo = (uint32_t)(eop_mc >> 8);
    m->cp_hqd_eop_base_addr_hi = (uint32_t)(eop_mc >> 40);
    m->cp_hqd_eop_control = 8u; /* 2^(8+1) = 512 dwords = 2 KiB */
    m->cp_mqd_base_addr_lo = (uint32_t)(mqd_mc & 0xFFFFFFFCull);
    m->cp_mqd_base_addr_hi = (uint32_t)(mqd_mc >> 32);
    m->cp_mqd_control = 0x00000100u; /* regCP_MQD_CONTROL_DEFAULT: PRIV_STATE=1, VMID=0 */
    m->cp_hqd_pq_base_lo = (uint32_t)(ring_mc >> 8);
    m->cp_hqd_pq_base_hi = (uint32_t)(ring_mc >> 40);
    m->cp_hqd_pq_rptr_report_addr_lo = (uint32_t)(wb_mc & 0xFFFFFFFCull);
    m->cp_hqd_pq_rptr_report_addr_hi = (uint32_t)((wb_mc >> 32) & 0xFFFFu);
    m->cp_hqd_pq_wptr_poll_addr_lo = (uint32_t)((wb_mc + 16ull) & 0xFFFFFFF8ull);
    m->cp_hqd_pq_wptr_poll_addr_hi = (uint32_t)(((wb_mc + 16ull) >> 32) & 0xFFFFu);
    /* Exact gc_11_0_0_sh_mask.h / gfx_v11_0_compute_mqd_init bits:
     * QUEUE_SIZE(0) = log2(ring_dw)-1 (9=1024 dw for KIQ/MES, 11=4096 dw for Comp0),
     * RPTR_BLOCK_SIZE(8) = 9 for KIQ/MES, 8 (256 dw < ring_dw) for Comp0, MIN_AVAIL_SIZE(20)=3,
     * NO_UPDATE_RPTR(27) for MES/KIQ, UNORD_DISPATCH(28)=1, PRIV_STATE(30)=1, KMD_QUEUE(31)=1 */
    const uint32_t q_sz_enc = (ring_dw >= 4096u) ? 11u : ((ring_dw >= 2048u) ? 10u : 9u);
    const uint32_t rptr_blk_enc = is_mes ? 9u : 8u;
    m->cp_hqd_pq_control = 0x00300000u | q_sz_enc | (rptr_blk_enc << 8) | (is_mes ? (1u << 27) : 0u) |
                           (1u << 28) | (1u << 30) | (1u << 31);
    /* CP_HQD_PQ_DOORBELL_CONTROL: DOORBELL_OFFSET(2) | DOORBELL_EN(30) */
    m->cp_hqd_pq_doorbell_control = (db_idx << 2) | (1u << 30);
    m->cp_hqd_persistent_state = 0x0BE05501u; /* regCP_HQD_PERSISTENT_STATE_DEFAULT (PRELOAD_SIZE=0x55) */
    m->cp_hqd_ib_control = 0x00300000u;       /* regCP_HQD_IB_CONTROL_DEFAULT (MIN_IB_AVAIL_SIZE=3) */
    m->cp_hqd_quantum = (1u << 0) | (1u << 4) | (1u << 8);
    m->cp_hqd_active = 1u;
}

static void init_gfx_mqd(struct v11_gfx_mqd *m, uint64_t mqd_mc, uint64_t ring_mc,
                         uint64_t csa_mc, uint64_t wb_mc, uint32_t db_idx) {
    memset(m, 0, sizeof(*m));
    m->cp_mqd_base_addr = (uint32_t)(mqd_mc & 0xFFFFFFFCull);
    m->cp_mqd_base_addr_hi = (uint32_t)(mqd_mc >> 32);
    m->cp_gfx_mqd_control = 0x00000100u; /* regCP_GFX_MQD_CONTROL_DEFAULT: PRIV_STATE=1, VMID=0 */
    m->cp_gfx_hqd_quantum = 0x00000A01u; /* regCP_GFX_HQD_QUANTUM_DEFAULT: QUANTUM_EN=1 */
    m->cp_gfx_hqd_base = (uint32_t)(ring_mc >> 8);
    m->cp_gfx_hqd_base_hi = (uint32_t)(ring_mc >> 40);
    m->cp_gfx_hqd_rptr_addr = (uint32_t)(wb_mc & 0xFFFFFFFCull);
    m->cp_gfx_hqd_rptr_addr_hi = (uint32_t)((wb_mc >> 32) & 0xFFFFu);
    m->cp_rb_wptr_poll_addr_lo = (uint32_t)((wb_mc + 16ull) & 0xFFFFFFFCull);
    m->cp_rb_wptr_poll_addr_hi = (uint32_t)(((wb_mc + 16ull) >> 32) & 0xFFFFu);
    /* regCP_GFX_HQD_CNTL_DEFAULT (0x00A00000) | RB_BUFSZ(0)=10 (2048 dw) | RB_BLKSZ(8)=8 | KMD_QUEUE(29)=1 */
    m->cp_gfx_hqd_cntl = 0x00A00000u | 10u | (8u << 8) | (1u << 29);
    /* CP_RB_DOORBELL_CONTROL: DOORBELL_OFFSET(2) | DOORBELL_EN(30) */
    m->cp_rb_doorbell_control = (db_idx << 2) | (1u << 30);
    m->fw_work_area_base_lo = (uint32_t)csa_mc;
    m->fw_work_area_base_hi = (uint32_t)(csa_mc >> 32);
    m->cp_gfx_hqd_active = 1u;
}

static int mes_submit_and_wait(const BringupCtx *c, uint64_t *mes_wptr, const void *pkt, size_t sz,
                               uint64_t fence_vram_off) {
    uint32_t z[4] = { 0, 0, 0, 0 };
    (void)vram_write_buf(c, fence_vram_off, z, sizeof(z));
    const uint32_t dw = (uint32_t)(sz / 4u);
    const uint64_t ring_pos = (*mes_wptr & 1023ull) * 4ull;
    if (vram_write_buf(c, VRAM_MES_RING_OFF + ring_pos, pkt, sz) != 0) return -1;
    *mes_wptr += dw;

    /* Follow with QUERY_SCHEDULER_STATUS fence matching mes_v11_0_submit_pkt_and_poll_completion */
    union MESAPI__QUERY_MES_STATUS qstat;
    memset(&qstat, 0, sizeof(qstat));
    qstat.header.type = MES_API_TYPE_SCHEDULER;
    qstat.header.opcode = MES_SCH_API_QUERY_SCHEDULER_STATUS;
    qstat.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    qstat.api_status.api_completion_fence_addr = c->fb_mc + fence_vram_off + 8ull;
    qstat.api_status.api_completion_fence_value = 1u;
    const uint64_t ring_pos2 = (*mes_wptr & 1023ull) * 4ull;
    if (vram_write_buf(c, VRAM_MES_RING_OFF + ring_pos2, &qstat, sizeof(qstat)) != 0) return -1;
    *mes_wptr += (uint32_t)(sizeof(qstat) / 4u);

    uint32_t wp[2] = { (uint32_t)*mes_wptr, (uint32_t)(*mes_wptr >> 32) };
    (void)vram_write_buf(c, VRAM_MES_WB_OFF + 16ull, wp, sizeof(wp));
    ring_db64(c, DB_IDX_MES_SCHED, *mes_wptr);
    for (int i = 0; i < 4000; i++) {
        if (vram_read32(c, fence_vram_off) == 1u && vram_read32(c, fence_vram_off + 8ull) == 1u)
            return 0;
        usleep(500);
    }
    return -1;
}

static int smoke_queue_fence(const BringupCtx *c, uint64_t ring_off, uint64_t wb_off, uint32_t db_idx) {
    const uint64_t fence_off = wb_off + 256ull;
    const uint64_t fence_mc = c->fb_mc + fence_off;
    uint32_t z[2] = { 0, 0 };
    (void)vram_write_buf(c, fence_off, z, sizeof(z));
    /* Pad Comp0 smoke submission to 256 dwords (align_mask=0xff) so KMD starts on an exact MEC chunk boundary. */
    uint32_t pkt[256];
    pkt[0] = 0xC0064900u; /* PACKET3_RELEASE_MEM */
    pkt[1] = 0x06603514u; /* EOP + GL2_WB */
    pkt[2] = 0x40000000u; /* 64-bit fence data write */
    pkt[3] = (uint32_t)fence_mc;
    pkt[4] = (uint32_t)(fence_mc >> 32);
    pkt[5] = 0xCAFE0001u;
    pkt[6] = 0u;
    pkt[7] = 0u;
    for (uint32_t i = 8u; i < 256u; i++) pkt[i] = 0xFFFF1000u;
    if (vram_write_buf(c, ring_off, pkt, sizeof(pkt)) != 0) return -1;
    uint32_t wp[2] = { 256u, 0u };
    (void)vram_write_buf(c, wb_off + 16ull, wp, sizeof(wp));
    ring_db64(c, db_idx, 256ull);
    for (int i = 0; i < 1000; i++) {
        if (vram_read64(c, fence_off) == 0xCAFE0001ull) return 0;
        usleep(500);
    }
    return -1;
}

static int gfx_clear_state_and_smoke(const BringupCtx *c, uint64_t *out_wptr) {
    static uint32_t pkt[1280];
    uint32_t n = build_gfx11_csb(pkt, 1200u);
    if (n == 0u) return -1;

    const uint64_t fence_off = VRAM_GFX_WB_OFF + 256ull;
    const uint64_t fence_mc  = c->fb_mc + fence_off;
    uint32_t z[2] = { 0, 0 };
    (void)vram_write_buf(c, fence_off, z, sizeof(z));

    pkt[n++] = 0xC0064900u; /* PACKET3_RELEASE_MEM */
    pkt[n++] = 0x06603514u; /* CACHE_FLUSH_AND_INV_TS_EVENT + GL2_WB */
    pkt[n++] = 0x40000000u; /* 64-bit fence data write */
    pkt[n++] = (uint32_t)fence_mc;
    pkt[n++] = (uint32_t)(fence_mc >> 32);
    pkt[n++] = 0xCAFE0001u;
    pkt[n++] = 0u;
    pkt[n++] = 0u;
    /* Pad to 16-dword boundary with PACKET3_NOP (0xFFFF1000) */
    while (n & 15u) pkt[n++] = 0xFFFF1000u;

    if (vram_write_buf(c, VRAM_GFX_RING_OFF, pkt, (size_t)n * 4u) != 0) return -1;
    uint32_t wp[2] = { n, 0u };
    (void)vram_write_buf(c, VRAM_GFX_WB_OFF + 16ull, wp, sizeof(wp));
    ring_db64(c, DB_IDX_GFX0, (uint64_t)n);
    for (int i = 0; i < 1500; i++) {
        if (vram_read64(c, fence_off) == 0xCAFE0001ull) {
            if (out_wptr) *out_wptr = (uint64_t)n;
            return 0;
        }
        usleep(500);
    }
    return -1;
}

static int step_queues(BringupCtx *c) {
    printf("[3/4] MES 11.0 KIQ + Compute & GFX11 queue bringup + adopt...\n");
    fflush(stdout);

    /* Halt & reset MES pipes 0 & 1 first so MES never touches MQD/ring VRAM while zeroing */
    wreg(c, REG_GC_CP_MES_CNTL, (1u << 4) | (1u << 16) | (1u << 17) | (1u << 30));
    /* Clear any prior GFX / Compute HQDs on live re-run */
    grbm_select(c, 0u, 0u, 0u, 0u);
    wreg(c, REG_GC_CP_GFX_HQD_ACTIVE, 0u);
    grbm_select(c, 1u, 0u, 0u, 0u);
    wreg(c, REG_CP_HQD_ACTIVE, 0u);
    grbm_select(c, 0u, 0u, 0u, 0u);
    /* Ensure CP GFX PFP/ME & MEC ME1 are unhalted and RB wptr poll is configured */
    wreg(c, REG_GC_CP_MEC_CNTL, rreg(c, REG_GC_CP_MEC_CNTL) & ~(1u << 30));
    wreg(c, REG_GC_CP_ME_CNTL, rreg(c, REG_GC_CP_ME_CNTL) & ~((1u << 28) | (1u << 26)));
    wreg(c, REG_GC_CP_RB_WPTR_POLL_CNTL, 0x00900100u);
    usleep(1000);
    if (vram_zero(c, VRAM_KIQ_RING_OFF, 0x80000u) != 0) return -1;

    /* Program PRGRM_CNTR_START/HI per mes_v11_0_enable, then activate pipes 0 & 1 */

    for (uint32_t pipe = 0; pipe < 2u; pipe++) {
        const uint64_t uc_addr = c->mes_start[pipe] >> 2;
        grbm_select(c, 3u, pipe, 0u, 0u);
        wreg(c, REG_GC_CP_MES_PRGRM_CNTR_LO, (uint32_t)uc_addr);
        wreg(c, REG_GC_CP_MES_PRGRM_CNTR_HI, (uint32_t)(uc_addr >> 32));
    }
    grbm_select(c, 0u, 0u, 0u, 0u);

    wreg(c, REG_GC_CP_MES_CNTL, (1u << 26) | (1u << 27)); /* MES_PIPE0_ACTIVE | MES_PIPE1_ACTIVE */
    usleep(1000);

    grbm_select(c, 3u, 0u, 0u, 0u);
    const uint32_t sched_ver = rreg(c, REG_GC_CP_MES_GP3_LO);
    grbm_select(c, 3u, 1u, 0u, 0u);
    const uint32_t kiq_ver = rreg(c, REG_GC_CP_MES_GP3_LO);
    grbm_select(c, 0u, 0u, 0u, 0u);
    printf("  MES alive: sched_ver=0x%x kiq_ver=0x%x\n", sched_ver, kiq_ver);

    /* Tell RLC that KIQ is me=3, pipe=1, q=0 */
    uint32_t rlc = rreg(c, REG_GC_RLC_CP_SCHEDULERS) & 0xFFFFFF00u;
    wreg(c, REG_GC_RLC_CP_SCHEDULERS, rlc | (3u << 5) | (1u << 3) | 0x80u);
    wreg(c, REG_GC_CP_MAX_CONTEXT, 7u);
    wreg(c, REG_GC_CP_DEVICE_ID, 1u);

    /* Build KIQ (pipe 1) & MES scheduler (pipe 0) MQDs */
    struct v11_compute_mqd kiq_mqd, mes_mqd;
    init_compute_mqd(&kiq_mqd, c->fb_mc + VRAM_KIQ_MQD_OFF, c->fb_mc + VRAM_KIQ_RING_OFF, 1024u,
                     c->fb_mc + VRAM_KIQ_EOP_OFF, c->fb_mc + VRAM_KIQ_WB_OFF, DB_IDX_MES_KIQ, true);
    init_compute_mqd(&mes_mqd, c->fb_mc + VRAM_MES_MQD_OFF, c->fb_mc + VRAM_MES_RING_OFF, 1024u,
                     c->fb_mc + VRAM_MES_EOP_OFF, c->fb_mc + VRAM_MES_WB_OFF, DB_IDX_MES_SCHED, true);
    if (vram_write_buf(c, VRAM_KIQ_MQD_OFF, &kiq_mqd, sizeof(kiq_mqd)) != 0) return -1;
    if (vram_write_buf(c, VRAM_MES_MQD_OFF, &mes_mqd, sizeof(mes_mqd)) != 0) return -1;

    /* Ensure doorbell aperture, selfring aperture, and CP doorbell ranges are armed */
    wreg(c, REG_NBIO_DOORBELL_APER_EN, rreg(c, REG_NBIO_DOORBELL_APER_EN) | 1u);
    wreg(c, REG_GC_CP_RB_DB_RANGE_LO,  (0x08Bu * 2u) << 2);
    wreg(c, REG_GC_CP_RB_DB_RANGE_HI,  (0x0FFu * 2u) << 2);
    wreg(c, REG_GC_CP_MEC_DB_RANGE_LO, (0x000u * 2u) << 2);
    wreg(c, REG_GC_CP_MEC_DB_RANGE_HI, (0x08Au * 2u) << 2);
    wreg(c, REG_GC_CP_DEBUG, rreg(c, REG_GC_CP_DEBUG) | 0x8000u);
    wreg(c, REG_GC_CP_PQ_WPTR_POLL_CNTL, rreg(c, REG_GC_CP_PQ_WPTR_POLL_CNTL) & ~1u);

    /* Program KIQ HQD registers directly (me=3, pipe=1, q=0) per mes_v11_0_queue_init_register */
    grbm_select(c, 3u, 1u, 0u, 0u);
    if (rreg(c, REG_CP_HQD_ACTIVE) & 1u) {
        wreg(c, REG_CP_HQD_DEQUEUE_REQ, 1u);
        for (int i = 0; i < 1000; i++) {
            if (!(rreg(c, REG_CP_HQD_ACTIVE) & 1u)) break;
            usleep(10);
        }
        wreg(c, REG_CP_HQD_ACTIVE, 0u);
        wreg(c, REG_CP_HQD_DEQUEUE_REQ, 0u);
        wreg(c, REG_CP_HQD_PQ_RPTR, 0u);
    }
    wreg(c, REG_CP_HQD_VMID, 0u);
    wreg(c, REG_CP_HQD_PQ_DOORBELL_CNTL, 0u);
    wreg(c, REG_CP_MQD_BASE_ADDR, kiq_mqd.cp_mqd_base_addr_lo);
    wreg(c, REG_CP_MQD_BASE_ADDR_HI, kiq_mqd.cp_mqd_base_addr_hi);
    wreg(c, REG_CP_MQD_CONTROL, 0u);
    wreg(c, REG_CP_HQD_EOP_BASE_LO, kiq_mqd.cp_hqd_eop_base_addr_lo);
    wreg(c, REG_CP_HQD_EOP_BASE_HI, kiq_mqd.cp_hqd_eop_base_addr_hi);
    wreg(c, REG_CP_HQD_EOP_CONTROL, kiq_mqd.cp_hqd_eop_control);
    wreg(c, REG_CP_HQD_PQ_BASE, kiq_mqd.cp_hqd_pq_base_lo);
    wreg(c, REG_CP_HQD_PQ_BASE_HI, kiq_mqd.cp_hqd_pq_base_hi);
    wreg(c, REG_CP_HQD_PQ_RPTR_REPORT_LO, kiq_mqd.cp_hqd_pq_rptr_report_addr_lo);
    wreg(c, REG_CP_HQD_PQ_RPTR_REPORT_HI, kiq_mqd.cp_hqd_pq_rptr_report_addr_hi);
    wreg(c, REG_CP_HQD_PQ_CONTROL, kiq_mqd.cp_hqd_pq_control);
    wreg(c, REG_CP_HQD_PQ_WPTR_POLL_LO, kiq_mqd.cp_hqd_pq_wptr_poll_addr_lo);
    wreg(c, REG_CP_HQD_PQ_WPTR_POLL_HI, kiq_mqd.cp_hqd_pq_wptr_poll_addr_hi);
    wreg(c, REG_CP_HQD_PQ_WPTR_LO, 0u);
    wreg(c, REG_CP_HQD_PQ_WPTR_HI, 0u);
    wreg(c, REG_CP_HQD_PQ_DOORBELL_CNTL, kiq_mqd.cp_hqd_pq_doorbell_control);
    wreg(c, REG_CP_HQD_PERSISTENT_STATE, kiq_mqd.cp_hqd_persistent_state);
    wreg(c, REG_CP_HQD_ACTIVE, 1u);
    wreg(c, REG_GC_CP_PQ_STATUS, rreg(c, REG_GC_CP_PQ_STATUS) | (1u << 1)); /* DOORBELL_ENABLE */
    grbm_select(c, 0u, 0u, 0u, 0u);

    /* Use KIQ PACKET3_MAP_QUEUES (0xA2) to activate MES scheduler (me=2, pipe=0, q=0, eng=5)
     * followed by PACKET3_WRITE_DATA (0x37, DST_SEL=5 MEMORY | WR_CONFIRM) per gfx_v11_0_ring_emit_fence_kiq */
    const uint64_t mes_mqd_mc = c->fb_mc + VRAM_MES_MQD_OFF;
    const uint64_t mes_wp_mc  = c->fb_mc + VRAM_MES_WB_OFF + 16ull;
    const uint64_t kiq_f_mc   = c->fb_mc + VRAM_KIQ_WB_OFF + 256ull;
    uint32_t kpkt[12] = {
        0xC005A200u, /* PACKET3_MAP_QUEUES, 5 body dwords */
        (2u << 18) | (5u << 26) | (1u << 29), /* ME=2, ENGINE_SEL=5 (MES), NUM_QUEUES=1 */
        (DB_IDX_MES_SCHED << 2),
        (uint32_t)mes_mqd_mc, (uint32_t)(mes_mqd_mc >> 32),
        (uint32_t)mes_wp_mc,  (uint32_t)(mes_wp_mc >> 32),
        /* KIQ fence write: PACKET3_WRITE_DATA (0x37), 3 body dwords */
        0xC0033700u,
        (5u << 8) | (1u << 20), /* WRITE_DATA_DST_SEL(5=MEMORY) | WR_CONFIRM */
        (uint32_t)kiq_f_mc, (uint32_t)(kiq_f_mc >> 32),
        1u
    };
    (void)vram_write_buf(c, VRAM_KIQ_RING_OFF, kpkt, sizeof(kpkt));
    uint32_t kwp[2] = { 12u, 0u };
    (void)vram_write_buf(c, VRAM_KIQ_WB_OFF + 16ull, kwp, sizeof(kwp));
    ring_db64(c, DB_IDX_MES_KIQ, 12ull);
    bool kiq_ok = false;
    for (int i = 0; i < 2000; i++) {
        if (vram_read32(c, VRAM_KIQ_WB_OFF + 256ull) == 1u) { kiq_ok = true; break; }
        usleep(500);
    }
    if (!kiq_ok) {
        grbm_select(c, 3u, 1u, 0u, 0u);
        uint32_t hw_rptr = rreg(c, REG_CP_HQD_PQ_RPTR);
        uint32_t hw_wptr = rreg(c, REG_CP_HQD_PQ_WPTR_LO);
        uint32_t hw_act  = rreg(c, REG_CP_HQD_ACTIVE);
        uint32_t hw_db   = rreg(c, REG_CP_HQD_PQ_DOORBELL_CNTL);
        grbm_select(c, 0u, 0u, 0u, 0u);
        fprintf(stderr, "ninpiabringup: KIQ MAP_QUEUES (MES) timed out (wb_rptr=%u hw_rptr=%u hw_wptr=%u act=%u db=0x%x f=0x%x fault=0x%x@0x%x_%08x)\n",
                vram_read32(c, VRAM_KIQ_WB_OFF), hw_rptr, hw_wptr, hw_act, hw_db,
                vram_read32(c, VRAM_KIQ_WB_OFF + 256ull),
                rreg(c, REG_GCVM_L2_FAULT_STATUS), rreg(c, REG_GCVM_L2_FAULT_ADDR_HI), rreg(c, REG_GCVM_L2_FAULT_ADDR_LO));
        return -1;
    }
    printf("  KIQ MAP_QUEUES (MES) OK!\n");

    /* MESAPI_SET_HW_RESOURCES */
    uint64_t mes_wptr = 0;
    const uint64_t mes_fence_off = VRAM_MES_WB_OFF + 256ull;
    const uint64_t mes_fence_mc  = c->fb_mc + mes_fence_off;
    union MESAPI_SET_HW_RESOURCES rsrc;
    memset(&rsrc, 0, sizeof(rsrc));
    rsrc.header.type = MES_API_TYPE_SCHEDULER;
    rsrc.header.opcode = MES_SCH_API_SET_HW_RSRC;
    rsrc.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    rsrc.vmid_mask_gfxhub = 0x0000FF00u; /* VMIDs 8..15 */
    rsrc.vmid_mask_mmhub  = 0x0000FF00u;
    rsrc.g_sch_ctx_gpu_mc_ptr = c->fb_mc + VRAM_MES_SCH_CTX_OFF;
    rsrc.query_status_fence_gpu_mc_ptr = c->fb_mc + VRAM_MES_WB_OFF + 512ull;
    rsrc.compute_hqd_mask[0] = 0x0000000Fu;
    rsrc.gfx_hqd_mask[0] = 0x00000003u;
    rsrc.gc_base[0] = 0x00001260u; rsrc.gc_base[1] = 0x0000A000u;
    rsrc.mmhub_base[0] = 0x00013200u; rsrc.mmhub_base[1] = 0x0001A000u;
    rsrc.osssys_base[0] = 0x000010A0u;
    rsrc.disable_reset = 1;
    rsrc.disable_mes_log = 1;
    rsrc.use_different_vmid_compute = 1;
    rsrc.enable_reg_active_poll = 1;
    rsrc.enable_level_process_quantum_check = 1;
    rsrc.api_status.api_completion_fence_addr = mes_fence_mc;
    rsrc.api_status.api_completion_fence_value = 1u;
    if (mes_submit_and_wait(c, &mes_wptr, &rsrc, sizeof(rsrc), mes_fence_off) != 0) {
        grbm_select(c, 3u, 0u, 0u, 0u);
        fprintf(stderr, "ninpiabringup: MES SET_HW_RESOURCES timed out (f0=%u f1=%u mes_rptr=%u mes_wptr=%u act=%u db=0x%x fault=0x%x)\n",
                vram_read32(c, mes_fence_off), vram_read32(c, mes_fence_off + 8ull),
                rreg(c, REG_CP_HQD_PQ_RPTR), rreg(c, REG_CP_HQD_PQ_WPTR_LO),
                rreg(c, REG_CP_HQD_ACTIVE), rreg(c, REG_CP_HQD_PQ_DOORBELL_CNTL),
                rreg(c, REG_GCVM_L2_FAULT_STATUS));
        grbm_select(c, 0u, 0u, 0u, 0u);
        return -1;
    }
    printf("  MES SET_HW_RESOURCES OK!\n");

    if ((sched_ver & 0xFFu) >= 0x52u) {
        union MESAPI_SET_HW_RESOURCES_1 rsrc1;
        memset(&rsrc1, 0, sizeof(rsrc1));
        rsrc1.header.type = MES_API_TYPE_SCHEDULER;
        rsrc1.header.opcode = MES_SCH_API_SET_HW_RSRC_1;
        rsrc1.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
        rsrc1.enable_mes_info_ctx = 1;
        rsrc1.cleaner_shader_fence_mc_addr = c->fb_mc + VRAM_MES_RSRC1_OFF;
        rsrc1.api_status.api_completion_fence_addr = mes_fence_mc;
        rsrc1.api_status.api_completion_fence_value = 1u;
        (void)mes_submit_and_wait(c, &mes_wptr, &rsrc1, sizeof(rsrc1), mes_fence_off);
    }

    /* Prepare Compute Queue 0 & GFX Queue 0 MQDs and map via MESAPI__ADD_QUEUE (map_legacy_kq=1) */
    struct v11_compute_mqd comp_mqd;
    struct v11_gfx_mqd gfx_mqd;
    init_compute_mqd(&comp_mqd, c->fb_mc + VRAM_COMP_MQD_OFF, c->fb_mc + VRAM_COMP_RING_OFF, VRAM_COMP_RING_DW,
                     c->fb_mc + VRAM_COMP_EOP_OFF, c->fb_mc + VRAM_COMP_WB_OFF, DB_IDX_COMP0, false);
    init_gfx_mqd(&gfx_mqd, c->fb_mc + VRAM_GFX_MQD_OFF, c->fb_mc + VRAM_GFX_RING_OFF,
                 c->fb_mc + VRAM_GFX_CSA_OFF, c->fb_mc + VRAM_GFX_WB_OFF, DB_IDX_GFX0);
    if (vram_write_buf(c, VRAM_COMP_MQD_OFF, &comp_mqd, sizeof(comp_mqd)) != 0) return -1;
    if (vram_write_buf(c, VRAM_GFX_MQD_OFF, &gfx_mqd, sizeof(gfx_mqd)) != 0) return -1;

    union MESAPI__ADD_QUEUE addq;
    memset(&addq, 0, sizeof(addq));
    addq.header.type = MES_API_TYPE_SCHEDULER;
    addq.header.opcode = MES_SCH_API_ADD_QUEUE;
    addq.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    addq.pipe_id = 0; addq.queue_id = 0;
    addq.doorbell_offset = DB_IDX_COMP0;
    addq.mqd_addr = c->fb_mc + VRAM_COMP_MQD_OFF;
    addq.wptr_addr = c->fb_mc + VRAM_COMP_WB_OFF + 16ull;
    addq.queue_type = MES_QUEUE_TYPE_COMPUTE;
    addq.map_legacy_kq = 1;
    addq.api_status.api_completion_fence_addr = mes_fence_mc;
    addq.api_status.api_completion_fence_value = 1u;
    if (mes_submit_and_wait(c, &mes_wptr, &addq, sizeof(addq), mes_fence_off) != 0) {
        fprintf(stderr, "ninpiabringup: MES ADD_QUEUE (Compute) timed out (f0=%u f1=%u)\n",
                vram_read32(c, mes_fence_off), vram_read32(c, mes_fence_off + 8ull));
        return -1;
    }

    memset(&addq, 0, sizeof(addq));
    addq.header.type = MES_API_TYPE_SCHEDULER;
    addq.header.opcode = MES_SCH_API_ADD_QUEUE;
    addq.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    addq.pipe_id = 0; addq.queue_id = 0;
    addq.doorbell_offset = DB_IDX_GFX0;
    addq.mqd_addr = c->fb_mc + VRAM_GFX_MQD_OFF;
    addq.wptr_addr = c->fb_mc + VRAM_GFX_WB_OFF + 16ull;
    addq.queue_type = MES_QUEUE_TYPE_GFX;
    addq.map_legacy_kq = 1;
    addq.api_status.api_completion_fence_addr = mes_fence_mc;
    addq.api_status.api_completion_fence_value = 1u;
    if (mes_submit_and_wait(c, &mes_wptr, &addq, sizeof(addq), mes_fence_off) != 0) {
        fprintf(stderr, "ninpiabringup: MES ADD_QUEUE (GFX) timed out (f0=%u f1=%u)\n",
                vram_read32(c, mes_fence_off), vram_read32(c, mes_fence_off + 8ull));
        return -1;
    }

    /* Hardware fence smoke test on Compute q0, plus gfx_v11_0_cp_gfx_start CLEAR_STATE + fence on GFX q0 */
    if (smoke_queue_fence(c, VRAM_COMP_RING_OFF, VRAM_COMP_WB_OFF, DB_IDX_COMP0) != 0) {
        fprintf(stderr, "ninpiabringup: Compute queue 0 fence smoke test timed out (f=0x%llx fault=0x%x)\n",
                (unsigned long long)vram_read64(c, VRAM_COMP_WB_OFF + 256ull),
                rreg(c, REG_GCVM_L2_FAULT_STATUS));
        return -1;
    }
    uint64_t gfx_wptr = 0;
    if (gfx_clear_state_and_smoke(c, &gfx_wptr) != 0) {
        grbm_select(c, 0u, 0u, 0u, 0u);
        fprintf(stderr, "ninpiabringup: GFX queue 0 CLEAR_STATE+fence timed out (f=0x%llx act=%u rptr=%u wptr=%u db=0x%x cntl=0x%x me=0x%x cp=0x%x grbm=0x%x fault=0x%x)\n",
                (unsigned long long)vram_read64(c, VRAM_GFX_WB_OFF + 256ull),
                rreg(c, REG_GC_CP_GFX_HQD_ACTIVE), rreg(c, REG_GC_CP_GFX_HQD_RPTR),
                rreg(c, REG_GC_CP_GFX_HQD_WPTR), rreg(c, REG_GC_CP_RB_DOORBELL_CNTL),
                rreg(c, REG_GC_CP_GFX_HQD_CNTL), rreg(c, REG_GC_CP_ME_CNTL),
                rreg(c, REG_GC_CP_STAT), rreg(c, REG_GC_GRBM_STATUS),
                rreg(c, REG_GCVM_L2_FAULT_STATUS));
        return -1;
    }

    uint64_t a0[6] = { VRAM_COMP_RING_OFF, VRAM_COMP_RING_DW, VRAM_COMP_WB_OFF, (uint64_t)DB_IDX_COMP0 * 4ull,
                       256ull, (VRAM_COMP_WB_OFF + 256ull) | 0ull };
    uint64_t a1[6] = { VRAM_GFX_RING_OFF,  VRAM_GFX_RING_DW, VRAM_GFX_WB_OFF, (uint64_t)DB_IDX_GFX0 * 4ull,
                       gfx_wptr, (VRAM_GFX_WB_OFF + 256ull) | 1ull };
    if (IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_ADOPT_RING, a0, 6, NULL, NULL) != KERN_SUCCESS ||
        IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_ADOPT_RING, a1, 6, NULL, NULL) != KERN_SUCCESS) {
        fprintf(stderr, "ninpiabringup: adoptGcQueue failed\n");
        return -1;
    }
    printf("  Compute q0 & GFX q1 verified & adopted cleanly!\n");
    return 0;
}

static uint32_t vcn_dpg_offset_dw(uint32_t reg) {
    /* Exact MIT amdgpu_vcn.h SOC15_DPG_MODE_OFFSET:
     * VCN_AON_SOC_ADDRESS_2_0=0x1F800 -> IP 0x30000; VCN_VID_SOC_ADDRESS_2_0=0x1FB00 -> IP 0x0 */
    const uint32_t byte_addr = (reg << 2) & 0xFFFFFu;
    uint32_t internal_byte = byte_addr;
    if (byte_addr >= 0x1FB00u && byte_addr < (0x1FB00u + 0x2600u))
        internal_byte = byte_addr - 0x1FB00u;
    else if (byte_addr >= 0x1F800u && byte_addr < (0x1F800u + 0x600u))
        internal_byte = (byte_addr - 0x1F800u) + 0x30000u;
    return internal_byte >> 2;
}

static void dpg_sram_emit(uint32_t *buf, uint32_t *n, uint32_t reg, uint32_t val) {
    buf[(*n)++] = vcn_dpg_offset_dw(reg);
    buf[(*n)++] = val;
}

static void hdp_flush_remap(const BringupCtx *c) {
    const uint32_t remap = rreg(c, 0x0E4Du); /* NBIO_REMAP_HDP_MEM_FLUSH_CNTL */
    if (remap != 0u && remap != 0xFFFFFFFFu && (remap & 3u) == 0u)
        wreg(c, remap >> 2, 0u);
    else
        wreg(c, REG_NBIO_HDP_FLUSH, 0u);
}

static int step_vcn(BringupCtx *c, const char *fw_dir) {
    printf("[4/4] VCN 4.0.2 DPG (indirect PSP SRAM) unified ring bringup & adopt...\n");
    /* If run standalone while VCN is already powered up, cleanly cold power-down FIRST:
     * disable RB1 fetch (0x7e85=0x1fb), clear DPG pause & PG_MODE|PG_EN (0x7e02=1),
     * then SMU PowerDownVcn(0x06) + 100ms settle so VCN reaches cold 0xffffffff! */
    const uint32_t cur_ps = rreg(c, REG_VCN_POWER_STATUS);
    bool cold_off = (cur_ps == 0xFFFFFFFFu || cur_ps == 0xdeadbeefu);
    if (!cold_off) {
        wreg(c, REG_VCN_RB_ENABLE, rreg(c, REG_VCN_RB_ENABLE) & ~0x4u);
        wreg(c, REG_VCN_DPG_PAUSE, 0u);
        wreg(c, REG_VCN_POWER_STATUS, 1u);
        (void)smu_msg(c, 0x06u, 0u, NULL); /* PowerDownVcn */
        usleep(100000);
        const uint32_t ps_dn = rreg(c, REG_VCN_POWER_STATUS);
        printf("  VCN pre-reset: cur_ps=0x%x -> after PowerDownVcn ps=0x%x\n", cur_ps, ps_dn);
        cold_off = (ps_dn == 0xFFFFFFFFu || ps_dn == 0xdeadbeefu);
        if (cold_off)
            c->vcn_fw_mc = 0ull;
    }

    /* Load VCN 4.0.2 FW into PSP TMR while VCN is cold off (step_psp already loads it on cold boot) */
    if (cold_off && c->vcn_fw_mc == 0ull && fw_dir) {
        char path[512];
        uint8_t hdr[256];
        size_t flen = 0, uoff = 0, usz = 0;
        snprintf(path, sizeof(path), "%s/vcn_4_0_2.bin", fw_dir);
        if (read_fw_header(path, hdr, &flen) == 0 && ninpia_ucode_parse_common(hdr, sizeof(hdr), flen, &uoff, &usz)) {
            c->vcn_fw_sz = (uint32_t)usz;
            uint64_t tmr_mc = 0ull;
            if (load_ip_fw(c, fw_dir, "vcn_4_0_2.bin", uoff, usz, 13u, 0x900000ull, &tmr_mc) == 0 &&
                tmr_mc >= c->fb_mc && tmr_mc < c->fb_mc + c->fb_size) {
                c->vcn_fw_mc = tmr_mc;
                printf("  VCN 4.0.2 FW loaded to TMR mc=0x%llx (%u B)\n",
                       (unsigned long long)c->vcn_fw_mc, c->vcn_fw_sz);
            }
        }
    }

    if (smu_msg(c, 0x07u, 0u, NULL) != 0) {
        fprintf(stderr, "ninpiabringup: SMU PowerUpVcn failed (non-fatal)\n");
        return 0;
    }
    usleep(50000);
    const uint32_t ps_up = rreg(c, REG_VCN_POWER_STATUS);
    if (ps_up == 0xFFFFFFFFu || ps_up == 0xdeadbeefu) {
        fprintf(stderr, "ninpiabringup: VCN did not power up (ps=0x%x) — non-fatal\n", ps_up);
        return 0;
    }

    if (vram_zero(c, VRAM_VCN_STACK_OFF, 0xC0000u) != 0) return -1;

    /* Exact amdgpu_vcn4_fw_shared per MIT vcn_v4_0_fw_shared_init */
    struct NinpiaVcn4FwShared sh;
    memset(&sh, 0, sizeof(sh));
    sh.present_flag_0 = (1u << 2) | (1u << 4) | (1u << 11); /* UNIFIED_QUEUE | DRM_KEY_INJECT | SMU_DPM_IF (0x814) */
    sh.sq_is_enabled = 1u;
    sh.sq_queue_mode = 0u;
    sh.smu_if_type = 1u;    /* AMDGPU_VCN_SMU_DPM_INTERFACE_APU */
    sh.drm_key_method = 2u; /* AMDGPU_DRM_KEY_INJECT_WORKAROUND_VCNFW_ASD_HANDSHAKING */
    (void)vram_write_buf(c, VRAM_VCN_SHARED_OFF, &sh, sizeof(sh));
    hdp_flush_remap(c);

    const uint64_t ctx_mc    = c->fb_mc + VRAM_VCN_CTX_OFF;
    const uint64_t shared_mc = c->fb_mc + VRAM_VCN_SHARED_OFF;
    const uint64_t rb_mc     = c->fb_mc + VRAM_VCN_RING_OFF;
    const uint32_t gb_cfg    = rreg(c, REG_GC_GB_ADDR_CONFIG);

    /* Exact MIT vcn_v4_0_start_dpg_mode(vinst, indirect=true) for AMD Phoenix VCN 4.0.2
     * (with AMD_CG_SUPPORT_VCN_MGCG set so the 4 CGC writes are skipped -> exact 27 pairs = 216 B!):
     * CRITICAL: Force clean 0x1 -> 0x105 rising edge on UVD_POWER_STATUS (clearing any stale PG_EN/PG_MODE
     * bit 0x104 first so DPG hardware never wedges in 0x106)! */
    wreg(c, REG_VCN_DPG_PAUSE, 0u);
    wreg(c, REG_VCN_POWER_STATUS, 0x00000001u);
    const uint32_t ps_clr = rreg(c, REG_VCN_POWER_STATUS);
    wreg(c, REG_VCN_POWER_STATUS, ps_clr | 0x4u | 0x100u);
    const uint32_t ps_arm = rreg(c, REG_VCN_POWER_STATUS);
    printf("  VCN DPG arm: ps_up=0x%x -> clr=0x%x -> arm=0x%x\n", ps_up, ps_clr, ps_arm);

    /* 2) Build exact 27-pair (216 B) indirect DPG SRAM table per MIT vcn_v4_0_start_dpg_mode */
    uint32_t sram[64];
    uint32_t sn = 0u;
    dpg_sram_emit(sram, &sn, REG_VCN_VCPU_CNTL, (0xFFu << 20) | (1u << 9) | (1u << 28));
    dpg_sram_emit(sram, &sn, REG_VCN_MASTINT_EN, 0u);
    /* WRITE_CLEAN_TIMER_EN|REQ_MODE|CRC_RESET|MASK_MC_URGENT|DATA_COHERENCY|VCPU_DATA_COHERENCY|(8<<0)|0x100000 */
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_CTRL, 0x00307308u);
    dpg_sram_emit(sram, &sn, REG_VCN_MPC_CNTL, 2u << 3);
    dpg_sram_emit(sram, &sn, REG_VCN_MPC_SET_MUXA0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
    dpg_sram_emit(sram, &sn, REG_VCN_MPC_SET_MUXB0, (1u << 6) | (2u << 12) | (3u << 18) | (4u << 24));
    dpg_sram_emit(sram, &sn, REG_VCN_MPC_SET_MUX,   (0u << 0) | (1u << 3)  | (2u << 6));

    /* vcn_v4_0_mc_resume_dpg_mode(indirect=true): cache0/1 BARs & sz0 left 0 for PSP patching */
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_BAR0_LO, 0u);
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_BAR0_HI, 0u);
    dpg_sram_emit(sram, &sn, REG_VCN_CACHE_OFF0,  0u);
    dpg_sram_emit(sram, &sn, REG_VCN_CACHE_SZ0,   0u);

    dpg_sram_emit(sram, &sn, REG_VCN_LMI_BAR1_LO, 0u);
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_BAR1_HI, 0u);
    dpg_sram_emit(sram, &sn, REG_VCN_CACHE_OFF1,  0u);
    dpg_sram_emit(sram, &sn, REG_VCN_CACHE_SZ1,   0x20000u);

    dpg_sram_emit(sram, &sn, REG_VCN_LMI_BAR2_LO, (uint32_t)ctx_mc);
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_BAR2_HI, (uint32_t)(ctx_mc >> 32));
    dpg_sram_emit(sram, &sn, REG_VCN_CACHE_OFF2,  0u);
    dpg_sram_emit(sram, &sn, REG_VCN_CACHE_SZ2,   0x80000u);

    dpg_sram_emit(sram, &sn, REG_VCN_LMI_NC0_BAR_LO, (uint32_t)shared_mc);
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_NC0_BAR_HI, (uint32_t)(shared_mc >> 32));
    dpg_sram_emit(sram, &sn, REG_VCN_NONCACHE_OFF0,  0u);
    dpg_sram_emit(sram, &sn, REG_VCN_NONCACHE_SZ0,   0x1000u);

    dpg_sram_emit(sram, &sn, REG_VCN_GFX10_ADDR_CONFIG, gb_cfg);

    dpg_sram_emit(sram, &sn, REG_VCN_VCPU_CNTL, (0xFFu << 20) | (1u << 9));
    dpg_sram_emit(sram, &sn, REG_VCN_LMI_CTRL2, 0x1Fu << 17);
    dpg_sram_emit(sram, &sn, REG_VCN_MASTINT_EN, 1u << 1);

    /* 3) Stage 216-byte DPG SRAM buffer & commit via PSP GFX_FW_TYPE_VCN0_RAM (49) */
    const size_t sram_bytes = (size_t)sn * sizeof(uint32_t);
    const uint64_t sram_buf_off = 0x980000ull; /* inside 16 MiB VRAM_FW_BUF_OFF, clear of FW slices */
    uint64_t sin[1] = { sram_buf_off };
    if (IOConnectCallMethod(c->conn, NINPIA_SEL_PRIV_FW_STAGE, sin, 1,
                            sram, sram_bytes, NULL, NULL, NULL, NULL) != KERN_SUCCESS) {
        fprintf(stderr, "ninpiabringup: stage VCN0_RAM failed — skipping VCN\n");
        return 0;
    }
    uint64_t pin[4] = { 4ull, 49ull /* GFX_FW_TYPE_VCN0_RAM */, sram_buf_off, (uint64_t)sram_bytes };
    uint64_t pout[4] = {};
    if (psp_ctl(c, pin, 4, pout) != 0 || pout[0] != 0ull) {
        fprintf(stderr, "ninpiabringup: PSP GFX_FW_TYPE_VCN0_RAM(49) failed (status=0x%llx) — skipping VCN\n",
                (unsigned long long)pout[0]);
        return 0;
    }
    printf("  PSP VCN0_RAM(49) DPG SRAM updated (%zu B, status=0x%llx, ps=0x%x)\n",
           sram_bytes, (unsigned long long)pout[0], rreg(c, REG_VCN_POWER_STATUS));

    /* 4) Program unified ring base/size/ptrs (exact vcn_v4_0_start_dpg_mode sequence) */
    wreg(c, REG_VCN_RB_BASE_LO, (uint32_t)rb_mc);
    wreg(c, REG_VCN_RB_BASE_HI, (uint32_t)(rb_mc >> 32));
    wreg(c, REG_VCN_RB_SIZE, 1024u);

    wreg(c, REG_VCN_RB_ENABLE, rreg(c, REG_VCN_RB_ENABLE) & ~0x4u); /* RB1_EN = 0 */
    sh.sq_queue_mode = 1u; /* FW_QUEUE_RING_RESET */
    (void)vram_write_buf(c, VRAM_VCN_SHARED_OFF, &sh, sizeof(sh));
    hdp_flush_remap(c);
    wreg(c, REG_VCN_RB_RPTR, 0u);
    wreg(c, REG_VCN_RB_WPTR, 0u);
    const uint32_t r0 = rreg(c, REG_VCN_RB_RPTR);
    wreg(c, REG_VCN_RB_WPTR, r0);
    wreg(c, REG_VCN_RB_ENABLE, rreg(c, REG_VCN_RB_ENABLE) | 0x4u);  /* RB1_EN = 1 */
    sh.sq_queue_mode = 0u;
    (void)vram_write_buf(c, VRAM_VCN_SHARED_OFF, &sh, sizeof(sh));
    hdp_flush_remap(c);
    (void)rreg(c, REG_VCN_STATUS);
    usleep(5000);

    /* 5) VCN 4.0.2 unified ring smoke test:
     *    Slot 0 [0x00..0x3F]: amdgpu_vcn_enc_ring_test_ring (VCN_ENC_CMD_END + 63 NOPs -> wptr=64)
     *    Slot 1 [0x40..0x7F]: VCN_ENC_CMD_FENCE(0xCAFE0002) + TRAP + END + NOPs -> wptr=128 */
    const uint64_t vcn_fence_off = VRAM_VCN_RING_OFF + 1024ull * 4ull;
    const uint64_t vcn_fence_mc  = c->fb_mc + vcn_fence_off;
    uint32_t vzero = 0u;
    (void)vram_write_buf(c, vcn_fence_off, &vzero, sizeof(vzero));
    uint32_t vpkt[128];
    memset(vpkt, 0, sizeof(vpkt));
    vpkt[0]  = 0x00000001u; /* Slot 0: VCN_ENC_CMD_END (ring test) */
    vpkt[64] = 0x00000003u; /* Slot 1: VCN_ENC_CMD_FENCE */
    vpkt[65] = (uint32_t)vcn_fence_mc;
    vpkt[66] = (uint32_t)(vcn_fence_mc >> 32);
    vpkt[67] = 0xCAFE0002u;
    vpkt[68] = 0x00000004u; /* VCN_ENC_CMD_TRAP */
    vpkt[69] = 0x00000001u; /* VCN_ENC_CMD_END */
    (void)vram_write_buf(c, VRAM_VCN_RING_OFF, vpkt, sizeof(vpkt));
    hdp_flush_remap(c);

    wreg(c, REG_VCN_RB_WPTR, 64u);
    bool slot0_ok = false;
    for (int i = 0; i < 400; i++) {
        if (rreg(c, REG_VCN_RB_RPTR) == 64u) { slot0_ok = true; break; }
        usleep(1000);
    }
    bool vcn_ring_ok = false;
    if (slot0_ok) {
        wreg(c, REG_VCN_RB_WPTR, 128u);
        for (int i = 0; i < 400; i++) {
            if (rreg(c, REG_VCN_RB_RPTR) == 128u && vram_read32(c, vcn_fence_off) == 0xCAFE0002u) {
                vcn_ring_ok = true;
                break;
            }
            usleep(1000);
        }
    }
    if (!vcn_ring_ok) {
        fprintf(stderr, "ninpiabringup: VCN 4.0.2 DPG smoke test failed (slot0=%d fw=0x%llx rptr=%u wptr=%u f=0x%x st=0x%x ps=0x%x db=0x%x en=0x%x mmf=0x%x@0x%x_%08x) — skipping VCN adopt\n",
                slot0_ok ? 1 : 0, (unsigned long long)c->vcn_fw_mc,
                rreg(c, REG_VCN_RB_RPTR), rreg(c, REG_VCN_RB_WPTR),
                vram_read32(c, vcn_fence_off), rreg(c, REG_VCN_STATUS), rreg(c, REG_VCN_POWER_STATUS),
                rreg(c, REG_VCN_RB1_DB_CTRL), rreg(c, REG_VCN_RB_ENABLE),
                rreg(c, 0x1A70Cu), rreg(c, 0x1A70Eu), rreg(c, 0x1A70Du));
        return 0;
    }

    uint64_t en = 1ull;
    kern_return_t kr = IOConnectCallScalarMethod(c->conn, NINPIA_SEL_PRIV_ADOPT_VCN, &en, 1, NULL, NULL);
    printf("  VCN 4.0.2 DPG smoke OK & adopted (kr=0x%x rptr=%u status=0x%x ps=0x%x rb=0x%x_%08x sz=%u)\n",
           kr, rreg(c, REG_VCN_RB_RPTR), rreg(c, REG_VCN_STATUS), rreg(c, REG_VCN_POWER_STATUS),
           rreg(c, REG_VCN_RB_BASE_HI), rreg(c, REG_VCN_RB_BASE_LO), rreg(c, REG_VCN_RB_SIZE));
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: ninpiabringup <psp|gart|queues|vcn|all> [fw_dir]\n");
        return 2;
    }
    const char *cmd = argv[1];
    const char *fw_dir = (argc >= 3) ? argv[2] : "/Users/Shared/ninpia/fw";

    BringupCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(NINPIA_SERVICE_NAME));
    if (!svc) { fprintf(stderr, "ninpiabringup: %s not found\n", NINPIA_SERVICE_NAME); return 1; }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), NINPIA_UC_TYPE, &ctx.conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ninpiabringup: IOServiceOpen failed (0x%x)\n", kr);
        return 1;
    }
    if (!query_fb_layout(&ctx)) {
        fprintf(stderr, "ninpiabringup: failed to query FB layout\n");
        IOServiceClose(ctx.conn);
        return 1;
    }
    {
        char mp[512];
        snprintf(mp, sizeof(mp), "%s/gc_11_0_1_mes_2.bin", fw_dir);
        ctx.mes_start[0] = read_mes_start_addr(mp);
        snprintf(mp, sizeof(mp), "%s/gc_11_0_1_mes1.bin", fw_dir);
        ctx.mes_start[1] = read_mes_start_addr(mp);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);

    int rc = 0;
    if (strcmp(cmd, "psp") == 0) {
        rc = step_psp(&ctx, fw_dir);
    } else if (strcmp(cmd, "gart") == 0) {
        rc = step_gart(&ctx);
    } else if (strcmp(cmd, "queues") == 0) {
        rc = step_queues(&ctx);
    } else if (strcmp(cmd, "vcn") == 0) {
        rc = step_vcn(&ctx, fw_dir);
    } else if (strcmp(cmd, "all") == 0) {
        if ((rc = step_psp(&ctx, fw_dir)) == 0 &&
            (rc = step_gart(&ctx)) == 0 &&
            (rc = step_queues(&ctx)) == 0) {
            (void)step_vcn(&ctx, fw_dir);
            uint64_t claim = 1ull;
            kr = IOConnectCallScalarMethod(ctx.conn, NINPIA_SEL_PRIV_CLAIM_GPU, &claim, 1, NULL, NULL);
            if (kr != KERN_SUCCESS) {
                fprintf(stderr, "ninpiabringup: claim GPU failed (0x%x)\n", kr);
                rc = -1;
            } else {
                printf("PASS: ninpiabringup all completed & GPU claimed!\n");
            }
        }
    } else {
        fprintf(stderr, "ninpiabringup: unknown subcommand '%s'\n", cmd);
        rc = 2;
    }
    IOServiceClose(ctx.conn);
    return rc == 0 ? 0 : 1;
}
