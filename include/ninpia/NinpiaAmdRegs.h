/*
 * NinpiaAmdRegs.h — Clean-room AMD Phoenix (Radeon 780M / GFX11.0.3 / GC 11.0.1 /
 *                   MMHUB 3.0.1 / VCN 4.0.2 / SMU 13.0.4 / IH 6.0 / DCN 3.1.4 / NBIO 7.7)
 *                   hardware register offsets computed directly from AMD MIT-licensed
 *                   asic_reg headers and Phoenix IP Discovery segment bases.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_AMD_REGS_H
#define NINPIA_AMD_REGS_H

#include <stdint.h>

namespace ninpia::regs {

/* Supported AMD Phoenix / Hawk Point PCI Device IDs (Vendor 0x1002) */
static constexpr uint16_t kPciVendorAmd     = 0x1002u;
static constexpr uint16_t kPciDevPhoenix1   = 0x15BFu; /* Ryzen 7040/8040 Radeon 780M/760M */
static constexpr uint16_t kPciDevPhoenix2   = 0x15C8u; /* Phoenix2 Radeon 740M */
static constexpr uint16_t kPciDevPhoenix3   = 0x1900u; /* Ryzen 8040/200 Radeon 780M */

/* AMD Phoenix IP Discovery BAR5 MMIO dword segment bases (MIT yellow_carp / phoenix) */
static constexpr uint32_t kNbSeg2           = 0x00000D20u; /* NBIO 7.7.0 seg 2 */
static constexpr uint32_t kOssSeg0          = 0x000010A0u; /* OSSSYS 6.0.0 seg 0 */
static constexpr uint32_t kGcSeg0           = 0x00001260u; /* GC 11.0.1 seg 0 */
static constexpr uint32_t kGcSeg1           = 0x0000A000u; /* GC 11.0.1 seg 1 */
static constexpr uint32_t kDcnSeg2          = 0x000034C0u; /* DCN 3.1.4 seg 2 */
static constexpr uint32_t kDcnSeg3          = 0x00009000u; /* DCN 3.1.4 seg 3 */
static constexpr uint32_t kVcnSeg1          = 0x00007E00u; /* VCN 4.0.2 seg 1 */
static constexpr uint32_t kMpSeg1           = 0x00016000u; /* MP0 / MP1 13.0.4 seg 1 */
static constexpr uint32_t kMmSeg1           = 0x0001A000u; /* MMHUB 3.0.1 seg 1 */

/* Fixed BAR0 VRAM staging windows (within 256 MiB visible aperture, completely clear of
 * [0..32 MiB) Head 0 linear framebuffer so panels up to 3840x2160 / 3200x2000 / 3072x1920
 * never overlap PSP_KM_Ring, SMU_Table, or GART/ring buffers!) */
static constexpr uint64_t kVramPspRingOff   = 0x02010000ull; /* 36 KiB PSP KM ring @ 32 MiB + 64 KiB */
static constexpr uint64_t kVramTmrOff       = 0x10000000ull; /* 74 MiB PSP TMR @ +256 MiB (fallback +128 MiB) */
static constexpr uint64_t kVramTmrFallback  = 0x08000000ull;
static constexpr uint64_t kVramTmrSize      = 0x04A00000ull; /* 74 MiB */
static constexpr uint64_t kVramTmrCap       = 0x05000000ull; /* 80 MiB max */
static constexpr uint64_t kVramSmuTableOff  = 0x02000000ull; /* 32 MiB */
static constexpr uint64_t kVramFwBufOff     = 0x04000000ull; /* 64 MiB */
static constexpr uint64_t kVramFwBufSize    = 0x01000000ull; /* 16 MiB */

/* NBIO 7.7.0 (nbio_7_7_0_offset.h + kNbSeg2) */
static constexpr uint32_t kNbioDoorbellAperEn      = kNbSeg2 + 0x00C0u; /* 0x0DE0 */
static constexpr uint32_t kNbioBifIntCntl          = kNbSeg2 + 0x00F1u; /* 0x0E11 */
static constexpr uint32_t kNbioBifIntCntl2         = kNbSeg2 + 0x00F2u; /* 0x0E12 */
static constexpr uint32_t kNbioHdpMemCoherencyFlush = kNbSeg2 + 0x00F7u; /* 0x0E17 */
static constexpr uint32_t kNbioHdpMemCoherencyInval = kNbSeg2 + 0x00FAu; /* 0x0E1A */
static constexpr uint32_t kNbioBifFbEn             = kNbSeg2 + 0x0100u; /* 0x0E20 */
static constexpr uint32_t kNbioRemapHdpMemFlush    = kNbSeg2 + 0x012Du; /* 0x0E4D */

