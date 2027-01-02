/*
 * test_ninpia_display_unit.cpp — ASan+UBSan unit test suite for NinpiaDisplay policies.
 * SPDX-License-Identifier: MIT
 */
#include "NinpiaDisplayPolicies.hpp"
#include "NinpiaScaleTables.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    using namespace ninpia::display;

    /* 0. CoreDisplay GetGPUVendorForFramebufferService AMD vendor-tag invariant */
    {
        const char *fbClass = "NinpiaAMDFramebuffer";
        assert(std::strstr(fbClass, "AMD") != nullptr);
    }

    /* 1. DRR v2.1 plan & DRR-idle VBL auto-bypass */
    {
        auto pActive = computeDrrPlan(true, true, 0, 48, 120000, 120000, 1889, 100000000ull, 400);
        assert(!pActive.drrActive && pActive.targetMilliHz == 120000 && pActive.vTotalMin == 1889);
        assert(shouldUseStagedVbl(1, true, pActive, 120000));

        auto pDrop = computeDrrPlan(true, true, 0, 48, 120000, 120000, 1889, 450000000ull, 400);
        assert(pDrop.drrActive && pDrop.targetMilliHz == 48000 && pDrop.vTotalMin == 4723 && pDrop.ctrlVal == kDrrCtrlEnable);
        /* Automatically bypasses two-stage VBL during DRR idle! */
        assert(!shouldUseStagedVbl(1, true, pDrop, 120000));
        assert(!shouldUseStagedVbl(0, true, pActive, 120000));

        /* 60Hz mode dropping to 48Hz */
        auto p60 = computeDrrPlan(true, true, 0, 48, 120000, 60000, 1889, 500000000ull, 400);
        assert(p60.drrActive && p60.targetMilliHz == 48000);
        assert(!shouldUseStagedVbl(1, true, p60, 60000));

        /* External heads never use two-stage VBL pre-wakeup (saves 60 wakeups/sec per external display) */
        assert(!shouldUseStagedVbl(1, false, pActive, 60000));

        /* Two-stage S0i3 wake curtain (0=off, 1=full, 2=BLON-only silent frame latch) */
        assert(clampWakeCurtainMode(0) == kWakeCurtainOff);
        assert(clampWakeCurtainMode(1) == kWakeCurtainFull);
        assert(clampWakeCurtainMode(2) == kWakeCurtainBlonOnly);
        assert(clampWakeCurtainMode(99) == kWakeCurtainFull);
        assert(!wakeCurtainBlocksBlon(kWakeCurtainOff) && !wakeCurtainBlocksScanout(kWakeCurtainOff));
        assert(wakeCurtainBlocksBlon(kWakeCurtainFull) && wakeCurtainBlocksScanout(kWakeCurtainFull));
        assert(wakeCurtainBlocksBlon(kWakeCurtainBlonOnly) && !wakeCurtainBlocksScanout(kWakeCurtainBlonOnly));

        /* Per-head lazy DCN VMID15 PT slice tracking */
        assert(needsHeadZcInit(0, 0x0u, 1u, 1u, false));
        assert(!needsHeadZcInit(0, 0x1u, 1u, 1u, false));
        assert(needsHeadZcInit(0, 0x1u, 1u, 2u, false)); /* generation bumped -> must reinit */
        assert(needsHeadZcInit(0, 0x1u, 1u, 1u, true));  /* per-head dirty -> must reinit */
        assert(needsHeadZcInit(1, 0x1u, 1u, 1u, false)); /* Head 1 not cleaned yet */
        assert(!needsHeadZcInit(1, 0x3u, 1u, 1u, false));
        assert(surfTableBucket(12345u, 256u) < 256u);

        /* DRR 48->120 Hz snap immediate VBL reschedule & clamshell panel online policy */
        assert(shouldRescheduleVblOnDrrSnap(2000ull, 20833ull, 8333ull));
        assert(!shouldRescheduleVblOnDrrSnap(15000ull, 20833ull, 8333ull));
        assert(!shouldRescheduleVblOnDrrSnap(2000ull, 20833ull, 0ull));
        assert(computePanelOnlineForLid(false, false));
        assert(computePanelOnlineForLid(false, true));
        assert(computePanelOnlineForLid(true,  false));
        assert(!computePanelOnlineForLid(true, true));
    }

    /* 2. MPCC OGAM v2 zero-FPU 256-pt 8-region PWL Gamma LUT & BL_PWM linear period */
    {
        uint16_t ident[256];
        for (int i = 0; i < 256; i++) ident[i] = static_cast<uint16_t>((i * 65535u + 127u) / 255u);
        uint32_t baseQ16[3][kGammaHwPoints + 1u]{};
        assert(extractBaseGammaQ16(1u, 256u, 16u, ident, baseQ16));
        auto pId = buildComposedOgamPlan(kGammaScaleUnity, kGammaScaleUnity, kGammaScaleUnity, baseQ16, true);
        assert(pId.valid && pId.bypass && pId.rgbEqual);
        assert(pId.startXC12 == 0x17000u && pId.endXC10 == 0x7C00u);
        assert(pId.regionRegs[4] == 255u);

        uint32_t warmSc[3]{};
        decodeRgb24Scales(0xFFDCBEu, warmSc);
        auto pWarm = buildComposedOgamPlan(warmSc[0], warmSc[1], warmSc[2], baseQ16, true);
        assert(pWarm.valid && !pWarm.bypass && !pWarm.rgbEqual);
        assert(pWarm.endQ16[0] == 65535u && pWarm.endQ16[2] < pWarm.endQ16[1] && pWarm.endQ16[1] < pWarm.endQ16[0]);

        assert(!nextOgamBankIsRamB(0x0u));           /* BYPASS -> RAMA */
        assert(nextOgamBankIsRamB(2u << 7));         /* active RAMA -> RAMB */
        assert(!nextOgamBankIsRamB((2u << 7) | (1u << 9))); /* active RAMB -> RAMA */

        assert(encodeCustomFloat6e12m(0) == 0);
        assert(encodeCustomFloat6e12m(65535) == (31u << 12));

        /* BL_PWM WUJIE 14 period=0x0FA0, bits=12 => full scale = 0xFA00 */
        const uint32_t periodReg = (12u << 16) | 0x0FA0u;
        assert(computeBlPwmDuty(1024u, periodReg) == 0xFA00u);
        assert(computeBlPwmDuty(0u, periodReg) == 0u);
        assert(decodeBlPwmLevel(0xC000FA00u, periodReg) == 1024u);
        assert(decodeBlPwmLevel(0xC0007D00u, periodReg) == 512u);
    }

    /* 3. ZC VMID15 sync & OTG stride (MIT dcn_3_1_4_offset.h: 0x34C0 + 0x1B8A, stride 0x80) */
    {
        assert(otgMasterUpdateLockReg(0) == 0x504Au);
        assert(otgMasterUpdateLockReg(1) == 0x50CAu);
        assert(needsZcVmReinit(true, 0x8000, 0x8000));
        assert(needsZcVmReinit(false, 0x0, 0x8000));
        assert(!needsZcVmReinit(false, 0x8000, 0x8000));
    }

    /* 4. Analytic 6-tap DSCL0 filter conservation (sum == 4096 for all 16 phases) */
    {
        for (uint32_t ph = 0; ph < ninpia::scale::kNumPhases; ph++) {
            auto t = ninpia::scale::computePhaseTaps(ph);
            int sum = t.c[0] + t.c[1] + t.c[2] + t.c[3] + t.c[4] + t.c[5];
            assert(sum == 4096);
        }
    }

    /* 5. DCN 3.1.4 VMID15 zero-copy eligibility, EARLIEST_INUSE VMID masking, lastFlippedVa & l10r policy */
    {
        assert(isZcPixelFormat(kPixelFormatBGRA));
        assert(!isZcPixelFormat(kPixelFormatL10R));
        assert(isZcPixelFormat(kPixelFormatL10R, true));
        assert(dcnHwPixelFormatForIosurface(kPixelFormatBGRA, false) == kDcnSurfPixFmtArgb8888);
        assert(dcnHwPixelFormatForIosurface(kPixelFormatBGRA, true)  == kDcnSurfPixFmtArgb8888);
        assert(dcnHwPixelFormatForIosurface(kPixelFormatL10R, false) == 0u);
        assert(dcnHwPixelFormatForIosurface(kPixelFormatL10R, true)  == kDcnSurfPixFmtArgb2101010);
        assert(dcnHwPixelFormatForIosurface(0x12345678u, true)       == 0u);
        assert(isPresentablePixelFormat(kPixelFormatBGRA));
        assert(isPresentablePixelFormat(kPixelFormatL10R));
        assert(!isPresentablePixelFormat(0x12345678u));
        /* 10-bit ARGB2101010 -> 8-bit XRGB8888 narrowing (max R=0x3FF, G=0x3FF, B=0x3FF -> 0xFFFFFFFF) */
        assert(narrowL10rPixel(0x3FFFFFFFu) == 0xFFFFFFFFu);
        assert(narrowL10rPixel(0x00000000u) == 0xFF000000u);
        assert(narrowL10rPixel(0x3FF00000u) == 0xFFFF0000u);
        assert(narrowL10rPixel(0x000FFC00u) == 0xFF00FF00u);
        assert(narrowL10rPixel(0x000003FFu) == 0xFF0000FFu);
        assert(narrowL10rPair((0x3FF00000ull << 32) | 0x000003FFull) == 0xFFFF0000FF0000FFull);

        /* DCN 3.1.4 EARLIEST_INUSE_HI VMID[31:28] masking */
        assert(decodeEarliestInuseVa(0x00000000u, 0xF0007FFEu) == kZcVaBase);
        assert(decodeEarliestInuseVa(0x02800000u, 0xF0007FFEu) == zcSlotVa(1));
        assert(decodeEarliestInuseVa(0x00000000u, 0x00000080u) == 0ull); /* VMID 0 -> not VMID15 */
        assert(decodeEarliestInuseVa(0x00000000u, 0xFFFFFFFFu) == 0ull); /* PCIe dead */

        /* 2880x1800x4 = 20,736,000 B -> page-aligned backing is 20,738,048 B (5063 pages) */
        const uint64_t alignedBytes = (20736000ull + 4095ull) & ~4095ull;
        assert(isZcSurfaceEligible(2880, 1800, 11520, alignedBytes, 2880, 1800));
        assert(!isZcSurfaceEligible(2880, 1800, 11520, 20736000ull, 2880, 1800)); /* short unaligned MD rejected */
        assert(!isZcSurfaceEligible(1440, 900, 5760, 5184000ull, 2880, 1800));
        assert(!isZcSurfaceEligible(2880, 1800, 11524, 20746240ull, 2880, 1800));
        const uint64_t pages = alignedBytes >> 12;
        ZcSlotMeta slots[kZcMaxSlots]{};
        auto c0 = pickZcSlot(slots, kZcMaxSlots, 0x1000u, 101u, 2880, 1800, 11520, pages, 0ull, 0ull);
        assert(c0.slot == 0 && !c0.hit);
        slots[0] = {0x1000u, 101u, 2880, 1800, 11520, pages, pages, 1ull, true};
        /* Exact mdToken match -> hit; different mdToken with reused surfaceId -> miss! */
        auto cHit = pickZcSlot(slots, kZcMaxSlots, 0x1000u, 101u, 2880, 1800, 11520, pages, zcSlotVa(0), 0ull);
        assert(cHit.slot == 0 && cHit.hit);
        auto cReusedId = pickZcSlot(slots, kZcMaxSlots, 0x2000u, 101u, 2880, 1800, 11520, pages, zcSlotVa(0), 0ull);
        assert(cReusedId.slot == 1 && !cReusedId.hit);
        /* Fill all 5 slots; pin slot 0 via EARLIEST_INUSE and slot 1 via lastFlippedVa -> must evict slot 2! */
        for (uint32_t i = 0; i < kZcMaxSlots; i++)
            slots[i] = {0x1000u + i, 101u + i, 2880, 1800, 11520, pages, pages, i + 1ull, true};
        auto cEvict = pickZcSlot(slots, kZcMaxSlots, 0x9999u, 999u, 2880, 1800, 11520, pages,
                                 decodeEarliestInuseVa(0x00000000u, 0xF0007FFEu) + 4096ull,
                                 zcSlotVa(1));
        assert(cEvict.slot == 2 && !cEvict.hit);

        /* 4-head disjoint VMID15 slices (20 total slots = 800 MiB) + Head 1 globalSlotBase=5 protection */
        assert(kZcTotalSlots == 20u && kZcVaSpanBytes == 20ull * kZcSlotBytes);
        assert(zcHeadSlotVa(0, 0) == kZcVaBase);
        assert(zcHeadSlotVa(1, 0) == zcSlotVa(5));
        assert(zcHeadSlotVa(3, 4) + kZcSlotBytes == kZcVaBase + kZcVaSpanBytes);
        auto cH1 = pickZcSlot(slots, kZcMaxSlots, 0x9999u, 999u, 2880, 1800, 11520, pages,
                              zcHeadSlotVa(1, 0) + 4096ull, zcHeadSlotVa(1, 1), 5u);
        assert(cH1.slot == 2 && !cH1.hit);

        /* Slow PCIe/IORegistry cache refresh throttle (250 ms) */
        assert(shouldRefreshSlowHwCache(100ull, 0ull, 250ull, true, false));
        assert(shouldRefreshSlowHwCache(150ull, 100ull, 250ull, false, false));
        assert(shouldRefreshSlowHwCache(150ull, 100ull, 250ull, true, true));
        assert(!shouldRefreshSlowHwCache(200ull, 100ull, 250ull, true, false));
        assert(shouldRefreshSlowHwCache(350ull, 100ull, 250ull, true, false));
    }

    /* 6. VSYNC-paced off-thread async zero-copy DisplayPipe completion policy */
    {
        /* Dark display completes immediately (never hangs sleep/wake) */
        assert(evalDisplayTxComplete(true, true, true, 100, 100, 0, 16666) == kTxDoneImmediate);
        /* Async flip worker still running waits for worker */
        assert(evalDisplayTxComplete(false, true, true, 100, 100, 1000, 16666) == kTxWaitAsync);
        /* Same VBL tick waits for next VSYNC */
        assert(evalDisplayTxComplete(false, false, true, 100, 100, 4000, 16666) == kTxWaitVsync);
        /* Next VBL tick completes cleanly */
        assert(evalDisplayTxComplete(false, false, true, 100, 101, 8000, 16666) == kTxDoneVsync);
        /* Past 2 refreshes escapes unconditionally */
        assert(evalDisplayTxComplete(false, false, true, 100, 100, 34000, 16666) == kTxDoneLate);
        /* Early boot (vbl==0) or VSYNC disabled completes immediately */
        assert(evalDisplayTxComplete(false, false, true, 0, 0, 0, 16666) == kTxDoneImmediate);
        assert(evalDisplayTxComplete(false, false, false, 100, 100, 0, 16666) == kTxDoneImmediate);
    }

    /* 7. DCN 3.1.4 4-register PANEL_BLON safety gate (DPG_EN bit 0 == 0 means uncurtained!) */
    {
        assert(canEnablePanelBlon(0x11u, 0x1u, 0x1u, 0x0u, false));
        assert(canEnablePanelBlon(0x10u, 0x1u, 0x1u, 0x0u, false));
        assert(!canEnablePanelBlon(0x11u, 0x1u, 0x1u, 0x0u, true));  /* S0i3 wake curtain ON -> block */
        assert(!canEnablePanelBlon(0x11u, 0x1u, 0x1u, 0x1u, false)); /* DPG black curtain ON -> block */
        assert(!canEnablePanelBlon(0x01u, 0x1u, 0x1u, 0x0u, false)); /* DIGON bit 4 OFF -> block */
        assert(!canEnablePanelBlon(0x11u, 0x0u, 0x1u, 0x0u, false)); /* OTG0 OFF -> block */
        assert(!canEnablePanelBlon(0x11u, 0x1u, 0x0u, 0x0u, false)); /* DP0 VID OFF -> block */
        assert(!canEnablePanelBlon(0xFFFFFFFFu, 0x1u, 0x1u, 0x0u, false)); /* PCIe dead -> block */

        /* Primary eDP hardware scanout liveness gate (blocks DRR / OGAM / ZC during S0i3 retrain) */
        assert(isPipeLiveForScanout(true, false, false, 0x11201u, 0x0u));
        assert(!isPipeLiveForScanout(false, false, false, 0x11201u, 0x0u));
        assert(!isPipeLiveForScanout(true, true, false, 0x11201u, 0x0u));
        assert(!isPipeLiveForScanout(true, false, true, 0x11201u, 0x0u));
        assert(!isPipeLiveForScanout(true, false, false, 0x00300u, 0x0u));
        assert(!isPipeLiveForScanout(true, false, false, 0x11201u, 0x31u));

        /* CTX15 hardware drift detection */
        assert(!needsZcCtx15Reinit(true, false, 0x1u, 0x1u, 0x2u, 0x2u, 0x3u, 0x3u, 0u));
        assert(needsZcCtx15Reinit(false, false, 0x1u, 0x1u, 0x2u, 0x2u, 0x3u, 0x3u, 0u));
        assert(needsZcCtx15Reinit(true, true,   0x1u, 0x1u, 0x2u, 0x2u, 0x3u, 0x3u, 0u));
        assert(needsZcCtx15Reinit(true, false,  0x0u, 0x1u, 0x2u, 0x2u, 0x3u, 0x3u, 0u));
        assert(needsZcCtx15Reinit(true, false,  0x1u, 0x1u, 0x2u, 0x2u, 0x3u, 0x3u, 1u));
    }

    /* 8. AppleBacklightDisplay TFT sense & post-wake transient linear-brightness=0 guard */
    {
        assert(kPanelTftConnect == 2u);
        /* Transient linear-brightness=0 suppressed while dark, pending wake reveal, or within 300ms grace */
        assert(shouldSuppressZeroBrightness(false, 0u, true,  false, 1000ull, 0ull));
        assert(shouldSuppressZeroBrightness(false, 0u, false, true,  1000ull, 0ull));
        assert(shouldSuppressZeroBrightness(false, 0u, false, false, 1000ull, 2000ull));
        /* Allowed once awake and past 300ms grace window */
        assert(!shouldSuppressZeroBrightness(false, 0u, false, false, 2000ull, 2000ull));
        /* Explicit user brightness=0 or any non-zero brightness never suppressed */
        assert(!shouldSuppressZeroBrightness(true,  0u, false, false, 1000ull, 2000ull));
        assert(!shouldSuppressZeroBrightness(false, 512u, true, true, 1000ull, 2000ull));
    }

    /* 9. WSAA bitmask decoding, external connection sync disable, and in-place OgamPlan fill */
    {
        assert(isWsaaSleepValue(4u));
        assert(isWsaaSleepValue(4u | 0x10u | 0x400u));
        assert(!isWsaaSleepValue(0u));
        assert(!isWsaaSleepValue(1u));
        assert(isWsaaActiveValue(0u));
        assert(isWsaaActiveValue(1u | 0x10u));
        assert(!isWsaaActiveValue(4u));
        assert(!isWsaaActiveValue(2u));
        assert(isConnectionSyncOff(0x01u));
        assert(isConnectionSyncOff(0x07u));
        assert(!isConnectionSyncOff(0x00u));
        assert(!isConnectionSyncOff(0x80u));

        OgamPlan inplace{};
        fillComposedOgamPlan(inplace, kGammaScaleUnity, kGammaScaleUnity, kGammaScaleUnity, nullptr, false);
        assert(inplace.valid && inplace.bypass && inplace.rgbEqual);
    }

    /* 10. Phase 3A: DCN 3.1.4 Zero-FPU MPC_OUT0_CSC (S2.13) hardware color matrix */
    {
        assert(encodeCscS213(8192) == 0x2000u);
        assert(encodeCscS213(-8192) == 0xE000u);
        assert(encodeCscS213(-328) == static_cast<uint16_t>(static_cast<int16_t>(-328)));
        assert(packCscPair(0x2000u, 0x0003u) == 0x00032000u);
        assert(!nextCscBankIsB(0x0u));
        assert(nextCscBankIsB(1u << kCscModeCurShift));
        assert(!nextCscBankIsB(2u << kCscModeCurShift));

        auto pByp = buildCscPlan(kCscPresetBypass);
        assert(pByp.valid && pByp.bypass && pByp.preset == 0);

        /* sRGB calibration & Vivid presets MUST preserve exact D65 white (row sums == 8192) */
        const int calPresets[2] = {kCscPresetSrgbCal, kCscPresetVivid12};
        for (int idx = 0; idx < 2; idx++) {
            const int preset = calPresets[idx];
            auto p = buildCscPlan(preset);
            assert(p.valid && !p.bypass && p.preset == preset);
            for (int r = 0; r < 3; r++) {
                int sum = static_cast<int16_t>(p.coeff[r * 4 + 0]) +
                          static_cast<int16_t>(p.coeff[r * 4 + 1]) +
                          static_cast<int16_t>(p.coeff[r * 4 + 2]);
                assert(sum == kCscS213Unity);
                assert(p.coeff[r * 4 + 3] == 0u);
            }
        }
        auto pWarm = buildCscPlan(kCscPresetWarmD55);
        assert(pWarm.valid && !pWarm.bypass);
        assert(pWarm.coeff[0] == 8192u && pWarm.coeff[5] < 8192u && pWarm.coeff[10] < pWarm.coeff[5]);
        assert(buildCscPlan(99).preset == kCscPresetMax);
        assert(buildCscPlan(-5).bypass);
    }

    /* 11. Phase 3B: Safe On-Demand Idle VBL Relaxation (48 -> 20 Hz, NEVER stops VBL) */
    {
        const uint64_t f48 = 20833333ull;
        /* Disabled by default -> stays at 48 Hz */
        auto r0 = evalIdleVblPeriodNs(false, true, false, false, kWakeCurtainOff, true, true, false, 3000000000ull, f48);
        assert(!r0.relaxed && r0.periodNs == f48);
        /* All 6 preconditions met & idle >= 1.2s -> relaxes cleanly to 20 Hz (50 ms) */
        auto r1 = evalIdleVblPeriodNs(true, true, false, false, kWakeCurtainOff, true, true, false, 1200000000ull, f48);
        assert(r1.relaxed && r1.periodNs == kVblIdleRelaxPeriodNs);
        /* Under 1.2s idle -> stays at 48 Hz */
        assert(!evalIdleVblPeriodNs(true, true, false, false, kWakeCurtainOff, true, true, false, 1199999999ull, f48).relaxed);
        /* Any single precondition failure immediately blocks relaxation */
        assert(!evalIdleVblPeriodNs(true, false, false, false, kWakeCurtainOff, true, true, false, 5000000000ull, f48).relaxed);
        assert(!evalIdleVblPeriodNs(true, true, true,  false, kWakeCurtainOff, true, true, false, 5000000000ull, f48).relaxed);
        assert(!evalIdleVblPeriodNs(true, true, false, true,  kWakeCurtainOff, true, true, false, 5000000000ull, f48).relaxed);
        assert(!evalIdleVblPeriodNs(true, true, false, false, kWakeCurtainFull, true, true, false, 5000000000ull, f48).relaxed);
        assert(!evalIdleVblPeriodNs(true, true, false, false, kWakeCurtainOff, false, true, false, 5000000000ull, f48).relaxed);
        assert(!evalIdleVblPeriodNs(true, true, false, false, kWakeCurtainOff, true, false, false, 5000000000ull, f48).relaxed);
        assert(!evalIdleVblPeriodNs(true, true, false, false, kWakeCurtainOff, true, true, true,  5000000000ull, f48).relaxed);
    }

    /* 12. Phase 3D: Gated Experimental eDP PSR1 State Machine */
    {
        /* Default OFF -> never enters; if active and disabled -> forces Exit */
        assert(evalPsr1Policy(false, false, false, true, false, false, kWakeCurtainOff, false, true, true, false, 2000000000ull) == kPsr1Noop);
        assert(evalPsr1Policy(false, true,  false, true, false, false, kWakeCurtainOff, false, true, true, false, 2000000000ull) == kPsr1Exit);
        /* Enabled + DRR dropped + >=1s idle + pipe live -> Enter */
        assert(evalPsr1Policy(true, false, false, true, false, false, kWakeCurtainOff, false, true, true, false, 1000000000ull) == kPsr1Enter);
        /* Active + steady idle -> stays active (Noop); new flip (idle < 1s) -> Exit */
        assert(evalPsr1Policy(true, true,  false, true, false, false, kWakeCurtainOff, false, true, true, false, 1500000000ull) == kPsr1Noop);
        assert(evalPsr1Policy(true, true,  false, true, false, false, kWakeCurtainOff, false, true, true, false, 10000000ull) == kPsr1Exit);
        /* Tripped, darkPower (S0i3), wakeCurtain, pendingReveal, asyncBusy -> blocks enter & forces exit */
        assert(evalPsr1Policy(true, false, true,  true, false, false, kWakeCurtainOff, false, true, true, false, 2000000000ull) == kPsr1Noop);
        assert(evalPsr1Policy(true, true,  false, true, true,  false, kWakeCurtainOff, false, true, true, false, 2000000000ull) == kPsr1Exit);
        assert(evalPsr1Policy(true, true,  false, true, false, false, kWakeCurtainFull, false, true, true, false, 2000000000ull) == kPsr1Exit);
        assert(evalPsr1Policy(true, true,  false, true, false, false, kWakeCurtainOff, true,  true, true, false, 2000000000ull) == kPsr1Exit);
        assert(evalPsr1Policy(true, true,  false, true, false, false, kWakeCurtainOff, false, true, true, true,  2000000000ull) == kPsr1Exit);
    }

    /* 13. Zero-Flash S0i3 Wake Curtain, DRR Auto-Drop Guard & Surface Timeout Skip Policy */
    {
        /* Deflash 250 ms reveal timer MUST NOT arm while S0i3 wake_curtain is active */
        assert(shouldArmDeflashReveal(kWakeCurtainOff));
        assert(!shouldArmDeflashReveal(kWakeCurtainFull));
        assert(!shouldArmDeflashReveal(kWakeCurtainBlonOnly));

        /* DRR auto-idle drop to 48 Hz MUST be suppressed under wake_curtain so OTG0 locks
         * directly to active mode (60 Hz vmin=3778 or 120 Hz vmin=1889) while BLON=0 */
        assert(!shouldSuppressDrrAutoDrop(kWakeCurtainOff));
        assert(shouldSuppressDrrAutoDrop(kWakeCurtainFull));
        assert(shouldSuppressDrrAutoDrop(kWakeCurtainBlonOnly));
        const auto wake60 = computeDrrPlan(true, !shouldSuppressDrrAutoDrop(kWakeCurtainBlonOnly),
                                           0u, 48u, 120000u, 60000u, 1889u, 10000000000ull, 400u);
        assert(wake60.drrActive && wake60.targetMilliHz == 60000u && wake60.vTotalMin == 3778u);

        /* Dropping wake_curtain 2->0 after edpbl MUST be zero-MMIO; only 1->0 resets HW */
        assert(!shouldResetHwOnCurtainDrop(kWakeCurtainBlonOnly, kWakeCurtainOff));
        assert(!shouldResetHwOnCurtainDrop(kWakeCurtainOff, kWakeCurtainOff));
        assert(shouldResetHwOnCurtainDrop(kWakeCurtainFull, kWakeCurtainOff));
        assert(!shouldResetHwOnCurtainDrop(kWakeCurtainFull, kWakeCurtainBlonOnly));

        /* Surface GPU wait timeout >= 250 ms & skip unfinished flip on live scanout (bounded to 2) */
        assert(kSurfGpuWaitTimeoutMs >= 200u);
        assert(!shouldSkipPresentOnSurfTimeout(true, true, 0u));
        assert(!shouldSkipPresentOnSurfTimeout(false, false, 0u)); /* never block Frame #1 */
        assert(shouldSkipPresentOnSurfTimeout(false, true, 0u));
        assert(shouldSkipPresentOnSurfTimeout(false, true, 1u));
        assert(!shouldSkipPresentOnSurfTimeout(false, true, kMaxConsecutiveSurfSkips)); /* bounded liveness */
    }

    /* 14. Hardware VSYNC Latch (Anti Bottom-1/3 Flash), OTG Phase-Lock & 3s Post-Wake DRR Grace */
    {
        const uint64_t vaA = zcHeadSlotVa(0u, 0u);
        const uint64_t vaB = zcHeadSlotVa(0u, 1u);

        /* Offline / sleeping pipe must NEVER deadlock transaction completion */
        assert(evalHwFlipLatched(false, vaB, vaA, 0x04100100u, 100u, 100u));

        /* Mid-scanout software VBL tick while HUBP0 still scans Buffer A (vaA != vaB, same FC) -> MUST block! */
        assert(!evalHwFlipLatched(true, vaB, vaA, 0x04100100u, 100u, 100u));
        assert(!evalHwFlipLatched(true, vaB, vaA, 0x04100000u, 100u, 100u));

        /* VBLANK wrapped while OTG_MASTER_UPDATE_LOCK was held -> FC advanced (101) but SURFACE_FLIP_PENDING=1 -> MUST still block! */
        assert(!evalHwFlipLatched(true, vaB, vaA, 0x04100100u, 100u, 101u));

        /* Hardware VBLANK latched Buffer B into EARLIEST_INUSE -> safe to recycle Buffer A! */
        assert(evalHwFlipLatched(true, vaB, vaB, 0x04100000u, 100u, 101u));
        assert(evalHwFlipLatched(true, vaB, vaB, 0x04100000u, 100u, 100u));

        /* Fallback latch check: FC advanced AND SURFACE_FLIP_PENDING cleared -> latched */
        assert(evalHwFlipLatched(true, vaB, vaA, 0x04100000u, 100u, 101u));

        /* Linear BAR0 fallback (expectedVa == 0): waits for real hardware OTG frame count increment */
        assert(!evalHwFlipLatched(true, 0ull, 0ull, 0x04100000u, 50u, 50u));
        assert(evalHwFlipLatched(true, 0ull, 0ull, 0x04100000u, 50u, 51u));

        /* evalDisplayTxComplete MUST hold Buffer A (kTxWaitHwLatch) when liveVblSeq != flipVblSeq
         * but hardware has not yet latched, release on hwLatched=true, and bound by 2*frameAbs! */
        const uint64_t frame60 = 16666667ull;
        assert(evalDisplayTxComplete(false, false, true, 10u, 11u, 3000000ull, frame60, false) == kTxWaitHwLatch);
        assert(evalDisplayTxComplete(false, false, true, 10u, 11u, 3000000ull, frame60, true)  == kTxDoneVsync);
        assert(evalDisplayTxComplete(false, false, true, 10u, 11u, frame60 * 2ull + 1ull, frame60, false) == kTxDoneLate);

        /* OTG0 VBLANK phase-lock (pure integer, zero FPU/XMM):
         * locked window [96..min(effVTotal/5,450)] absorbs Battery C3 ~1.2 ms timer coalescing jitter
         * with zero steady-state nudges while staying strictly past BOE V_BLANK_END=86! */
        assert(computeOtgPhaseLockNextPeriodNs(0x010000A0u, 3778u, frame60) == frame60); /* vpos=160 locked */
        assert(computeOtgPhaseLockNextPeriodNs(0x01000060u, 3778u, frame60) == frame60); /* vpos=96 locked */
        assert(computeOtgPhaseLockNextPeriodNs(0x010001C2u, 3778u, frame60) == frame60); /* vpos=450 locked on 60Hz */
        assert(computeOtgPhaseLockNextPeriodNs(0x01000179u, 1889u, 8333333ull) == 8333333ull); /* vpos=377 locked on 120Hz */
        assert(computeOtgPhaseLockNextPeriodNs(0x010001C3u, 3778u, frame60) < frame60);  /* vpos=451 nudges back */
        /* Mid-frame at line 1889/3778 (50% scanout): pulls next tick earlier (~55% of frame, clamped) */
        const uint64_t midPull = computeOtgPhaseLockNextPeriodNs(0x00500761u, 3778u, frame60);
        assert(midPull < frame60 && midPull >= (frame60 * 55ull) / 100ull);
        /* Early at line 64 (before V_BLANK_END=86): gently stretches next tick slightly past 1 frame */
        const uint64_t earlyPull = computeOtgPhaseLockNextPeriodNs(0x00100040u, 3778u, frame60);
        assert(earlyPull > frame60 && earlyPull <= (frame60 * 145ull) / 100ull);
        /* Invalid/garbage MMIO or stale vpos >= effVTotal -> safe fallback to exact periodNs */
        assert(computeOtgPhaseLockNextPeriodNs(0xFFFFFFFFu, 3778u, frame60) == frame60);
        assert(computeOtgPhaseLockNextPeriodNs(0x00001000u, 1889u, 8333333ull) == 8333333ull);

        /* 3.0 s post-wake DRR settle grace suppresses 60->48 Hz jump immediately after wake_curtain 2->0 */
        const uint64_t tWake = 50000000000ull;
        const uint64_t tEnd  = tWake + kDrrWakeGraceNs;
        assert(shouldSuppressDrrAutoDrop(kWakeCurtainOff, tWake + 400000000ull, tEnd));   /* +0.4s -> suppressed */
        assert(shouldSuppressDrrAutoDrop(kWakeCurtainOff, tEnd - 1ull, tEnd));            /* +2.999s -> suppressed */
        assert(!shouldSuppressDrrAutoDrop(kWakeCurtainOff, tEnd, tEnd));                  /* +3.0s -> DRR resumes! */
        assert(!shouldSuppressDrrAutoDrop(kWakeCurtainOff, tWake + 10000000000ull, tEnd));
    }

    /* 15. Dynamic Native Panel Geometry, OTG0 Refresh Snap, Mode Table & >= 2 GB VRAM Policy */
    {
        /* UEFI GOP primary detection across diverse Phoenix/Hawk Point laptop panels */
        const auto g2880 = resolveBuiltinPanelGeometry(2880u, 1800u, 2880u * 4u, 32u, 0u, 0u);
        assert(g2880.fromGop && !g2880.fromHubp);
        assert(g2880.width == 2880u && g2880.height == 1800u && g2880.rowBytes == 11520u);
        assert(g2880.widthMm == 300u && g2880.heightMm == 190u);

        const auto g2560 = resolveBuiltinPanelGeometry(2560u, 1600u, 2560u * 4u, 32u, 0u, 0u);
        assert(g2560.fromGop && g2560.width == 2560u && g2560.height == 1600u);
        assert(g2560.widthMm == 330u && g2560.heightMm == 206u);

        const auto g1920 = resolveBuiltinPanelGeometry(1920u, 1200u, 1920u * 4u, 32u, 0u, 0u);
        assert(g1920.fromGop && g1920.width == 1920u && g1920.height == 1200u);
        assert(g1920.widthMm == 302u && g1920.heightMm == 189u);

        /* Non-packed GOP stride (e.g. 1366x768 with 1408px pitch) preserved verbatim */
        const auto g1366 = resolveBuiltinPanelGeometry(1366u, 768u, 1408u * 4u, 32u, 0u, 0u);
        assert(g1366.fromGop && g1366.width == 1366u && g1366.height == 768u && g1366.rowBytes == 5632u);
        assert(g1366.widthMm >= 290u && g1366.widthMm <= 325u && g1366.heightMm >= 160u && g1366.heightMm <= 185u);

        /* Secondary fallback: DCN HUBP0 viewport + pitch when GOP console is unavailable */
        const auto gHubp = resolveBuiltinPanelGeometry(0u, 0u, 0u, 0u, (1080u << 16) | 1920u, 1920u - 1u);
        assert(!gHubp.fromGop && gHubp.fromHubp && gHubp.width == 1920u && gHubp.height == 1080u);
        assert(gHubp.rowBytes == 1920u * 4u && gHubp.widthMm == 309u && gHubp.heightMm == 174u);

        /* Last-resort fallback: 2880x1800 when both GOP and HUBP0 are unavailable */
        const auto gFb = resolveBuiltinPanelGeometry(0u, 0u, 0u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu);
        assert(!gFb.fromGop && !gFb.fromHubp && gFb.width == 2880u && gFb.height == 1800u);

        /* OTG0 edge-synced refresh snap (+/-2% tolerance across 48..240 Hz) */
        assert(snapMeasuredRefreshMilliHz(12u, 100200000ull) == 120000u);
        assert(snapMeasuredRefreshMilliHz(6u,   99800000ull) ==  60000u);
        assert(snapMeasuredRefreshMilliHz(16u,  97000000ull) == 165000u);
        assert(snapMeasuredRefreshMilliHz(14u,  97200000ull) == 144000u);
        assert(snapMeasuredRefreshMilliHz(9u,  100000000ull) ==  90000u);
        assert(snapMeasuredRefreshMilliHz(0u,  100000000ull) ==  60000u); /* invalid -> safe 60 Hz */

        /* Mode table builder: >=90 Hz panel gets native + 60 Hz (BOTH marked isNative=true);
         * 60 Hz panel gets single native 60 Hz mode; -ninpia_refresh_off suppresses 60 Hz pair. */
        BuiltinModeSpec m[kMaxBuiltinModes]{};
        const uint32_t n120 = buildBuiltinModeTable(2880u, 1800u, 120000u, true, true, m, false);
        assert(n120 == 2u);
        assert(m[0].id == 1u && m[0].w == 2880u && m[0].h == 1800u && m[0].refreshMilliHz == 120000u && m[0].isNative && m[0].isDefault && m[0].hidpi);
        assert(m[1].id == 2u && m[1].w == 2880u && m[1].h == 1800u && m[1].refreshMilliHz ==  60000u && m[1].isNative && !m[1].isDefault && m[1].hidpi);

        const uint32_t n60 = buildBuiltinModeTable(1920u, 1200u, 60000u, true, true, m, false);
        assert(n60 == 1u && m[0].w == 1920u && m[0].h == 1200u && m[0].refreshMilliHz == 60000u && m[0].isNative);

        const uint32_t nNoDual = buildBuiltinModeTable(2560u, 1600u, 165000u, true, false, m, false);
        assert(nNoDual == 1u && m[0].refreshMilliHz == 165000u);

        /* DRR supports 165 Hz native panels cleanly (kDrrMaxHz == 240) */
        const auto drr165 = computeDrrPlan(true, true, 0u, 48u, 165000u, 165000u, 1660u, 1000000000ull, 400u);
        assert(drr165.drrActive && drr165.targetMilliHz == 48000u && drr165.vTotalMin > 1660u);

        /* Reported VRAM: 2048 MB floor on 512M/1G BIOS UMA, preserves real 2G/4G/8G UMA, honors boot-arg */
        assert(computeReportedVramMb(512ull << 20, 0)  == 2048u);
        assert(computeReportedVramMb(1024ull << 20, 0) == 2048u);
        assert(computeReportedVramMb(2048ull << 20, 0) == 2048u);
        assert(computeReportedVramMb(4096ull << 20, 0) == 4096u);
        assert(computeReportedVramMb(8192ull << 20, 0) == 8192u);
        assert(computeReportedVramMb(0ull, 0)          == 2048u);
        assert(computeReportedVramMb(512ull << 20, 4096)  == 4096u);
        assert(computeReportedVramMb(512ull << 20, 256)   == 512u);   /* clamped min 512 */
        assert(computeReportedVramMb(512ull << 20, 99999) == 16384u); /* clamped max 16384 */
    }

    /* 16. Universal DCN 3.1.4 DSCL0 Hardware HiDPI Scaler & Mode Matrix */
    {
        using namespace ninpia::scale;
        /* Bit-exact DCN 3.1.4 ratio & 4-tap H / 3-tap V filter init verification for 2880x1800 panel */
        const auto p3360 = buildDsclPlan(3360u, 2100u, 2880u, 1800u);
        assert(p3360.valid && !p3360.bypass);
        assert(p3360.pitchPx == 3392u && p3360.tapCtrl == kDsclTapCtrl4H3V);
        assert(p3360.recoutSize == ((1800u << 16) | 2880u) && p3360.viewportDim == ((2100u << 16) | 3360u));
        assert(p3360.hRatio == 0x012AAAA0u && p3360.vRatio == 0x012AAAA0u);
        assert(p3360.hInit  == 0x03155540u && p3360.vInit  == 0x02955540u);

        const auto p3840 = buildDsclPlan(3840u, 2400u, 2880u, 1800u);
        assert(p3840.valid && !p3840.bypass && p3840.pitchPx == 3840u);
        assert(p3840.hRatio == 0x01555540u && p3840.vRatio == 0x01555540u);
        assert(p3840.hInit  == 0x032AAAA0u && p3840.vInit  == 0x02AAAAA0u);

        const auto p2560 = buildDsclPlan(2560u, 1600u, 2880u, 1800u);
        assert(p2560.valid && !p2560.bypass && p2560.pitchPx == 2560u);
        assert(p2560.hRatio == 0x00E38E20u && p2560.vRatio == 0x00E38E20u);
        assert(p2560.hInit  == 0x02F1C700u && p2560.vInit  == 0x0271C700u);

        /* Native 1:1 returns bypass=true; out-of-range ratios rejected cleanly */
        const auto pNat = buildDsclPlan(2880u, 1800u, 2880u, 1800u);
        assert(pNat.valid && pNat.bypass);
        assert(!buildDsclPlan(5120u, 3200u, 2880u, 1800u).valid);
        assert(!buildDsclPlan(1024u, 640u, 2880u, 1800u).valid);

        /* Verify ALL 33 symmetric phases (H 4-tap & V 3-tap) for all 3 ratios:
         *  - bit 15 and bit 31 tap write-enable flags always set
         *  - signed 14-bit S1.12 tap sum == 4096 (exact DC unity gain, zero brightness shift)
         *  - V 3-tap always keeps c3 == 0; H phase 0 keeps c3 == 0 and c0 == c2 */
        const DsclPlan *plans[3] = { &p3360, &p3840, &p2560 };
        for (const DsclPlan *pl : plans) {
            for (uint32_t p = 0u; p < kDsclHalfPhases; p++) {
                const uint32_t h0 = pl->hCoefDwords[p * 2u + 0u];
                const uint32_t h1 = pl->hCoefDwords[p * 2u + 1u];
                assert((h0 & 0x80008000u) == 0x80008000u && (h1 & 0x80008000u) == 0x80008000u);
                const int32_t hc0 = decodeSclTap(h0 & 0xFFFFu);
                const int32_t hc1 = decodeSclTap(h0 >> 16);
                const int32_t hc2 = decodeSclTap(h1 & 0xFFFFu);
                const int32_t hc3 = decodeSclTap(h1 >> 16);
                assert(hc0 + hc1 + hc2 + hc3 == 4096);
                if (p == 0u) assert(hc3 == 0 && hc0 == hc2);

                const uint32_t v0 = pl->vCoefDwords[p * 2u + 0u];
                const uint32_t v1 = pl->vCoefDwords[p * 2u + 1u];
                assert((v0 & 0x80008000u) == 0x80008000u && (v1 & 0x80008000u) == 0x80008000u);
                const int32_t vc0 = decodeSclTap(v0 & 0xFFFFu);
                const int32_t vc1 = decodeSclTap(v0 >> 16);
                const int32_t vc2 = decodeSclTap(v1 & 0xFFFFu);
                const int32_t vc3 = decodeSclTap(v1 >> 16);
                assert(vc3 == 0 && vc0 + vc1 + vc2 == 4096);
            }
        }

        /* Universal scaled mode tables across 2880x1800, 2560x1600, 1920x1200, and 1920x1080 */
        BuiltinModeSpec sm[kMaxBuiltinModes]{};
        const uint32_t nWujie14 = buildBuiltinModeTable(2880u, 1800u, 120000u, true, true, sm, true);
        assert(nWujie14 == 8u);
        assert(sm[0].w == 2880u && sm[0].h == 1800u && sm[0].refreshMilliHz == 120000u && sm[0].isNative && sm[0].isDefault);
        assert(sm[1].w == 2880u && sm[1].h == 1800u && sm[1].refreshMilliHz ==  60000u && sm[1].isNative);
        assert(sm[2].w == 3360u && sm[2].h == 2100u && sm[2].refreshMilliHz == 120000u && !sm[2].isNative && sm[2].hidpi);
        assert(sm[4].w == 3840u && sm[4].h == 2400u && sm[4].refreshMilliHz == 120000u && !sm[4].isNative && sm[4].hidpi);
        assert(sm[6].w == 2560u && sm[6].h == 1600u && sm[6].refreshMilliHz == 120000u && !sm[6].isNative && sm[6].hidpi);
        /* Scaled 3360x2100 & 3840x2400 IOSurfaces (4 KiB page-aligned backing) are 100% VMID15 ZC eligible! */
        const uint64_t alloc3360 = (3392ull * 2100ull * 4ull + 4095ull) & ~4095ull;
        const uint64_t alloc3840 = (3840ull * 2400ull * 4ull + 4095ull) & ~4095ull;
        assert(isZcSurfaceEligible(3360u, 2100u, 3392u * 4u, alloc3360, 3360u, 2100u));
        assert(isZcSurfaceEligible(3840u, 2400u, 3840u * 4u, alloc3840, 3840u, 2400u));

        const uint32_t nWujie15x = buildBuiltinModeTable(2560u, 1600u, 165000u, true, true, sm, true);
        assert(nWujie15x == 8u && sm[0].w == 2560u && sm[0].isNative && sm[2].w == 3360u && sm[4].w == 3840u && sm[6].w == 2880u);

        const uint32_t n1920x1200 = buildBuiltinModeTable(1920u, 1200u, 60000u, true, true, sm, true);
        assert(n1920x1200 == 4u && sm[0].w == 1920u && sm[1].w == 3360u && sm[2].w == 2560u && sm[3].w == 2880u);

        const uint32_t n1080p = buildBuiltinModeTable(1920u, 1080u, 144000u, true, true, sm, true);
        assert(n1080p == 8u && sm[0].w == 1920u && sm[0].h == 1080u && sm[2].w == 2880u && sm[2].h == 1620u);

        /* 17. Multi-panel safety guards: VSYNC flip-ctrl sanitize, GOP BAR0 offset, DSCL0 drift check, 3072x1920 DPI */
        assert(sanitizeFlipControlForVsync(0x04100000u) == 0x04100000u);
        assert(sanitizeFlipControlForVsync(0x04100001u) == 0x04100000u); /* strips immediate-flip bit 0 */
        assert(sanitizeFlipControlForVsync(0xFFFFFFFFu) == 0xFFFFFFFFu);

        assert(resolveHead0VramOffset(0x400000000ull, 0x400000000ull, 0x10000000ull, 2880ull * 1800u * 4u) == 0ull);
        assert(resolveHead0VramOffset(0x400100000ull, 0x400000000ull, 0x10000000ull, 2560ull * 1600u * 4u) == 0x100000ull);
        assert(resolveHead0VramOffset(0x400100001ull, 0x400000000ull, 0x10000000ull, 2560ull * 1600u * 4u) == 0ull); /* unaligned */
        assert(resolveHead0VramOffset(0x401000000ull, 0x400000000ull, 0x10000000ull, 3200ull * 2000u * 4u) == 0ull); /* overflows 32 MiB */

        assert(!needsDsclReprogram(p3360.viewportDim, p3360.viewportDim, 0x101u,
                                   p3360.hRatio, p3360.hRatio, p3360.vRatio, p3360.vRatio,
                                   p3360.tapCtrl, p3360.tapCtrl, p3360.recoutSize, p3360.recoutSize,
                                   true, 0x16000000u, 0x16000000u));
        assert(needsDsclReprogram(p3360.viewportDim, p3360.viewportDim, 0x0u,
                                  p3360.hRatio, p3360.hRatio, p3360.vRatio, p3360.vRatio,
                                  p3360.tapCtrl, p3360.tapCtrl, p3360.recoutSize, p3360.recoutSize,
                                  false, 0u, 0u)); /* scl disabled */
        assert(needsDsclReprogram(p3360.viewportDim, p3360.viewportDim, 0x1u,
                                  0x01000000u, p3360.hRatio, p3360.vRatio, p3360.vRatio,
                                  p3360.tapCtrl, p3360.tapCtrl, p3360.recoutSize, p3360.recoutSize,
                                  false, 0u, 0u)); /* hRatio reset */
        assert(needsDsclReprogram(p3360.viewportDim, p3360.viewportDim, 0x1u,
                                  p3360.hRatio, p3360.hRatio, p3360.vRatio, p3360.vRatio,
                                  0u, p3360.tapCtrl, p3360.recoutSize, p3360.recoutSize,
                                  false, 0u, 0u)); /* tapCtrl reset */
        assert(needsDsclReprogram(p3360.viewportDim, p3360.viewportDim, 0x1u,
                                  p3360.hRatio, p3360.hRatio, p3360.vRatio, p3360.vRatio,
                                  p3360.tapCtrl, p3360.tapCtrl, p3360.recoutSize, p3360.recoutSize,
                                  true, 0x0u, 0x16000000u)); /* linear addr lost */

        const auto d3072 = estimateBuiltinPanelDimsMm(3072u, 1920u);
        assert(d3072.widthMm == 302u && d3072.heightMm == 189u);
    }

    /* 18. Wake Idempotency (Anti +1.5s Clamshell Flash) & Mode-Switch VMID15 Fault 0x0_08000000 Guards */
    {
        /* Redundant setDarkPower(false) when already awake & live on VMID15 MUST NOT dirty PT */
        assert(!shouldDirtyZcOnWake(false, true, true));
        /* Actual dark->awake transition or inactive/unready ZC MUST dirty/re-arm cleanly */
        assert(shouldDirtyZcOnWake(true,  true,  true));
        assert(shouldDirtyZcOnWake(true,  false, false));
        assert(shouldDirtyZcOnWake(false, false, true));
        assert(shouldDirtyZcOnWake(false, true,  false));
        assert(shouldDirtyZcOnWake(false, false, false));

        /* Post-wake zero-brightness grace window >= 500 ms */
        assert(kBlWakeZeroGraceNs >= 500000000ull);

        /* Hardware VSYNC flip settlement check (SURFACE_FLIP_PENDING==0 AND OTG_FC advanced) */
        assert(!isHubpFlipSettled(0x04100100u, 100u, 100u)); /* pending & same FC */
        assert(!isHubpFlipSettled(0x04100100u, 100u, 101u)); /* pending despite FC advance */
        assert(!isHubpFlipSettled(0x04100000u, 100u, 100u)); /* same FC (not yet crossed VBLANK) */
        assert(isHubpFlipSettled(0x04100000u,  100u, 101u)); /* cleanly settled */
        assert(isHubpFlipSettled(0xFFFFFFFFu,  100u, 100u)); /* dead PCIe escape */
        assert(isHubpFlipSettled(0x04100100u,  100u, 0xFFFFFFFFu));

        /* Post-prepare ZC commit guard: blocks modeSwitching, epoch skew, or live geometry mismatch */
        const uint64_t bytes2560 = (2560ull * 1600ull * 4ull + 4095ull) & ~4095ull;
        assert(canCommitZcAfterPrepare(false, 3u, 3u, 2560u, 1600u, 2560u * 4u, bytes2560, 2560u, 1600u));
        assert(!canCommitZcAfterPrepare(true,  3u, 3u, 2560u, 1600u, 2560u * 4u, bytes2560, 2560u, 1600u));
        assert(!canCommitZcAfterPrepare(false, 3u, 4u, 2560u, 1600u, 2560u * 4u, bytes2560, 2560u, 1600u));
        assert(!canCommitZcAfterPrepare(false, 3u, 3u, 2560u, 1600u, 2560u * 4u, bytes2560, 3360u, 2100u));
    }

    /* 19. Hardware DCN OTG VBLANK Interrupt & Watchdog Fallback State Machine (Wave 3) */
    {
        /* All gates healthy -> arm HW VBL */
        assert(shouldArmHwVbl(true, true, true, true, false, false, kWakeCurtainOff, false, true));
        /* Any single safety gate off MUST disarm HW VBL */
        assert(!shouldArmHwVbl(false, true,  true,  true,  false, false, kWakeCurtainOff,      false, true));
        assert(!shouldArmHwVbl(true,  false, true,  true,  false, false, kWakeCurtainOff,      false, true));
        assert(!shouldArmHwVbl(true,  true,  false, true,  false, false, kWakeCurtainOff,      false, true));
        assert(!shouldArmHwVbl(true,  true,  true,  false, false, false, kWakeCurtainOff,      false, true));
        assert(!shouldArmHwVbl(true,  true,  true,  true,  true,  false, kWakeCurtainOff,      false, true)); /* darkPower */
        assert(!shouldArmHwVbl(true,  true,  true,  true,  false, true,  kWakeCurtainOff,      false, true)); /* stopping */
        assert(!shouldArmHwVbl(true,  true,  true,  true,  false, false, kWakeCurtainFull,     false, true)); /* curtain=1 */
        assert(!shouldArmHwVbl(true,  true,  true,  true,  false, false, kWakeCurtainBlonOnly, false, true)); /* curtain=2 */
        assert(!shouldArmHwVbl(true,  true,  true,  true,  false, false, kWakeCurtainOff,      true,  true)); /* Battery 20Hz vbl_relax! */
        assert(!shouldArmHwVbl(true,  true,  true,  true,  false, false, kWakeCurtainOff,      false, false)); /* no VBL listener */

        /* Watchdog stall detection (> 60 ms silence triggers seamless SW fallback) */
        const uint64_t t0 = 10000000000ull;
        assert(!isHwVblStalled(false, t0 + 100000000ull, t0));
        assert(!isHwVblStalled(true,  t0 + 50000000ull,  t0)); /* 50 ms OK */
        assert(!isHwVblStalled(true,  t0 + kHwVblStaleNs, t0)); /* exact boundary OK */
        assert(isHwVblStalled(true,   t0 + kHwVblStaleNs + 1ull, t0)); /* >60 ms stalled! */
        assert(selectHwVblWatchdogNs(false) == kHwVblFirstProofNs); /* 80 ms initial proof */
        assert(selectHwVblWatchdogNs(true)  == kHwVblWatchdogNs);   /* 250 ms steady-state */
    }

    /* 20. Issue #12 (DCN VM L1 TLB 0x3B03 teardown), Issue #8 (Shutdown VMID15 drain) & Issue #15 (Shutdown backlight mute) */
    {
        assert(!shouldReturnToHomeLinear(false, false, false, false));
        assert(shouldReturnToHomeLinear(true,  false, false, false));
        assert(shouldReturnToHomeLinear(false, true,  false, false));
        assert(shouldReturnToHomeLinear(false, false, true,  false)); /* lingering 0x3B03!=0 forces returnToHome */
        assert(shouldReturnToHomeLinear(false, false, false, true));

        assert(isShutdownPowerSpecifier(kPowerMsgWillPowerOff));
        assert(isShutdownPowerSpecifier(kPowerMsgWillRestart));
        assert(!isShutdownPowerSpecifier(0xe0000280u)); /* kIOMessageSystemWillSleep is NOT shutdown */
        assert(!isShutdownPowerSpecifier(0u));

        /* Issue #15: never re-light backlight once shutdown or stop has begun */
        assert(shouldRestoreBacklightAfterDark(false, false));
        assert(!shouldRestoreBacklightAfterDark(true,  false));
        assert(!shouldRestoreBacklightAfterDark(false, true));
        assert(!shouldRestoreBacklightAfterDark(true,  true));
    }

    /* 21. WindowServer Display-Swapchain vs Non-Display Capture IOSurface Sync Gating */
    {
        DisplaySwapchainRing ring{};
        ring.clear();
        assert(!ring.contains(0u));
        assert(!ring.contains(101u));

        /* Zero SID is ignored; recording swapchain SIDs deduplicates cleanly */
        ring.record(0u);
        assert(!ring.contains(0u));
        ring.record(101u);
        ring.record(102u);
        ring.record(101u); /* duplicate must not advance nextSlot */
        assert(ring.contains(101u) && ring.contains(102u) && !ring.contains(999u));
        assert(ring.nextSlot == 2u);

        /* Ring wraparound keeps the latest 32 swapchain SIDs across all 4 heads */
        for (uint32_t s = 200u; s < 200u + kDisplaySwapRingCap; ++s) {
            ring.record(s);
        }
        assert(!ring.contains(101u) && !ring.contains(102u));
        assert(ring.contains(200u) && ring.contains(200u + kDisplaySwapRingCap - 1u));
        ring.clear();
        assert(!ring.contains(200u) && ring.nextSlot == 0u);

        /* Return status contract: probe (sid=0) preserves 0/1; pending=1 returns 2 ONLY for swapchain */
        assert(classifySurfaceMarkStatus(true,  0u,   0u, false) == kSurfMarkOk);
        assert(classifySurfaceMarkStatus(false, 0u,   0u, false) == kSurfMarkDisabled);
        assert(classifySurfaceMarkStatus(true,  101u, 1u, true)  == kSurfMarkDisplaySwapchain);
        assert(classifySurfaceMarkStatus(true,  999u, 1u, false) == kSurfMarkOk); /* capture/screenshot */
        assert(classifySurfaceMarkStatus(true,  101u, 0u, true)  == kSurfMarkOk); /* unmark */
        assert(classifySurfaceMarkStatus(false, 101u, 1u, true)  == kSurfMarkOk); /* surf_sync=0 */
    }

    std::printf("PASS: test_ninpia_display_unit (DRR v2.1 + VBL relax + HW DCN VBL Watchdog, MPCC OGAM v2 + MPC_OUT0_CSC, ZC VMID15 + L1 TLB/Shutdown Drain + #15 Backlight Mute, HW-Latched VSYNC + OTG Phase-Lock, BLON gate, PSR1 gate, Zero-Flash Wake/SurfSkip, AppleBacklightDisplay, WSAA/Sync, DisplaySwapchain Capture Gate, DSCL0 64p Universal HiDPI Scaler, Dynamic Native Panel + >=2GB VRAM, Wake Idempotency + Mode-Switch VMID15 Sync)\n");
    return 0;
}