/* GC 11.0.1 core / CP / RLC / SQ / SDMA 6.0.1 (gc_11_0_0_offset.h + kGcSeg0 / kGcSeg1) */
static constexpr uint32_t kGcSdma0Cntl             = kGcSeg0 + 0x001Cu; /* 0x127C */
static constexpr uint32_t kGcSdma0StatusReg        = kGcSeg0 + 0x0025u; /* 0x1285 */
static constexpr uint32_t kGcSdma0RlcCgcgCtrl      = kGcSeg0 + 0x005Cu; /* 0x12BC */
static constexpr uint32_t kGcSdma0F32Cntl          = kGcSeg1 + 0x589Au; /* 0xF89A */
static constexpr uint32_t kGcGrbmStatus2           = kGcSeg0 + 0x0DA2u; /* 0x2002 */
static constexpr uint32_t kGcGrbmStatus            = kGcSeg0 + 0x0DA4u; /* 0x2004 */
static constexpr uint32_t kGcCpStat                = kGcSeg0 + 0x0F40u; /* 0x21A0 */
static constexpr uint32_t kGcCpRbWptrPollCntl      = kGcSeg0 + 0x0F62u; /* 0x21C2 */
static constexpr uint32_t kGcSqCmd                 = kGcSeg0 + 0x111Bu; /* 0x237B */
static constexpr uint32_t kGcCcSaUnitDisable       = kGcSeg0 + 0x0FE9u; /* 0x2249 CC_GC_SA_UNIT_DISABLE */
static constexpr uint32_t kGcCcShaderArrayConfig   = kGcSeg0 + 0x100Fu; /* 0x226F CC_GC_SHADER_ARRAY_CONFIG */
static constexpr uint32_t kGcCcRbBackendDisable    = kGcSeg0 + 0x13DDu; /* 0x263D CC_RB_BACKEND_DISABLE */
static constexpr uint32_t kGcGbAddrConfig          = kGcSeg0 + 0x13DEu; /* 0x263E */
static constexpr uint32_t kGcCpRb0Base             = kGcSeg0 + 0x1DE0u; /* 0x3040 */
static constexpr uint32_t kGcCpRb0Cntl             = kGcSeg0 + 0x1DE1u; /* 0x3041 */
static constexpr uint32_t kGcCpIntCntl             = kGcSeg0 + 0x1DE9u; /* 0x3049 */
static constexpr uint32_t kGcCpDeviceId            = kGcSeg0 + 0x1DEBu; /* 0x304B */
static constexpr uint32_t kGcCpRbDbRangeLower      = kGcSeg0 + 0x1DFAu; /* 0x305A */
static constexpr uint32_t kGcCpRbDbRangeUpper      = kGcSeg0 + 0x1DFBu; /* 0x305B */
static constexpr uint32_t kGcCpMecDbRangeLower     = kGcSeg0 + 0x1DFCu; /* 0x305C */
static constexpr uint32_t kGcCpMecDbRangeUpper     = kGcSeg0 + 0x1DFDu; /* 0x305D */
static constexpr uint32_t kGcCpIntCntlRing0        = kGcSeg0 + 0x1E0Au; /* 0x306A */
static constexpr uint32_t kGcCpDebug               = kGcSeg0 + 0x1E1Fu; /* 0x307F */
static constexpr uint32_t kGcCpDebugUtcl1HaltDis   = (1u << 15);        /* 0x8000 CPG_UTCL1_ERROR_HALT_DISABLE */
static constexpr uint32_t kGcCpMe1Pipe0IntCntl     = kGcSeg0 + 0x1E25u; /* 0x3085 */
static constexpr uint32_t kGcCpMe1Pipe1IntCntl     = kGcSeg0 + 0x1E26u; /* 0x3086 */
static constexpr uint32_t kGcCpMaxContext          = kGcSeg0 + 0x1E4Eu; /* 0x30AE */
static constexpr uint32_t kGcCpIntIdleEnableMask   = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21); /* CMP_BUSY|CNTX_BUSY|CNTX_EMPTY|GFX_IDLE */
static constexpr uint32_t kGcCpIntEopMask          = (1u << 26) | (1u << 31); /* TIME_STAMP_INT_ENABLE | GENERIC2_INT_ENABLE */
static constexpr uint32_t kGcCpMecCntl             = kGcSeg1 + 0x0802u; /* 0xA802 */
static constexpr uint32_t kGcCpMeCntl              = kGcSeg1 + 0x0803u; /* 0xA803 */
static constexpr uint32_t kGcGrbmGfxCntl           = kGcSeg1 + 0x0900u; /* 0xA900 */
static constexpr uint32_t kGcRlcSafeMode           = kGcSeg1 + 0x0980u; /* 0xA980 */
static constexpr uint32_t kGcShMemBases            = kGcSeg1 + 0x09E3u; /* 0xA9E3 */
static constexpr uint32_t kGcShMemConfig           = kGcSeg1 + 0x09E4u; /* 0xA9E4 */
static constexpr uint32_t kGcGrbmGfxIndex          = kGcSeg1 + 0x2200u; /* 0xC200 */
static constexpr uint32_t kGcGrbmGfxIndexBroadcast = 0xE0000000u;       /* SE|INSTANCE|SA broadcast */
static constexpr uint32_t kGcUserShaderArrayConfig = kGcSeg1 + 0x5B90u; /* 0xFB90 GC_USER_SHADER_ARRAY_CONFIG */
static constexpr uint32_t kGcUserSaUnitDisable     = kGcSeg1 + 0x5B92u; /* 0xFB92 GC_USER_SA_UNIT_DISABLE */
static constexpr uint32_t kGcUserRbBackendDisable  = kGcSeg1 + 0x5B94u; /* 0xFB94 GC_USER_RB_BACKEND_DISABLE */
static constexpr uint32_t kGcCpMesPrgrmCntrStart   = kGcSeg1 + 0x2800u; /* 0xC800 */
static constexpr uint32_t kGcCpMesCntl             = kGcSeg1 + 0x2807u; /* 0xC807 */
static constexpr uint32_t kGcCpMesDoorbellControl1 = kGcSeg1 + 0x283Cu; /* 0xC83C */
static constexpr uint32_t kGcRlcPgCntl             = kGcSeg1 + 0x4C43u; /* 0xEC43 */
static constexpr uint32_t kGcRlcCgttMgcgOverride   = kGcSeg1 + 0x4C48u; /* 0xEC48 */
static constexpr uint32_t kGcRlcCgcgCglsCtrl       = kGcSeg1 + 0x4C49u; /* 0xEC49 */
static constexpr uint32_t kGcRlcPgDelay3           = kGcSeg1 + 0x4C78u; /* 0xEC78 */
static constexpr uint32_t kGcRlcCgcgCglsCtrl3d     = kGcSeg1 + 0x4CC5u; /* 0xECC5 */

/* GFXHUB 3.0.3 VM / TLB / Protection Fault (gc_11_0_0_offset.h + kGcSeg0) */
static constexpr uint32_t kGcVmL2Cntl              = kGcSeg0 + 0x15BCu; /* 0x281C */
static constexpr uint32_t kGcVmL2Cntl2             = kGcSeg0 + 0x15BDu; /* 0x281D */
static constexpr uint32_t kGcVmL2Cntl3             = kGcSeg0 + 0x15BEu; /* 0x281E */
static constexpr uint32_t kGcVmL2Status            = kGcSeg0 + 0x15BFu; /* 0x281F */
static constexpr uint32_t kGcVmL2ProtFaultCntl     = kGcSeg0 + 0x15C4u; /* 0x2824 */
static constexpr uint32_t kGcVmL2ProtFaultCntl2    = kGcSeg0 + 0x15C5u; /* 0x2825 */
static constexpr uint32_t kGcVmL2ProtFaultStatus   = kGcSeg0 + 0x15C8u; /* 0x2828 */
static constexpr uint32_t kGcVmL2ProtFaultAddrLo   = kGcSeg0 + 0x15C9u; /* 0x2829 */
static constexpr uint32_t kGcVmL2ProtFaultAddrHi   = kGcSeg0 + 0x15CAu; /* 0x282A */
static constexpr uint32_t kGcVmL2ProtFaultDefLo    = kGcSeg0 + 0x15CBu; /* 0x282B */
static constexpr uint32_t kGcVmL2ProtFaultDefHi    = kGcSeg0 + 0x15CCu; /* 0x282C */
static constexpr uint32_t kGcVmIdApLowLo           = kGcSeg0 + 0x15CEu; /* 0x282E */
static constexpr uint32_t kGcVmL2Cntl4             = kGcSeg0 + 0x15D4u; /* 0x2834 */
static constexpr uint32_t kGcVmL2Cntl5             = kGcSeg0 + 0x15DAu; /* 0x283A */
static constexpr uint32_t kGcVmCtx0Cntl            = kGcSeg0 + 0x1688u; /* 0x28E8 */
static constexpr uint32_t kGcVmInvEng0Sem          = kGcSeg0 + 0x1699u; /* 0x28F9 */
static constexpr uint32_t kGcVmInvEng17Sem         = kGcSeg0 + 0x16AAu; /* 0x290A */
static constexpr uint32_t kGcVmInvEng1Req          = kGcSeg0 + 0x16ACu; /* 0x290C */
static constexpr uint32_t kGcVmInvEng17Req         = kGcSeg0 + 0x16BCu; /* 0x291C */
static constexpr uint32_t kGcVmInvEng1Ack          = kGcSeg0 + 0x16BEu; /* 0x291E */
static constexpr uint32_t kGcVmInvEng17Ack         = kGcSeg0 + 0x16CEu; /* 0x292E */
static constexpr uint32_t kGcVmInvEng0StartLo      = kGcSeg0 + 0x16CFu; /* 0x292F */
static constexpr uint32_t kGcVmCtx0BaseLo          = kGcSeg0 + 0x16F3u; /* 0x2953 */
static constexpr uint32_t kGcVmCtx0StartLo         = kGcSeg0 + 0x1713u; /* 0x2973 */
static constexpr uint32_t kGcVmCtx0EndLo           = kGcSeg0 + 0x1733u; /* 0x2993 */
static constexpr uint32_t kGcVmFaultEnableDefault  = 0x00001FFCu;
/* ENABLE_CONTEXT(0)=1 | PAGE_TABLE_DEPTH(2:1)=3 (4-level) | ALL *_FAULT_ENABLE_INTERRUPT+DEFAULT(24:9) */
static constexpr uint32_t kGcVmCtxCntlDefault      = 0x01FFFE07u;

/* MMHUB 3.0.1 FB location & VM / TLB (mmhub_3_0_1_offset.h + kMmSeg1) */
static constexpr uint32_t kMmVmL2Cntl              = kMmSeg1 + 0x0700u; /* 0x1A700 */
static constexpr uint32_t kMmVmL2Cntl2             = kMmSeg1 + 0x0701u; /* 0x1A701 */
static constexpr uint32_t kMmVmL2Cntl3             = kMmSeg1 + 0x0702u; /* 0x1A702 */
static constexpr uint32_t kMmVmL2Status            = kMmSeg1 + 0x0703u; /* 0x1A703 */
static constexpr uint32_t kMmVmFaultCntl2          = kMmSeg1 + 0x0709u; /* 0x1A709 */
static constexpr uint32_t kMmVmFaultStatus         = kMmSeg1 + 0x070Cu; /* 0x1A70C */
static constexpr uint32_t kMmVmFaultAddrLo         = kMmSeg1 + 0x070Du; /* 0x1A70D */
static constexpr uint32_t kMmVmFaultAddrHi         = kMmSeg1 + 0x070Eu; /* 0x1A70E */
static constexpr uint32_t kMmVmFaultDefLo          = kMmSeg1 + 0x070Fu; /* 0x1A70F */
static constexpr uint32_t kMmVmFaultDefHi          = kMmSeg1 + 0x0710u; /* 0x1A710 */
static constexpr uint32_t kMmVmIdApLowLo           = kMmSeg1 + 0x0712u; /* 0x1A712 */
static constexpr uint32_t kMmVmL2Cntl4             = kMmSeg1 + 0x0718u; /* 0x1A718 */
static constexpr uint32_t kMmVmBankSel             = kMmSeg1 + 0x071Bu; /* 0x1A71B */
static constexpr uint32_t kMmVmL2Cntl5             = kMmSeg1 + 0x071Eu; /* 0x1A71E */
static constexpr uint32_t kMmVmCtx0Cntl            = kMmSeg1 + 0x0740u; /* 0x1A740 */
static constexpr uint32_t kMmVmInvEng0Sem          = kMmSeg1 + 0x0751u; /* 0x1A751 */
static constexpr uint32_t kMmVmInvEng17Sem         = kMmSeg1 + 0x0762u; /* 0x1A762 */
static constexpr uint32_t kMmVmInvEng17Req         = kMmSeg1 + 0x0774u; /* 0x1A774 */
static constexpr uint32_t kMmVmInvEng17Ack         = kMmSeg1 + 0x0786u; /* 0x1A786 */
static constexpr uint32_t kMmVmInvEng0StartLo      = kMmSeg1 + 0x0787u; /* 0x1A787 */
static constexpr uint32_t kMmVmCtx0BaseLo          = kMmSeg1 + 0x07ABu; /* 0x1A7AB */
static constexpr uint32_t kMmVmCtx0StartLo         = kMmSeg1 + 0x07CBu; /* 0x1A7CB */
static constexpr uint32_t kMmVmCtx0EndLo           = kMmSeg1 + 0x07EBu; /* 0x1A7EB */
static constexpr uint32_t kMmMcVmFbOffset          = kMmSeg1 + 0x08D7u; /* 0x1A8D7 */
static constexpr uint32_t kMmSysapDefLsb           = kMmSeg1 + 0x08D8u; /* 0x1A8D8 */
static constexpr uint32_t kMmSysapDefMsb           = kMmSeg1 + 0x08D9u; /* 0x1A8D9 */
static constexpr uint32_t kMmMcVmFbLocBase         = kMmSeg1 + 0x08ECu; /* 0x1A8EC */
static constexpr uint32_t kMmMcVmFbLocTop          = kMmSeg1 + 0x08EDu; /* 0x1A8ED */
static constexpr uint32_t kMmVmMxL1TlbCntl         = kMmSeg1 + 0x08F3u; /* 0x1A8F3 */

/* VCN 4.0.2 Unified Ring (vcn_4_0_0_offset.h + kVcnSeg1) */
static constexpr uint32_t kVcnPowerStatus          = kVcnSeg1 + 0x0002u; /* 0x7E02 */
static constexpr uint32_t kVcnRbRptr               = kVcnSeg1 + 0x00ACu; /* 0x7EAC */
static constexpr uint32_t kVcnRbWptr               = kVcnSeg1 + 0x00ADu; /* 0x7EAD */
static constexpr uint32_t kVcnRbBaseLo             = kVcnSeg1 + 0x00EAu; /* 0x7EEA */
static constexpr uint32_t kVcnRbBaseHi             = kVcnSeg1 + 0x00EBu; /* 0x7EEB */
static constexpr uint32_t kVcnRbSize               = kVcnSeg1 + 0x00ECu; /* 0x7EEC */
static constexpr uint32_t kVcnStatus               = kVcnSeg1 + 0x0143u; /* 0x7F43 */
static constexpr uint32_t kVcnLmiCtrl              = kVcnSeg1 + 0x02B0u; /* 0x80B0 */
static constexpr uint32_t kVcnEncCmdNop            = 0x00000000u;
static constexpr uint32_t kVcnEncCmdEnd            = 0x00000001u;
static constexpr uint32_t kVcnEncCmdIb             = 0x00000002u;
static constexpr uint32_t kVcnEncCmdFence          = 0x00000003u;
static constexpr uint32_t kVcnEncCmdTrap           = 0x00000004u;

/* OSSSYS IH v6.0 (osssys_6_0_0_offset.h + kOssSeg0) */
static constexpr uint32_t kIhRbCntl                = kOssSeg0 + 0x0080u; /* 0x1120 */
static constexpr uint32_t kIhRbBase                = kOssSeg0 + 0x0081u; /* 0x1121 */
static constexpr uint32_t kIhRbBaseHi              = kOssSeg0 + 0x0082u; /* 0x1122 */
static constexpr uint32_t kIhRbRptr                = kOssSeg0 + 0x0083u; /* 0x1123 */
static constexpr uint32_t kIhRbWptr                = kOssSeg0 + 0x0084u; /* 0x1124 */
static constexpr uint32_t kIhRbWptrAddrHi          = kOssSeg0 + 0x0085u; /* 0x1125 */
static constexpr uint32_t kIhRbWptrAddrLo          = kOssSeg0 + 0x0086u; /* 0x1126 */
static constexpr uint32_t kIhDoorbellRptr          = kOssSeg0 + 0x0087u; /* 0x1127 */
static constexpr uint32_t kIhCntl                  = kOssSeg0 + 0x00C0u; /* 0x1160 */
static constexpr uint32_t kIhFloodCntl             = kOssSeg0 + 0x00D5u; /* 0x1175 */
static constexpr uint32_t kIhStormClient           = kOssSeg0 + 0x00DAu; /* 0x117A */
static constexpr uint32_t kIhMsiStorm              = kOssSeg0 + 0x00F1u; /* 0x1191 */
static constexpr uint32_t kIhChicken               = kOssSeg0 + 0x018Du; /* 0x122D */
static constexpr uint32_t kIhClientIdDcn           = 0x04u; /* SOC21_IH_CLIENTID_DCN */
static constexpr uint32_t kIhSrcIdOtg0VupdateNoLock = 0x57u; /* 0x57..0x5A for OTG0..3 */

/* PSP 13.0.4 (mp_13_0_4_offset.h + kMpSeg1) */
static constexpr uint32_t kPspC2pMsg58             = kMpSeg1 + 0x007Au; /* 0x1607A */
static constexpr uint32_t kPspC2pMsg64             = kMpSeg1 + 0x0080u; /* 0x16080 */
static constexpr uint32_t kPspC2pMsg67             = kMpSeg1 + 0x0083u; /* 0x16083 */
static constexpr uint32_t kPspC2pMsg69             = kMpSeg1 + 0x0085u; /* 0x16085 */
static constexpr uint32_t kPspC2pMsg70             = kMpSeg1 + 0x0086u; /* 0x16086 */
static constexpr uint32_t kPspC2pMsg71             = kMpSeg1 + 0x0087u; /* 0x16087 */
static constexpr uint32_t kPspC2pMsg81             = kMpSeg1 + 0x0091u; /* 0x16091 */
static constexpr uint32_t kPspRingSizeReg          = 0x1000u;
static constexpr uint32_t kPspRingBufBytes         = 0x4000u;
static constexpr uint32_t kPspCmdBufRel            = 0x4000u;
static constexpr uint32_t kPspFenceRel             = 0x8000u;
static constexpr uint32_t kPspRespOffset           = 864u;
static constexpr uint32_t kPspRespFwAddrLoOffset   = 872u;
static constexpr uint32_t kPspRespFwAddrHiOffset   = 876u;
static constexpr uint32_t kPspRespTmrSizeOffset    = 880u;
static constexpr uint32_t kPspUrespOffset          = 928u;
static constexpr uint32_t kPspCmdUnionOffset       = 28u;
static constexpr uint32_t kPspCmdSetupTmr          = 5u;
static constexpr uint32_t kPspCmdLoadIpFw          = 6u;
static constexpr uint32_t kPspCmdLoadToc           = 0x20u;
static constexpr uint32_t kPspCmdAutoloadRlc       = 0x21u;

/* SMU 13.0.4 (mp_13_0_4_offset.h + kMpSeg1) */
static constexpr uint32_t kSmuDrvMsgReg            = kMpSeg1 + 0x0282u; /* 0x16282 */
static constexpr uint32_t kSmuDrvArgReg            = kMpSeg1 + 0x0292u; /* 0x16292 */
static constexpr uint32_t kSmuDrvRespReg           = kMpSeg1 + 0x029Au; /* 0x1629A */
static constexpr uint32_t kSmuVbiosMsgReg          = kMpSeg1 + 0x0283u; /* 0x16283 */
static constexpr uint32_t kSmuVbiosArgReg          = kMpSeg1 + 0x0293u; /* 0x16293 */
static constexpr uint32_t kSmuVbiosRespReg         = kMpSeg1 + 0x029Bu; /* 0x1629B */

static constexpr uint32_t kSmuResultOk             = 0x01u;
static constexpr uint32_t kSmuDriverIfVer          = 8u;
static constexpr uint32_t kSmuTableDpmClocks       = 4u;
static constexpr uint32_t kSmuTableMetrics         = 7u;
static constexpr uint32_t kSmuDpmClocksBytes       = 304u;
static constexpr uint32_t kSmuDpmMinGfxOff         = 296u;

enum Smu1304Msg : uint32_t {
    kSmuMsgTest                = 0x01u,
    kSmuMsgGetPmfwVersion      = 0x02u,
    kSmuMsgGetDriverIfVersion  = 0x03u,
    kSmuMsgPowerDownVcn        = 0x06u,
    kSmuMsgPowerUpVcn          = 0x07u,
    kSmuMsgSetHardMinVcn       = 0x08u,
    kSmuMsgSetDramAddrHi       = 0x0Du,
    kSmuMsgSetDramAddrLo       = 0x0Eu,
    kSmuMsgTransferTable       = 0x0Fu,
    kSmuMsgGetEnabledFeatures  = 0x12u,
    kSmuMsgSetHardMinSocclk    = 0x13u,
    kSmuMsgSetSoftMinVcn       = 0x15u,
    kSmuMsgEnableGfxImu        = 0x16u,
    kSmuMsgGetGfxclk           = 0x17u,
    kSmuMsgGetFclk             = 0x18u,
    kSmuMsgAllowGfxOff         = 0x19u,
    kSmuMsgDisallowGfxOff      = 0x1Au,
    kSmuMsgSetSoftMaxGfxClk    = 0x1Bu,
    kSmuMsgSetHardMinGfxClk    = 0x1Cu,
    kSmuMsgSetSoftMaxSocclk    = 0x1Du,
    kSmuMsgSetSoftMaxFclk      = 0x1Eu,
    kSmuMsgSetSoftMaxVcn       = 0x1Fu,
    kSmuMsgSetHardMinFclk      = 0x23u,
};

/* DCN 3.1.4 Display Core (dcn_3_1_4_offset.h + kDcnSeg2 / kDcnSeg3) */
static constexpr uint32_t kDcnOtg0HTotal           = kDcnSeg2 + 0x1B2Au; /* 0x4FEA */
static constexpr uint32_t kDcnOtg0VTotal           = kDcnSeg2 + 0x1B2Fu; /* 0x4FEF */
static constexpr uint32_t kDcnOtg0VTotalMin        = kDcnSeg2 + 0x1B30u; /* 0x4FF0 */
static constexpr uint32_t kDcnOtg0VTotalMax        = kDcnSeg2 + 0x1B31u; /* 0x4FF1 */
static constexpr uint32_t kDcnOtg0VTotalCtrl       = kDcnSeg2 + 0x1B33u; /* 0x4FF3 */
static constexpr uint32_t kDcnOtg0Control          = kDcnSeg2 + 0x1B41u; /* 0x5001 */
static constexpr uint32_t kDcnOtg0StatusPosition   = kDcnSeg2 + 0x1B4Au; /* 0x500A [15:0]=VPOS, [31:16]=HPOS */
static constexpr uint32_t kDcnOtg0StatusFrameCount = kDcnSeg2 + 0x1B4Cu; /* 0x500C */
static constexpr uint32_t kDcnOtg0GlobalSyncStatus = kDcnSeg2 + 0x1B89u; /* 0x5049 */
static constexpr uint32_t kDcnOtg0MasterUpdateLock = kDcnSeg2 + 0x1B8Au; /* 0x504A */
static constexpr uint32_t kDcnOtgStride            = 0x0080u;            /* OTG1 - OTG0 */
static constexpr uint32_t kDcnOtgVupdateNoLockIntEn    = (1u << 12);     /* 0x00001000 */
static constexpr uint32_t kDcnOtgVupdateNoLockOccurred = (1u << 14);     /* 0x00004000 */
static constexpr uint32_t kDcnOtgVupdateNoLockIntSts   = (1u << 15);     /* 0x00008000 */
static constexpr uint32_t kDcnOtgVupdateNoLockEventClr = (1u << 16);     /* 0x00010000 W1C */
static constexpr uint32_t kDcnOtgSyncAllClearMask      = 0x00410410u;    /* bits 4,10,16,22 W1C */

static constexpr uint32_t kDcnVmFbLocBase          = kDcnSeg2 + 0x0475u; /* 0x3935 */
static constexpr uint32_t kDcnVmFbLocTop           = kDcnSeg2 + 0x0476u; /* 0x3936 */
static constexpr uint32_t kDcnVmFbOffset           = kDcnSeg2 + 0x0477u; /* 0x3937 */
static constexpr uint32_t kDcnVmAgpBot             = kDcnSeg2 + 0x0478u; /* 0x3938 */
static constexpr uint32_t kDcnVmAgpTop             = kDcnSeg2 + 0x0479u; /* 0x3939 */
static constexpr uint32_t kDcnVmAgpBase            = kDcnSeg2 + 0x047Au; /* 0x393A */
static constexpr uint32_t kDcnVmCtx15Cntl          = kDcnSeg2 + 0x05C2u; /* 0x3A82 */
static constexpr uint32_t kDcnVmCtx15BaseHi        = kDcnSeg2 + 0x05C3u; /* 0x3A83 */
static constexpr uint32_t kDcnVmCtx15BaseLo        = kDcnSeg2 + 0x05C4u; /* 0x3A84 */
static constexpr uint32_t kDcnVmCtx15StartHi       = kDcnSeg2 + 0x05C5u; /* 0x3A85 */
static constexpr uint32_t kDcnVmCtx15StartLo       = kDcnSeg2 + 0x05C6u; /* 0x3A86 */
static constexpr uint32_t kDcnVmCtx15EndHi         = kDcnSeg2 + 0x05C7u; /* 0x3A87 */
static constexpr uint32_t kDcnVmCtx15EndLo         = kDcnSeg2 + 0x05C8u; /* 0x3A88 */
static constexpr uint32_t kDcnVmFaultCntl          = kDcnSeg2 + 0x05CBu; /* 0x3A8B */
static constexpr uint32_t kDcnVmFaultStatus        = kDcnSeg2 + 0x05CCu; /* 0x3A8C */
static constexpr uint32_t kDcnVmFaultAddrMsb       = kDcnSeg2 + 0x05CDu; /* 0x3A8D */
static constexpr uint32_t kDcnVmFaultAddrLsb       = kDcnSeg2 + 0x05CEu; /* 0x3A8E */

static constexpr uint32_t kDcnHubp0SurfConfig      = kDcnSeg2 + 0x05E5u; /* 0x3AA5 */
static constexpr uint32_t kDcnHubp0PriVpStart      = kDcnSeg2 + 0x05E9u; /* 0x3AA9 */
static constexpr uint32_t kDcnHubp0PriViewportDim  = kDcnSeg2 + 0x05EAu; /* 0x3AAA */
static constexpr uint32_t kDcnHubp0PriVpStartC     = kDcnSeg2 + 0x05EBu; /* 0x3AAB */
static constexpr uint32_t kDcnHubp0PriVpDimC       = kDcnSeg2 + 0x05ECu; /* 0x3AAC */
static constexpr uint32_t kDcnHubp0SecVpStart      = kDcnSeg2 + 0x05EDu; /* 0x3AAD */
static constexpr uint32_t kDcnHubp0SecVpDim        = kDcnSeg2 + 0x05EEu; /* 0x3AAE */
static constexpr uint32_t kDcnHubp0SecVpStartC     = kDcnSeg2 + 0x05EFu; /* 0x3AAF */
static constexpr uint32_t kDcnHubp0SecVpDimC       = kDcnSeg2 + 0x05F0u; /* 0x3AB0 */
static constexpr uint32_t kDcnHubp0Pitch           = kDcnSeg2 + 0x0607u; /* 0x3AC7 */
static constexpr uint32_t kDcnHubp0VmidSettings0   = kDcnSeg2 + 0x0609u; /* 0x3AC9 */
static constexpr uint32_t kDcnHubp0PriAddrLo       = kDcnSeg2 + 0x060Au; /* 0x3ACA */
static constexpr uint32_t kDcnHubp0PriAddrHi       = kDcnSeg2 + 0x060Bu; /* 0x3ACB */
static constexpr uint32_t kDcnHubp0FlipCtrl        = kDcnSeg2 + 0x061Bu; /* 0x3ADB */
static constexpr uint32_t kDcnHubp0EarliestInuseLo = kDcnSeg2 + 0x0625u; /* 0x3AE5 */
static constexpr uint32_t kDcnHubp0EarliestInuseHi = kDcnSeg2 + 0x0626u; /* 0x3AE6 */
static constexpr uint32_t kDcnHubp0VmSysApLowLo    = kDcnSeg2 + 0x0635u; /* 0x3AF5 */
static constexpr uint32_t kDcnHubp0VmSysApHighLo   = kDcnSeg2 + 0x0636u; /* 0x3AF6 */
static constexpr uint32_t kDcnHubp0MxL1TlbCntl     = kDcnSeg2 + 0x0643u; /* 0x3B03 */
static constexpr uint32_t kDcnHubpStride           = 0x00DCu;            /* HUBP1 - HUBP0 */
static constexpr uint32_t kDcnCnvc0SurfPixFmt      = kDcnSeg2 + 0x0CCFu; /* 0x418F CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT */
static constexpr uint32_t kDcnCnvcStride           = 0x016Bu;            /* CNVC_CFG1 - CNVC_CFG0 (0x42FA - 0x418F) */

/* DCN 3.1.4 DSCL0 hardware polyphase plane scaler (MIT dcn_3_1_4_offset.h + kDcnSeg2) */
static constexpr uint32_t kDcnDscl0CoefRamTapSel   = kDcnSeg2 + 0x0CF9u; /* 0x41B9 */
static constexpr uint32_t kDcnDscl0CoefRamTapData  = kDcnSeg2 + 0x0CFAu; /* 0x41BA */
static constexpr uint32_t kDcnDscl0SclMode         = kDcnSeg2 + 0x0CFBu; /* 0x41BB */
static constexpr uint32_t kDcnDscl0SclTapCtrl      = kDcnSeg2 + 0x0CFCu; /* 0x41BC */
static constexpr uint32_t kDcnDscl0Control         = kDcnSeg2 + 0x0CFDu; /* 0x41BD */
static constexpr uint32_t kDcnDscl0TwoTapCtrl      = kDcnSeg2 + 0x0CFEu; /* 0x41BE */
static constexpr uint32_t kDcnDscl0HorzRatio       = kDcnSeg2 + 0x0D00u; /* 0x41C0 */
static constexpr uint32_t kDcnDscl0HorzInit        = kDcnSeg2 + 0x0D01u; /* 0x41C1 */
static constexpr uint32_t kDcnDscl0HorzRatioC      = kDcnSeg2 + 0x0D02u; /* 0x41C2 */
static constexpr uint32_t kDcnDscl0HorzInitC       = kDcnSeg2 + 0x0D03u; /* 0x41C3 */
static constexpr uint32_t kDcnDscl0VertRatio       = kDcnSeg2 + 0x0D04u; /* 0x41C4 */
static constexpr uint32_t kDcnDscl0VertInit        = kDcnSeg2 + 0x0D05u; /* 0x41C5 */
static constexpr uint32_t kDcnDscl0VertRatioC      = kDcnSeg2 + 0x0D07u; /* 0x41C7 */
static constexpr uint32_t kDcnDscl0VertInitC       = kDcnSeg2 + 0x0D08u; /* 0x41C8 */
static constexpr uint32_t kDcnDscl0Autocal         = kDcnSeg2 + 0x0D0Cu; /* 0x41CC */
static constexpr uint32_t kDcnDscl0RecoutStart     = kDcnSeg2 + 0x0D11u; /* 0x41D1 */
static constexpr uint32_t kDcnDscl0RecoutSize      = kDcnSeg2 + 0x0D12u; /* 0x41D2 */
static constexpr uint32_t kDcnDscl0MpcSize         = kDcnSeg2 + 0x0D13u; /* 0x41D3 */
static constexpr uint32_t kDcnDscl0LbDataFormat    = kDcnSeg2 + 0x0D14u; /* 0x41D4 */
static constexpr uint32_t kDcnDscl0LbMemCtrl       = kDcnSeg2 + 0x0D15u; /* 0x41D5 */
static constexpr uint32_t kDcnDscl0MemPwrCtrl      = kDcnSeg2 + 0x0D17u; /* 0x41D7 */

/* Dedicated BAR0 / UMA VRAM offsets:
 *  - OSSSYS IH v6.0 4 KiB ring + 4 KiB WPTR writeback (MC_SPACE=0 FB aperture, zero MMHUB faults)
 *  - DCN 3.1.4 VMID15 flat 4 KiB page tables (20 x 40 MiB = 1600 KiB)
 *  - Head 0 DSCL0 scaled linear fallback buffer (38 MiB @ +352 MiB, clear of PSP TMR [256..330 MiB)
 *    and inside 512 MiB BIOS UMA; covers up to 3840x2400x4 = 35.16 MiB) */
static constexpr uint64_t kVramIhRingOff           = 0x02290000ull;
static constexpr uint64_t kVramDcnZcPtOff          = 0x02600000ull;
static constexpr uint64_t kVramDmubCw4Off          = 0x02810000ull; /* DMCUB INBOX1 (8 KiB) + OUTBOX1 (8 KiB) */
static constexpr uint64_t kVramDsclLinearOff       = 0x16000000ull; /* 352 MiB in UMA DRAM */
static constexpr uint64_t kVramDsclLinearBytes     = 0x02600000ull; /* 38 MiB (>= 3840x2400x4) */

static constexpr uint32_t kDcnMpcc0MemPwrCtrl      = kDcnSeg3 + 0x000Cu; /* 0x900C */
static constexpr uint32_t kDcnMpccOgam0Ctrl        = kDcnSeg3 + 0x0100u; /* 0x9100 */
static constexpr uint32_t kDcnMpccOgam0LutIndex    = kDcnSeg3 + 0x0101u; /* 0x9101 */
static constexpr uint32_t kDcnMpccOgam0LutData     = kDcnSeg3 + 0x0102u; /* 0x9102 */
static constexpr uint32_t kDcnMpccOgam0LutCtrl     = kDcnSeg3 + 0x0103u; /* 0x9103 */
static constexpr uint32_t kDcnMpccOgam0RamABase    = kDcnSeg3 + 0x0104u; /* 0x9104..0x9126 (35 dw) */
static constexpr uint32_t kDcnMpccOgam0RamBBase    = kDcnSeg3 + 0x0127u; /* 0x9127..0x9149 (35 dw) */
static constexpr uint32_t kDcnMpccOgam0MemPwrCtrl  = kDcnMpcc0MemPwrCtrl;

/* DCN 3.1.4 MPC_OUT0_CSC double-buffered 3x4 color matrix (MIT dcn_3_1_4_offset.h + kDcnSeg3) */
static constexpr uint32_t kDcnMpcOutCscCoefFormat  = kDcnSeg3 + 0x05A0u; /* 0x95A0 bit 0: 0=S2.13, 1=S3.12 */
static constexpr uint32_t kDcnMpcOut0CscMode       = kDcnSeg3 + 0x05A1u; /* 0x95A1 [1:0]=mode, [8:7]=current */
static constexpr uint32_t kDcnMpcOut0CscABase      = kDcnSeg3 + 0x05A2u; /* 0x95A2..0x95A7 (6 dw) */
static constexpr uint32_t kDcnMpcOut0CscBBase      = kDcnSeg3 + 0x05A8u; /* 0x95A8..0x95AD (6 dw) */

static constexpr uint32_t kDcnDpg0Control          = kDcnSeg2 + 0x1854u; /* 0x4D14 */
static constexpr uint32_t kDcnDp0VidStreamCntl     = kDcnSeg2 + 0x210Cu; /* 0x55CC */
static constexpr uint32_t kDcnPwrseq0Cntl          = kDcnSeg2 + 0x2F14u; /* 0x63D4 */
static constexpr uint32_t kDcnPwrseq0BlPwmCntl     = kDcnSeg2 + 0x2F19u; /* 0x63D9 */
static constexpr uint32_t kDcnPwrseq0BlPwmCntl2    = kDcnSeg2 + 0x2F1Au; /* 0x63DA */
static constexpr uint32_t kDcnPwrseq0BlPwmPeriod   = kDcnSeg2 + 0x2F1Bu; /* 0x63DB */
static constexpr uint32_t kDcnPwrseq0BlPwmLock     = kDcnSeg2 + 0x2F1Cu; /* 0x63DC */
static constexpr uint32_t kDcnPwrseqStride         = 0x006Cu;            /* PWRSEQ1 - PWRSEQ0 (0x2F85 - 0x2F19) */

/* DCN 3.1.4 S0i3 power-gating, DMCUB GPINT & HPD status registers (MIT dcn_3_1_4_offset.h) */
static constexpr uint32_t kDcnDom0PgCfg            = kDcnSeg2 + 0x0080u; /* 0x3540 HUBP0 PG */
static constexpr uint32_t kDcnDom0PgSts            = kDcnSeg2 + 0x0081u; /* 0x3541 */
static constexpr uint32_t kDcnDom1PgCfg            = kDcnSeg2 + 0x0082u; /* 0x3542 DPP0 PG */
static constexpr uint32_t kDcnDom1PgSts            = kDcnSeg2 + 0x0083u; /* 0x3543 */
static constexpr uint32_t kDcnDcIpReqCntl          = kDcnSeg2 + 0x0095u; /* 0x3555 */
static constexpr uint32_t kDcnDmcubInbox1Base      = kDcnSeg2 + 0x01D4u; /* 0x3694 */
static constexpr uint32_t kDcnDmcubInbox1Size      = kDcnSeg2 + 0x01D5u; /* 0x3695 */
static constexpr uint32_t kDcnDmcubInbox1Wptr      = kDcnSeg2 + 0x01D6u; /* 0x3696 */
static constexpr uint32_t kDcnDmcubInbox1Rptr      = kDcnSeg2 + 0x01D7u; /* 0x3697 */
static constexpr uint32_t kDcnDmcubScratch0        = kDcnSeg2 + 0x01E3u; /* 0x36A3 */
static constexpr uint32_t kDcnDmcubScratch7        = kDcnSeg2 + 0x01EAu; /* 0x36AA GPINT response */
static constexpr uint32_t kDcnDmcubGpint1          = kDcnSeg2 + 0x01F8u; /* 0x36B8 */
static constexpr uint32_t kDcnDmcubGpintDataOut    = kDcnSeg2 + 0x01F9u; /* 0x36B9 */
static constexpr uint32_t kDcnDchubbubSdpifFbBase  = kDcnSeg2 + 0x046Du; /* 0x392D */
static constexpr uint32_t kDcnHubp0Cntl            = kDcnSeg2 + 0x05F3u; /* 0x3AB3 */
static constexpr uint32_t kDcnHpd0IntStatus        = kDcnSeg2 + 0x1F14u; /* 0x53D4 eDP */
static constexpr uint32_t kDcnHpd1IntStatus        = kDcnSeg2 + 0x1F1Cu; /* 0x53DC HDMI */
static constexpr uint32_t kDcnHpd2IntStatus        = kDcnSeg2 + 0x1F24u; /* 0x53E4 USB-C #1 */
static constexpr uint32_t kDcnHpd3IntStatus        = kDcnSeg2 + 0x1F2Cu; /* 0x53EC USB-C #2 */

/* GFX11 GPUVM 4-level page-table bit masks (public AMD gmc_v11_0) */
static constexpr uint64_t kPteValid                = 1ull << 0;
static constexpr uint64_t kPteSystem               = 1ull << 1;
static constexpr uint64_t kPteSnooped              = 1ull << 2;
static constexpr uint64_t kPteExecutable           = 1ull << 4;
static constexpr uint64_t kPteReadable             = 1ull << 5;
static constexpr uint64_t kPteWriteable            = 1ull << 6;
static constexpr uint64_t kPteFragShift            = 7u;
static constexpr uint64_t kPteFragMask             = 0x1Full << 7;
static constexpr uint64_t kPteMtypeNc              = 0ull << 48;
static constexpr uint64_t kPteSysRwFlags           = kPteValid | kPteSystem | kPteSnooped | kPteReadable | kPteWriteable;
static constexpr uint64_t kPteSysRoFlags           = kPteValid | kPteSystem | kPteSnooped | kPteReadable;
static constexpr uint64_t kPdeSysFlags             = kPteValid | kPteSystem | kPteSnooped;

} /* namespace ninpia::regs */

#endif /* NINPIA_AMD_REGS_H */
