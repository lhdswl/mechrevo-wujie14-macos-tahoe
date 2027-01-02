/*
 * NinpiaDisplayPolicies.hpp — Clean-room pure-C++ DCN 3.1.4 hardware policies:
 *   1. eDP Hardware ProMotion DRR v2.1 (48..120 Hz VRR + DRR-idle VBL auto-bypass)
 *   2. MPCC OGAM v2 Zero-FPU Hardware Gamma LUT (RAMA <-> RAMB <-> BYPASS)
 *   3. DCN 3.1.4 Zero-Copy VMID15 Power/Drift Sync Policy
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_DISPLAY_POLICIES_HPP
#define NINPIA_DISPLAY_POLICIES_HPP

#include <stdint.h>

namespace ninpia::display {

/* ---- 1. DCN 3.1.4 eDP Hardware ProMotion DRR v2.1 ---- */
static constexpr uint32_t kDrrMinHz        = 48u;
static constexpr uint32_t kDrrMaxHz        = 240u;
static constexpr uint32_t kDrrIdleMinMs    = 200u;
static constexpr uint32_t kDrrIdleMaxMs    = 10000u;
static constexpr uint32_t kDrrCtrlEnable   = 0x00020003u; /* VTOTAL_MIN/MAX_EN + EVENT_SEL */
static constexpr uint32_t kDrrCtrlBypass   = 0x00000000u;

struct DrrPlan {
    bool     drrActive;
    uint32_t targetMilliHz;
    uint32_t vTotalMin;
    uint32_t vTotalMax;
    uint32_t ctrlVal;
    uint64_t effFrameNs;
};

static inline uint32_t clampDrrIdleMs(int reqMs) {
    if (reqMs < static_cast<int>(kDrrIdleMinMs)) return kDrrIdleMinMs;
    if (reqMs > static_cast<int>(kDrrIdleMaxMs)) return kDrrIdleMaxMs;
    return static_cast<uint32_t>(reqMs);
}

static inline DrrPlan computeDrrPlan(bool drrEnabled,
                                     bool autoIdle,
                                     uint32_t overrideHz,
                                     uint32_t idleHz,
                                     uint32_t nativeMilliHz,
                                     uint32_t modeMilliHz,
                                     uint32_t baseVTotal,
                                     uint64_t idleElapsedNs,
                                     uint32_t idleThresholdMs) {
    DrrPlan p{};
    if (nativeMilliHz < 48000u) nativeMilliHz = 120000u;
    if (modeMilliHz < 48000u || modeMilliHz > nativeMilliHz) modeMilliHz = nativeMilliHz;
    if (baseVTotal < 100u) baseVTotal = 1889u;

    uint32_t effMilliHz = modeMilliHz;
    if (drrEnabled) {
        if (overrideHz >= kDrrMinHz && overrideHz <= kDrrMaxHz) {
            uint32_t req = overrideHz * 1000u;
            effMilliHz = (req > nativeMilliHz) ? nativeMilliHz : req;
        } else if (autoIdle) {
            const uint32_t clampIdle = (idleHz < kDrrMinHz) ? kDrrMinHz : (idleHz > kDrrMaxHz ? kDrrMaxHz : idleHz);
            const uint64_t threshNs = static_cast<uint64_t>(idleThresholdMs) * 1000000ull;
            if (idleElapsedNs >= threshNs) {
                const uint32_t dropMilli = clampIdle * 1000u;
                if (dropMilli < effMilliHz)
                    effMilliHz = dropMilli;
            }
        }
    }

    p.targetMilliHz = effMilliHz;
    p.effFrameNs = (1000000000000ull + (effMilliHz / 2u)) / effMilliHz;
    if (!drrEnabled || effMilliHz >= nativeMilliHz) {
        p.drrActive = false;
        p.vTotalMin = baseVTotal;
        p.vTotalMax = baseVTotal;
        p.ctrlVal   = kDrrCtrlBypass;
    } else {
        uint64_t vt = (static_cast<uint64_t>(baseVTotal) * nativeMilliHz + (effMilliHz / 2u)) / effMilliHz;
        if (vt < baseVTotal) vt = baseVTotal;
        if (vt > baseVTotal * 3u) vt = baseVTotal * 3u;
        p.drrActive = true;
        p.vTotalMin = static_cast<uint32_t>(vt);
        p.vTotalMax = static_cast<uint32_t>(vt);
        p.ctrlVal   = kDrrCtrlEnable;
    }
    return p;
}

/* Automatically disable two-stage VBL pre-wakeup on external fixed-60Hz heads and
 * whenever Head 0 is dropped into DRR idle (halves kernel timer wakeups on external displays). */
static inline bool shouldUseStagedVbl(int vblStagedSysctl, bool isPrimaryHead, const DrrPlan &plan, uint32_t modeMilliHz) {
    if (vblStagedSysctl == 0 || !isPrimaryHead)
        return false;
    if (plan.drrActive && plan.targetMilliHz < modeMilliHz)
        return false;
    return true;
}

/* Two-stage S0i3 wake curtain:
 *   0 = Off (normal operation)
 *   1 = Full curtain (blocks BLON, ZC, CPU blits, DRR, OGAM during link-train / edpclear / edpkick)
 *   2 = BLON-only curtain (allows silent Frame #1/#2 ZC/linear latch onto HUBP0 while holding BLON=0) */
enum WakeCurtainMode : int {
    kWakeCurtainOff      = 0,
    kWakeCurtainFull     = 1,
    kWakeCurtainBlonOnly = 2,
};

static inline int clampWakeCurtainMode(int v) {
    if (v <= 0) return kWakeCurtainOff;
    if (v == kWakeCurtainBlonOnly) return kWakeCurtainBlonOnly;
    return kWakeCurtainFull;
}

static inline bool wakeCurtainBlocksBlon(int mode) {
    return mode != kWakeCurtainOff;
}

static inline bool wakeCurtainBlocksScanout(int mode) {
    return mode == kWakeCurtainFull;
}

/* Only arm IOFramebuffer's 250 ms deflash timer on non-S0i3 wakes (display sleep / lid open);
 * during S0i3 wake_curtain=1/2 ninpia_edp_on.sh owns the unveil timeline and firing
 * resumeDisplayPipes() 250 ms into DMUB/eDP link-train wakes WindowServer 3.5 s too early! */
static inline bool shouldArmDeflashReveal(int wakeCurtainMode) {
    return wakeCurtainMode == kWakeCurtainOff;
}

/* Suppress DRR idle drop to 48 Hz while wake curtain is active OR during the 3.0 s post-wake
 * settle grace so OTG0 latches straight to active refresh (60/120 Hz) with zero post-BLON jumps. */
static constexpr uint64_t kDrrWakeGraceNs    = 3000000000ull; /* 3.0 s post-wake DRR settle grace */
static constexpr uint64_t kBlWakeZeroGraceNs =  500000000ull; /* 500 ms post-wake zero-brightness clobber grace */

/* Only dirty per-head VMID15 / DSCL / color cache on an actual dark -> awake transition or when
 * the head is not already scanning live on VMID15. Redundant post-wake setPowerState(1) calls
 * (e.g. delayed ACPI Clamshell opened ~1.5s after S0i3 unveil) MUST be idempotent so they never
 * hot-wipe an actively scanned VMID15 page table into a 1-frame black flash! */
static inline bool shouldDirtyZcOnWake(bool wasDark, bool zcActive, bool zcVmReady) {
    return wasDark || !zcActive || !zcVmReady;
}

static inline bool shouldSuppressDrrAutoDrop(int wakeCurtainMode,
                                             uint64_t nowNs = 0ull,
                                             uint64_t drrWakeGraceEndNs = 0ull) {
    if (wakeCurtainMode != kWakeCurtainOff)
        return true;
    return (drrWakeGraceEndNs != 0ull) && (nowNs < drrWakeGraceEndNs);
}

/* Transitioning 2->0 after edpbl asserts BLON=1 MUST be a pure zero-MMIO flag drop because
 * DRR/OGAM/CSC/ZC were already synced while dark; only reset HW on direct 1->0 fallback. */
static inline bool shouldResetHwOnCurtainDrop(int prevMode, int newMode) {
    return (newMode == kWakeCurtainOff) && (prevMode == kWakeCurtainFull);
}

/* Surface GPU completion wait budget & anti-flash incomplete-frame skip policy:
 * 250 ms covers slow post-S0i3 LockScreen/blur frames cleanly; if a frame still times out
 * while a valid live frame is already scanning out, hold the previous clean frame (up to 2
 * consecutive timeouts) instead of flashing an unfinished/half-cleared IOSurface onto HUBP0. */
static constexpr uint32_t kSurfGpuWaitTimeoutMs    = 250u;
static constexpr uint32_t kMaxConsecutiveSurfSkips = 2u;

static inline bool shouldSkipPresentOnSurfTimeout(bool gpuReady,
                                                  bool hasLiveScanout,
                                                  uint32_t consecutiveTimeouts) {
    if (gpuReady || !hasLiveScanout)
        return false;
    return consecutiveTimeouts < kMaxConsecutiveSurfSkips;
}

/* Per-head lazy DCN VMID15 PT slice initialization check */
static inline bool needsHeadZcInit(uint32_t head, uint32_t cleanMask,
                                   uint32_t headGen, uint32_t globalGen,
                                   bool headDirty) {
    if (head >= 4u) return false;
    if (headDirty || headGen != globalGen) return true;
    return (cleanMask & (1u << head)) == 0u;
}

/* Fast multiplicative hash bucket for IOSurface pending table (power-of-two cap) */
static inline uint32_t surfTableBucket(uint32_t sid, uint32_t cap) {
    if (cap == 0u) return 0u;
    return ((sid * 2654435761u) >> 24) & (cap - 1u);
}

/* Return status codes for NinpiaAccelerator::markSurfaceGpuPending() (matches NINPIA_SURF_MARK_*) */
static constexpr int kSurfMarkOk               = 0;
static constexpr int kSurfMarkDisabled         = 1;
static constexpr int kSurfMarkDisplaySwapchain = 2;
static constexpr uint32_t kDisplaySwapRingCap  = 32u;

/* Fixed-size ring of IOSurfaceIDs actually presented to NinpiaDisplayPipe::performTransaction.
 * Only surfaces confirmed to belong to a live display swapchain are eligible for WindowServer's
 * early-Scheduled off-thread flip fast-path; all capture/screenshot/offscreen IOSurfaces
 * (CGDisplayCreateImage, CGWindowListCreateImage, SCStream, ToDesk, OBS) stay strictly
 * GPU-completed before returning to WindowServer. */
struct DisplaySwapchainRing {
    uint32_t sids[kDisplaySwapRingCap];
    uint32_t nextSlot;

    void clear() {
        for (uint32_t i = 0u; i < kDisplaySwapRingCap; ++i)
            sids[i] = 0u;
        nextSlot = 0u;
    }

    bool contains(uint32_t sid) const {
        if (sid == 0u) return false;
        for (uint32_t i = 0u; i < kDisplaySwapRingCap; ++i) {
            if (sids[i] == sid)
                return true;
        }
        return false;
    }

    void record(uint32_t sid) {
        if (sid == 0u || contains(sid))
            return;
        sids[nextSlot] = sid;
        nextSlot = (nextSlot + 1u) % kDisplaySwapRingCap;
    }
};

static inline int classifySurfaceMarkStatus(bool syncEnabled,
                                            uint32_t sid,
                                            uint32_t pending,
                                            bool isDisplaySwapchain) {
    if (sid == 0u)
        return syncEnabled ? kSurfMarkOk : kSurfMarkDisabled;
    if (!syncEnabled || pending == 0u)
        return kSurfMarkOk;
    return isDisplaySwapchain ? kSurfMarkDisplaySwapchain : kSurfMarkOk;
}

/* Pull the VBL timer forward immediately when DRR snaps from 48 Hz back to 120 Hz
 * so the first interactive frame never waits out the remaining 20.8 ms 48 Hz tick. */
static inline bool shouldRescheduleVblOnDrrSnap(uint64_t nowAbs, uint64_t nextVblAbs, uint64_t newFrameAbs) {
    return (newFrameAbs > 0ull) && (nextVblAbs > nowAbs + newFrameAbs);
}

/* Clamshell desktop mode: take built-in eDP offline ONLY when lid is closed AND an
 * external monitor is active; never offline the sole built-in display on laptop-only sleep. */
static inline bool computePanelOnlineForLid(bool lidClosed, bool anyExternalOnline) {
    return !(lidClosed && anyExternalOnline);
}

/* ---- 2. DCN 3.1.4 MPCC OGAM v2 Zero-FPU Hardware Gamma LUT ---- */
static constexpr uint32_t kGammaModeBypass      = 0x0u;
static constexpr uint32_t kGammaModeRamA        = 0x2u;         /* MODE=2, SELECT=0 (RAMA) */
static constexpr uint32_t kGammaModeRamB        = 0x6u;         /* MODE=2, SELECT=1 (RAMB) */
static constexpr uint32_t kGammaCtrlCurModeMask = 0x3u;
static constexpr uint32_t kGammaCtrlCurModeSh   = 7u;
static constexpr uint32_t kGammaCtrlCurRamBBit  = (1u << 9);
static constexpr uint32_t kGammaPwrDisBit       = (1u << 2);    /* MPCC_OGAM_MEM_PWR_DIS */
static constexpr uint32_t kGammaPwrStateMask    = (3u << 8);    /* MPCC_OGAM_MEM_PWR_STATE (0=on) */
static constexpr uint32_t kGammaPwrGate         = 0x00000110u;  /* RAMA+RAMB deep sleep */
static constexpr uint32_t kGammaLutMaskR        = 4u;
static constexpr uint32_t kGammaLutMaskG        = 2u;
static constexpr uint32_t kGammaLutMaskB        = 1u;
static constexpr uint32_t kGammaLutMaskRgb      = 7u;
static constexpr uint32_t kGammaLutHostRamB     = (1u << 6);
static constexpr uint32_t kGammaHwPoints        = 256u;
static constexpr uint32_t kGammaRegionRegs      = 17u;
static constexpr uint32_t kGammaScaleUnity      = 65536u;

/* Bank-relative offsets inside MPCC_OGAM0 RAMA (0x9104) / RAMB (0x9127) */
static constexpr uint32_t kOgamBankStartCntlB   = 0x00u;
static constexpr uint32_t kOgamBankStartCntlG   = 0x01u;
static constexpr uint32_t kOgamBankStartCntlR   = 0x02u;
static constexpr uint32_t kOgamBankStartSlopeB  = 0x03u;
static constexpr uint32_t kOgamBankStartSlopeG  = 0x04u;
static constexpr uint32_t kOgamBankStartSlopeR  = 0x05u;
static constexpr uint32_t kOgamBankStartBaseB   = 0x06u;
static constexpr uint32_t kOgamBankStartBaseG   = 0x07u;
static constexpr uint32_t kOgamBankStartBaseR   = 0x08u;
static constexpr uint32_t kOgamBankEndCntl1B    = 0x09u;
static constexpr uint32_t kOgamBankEndCntl2B    = 0x0Au;
static constexpr uint32_t kOgamBankEndCntl1G    = 0x0Bu;
static constexpr uint32_t kOgamBankEndCntl2G    = 0x0Cu;
static constexpr uint32_t kOgamBankEndCntl1R    = 0x0Du;
static constexpr uint32_t kOgamBankEndCntl2R    = 0x0Eu;
static constexpr uint32_t kOgamBankOffsetB      = 0x0Fu;
static constexpr uint32_t kOgamBankOffsetG      = 0x10u;
static constexpr uint32_t kOgamBankOffsetR      = 0x11u;
static constexpr uint32_t kOgamBankRegion0_1    = 0x12u; /* 17 dwords: REGION_0_1..REGION_32_33 */

/* Convert Q16.16 fixed-point [0..65536+] into AMD DCN custom float (6-bit biased-31 exp + 10/12-bit mantissa) */
static inline uint32_t encodeCustomFloatQ16(uint32_t q16, uint32_t mantBits) {
    if (q16 == 0u || (mantBits != 10u && mantBits != 12u))
        return 0u;
    const uint32_t msb = 31u - static_cast<uint32_t>(__builtin_clz(q16));
    const int32_t expVal = 31 + (static_cast<int32_t>(msb) - 16);
    if (expVal <= 0)
        return 0u;
    if (expVal > 63)
        return (63u << mantBits) | ((1u << mantBits) - 1u);
    const uint32_t mask = (1u << mantBits) - 1u;
    const uint32_t mant = (msb >= mantBits) ? ((q16 >> (msb - mantBits)) & mask)
                                            : ((q16 << (mantBits - msb)) & mask);
    return (static_cast<uint32_t>(expVal) << mantBits) | mant;
}

static inline uint32_t encodeCustomFloat6e12m(uint32_t val16) {
    const uint32_t q16 = (val16 >= 65535u) ? 65536u : ((val16 * 65536u + 32767u) / 65535u);
    return encodeCustomFloatQ16(q16, 12u);
}

static inline void decodeRgb24Scales(uint32_t rgb24, uint32_t outQ16[3]) {
    if (rgb24 == 0u) {
        outQ16[0] = outQ16[1] = outQ16[2] = kGammaScaleUnity;
        return;
    }
    const uint32_t c[3] = { (rgb24 >> 16) & 0xFFu, (rgb24 >> 8) & 0xFFu, rgb24 & 0xFFu };
    for (uint32_t i = 0; i < 3u; i++)
        outQ16[i] = (c[i] == 255u) ? kGammaScaleUnity : ((c[i] * kGammaScaleUnity + 127u) / 255u);
}

static inline bool nextOgamBankIsRamB(uint32_t liveCtrlReg) {
    const uint32_t curMode = (liveCtrlReg >> kGammaCtrlCurModeSh) & kGammaCtrlCurModeMask;
    if (curMode != kGammaModeRamA)
        return false;
    return (liveCtrlReg & kGammaCtrlCurRamBBit) == 0u;
}

struct OgamPlan {
    bool     valid;
    bool     bypass;
    bool     rgbEqual;
    uint32_t startXC12;          /* 2^-8 in 6e12m = 0x17000 */
    uint32_t endXC10;            /* 2^0  in 6e10m = 0x7C00  */
    uint32_t startBase[3];       /* [R, G, B] in 6e12m */
    uint32_t startSlope[3];      /* [R, G, B] in 6e12m */
    uint32_t endBase[3];         /* [R, G, B] in 6e12m */
    uint32_t lut[3][kGammaHwPoints];
    uint32_t regionRegs[kGammaRegionRegs];
    uint16_t endQ16[3];
};

static inline uint32_t sampleGammaInputQ16(const uint8_t *raw, uint32_t chOffsetEntries,
                                           uint32_t count, uint32_t dataWidth, uint32_t k256) {
    if (!raw || count < 2u) return 0u;
    if (k256 > 256u) k256 = 256u;
    const uint32_t pos = k256 * (count - 1u);
    const uint32_t idx0 = pos >> 8;
    const uint32_t frac = pos & 0xFFu;
    const uint32_t idx1 = (idx0 + 1u < count) ? (idx0 + 1u) : (count - 1u);

    uint32_t v0 = 0u, v1 = 0u;
    if (dataWidth == 8u) {
        v0 = (static_cast<uint32_t>(raw[chOffsetEntries + idx0]) * 65536u + 127u) / 255u;
        v1 = (static_cast<uint32_t>(raw[chOffsetEntries + idx1]) * 65536u + 127u) / 255u;
    } else {
        const uint16_t *u16 = reinterpret_cast<const uint16_t *>(raw);
        const uint32_t s0 = u16[chOffsetEntries + idx0];
        const uint32_t s1 = u16[chOffsetEntries + idx1];
        v0 = (s0 == 65535u) ? 65536u : ((s0 * 65536u + 32767u) / 65535u);
        v1 = (s1 == 65535u) ? 65536u : ((s1 * 65536u + 32767u) / 65535u);
    }
    if (frac == 0u || idx0 == idx1)
        return v0;
    const uint64_t blend = (static_cast<uint64_t>(v0) * (256u - frac) +
                            static_cast<uint64_t>(v1) * frac + 128ull) >> 8;
    return (blend > 65536ull) ? 65536u : static_cast<uint32_t>(blend);
}

static inline bool extractBaseGammaQ16(uint32_t channelCount, uint32_t dataCount,
                                       uint32_t dataWidth, const void *data,
                                       uint32_t outBase[3][kGammaHwPoints + 1u]) {
    if (!data || !outBase || (channelCount != 1u && channelCount != 3u) ||
        dataCount < 2u || dataCount > 1024u || (dataWidth != 8u && dataWidth != 16u)) {
        return false;
    }
    const uint8_t *raw = static_cast<const uint8_t *>(data);
    const uint32_t chOff[3] = {
        0u,
        (channelCount == 3u) ? dataCount : 0u,
        (channelCount == 3u) ? (dataCount * 2u) : 0u
    };
    for (uint32_t ch = 0; ch < 3u; ch++) {
        for (uint32_t k = 0; k <= kGammaHwPoints; k++)
            outBase[ch][k] = sampleGammaInputQ16(raw, chOff[ch], dataCount, dataWidth, k);
    }
    return true;
}

static inline void fillComposedOgamPlan(OgamPlan &p,
                                        uint32_t rScaleQ16, uint32_t gScaleQ16, uint32_t bScaleQ16,
                                        const uint32_t baseQ16[3][kGammaHwPoints + 1u],
                                        bool hasBase) {
    p = {};
    const uint32_t scales[3] = {
        (rScaleQ16 > kGammaScaleUnity) ? kGammaScaleUnity : rScaleQ16,
        (gScaleQ16 > kGammaScaleUnity) ? kGammaScaleUnity : gScaleQ16,
        (bScaleQ16 > kGammaScaleUnity) ? kGammaScaleUnity : bScaleQ16
    };

    /* Exact 8-region exponential PWL over [2^-8 .. 2^0]: 1+2+4+8+16+32+64+128+1 = 256 points */
    p.startXC12 = encodeCustomFloatQ16(256u, 12u);   /* 2^-8 = 1/256 -> 0x17000 */
    p.endXC10   = encodeCustomFloatQ16(65536u, 10u); /* 2^0  = 1.0   -> 0x7C00  */
    for (uint32_t pair = 0; pair < 4u; pair++) {
        const uint32_t r0 = pair * 2u;
        const uint32_t r1 = pair * 2u + 1u;
        const uint32_t off0 = (1u << r0) - 1u;
        const uint32_t off1 = (1u << r1) - 1u;
        p.regionRegs[pair] = (off0 & 0x1FFu) | ((r0 & 7u) << 12) |
                             ((off1 & 0x1FFu) << 16) | ((r1 & 7u) << 28);
    }
    p.regionRegs[4] = 255u;

    bool isIdentity = true;
    bool allRgbEq = true;
    for (uint32_t ch = 0; ch < 3u; ch++) {
        const uint32_t sc = scales[ch];
        uint32_t y0 = (hasBase && baseQ16) ? baseQ16[ch][0] : 0u;
        uint32_t y1 = (hasBase && baseQ16) ? baseQ16[ch][1] : 256u;
        y0 = static_cast<uint32_t>((static_cast<uint64_t>(y0) * sc + 32768ull) >> 16);
        y1 = static_cast<uint32_t>((static_cast<uint64_t>(y1) * sc + 32768ull) >> 16);
        if (y0 > kGammaScaleUnity) y0 = kGammaScaleUnity;
        if (y1 > kGammaScaleUnity) y1 = kGammaScaleUnity;

        p.startBase[ch] = encodeCustomFloatQ16(y0, 12u);
        const uint32_t dy = (y1 > y0) ? (y1 - y0) : 0u;
        const uint32_t slopeQ16 = (dy <= (0xFFFFFFFFu >> 8)) ? (dy << 8) : 0xFFFFFFFFu;
        p.startSlope[ch] = encodeCustomFloatQ16(slopeQ16, 12u);
        if (y0 > 128u) isIdentity = false;

        uint32_t yLast = y0;
        for (uint32_t i = 0; i < kGammaHwPoints; i++) {
            const uint32_t k = i + 1u;
            const uint32_t baseY = (hasBase && baseQ16) ? baseQ16[ch][k] : (k * 256u);
            uint32_t yQ16 = static_cast<uint32_t>((static_cast<uint64_t>(baseY) * sc + 32768ull) >> 16);
            if (yQ16 > kGammaScaleUnity) yQ16 = kGammaScaleUnity;
            yLast = yQ16;
            p.lut[ch][i] = encodeCustomFloatQ16(yQ16, 12u);

            const uint32_t expQ16 = k * 256u;
            const uint32_t diff = (yQ16 > expQ16) ? (yQ16 - expQ16) : (expQ16 - yQ16);
            if (diff > 160u) isIdentity = false;
        }
        p.endBase[ch] = p.lut[ch][kGammaHwPoints - 1u];
        p.endQ16[ch]  = (yLast >= 65535u) ? 65535u : static_cast<uint16_t>(yLast);
    }

    for (uint32_t i = 0; i < kGammaHwPoints; i++) {
        if (p.lut[0][i] != p.lut[1][i] || p.lut[0][i] != p.lut[2][i]) {
            allRgbEq = false;
            break;
        }
    }
    if (p.startBase[0] != p.startBase[1] || p.startBase[0] != p.startBase[2] ||
        p.startSlope[0] != p.startSlope[1] || p.startSlope[0] != p.startSlope[2]) {
        allRgbEq = false;
    }

    p.valid = true;
    p.bypass = isIdentity;
    p.rgbEqual = allRgbEq;
}

static inline OgamPlan buildComposedOgamPlan(uint32_t rScaleQ16, uint32_t gScaleQ16, uint32_t bScaleQ16,
                                             const uint32_t baseQ16[3][kGammaHwPoints + 1u],
                                             bool hasBase) {
    OgamPlan p{};
    fillComposedOgamPlan(p, rScaleQ16, gScaleQ16, bScaleQ16, baseQ16, hasBase);
    return p;
}

/* Compute DCN 3.1.4 BL_PWM duty count from 0..1024 brightness level and live BL_PWM_PERIOD register */
static inline uint32_t computeBlPwmDuty(uint32_t level, uint32_t periodReg) {
    if (level > 1024u) level = 1024u;
    const uint32_t period = periodReg & 0xFFFFu;
    const uint32_t bits   = (periodReg >> 16) & 0xFu;
    if (period == 0u || bits == 0u || bits > 16u)
        return (level * 0xFA00u) / 1024u;
    uint64_t frac = (static_cast<uint64_t>(level) * 0x10000ull) / 1024ull;
    if (level > 0u && frac < (0x10000ull / 100ull))
        frac = 0x10000ull / 100ull;
    const uint64_t prod = frac * period;
    const uint64_t cnt = (prod >> bits) + ((prod >> (bits - 1u)) & 1ull);
    return (cnt > 0xFFFFull) ? 0xFFFFu : static_cast<uint32_t>(cnt);
}

static inline uint32_t decodeBlPwmLevel(uint32_t dutyReg, uint32_t periodReg) {
    const uint32_t duty = dutyReg & 0xFFFFu;
    if (duty == 0u) return 0u;
    const uint32_t period = periodReg & 0xFFFFu;
    const uint32_t bits   = (periodReg >> 16) & 0xFu;
    const uint32_t full = (period > 0u && bits > 0u && bits <= 16u)
                              ? static_cast<uint32_t>((static_cast<uint64_t>(period) << (16u - bits)))
                              : 0xFA00u;
    if (full == 0u) return 0u;
    const uint32_t lvl = static_cast<uint32_t>((static_cast<uint64_t>(duty) * 1024ull + full / 2u) / full);
    return (lvl > 1024u) ? 1024u : lvl;
}

/* 4-register DCN 3.1.4 PANEL_BLON hardware safety gate:
 * PANEL_BLON (PWRSEQ0_CNTL bit 0) may only be asserted when DIGON/power-good (bit 4) is set,
 * OTG0 master timing is enabled (bit 0), DP0 video stream is enabled (bit 0),
 * DPG0 test-pattern black curtain is OFF (DPG_EN bit 0 == 0), and wakeCurtain is false. */
static inline bool canEnablePanelBlon(uint32_t pwrseqCntl, uint32_t otg0Cntl,
                                      uint32_t dp0VidCntl, uint32_t dpg0Cntl,
                                      bool wakeCurtain = false) {
    if (wakeCurtain ||
        pwrseqCntl == 0xFFFFFFFFu || otg0Cntl == 0xFFFFFFFFu ||
        dp0VidCntl == 0xFFFFFFFFu || dpg0Cntl == 0xFFFFFFFFu) {
        return false;
    }
    return ((pwrseqCntl & 0x10u) != 0u) &&
           ((otg0Cntl & 1u) != 0u) &&
           ((dp0VidCntl & 1u) != 0u) &&
           ((dpg0Cntl & 1u) == 0u);
}

/* Primary eDP hardware scanout liveness gate: blocks DRR, MPCC OGAM, and DCN VMID15 Zero-Copy
 * from touching DCN pipe 0 registers while GPU is asleep, OTG0 is off, DPG0 curtain is active,
 * or ninpia_edp_on.sh holds the S0i3 wake curtain. */
static inline bool isPipeLiveForScanout(bool mmioSafe, bool gpuSleeping, bool wakeCurtain,
                                        uint32_t otg0Cntl, uint32_t dpg0Cntl) {
    if (!mmioSafe || gpuSleeping || wakeCurtain)
        return false;
    if (otg0Cntl == 0xFFFFFFFFu || dpg0Cntl == 0xFFFFFFFFu)
        return false;
    return ((otg0Cntl & 1u) != 0u) && ((dpg0Cntl & 1u) == 0u);
}

/* Apple built-in TFT panel sense constant (matches AppleBacklightDisplay instead of AppleDisplay) */
static constexpr uint32_t kPanelTftConnect = 2u;

/* Suppress transient linear-brightness=0 writes from corebrightnessd during sleep/reveal
 * or within the 300 ms post-wake grace window so they never clobber fBrightness to 0. */
static inline bool shouldSuppressZeroBrightness(bool isExplicitBrightnessKey,
                                                uint32_t level,
                                                bool darkPower,
                                                bool pendingReveal,
                                                uint64_t nowNs,
                                                uint64_t wakeGraceEndNs) {
    if (level != 0u || isExplicitBrightnessKey)
        return false;
    if (darkPower || pendingReveal)
        return true;
    return (wakeGraceEndNs != 0ull) && (nowNs < wakeGraceEndNs);
}

/* ---- 3. DCN 3.1.4 Zero-Copy VMID15 Sync, Pixel Format & Slot Policy ---- */
static constexpr uint32_t kPixelFormatBGRA = 0x42475241u; /* 'BGRA' 8-bit ARGB8888 */
static constexpr uint32_t kPixelFormatL10R = 0x6C313072u; /* 'l10r' 10-bit ARGB2101010 */
static constexpr uint32_t kDcnSurfPixFmtArgb8888    = 0x08u; /* DCN HUBP/CNVC SURFACE_PIXEL_FORMAT ARGB8888 */
static constexpr uint32_t kDcnSurfPixFmtArgb2101010 = 0x0Au; /* DCN HUBP/CNVC SURFACE_PIXEL_FORMAT ARGB2101010 */

/* Return DCN 3.1.4 hardware SURFACE_PIXEL_FORMAT code (0 = not hardware-ZC eligible) */
static inline uint32_t dcnHwPixelFormatForIosurface(uint32_t fmt, bool allow10Bit) {
    if (fmt == kPixelFormatBGRA)
        return kDcnSurfPixFmtArgb8888;
    if (allow10Bit && fmt == kPixelFormatL10R)
        return kDcnSurfPixFmtArgb2101010;
    return 0u;
}

static inline bool isZcPixelFormat(uint32_t fmt, bool allow10Bit = false) {
    return dcnHwPixelFormatForIosurface(fmt, allow10Bit) != 0u;
}

static inline bool isPresentablePixelFormat(uint32_t fmt) {
    return fmt == kPixelFormatBGRA || fmt == kPixelFormatL10R;
}

/* Narrow 10-bit ARGB2101010 ('l10r': 2:10:10:10) -> 8-bit XRGB8888 (pure GPR, zero FPU/XMM) */
static inline uint32_t narrowL10rPixel(uint32_t v) {
    return 0xFF000000u | ((v >> 6) & 0x00FF0000u) | ((v >> 4) & 0x0000FF00u) | ((v >> 2) & 0x000000FFu);
}

static inline uint64_t narrowL10rPair(uint64_t v) {
    return 0xFF000000FF000000ull |
           ((v >> 6) & 0x00FF000000FF0000ull) |
           ((v >> 4) & 0x0000FF000000FF00ull) |
           ((v >> 2) & 0x000000FF000000FFull);
}

static constexpr uint32_t kZcMaxHeads      = 4u;
static constexpr uint32_t kZcMaxSlots      = 5u;                        /* 5 slots per head */
static constexpr uint32_t kZcTotalSlots    = kZcMaxHeads * kZcMaxSlots; /* 20 total slots across 4 heads */
static constexpr uint64_t kZcSlotBytes     = 40ull * 1024ull * 1024ull; /* 40 MiB per slot (covers 2880x1800x4 = 20.7 MiB & 4K) */
static constexpr uint64_t kZcSlotPages     = kZcSlotBytes >> 12;        /* 10240 PTEs/slot */
static constexpr uint64_t kZcVaBase        = 0x00007FFE00000000ull;
static constexpr uint64_t kZcVaSpanBytes   = kZcSlotBytes * kZcTotalSlots; /* 800 MiB total VA window across 4 heads */
static constexpr uint64_t kZcPteSysFlags   = 0x77ull | (4ull << 48);     /* VALID|SYS|SNOOP|RW|MTYPE_UC */
static constexpr uint64_t kZcPteVramFlags  = 0x71ull;                    /* Safe VRAM fallback PTE */
static constexpr uint32_t kOtgLockEnMask     = 0x00000001u;
static constexpr uint32_t kOtgLockStatusMask = 0x00000100u;

struct ZcSlotMeta {
    uintptr_t mdToken;
    uint32_t  surfaceId;
    uint32_t  width;
    uint32_t  height;
    uint32_t  strideBytes;
    uint64_t  numPages;
    uint64_t  dirtyPages;
    uint64_t  lastUseTick;
    bool      valid;
};

struct ZcSlotChoice {
    int  slot;   /* 0..kZcMaxSlots-1, or -1 if none safe to evict */
    bool hit;
};

static inline uint32_t otgMasterUpdateLockReg(uint32_t head) {
    return 0x504Au + head * 0x0080u; /* DCN_BASE.seg2 (0x34C0) + regOTG0_OTG_MASTER_UPDATE_LOCK (0x1B8A), stride 0x80 */
}

/* DCN 3.1.4 EARLIEST_INUSE_HI encodes VMID in bits [31:28] and VA[47:32] in bits [15:0].
 * Return the masked 48-bit VMID15 VA, or 0 when HUBP is not scanning VMID 15. */
static inline uint64_t decodeEarliestInuseVa(uint32_t inuseLo, uint32_t inuseHi) {
    if (inuseHi == 0xFFFFFFFFu || ((inuseHi >> 28) & 0xFu) != 15u)
        return 0ull;
    return (static_cast<uint64_t>(inuseHi & 0xFFFFu) << 32) | inuseLo;
}

static inline bool needsZcVmReinit(bool powerDirty, uint32_t liveSysApLowLo, uint32_t expectedSysApLowLo) {
    return powerDirty || (liveSysApLowLo != expectedSysApLowLo);
}

static inline bool needsZcCtx15Reinit(bool vmReady, bool powerDirty,
                                      uint32_t baseLo, uint32_t expBaseLo,
                                      uint32_t startLo, uint32_t expStartLo,
                                      uint32_t endLo, uint32_t expEndLo,
                                      uint32_t cntl) {
    if (!vmReady || powerDirty)
        return true;
    return (baseLo != expBaseLo) || (startLo != expStartLo) || (endLo != expEndLo) || (cntl != 0u);
}

static inline bool isZcSurfaceEligible(uint32_t sw, uint32_t sh, uint32_t sbpr, uint64_t allocBytes,
                                       uint32_t panelW, uint32_t panelH) {
    if (sw == 0u || sh == 0u || sw != panelW || sh != panelH)
        return false;
    if ((sbpr & 255u) != 0u || sbpr < sw * 4u)
        return false;
    const uint64_t need = (static_cast<uint64_t>(sh) * sbpr + 4095ull) & ~4095ull;
    return need > 0ull && need <= allocBytes && need <= kZcSlotBytes;
}

static inline uint64_t zcSlotVa(uint32_t globalSlot) {
    return kZcVaBase + static_cast<uint64_t>(globalSlot) * kZcSlotBytes;
}

static inline uint64_t zcHeadSlotVa(uint32_t head, uint32_t localSlot) {
    return zcSlotVa(head * kZcMaxSlots + localSlot);
}

static inline bool shouldRefreshSlowHwCache(uint64_t nowAbs, uint64_t lastAbs,
                                            uint64_t intervalAbs,
                                            bool cachedMmioOk, bool cachedGpuAsleep) {
    if (!cachedMmioOk || cachedGpuAsleep || lastAbs == 0ull)
        return true;
    return (nowAbs > lastAbs) && ((nowAbs - lastAbs) >= intervalAbs);
}

static inline ZcSlotChoice pickZcSlot(const ZcSlotMeta *slots, uint32_t count,
                                      uintptr_t mdToken, uint32_t surfaceId,
                                      uint32_t sw, uint32_t sh, uint32_t sbpr,
                                      uint64_t numPages,
                                      uint64_t earliestInuseVa,
                                      uint64_t lastFlippedVa = 0ull,
                                      uint32_t globalSlotBase = 0u) {
    if (!slots || count == 0u || numPages == 0ull) return ZcSlotChoice{-1, false};
    if (mdToken != 0u) {
        for (uint32_t i = 0; i < count; i++) {
            if (slots[i].valid && slots[i].mdToken == mdToken &&
                slots[i].surfaceId == surfaceId &&
                slots[i].width == sw && slots[i].height == sh &&
                slots[i].strideBytes == sbpr && slots[i].numPages == numPages) {
                return ZcSlotChoice{static_cast<int>(i), true};
            }
        }
    }
    auto isProtected = [&](uint32_t i) -> bool {
        const uint64_t base = zcSlotVa(globalSlotBase + i);
        const uint64_t end  = base + kZcSlotBytes;
        if (earliestInuseVa >= base && earliestInuseVa < end)
            return true;
        if (lastFlippedVa >= base && lastFlippedVa < end)
            return true;
        return false;
    };
    /* Pass 1: pick first unused slot not protected by EARLIEST_INUSE or lastFlippedVa */
    for (uint32_t i = 0; i < count; i++) {
        if (!slots[i].valid && !isProtected(i))
            return ZcSlotChoice{static_cast<int>(i), false};
    }
    /* Pass 2: pick least-recently-used slot not protected by EARLIEST_INUSE or lastFlippedVa */
    int best = -1;
    uint64_t bestTick = ~0ull;
    for (uint32_t i = 0; i < count; i++) {
        if (isProtected(i)) continue;
        if (best < 0 || slots[i].lastUseTick < bestTick) {
            best = static_cast<int>(i);
            bestTick = slots[i].lastUseTick;
        }
    }
    return ZcSlotChoice{best, false};
}

static inline uint32_t sanitizeFlipControlForVsync(uint32_t rawFlipCtrl) {
    /* Clear bit 0 (SURFACE_FLIP_TYPE: 0=VSYNC, 1=IMMEDIATE/HSYNC) while preserving upper OEM bits */
    return (rawFlipCtrl == 0xFFFFFFFFu) ? rawFlipCtrl : (rawFlipCtrl & ~1u);
}

static inline uint64_t resolveHead0VramOffset(uint64_t gopBasePhys, uint64_t bar0Phys,
                                              uint64_t bar0Len, uint64_t frameBytes) {
    if (gopBasePhys == 0ull || bar0Phys == 0ull || bar0Len == 0ull || gopBasePhys < bar0Phys)
        return 0ull;
    const uint64_t off = gopBasePhys - bar0Phys;
    if (off == 0ull || (off & 0xFFFull) != 0ull)
        return 0ull;
    const uint64_t limit = (bar0Len < 0x02000000ull) ? bar0Len : 0x02000000ull;
    if (off >= limit || frameBytes > limit || off + frameBytes > limit)
        return 0ull;
    return off;
}

static inline bool needsDsclReprogram(uint32_t liveVp, uint32_t expVp,
                                      uint32_t liveSclMode,
                                      uint32_t liveHRatio, uint32_t expHRatio,
                                      uint32_t liveVRatio, uint32_t expVRatio,
                                      uint32_t liveTapCtrl, uint32_t expTapCtrl,
                                      uint32_t liveRecout, uint32_t expRecout,
                                      bool checkLinearAddr,
                                      uint32_t liveAddrLo, uint32_t expAddrLo) {
    if (liveVp != expVp || (liveSclMode & 1u) == 0u ||
        liveHRatio != expHRatio || liveVRatio != expVRatio ||
        liveTapCtrl != expTapCtrl || liveRecout != expRecout) {
        return true;
    }
    return checkLinearAddr && (liveAddrLo != expAddrLo);
}

/* ---- 4. Hardware-Verified VSYNC-Paced Async Zero-Copy DisplayPipe Completion Policy ---- */
static constexpr uint32_t kHubpFlipPendingMask = 0x00000100u; /* DCSURF_FLIP_CONTROL.SURFACE_FLIP_PENDING (bit 8) */

/* Check whether a hardware VSYNC flip (e.g. DSCL0/viewport/VMID=0 latch) has completed cleanly
 * on a real VBLANK boundary (SURFACE_FLIP_PENDING cleared AND OTG frame count advanced). */
static inline bool isHubpFlipSettled(uint32_t flipCtrl, uint32_t preFc, uint32_t liveFc) {
    if (flipCtrl == 0xFFFFFFFFu || liveFc == 0xFFFFFFFFu)
        return true;
    return ((flipCtrl & kHubpFlipPendingMask) == 0u) && (liveFc != preFc);
}

/* Verify that a VMID15 ZC flip is safe to commit after re-acquiring fLock past md->prepare():
 * rejects stale pre-mode-switch surfaces whose modeEpoch or geometry no longer matches fWidth/fHeight. */
static inline bool canCommitZcAfterPrepare(bool modeSwitching,
                                           uint32_t capturedEpoch,
                                           uint32_t liveEpoch,
                                           uint32_t srcW, uint32_t srcH,
                                           uint32_t srcStrideBytes,
                                           uint64_t allocBytes,
                                           uint32_t liveW, uint32_t liveH) {
    if (modeSwitching || capturedEpoch != liveEpoch)
        return false;
    return isZcSurfaceEligible(srcW, srcH, srcStrideBytes, allocBytes, liveW, liveH);
}

/* Verify that DCN HUBP has actually latched the flipped surface on a real hardware VBLANK before
 * allowing WindowServer to recycle & clear the previous frontbuffer (eliminates bottom-1/3 flash).
 *   - Offline / sleeping pipe -> true (never deadlock power transitions).
 *   - Zero-copy (expectedVa != 0): latched once EARLIEST_INUSE matches expectedVa, OR OTG frame
 *     count has advanced with SURFACE_FLIP_PENDING cleared.
 *   - Linear BAR0 (expectedVa == 0): latched once OTG frame count advances past pre-flip frame. */
static inline bool evalHwFlipLatched(bool pipeLive,
                                     uint64_t expectedVa,
                                     uint64_t inuseVa,
                                     uint32_t flipCtrl,
                                     uint32_t flipOtgFc,
                                     uint32_t liveOtgFc) {
    if (!pipeLive)
        return true;
    if (expectedVa != 0ull) {
        if (inuseVa == expectedVa)
            return true;
        return (liveOtgFc != flipOtgFc) && ((flipCtrl & kHubpFlipPendingMask) == 0u);
    }
    return liveOtgFc != flipOtgFc;
}

/* Pure-integer (zero FPU/XMM) DCN OTG VBLANK phase-lock for software VBL timer:
 * OTG_STATUS_POSITION (0x500A) reports [15:0]=OTG_VERT_COUNT in [0 .. effVTotal-1].
 * On BOE TL140ADXP24-0 V_BLANK_END=86 (VSTARTUP=73, VUPDATE=73..86); on standard external
 * 1080p/2K/4K panels V_BLANK_END=30..85. Locking inside [96 .. min(effVTotal/5, 450)]
 * (target line 160, ~1.2-1.6 ms wide) guarantees HUBP_EARLIEST_INUSE has ALREADY latched on
 * the first software VBL tick while completely absorbing Battery C3 timer coalescing jitter
 * (~0.8-1.2 ms) with zero steady-state phase nudges! */
static inline uint64_t computeOtgPhaseLockNextPeriodNs(uint32_t rawStatusPos,
                                                       uint32_t effVTotal,
                                                       uint64_t periodNs) {
    if (rawStatusPos == 0xFFFFFFFFu || effVTotal < 500u || effVTotal > 16384u || periodNs < 2000000ull)
        return periodNs;
    const uint32_t vpos = rawStatusPos & 0xFFFFu;
    if (vpos >= effVTotal)
        return periodNs;
    static constexpr uint32_t kTargetLine = 160u;
    static constexpr uint32_t kLockMin    =  96u;
    uint32_t lockMax = effVTotal / 5u;
    if (lockMax < 240u) lockMax = 240u;
    if (lockMax > 450u) lockMax = 450u;
    if (vpos >= kLockMin && vpos <= lockMax)
        return periodNs;
    const uint32_t remLines = (vpos < kLockMin)
                                  ? (effVTotal + (kTargetLine - vpos))
                                  : ((effVTotal - vpos) + kTargetLine);
    uint64_t wantNs = (periodNs * static_cast<uint64_t>(remLines)) / static_cast<uint64_t>(effVTotal);
    const uint64_t minNs = (periodNs * 55ull) / 100ull;
    const uint64_t maxNs = (periodNs * 145ull) / 100ull;
    if (wantNs < minNs) wantNs = minNs;
    if (wantNs > maxNs) wantNs = maxNs;
    return wantNs;
}

enum DisplayTxState : uint32_t {
    kTxDoneImmediate = 0u,
    kTxWaitAsync     = 1u,
    kTxWaitVsync     = 2u,
    kTxDoneVsync     = 3u,
    kTxDoneLate      = 4u,
    kTxWaitHwLatch   = 5u,
};

static inline DisplayTxState evalDisplayTxComplete(bool darkPower, bool asyncBusy, bool vsyncEn,
                                                   uint64_t flipVblSeq, uint64_t liveVblSeq,
                                                   uint64_t elapsedAbs, uint64_t frameAbs,
                                                   bool hwLatched = true) {
    if (darkPower)
        return kTxDoneImmediate;
    if (asyncBusy)
        return kTxWaitAsync;
    if (!vsyncEn || flipVblSeq == 0ull || liveVblSeq == 0ull || frameAbs == 0ull)
        return kTxDoneImmediate;
    if (liveVblSeq != flipVblSeq) {
        if (hwLatched)
            return kTxDoneVsync;
        if (elapsedAbs > frameAbs * 2ull)
            return kTxDoneLate;
        return kTxWaitHwLatch;
    }
    if (elapsedAbs > frameAbs * 2ull)
        return kTxDoneLate;
    return kTxWaitVsync;
}

/* ---- 5. WSAA & External Connection Sync Policies ---- */
static constexpr uint32_t kWsaaStateMask     = 0x0Fu;
static constexpr uint32_t kWsaaUnaccelerated = 0u;
static constexpr uint32_t kWsaaAccelerated   = 1u;
static constexpr uint32_t kWsaaSleep         = 4u;
static constexpr uint32_t kSyncDisableMask   = 0x07u; /* HSync|VSync|CSync disable */

static inline bool isWsaaSleepValue(uintptr_t val) {
    return (static_cast<uint32_t>(val) & kWsaaStateMask) == kWsaaSleep;
}

static inline bool isWsaaActiveValue(uintptr_t val) {
    const uint32_t st = static_cast<uint32_t>(val) & kWsaaStateMask;
    return st == kWsaaUnaccelerated || st == kWsaaAccelerated;
}

static inline bool isConnectionSyncOff(uintptr_t val) {
    return (static_cast<uint32_t>(val) & kSyncDisableMask) != 0u;
}

/* ---- 6. DCN 3.1.4 Zero-FPU MPC_OUT0_CSC Hardware Color Matrix (S2.13) ---- */
static constexpr uint32_t kCscModeBypass        = 0u;
static constexpr uint32_t kCscModeCoefA         = 1u;
static constexpr uint32_t kCscModeCoefB         = 2u;
static constexpr uint32_t kCscModeCurShift      = 7u;
static constexpr uint32_t kCscModeCurMask       = 3u;
static constexpr int32_t  kCscS213Unity         = 8192;  /* 1.0 in S2.13 (1 sign + 2 int + 13 frac) */

enum CscPreset : int {
    kCscPresetBypass   = 0, /* 100% identity bypass (factory sRGB default) */
    kCscPresetSrgbCal  = 1, /* TL140ADXP24-0 measured CIE primaries -> textbook D65 sRGB */
    kCscPresetWarmD55  = 2, /* Hardware D55 (~5500K) warm eye-care (zero OGAM SRAM power) */
    kCscPresetVivid12  = 3, /* Subtle +12% chroma boost with exact D65 white preservation */
    kCscPresetMax      = 3,
};

struct CscPlan {
    bool     valid;
    bool     bypass;
    int      preset;
    uint16_t coeff[12];  /* C11..C14, C21..C24, C31..C34 in S2.13 two's-complement */
    uint32_t packed[6];  /* Ready-to-write pairs: (C11|C12<<16) .. (C33|C34<<16) */
};

static inline int clampCscPreset(int v) {
    if (v <= kCscPresetBypass) return kCscPresetBypass;
    if (v > kCscPresetMax)     return kCscPresetMax;
    return v;
}

/* Encode signed fixed-point Q13 integer into DCN 3.1.4 S2.13 register format (16-bit 2's comp) */
static inline uint16_t encodeCscS213(int32_t q13) {
    if (q13 > 32767)  q13 = 32767;
    if (q13 < -32768) q13 = -32768;
    return static_cast<uint16_t>(static_cast<int16_t>(q13));
}

static inline uint32_t packCscPair(uint16_t lo, uint16_t hi) {
    return static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16);
}

static inline bool nextCscBankIsB(uint32_t liveModeReg) {
    const uint32_t cur = (liveModeReg >> kCscModeCurShift) & kCscModeCurMask;
    return (cur == kCscModeCoefA);
}

static inline CscPlan buildCscPlan(int reqPreset) {
    CscPlan p{};
    p.valid = true;
    p.preset = clampCscPreset(reqPreset);
    if (p.preset == kCscPresetBypass) {
        p.bypass = true;
        return p;
    }
    /* Row-major 3x4 fixed-point S2.13 coefficients (C14/C24/C34 offsets = 0).
     * Row sums == 8192 for presets 1 & 3 so neutral grays and peak D65 white stay bit-exact! */
    int32_t m[12] = { 8192, 0, 0, 0,  0, 8192, 0, 0,  0, 0, 8192, 0 };
    if (p.preset == kCscPresetSrgbCal) {
        /* Exact CIE XYZ D65 matrix for TL140ADXP24-0 R(0.6396,0.3203) G(0.2998,0.5996) B(0.1504,0.0596) */
        const int32_t cal[12] = {
            8208,    3,  -19, 0,
              90, 8091,   11, 0,
             -67,   -7, 8266, 0,
        };
        for (int i = 0; i < 12; i++) m[i] = cal[i];
    } else if (p.preset == kCscPresetWarmD55) {
        /* Clean D55 eye-care white point (~5500K): R=1.000, G=0.945, B=0.835 */
        const int32_t warm[12] = {
            8192,    0,    0, 0,
               0, 7741,    0, 0,
               0,    0, 6840, 0,
        };
        for (int i = 0; i < 12; i++) m[i] = warm[i];
    } else if (p.preset == kCscPresetVivid12) {
        /* Subtle +12% saturation matrix: diag=+1.08 (8848), off=-0.04 (-328), row sums=8192 */
        const int32_t vivid[12] = {
            8848, -328, -328, 0,
            -328, 8848, -328, 0,
            -328, -328, 8848, 0,
        };
        for (int i = 0; i < 12; i++) m[i] = vivid[i];
    }
    for (int i = 0; i < 12; i++)
        p.coeff[i] = encodeCscS213(m[i]);
    for (int i = 0; i < 6; i++)
        p.packed[i] = packCscPair(p.coeff[i * 2], p.coeff[i * 2 + 1]);
    p.bypass = false;
    return p;
}

/* ---- 7. Safe On-Demand Idle VBL Relaxation (48 Hz -> 20 Hz, NEVER stops VBL) ---- */
static constexpr uint64_t kVblIdleRelaxHoldNs   = 1200000000ull; /* 1.2 s strictly flip-free (800 ms after 400 ms DRR drop) */
static constexpr uint64_t kVblIdleRelaxPeriodNs =   50000000ull; /* 20 Hz (50 ms) floor */

struct VblIdlePlan {
    uint64_t periodNs;
    bool     relaxed;
};

static inline VblIdlePlan evalIdleVblPeriodNs(bool relaxEnabled,
                                              bool isPrimaryHead,
                                              bool darkPower,
                                              bool stopping,
                                              int wakeCurtainMode,
                                              bool drrEnabled,
                                              bool drrDropped,
                                              bool asyncBusy,
                                              uint64_t idleElapsedNs,
                                              uint64_t baseFrameNs) {
    if (!relaxEnabled || !isPrimaryHead || darkPower || stopping ||
        wakeCurtainMode != kWakeCurtainOff || !drrEnabled || !drrDropped ||
        asyncBusy || idleElapsedNs < kVblIdleRelaxHoldNs ||
        baseFrameNs >= kVblIdleRelaxPeriodNs) {
        return VblIdlePlan{ baseFrameNs, false };
    }
    return VblIdlePlan{ kVblIdleRelaxPeriodNs, true };
}

/* ---- 7b. Hardware DCN OTG VBLANK Interrupt & Watchdog Fallback Policy ---- */
static constexpr uint64_t kHwVblWatchdogNs   = 250000000ull; /* 250 ms (4 Hz) housekeeping when HW VBL live */
static constexpr uint64_t kHwVblFirstProofNs =  80000000ull; /* 80 ms initial proof window right after arming */
static constexpr uint64_t kHwVblStaleNs      =  60000000ull; /* 60 ms silence -> seamless SW VBL fallback */

/* Arm hardware OTG VUPDATE_NO_LOCK VBLANK interrupts ONLY when KMD IH v6.0 is active,
 * the pipe is live & awake, wake_curtain is off, Battery 20 Hz vbl_relax is NOT active,
 * and at least one VBL listener slot is enabled. */
static inline bool shouldArmHwVbl(bool hwVblEnabled, bool kmdIhActive,
                                  bool online, bool pipeLive,
                                  bool darkPower, bool stopping,
                                  int wakeCurtainMode, bool vblRelaxed,
                                  bool hasEnabledVblSlot) {
    return hwVblEnabled && kmdIhActive && online && pipeLive &&
           !darkPower && !stopping &&
           (wakeCurtainMode == kWakeCurtainOff) &&
           !vblRelaxed && hasEnabledVblSlot;
}

static inline bool isHwVblStalled(bool hwVblArmed, uint64_t nowNs,
                                  uint64_t lastEventOrArmNs,
                                  uint64_t staleThreshNs = kHwVblStaleNs) {
    if (!hwVblArmed || lastEventOrArmNs == 0ull || nowNs <= lastEventOrArmNs)
        return false;
    return (nowNs - lastEventOrArmNs) > staleThreshNs;
}

static inline uint64_t selectHwVblWatchdogNs(bool hasDeliveredEvent) {
    return hasDeliveredEvent ? kHwVblWatchdogNs : kHwVblFirstProofNs;
}

/* ---- 8. Gated Experimental eDP PSR1 State Machine (Default OFF; LINK_TRAIN_REQ=1 Safe) ---- */
static constexpr uint64_t kPsr1IdleEnterNs = 1000000000ull; /* 1.0 s flip-free before PSR1 enter */
static constexpr uint32_t kDmubGpintGetPsrState = 7u;

enum Psr1Action : uint32_t {
    kPsr1Noop  = 0u,
    kPsr1Enter = 1u,
    kPsr1Exit  = 2u,
};

static inline Psr1Action evalPsr1Policy(bool psrEnabled,
                                        bool psrActive,
                                        bool psrTripped,
                                        bool isPrimaryHead,
                                        bool darkPower,
                                        bool stopping,
                                        int wakeCurtainMode,
                                        bool pendingReveal,
                                        bool pipeLive,
                                        bool drrDropped,
                                        bool asyncBusy,
                                        uint64_t idleElapsedNs) {
    const bool eligible = psrEnabled && !psrTripped && isPrimaryHead &&
                          !darkPower && !stopping &&
                          (wakeCurtainMode == kWakeCurtainOff) &&
                          !pendingReveal && pipeLive && !asyncBusy;
    if (!eligible)
        return psrActive ? kPsr1Exit : kPsr1Noop;
    if (psrActive)
        return (idleElapsedNs < kPsr1IdleEnterNs) ? kPsr1Exit : kPsr1Noop;
    if (drrDropped && idleElapsedNs >= kPsr1IdleEnterNs)
        return kPsr1Enter;
    return kPsr1Noop;
}

/* ---- 9. Dynamic Native Panel Geometry, OTG0 Refresh Snap, Mode Table & VRAM Reporting ---- */
struct PanelDimsMm {
    uint32_t widthMm;
    uint32_t heightMm;
};

static inline uint32_t isqrt64(uint64_t x) {
    uint64_t r = 0ull;
    uint64_t bit = 1ull << 62;
    while (bit > x)
        bit >>= 2;
    while (bit != 0ull) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return static_cast<uint32_t>(r);
}

/* Pure-integer physical dimensions (zero FPU) so CoreDisplay computes accurate DPI instead
 * of falling back to 72-DPI 47" giant TV dimensions on built-in eDP panels across all laptops. */
static inline PanelDimsMm estimateBuiltinPanelDimsMm(uint32_t w, uint32_t h) {
    if (w == 2880u && h == 1800u) return PanelDimsMm{300u, 190u}; /* 14.0" 16:10 (243.8 DPI, exact BOE TL140ADXP24-0) */
    if (w == 3072u && h == 1920u) return PanelDimsMm{302u, 189u}; /* 14.0" 16:10 (~258 DPI Retina) */
    if (w == 2560u && h == 1600u) return PanelDimsMm{330u, 206u}; /* 15.3" 16:10 (~197 DPI Retina) */
    if (w == 3200u && h == 2000u) return PanelDimsMm{312u, 195u}; /* 14.5" 16:10 (~260 DPI Retina) */
    if (w == 3840u && h == 2400u) return PanelDimsMm{336u, 210u}; /* 15.6" 16:10 (~290 DPI Retina) */
    if (w == 3840u && h == 2160u) return PanelDimsMm{345u, 194u}; /* 15.6" 16:9  (~283 DPI Retina) */
    if (w == 2560u && h == 1440u) return PanelDimsMm{310u, 174u}; /* 14.0" 16:9  (~210 DPI Retina) */
    if (w == 1920u && h == 1200u) return PanelDimsMm{302u, 189u}; /* 14.0" 16:10 (~161 DPI) */
    if (w == 1920u && h == 1080u) return PanelDimsMm{309u, 174u}; /* 14.0" 16:9  (~157 DPI) */
    if (w < 640u || h < 400u)     return PanelDimsMm{300u, 190u};
    const uint64_t diagPx = isqrt64(static_cast<uint64_t>(w) * w + static_cast<uint64_t>(h) * h);
    if (diagPx == 0ull)
        return PanelDimsMm{300u, 190u};
    /* Default 14.0" (356 mm) diagonal preserving exact pixel aspect ratio */
    const uint32_t wMm = static_cast<uint32_t>((static_cast<uint64_t>(w) * 356ull + diagPx / 2ull) / diagPx);
    const uint32_t hMm = static_cast<uint32_t>((static_cast<uint64_t>(h) * 356ull + diagPx / 2ull) / diagPx);
    return PanelDimsMm{(wMm >= 100u && wMm <= 1200u) ? wMm : 300u,
                       (hMm >= 80u  && hMm <= 800u)  ? hMm : 190u};
}

struct PanelGeometry {
    uint32_t width;
    uint32_t height;
    uint32_t rowBytes;
    uint32_t widthMm;
    uint32_t heightMm;
    bool     fromGop;
    bool     fromHubp;
};

/* Resolve built-in panel native geometry dynamically:
 *   1. UEFI GOP boot console (getPlatform()->getConsoleInfo())
 *   2. Live DCN 3.1.4 HUBP0_PRI_VIEWPORT_DIMENSION (0x3AAA) + HUBP0_SURFACE_PITCH (0x3AC7)
 *   3. Fallback 2880x1800 only if both GOP and HUBP0 are absent (e.g. headless bring-up) */
static inline PanelGeometry resolveBuiltinPanelGeometry(uint32_t gopW, uint32_t gopH,
                                                        uint32_t gopRowBytes, uint32_t gopDepth,
                                                        uint32_t hubpVpDim, uint32_t hubpPitchReg) {
    PanelGeometry g{};
    if (gopDepth == 32u &&
        gopW >= 640u && gopW <= 8192u &&
        gopH >= 400u && gopH <= 8192u &&
        gopRowBytes >= gopW * 4u && (gopRowBytes & 3u) == 0u &&
        gopRowBytes <= gopW * 8u) {
        g.width    = gopW;
        g.height   = gopH;
        g.rowBytes = gopRowBytes;
        g.fromGop  = true;
    } else if (hubpVpDim != 0u && hubpVpDim != 0xFFFFFFFFu) {
        const uint32_t vw = hubpVpDim & 0x3FFFu;
        const uint32_t vh = (hubpVpDim >> 16) & 0x3FFFu;
        if (vw >= 640u && vw <= 8192u && vh >= 400u && vh <= 8192u) {
            uint32_t pitchPx = vw;
            if (hubpPitchReg != 0u && hubpPitchReg != 0xFFFFFFFFu) {
                const uint32_t p = (hubpPitchReg & 0x3FFFu) + 1u;
                if (p >= vw && p <= vw * 2u)
                    pitchPx = p;
            }
            g.width    = vw;
            g.height   = vh;
            g.rowBytes = pitchPx * 4u;
            g.fromHubp = true;
        }
    }
    if (g.width == 0u || g.height == 0u) {
        g.width    = 2880u;
        g.height   = 1800u;
        g.rowBytes = 2880u * 4u;
    }
    const PanelDimsMm mm = estimateBuiltinPanelDimsMm(g.width, g.height);
    g.widthMm  = mm.widthMm;
    g.heightMm = mm.heightMm;
    return g;
}

static inline uint32_t snapMeasuredRefreshMilliHz(uint32_t frames, uint64_t elapsedNs,
                                                  uint32_t fallbackMilliHz = 60000u) {
    if (frames < 2u || elapsedNs == 0ull)
        return fallbackMilliHz;
    const uint64_t raw = (static_cast<uint64_t>(frames) * 1000000000000ull + elapsedNs / 2ull) / elapsedNs;
    if (raw < 24000ull || raw > 360000ull)
        return fallbackMilliHz;
    uint32_t mhz = static_cast<uint32_t>(raw);
    static constexpr uint32_t kStd[] = {
        48000u, 50000u, 60000u, 75000u, 90000u, 100000u, 120000u, 144000u, 165000u, 240000u
    };
    for (uint32_t s : kStd) {
        if (mhz > (s * 49u) / 50u && mhz < (s * 51u) / 50u) {
            mhz = s;
            break;
        }
    }
    return mhz;
}

struct BuiltinModeSpec {
    uint32_t id;
    uint32_t w;
    uint32_t h;
    uint32_t refreshMilliHz;
    bool     hidpi;
    bool     isNative;
    bool     isDefault;
};

static constexpr uint32_t kMaxBuiltinModes = 8u;

static inline uint32_t buildBuiltinModeTable(uint32_t panelW, uint32_t panelH,
                                             uint32_t nativeMilliHz,
                                             bool allowHiRes, bool allowDualRefresh,
                                             BuiltinModeSpec out[kMaxBuiltinModes],
                                             bool allowScaledModes = false) {
    if (!out) return 0u;
    if (panelW < 640u || panelH < 400u) {
        panelW = 2880u;
        panelH = 1800u;
    }
    if (nativeMilliHz < 24000u || nativeMilliHz > 360000u)
        nativeMilliHz = 60000u;

    const bool emit60 = allowDualRefresh && (nativeMilliHz >= 90000u);
    uint32_t n = 0u;
    auto pushPair = [&](uint32_t w, uint32_t h, bool isNative, bool isDef) {
        if (n >= kMaxBuiltinModes)
            return;
        out[n] = BuiltinModeSpec{n + 1u, w, h, nativeMilliHz, allowHiRes, isNative, isDef};
        n++;
        if (emit60 && n < kMaxBuiltinModes) {
            out[n] = BuiltinModeSpec{n + 1u, w, h, 60000u, allowHiRes, isNative, false};
            n++;
        }
    };

    /* Slot 0: true physical native resolution (always Mode 1 default, kDisplayModeNativeFlag) */
    pushPair(panelW, panelH, true, true);

    if (!allowScaledModes || !allowHiRes)
        return n;

    /* Universal aspect-matched DCN 3.1.4 DSCL0 hardware-scaled Retina presets (up to 3 extra
     * resolutions x {nativeHz, 60Hz} = 8 total modes, 100% compatible with 40 MiB VMID15 ZC
     * slots and 38 MiB DSCL0 linear fallback buffer). */
    struct Dim { uint32_t w; uint32_t h; };
    static constexpr Dim kCand16x10[4] = {
        {3360u, 2100u}, /* 1680x1050 HiDPI */
        {3840u, 2400u}, /* 1920x1200 HiDPI */
        {2560u, 1600u}, /* 1280x800  HiDPI */
        {2880u, 1800u}, /* 1440x900  HiDPI */
    };
    static constexpr Dim kCand16x9[4] = {
        {2880u, 1620u}, /* 1440x810  HiDPI */
        {3200u, 1800u}, /* 1600x900  HiDPI */
        {2560u, 1440u}, /* 1280x720  HiDPI */
        {3840u, 2160u}, /* 1920x1080 HiDPI */
    };
    static constexpr Dim kCand3x2[4] = {
        {2880u, 1920u}, /* 1440x960  HiDPI */
        {3360u, 2240u}, /* 1680x1120 HiDPI */
        {2560u, 1706u}, /* 1280x853  HiDPI */
        {3000u, 2000u}, /* 1500x1000 HiDPI */
    };

    const Dim *cands = nullptr;
    uint32_t candCount = 0u;
    if (panelW * 10u == panelH * 16u) {
        cands = kCand16x10;
        candCount = 4u;
    } else if (panelW * 9u == panelH * 16u) {
        cands = kCand16x9;
        candCount = 4u;
    } else if (panelW * 2u == panelH * 3u) {
        cands = kCand3x2;
        candCount = 4u;
    }

    uint32_t added = 0u;
    for (uint32_t i = 0u; i < candCount && added < 3u && n < kMaxBuiltinModes; i++) {
        const uint32_t cw = cands[i].w;
        const uint32_t ch = cands[i].h;
        if (cw == panelW && ch == panelH)
            continue;
        if (cw > 3840u || ch > 2400u)
            continue;
        if (cw * 2u < panelW || ch * 2u < panelH || cw * 4u > panelW * 7u || ch * 4u > panelH * 7u)
            continue;
        const uint32_t pitchPx = (cw + 63u) & ~63u;
        const uint64_t bytes = static_cast<uint64_t>(pitchPx) * ch * 4ull;
        if (bytes > 0x02600000ull || bytes > kZcSlotBytes)
            continue;
        pushPair(cw, ch, false, false);
        added++;
    }
    return n;
}

/* Report >= 2048 MiB (2 GB) VRAM to macOS / OpenGL / QuartzCore / creative apps even when
 * BIOS UMA is 512 MiB (since AMD Phoenix is a unified-memory APU backed by system GTT),
 * while faithfully honoring larger 2G/4G/8G BIOS UMA allocations and optional ninpia_vram_mb=. */
static inline uint32_t computeReportedVramMb(uint64_t hwFbSizeBytes, int bootOverrideMb = 0) {
    if (bootOverrideMb > 0) {
        uint32_t mb = static_cast<uint32_t>(bootOverrideMb);
        if (mb < 512u)   mb = 512u;
        if (mb > 16384u) mb = 16384u;
        return mb;
    }
    const uint32_t hwMb = static_cast<uint32_t>(hwFbSizeBytes >> 20);
    return (hwMb < 2048u) ? 2048u : hwMb;
}

/* Issue #12: returnToHomeLocked() must also run whenever HUBPREQ0_DCN_VM_MX_L1_TLB_CNTL (0x3B03)
 * is still non-zero while on VMID=0, otherwise DCN 3.1.4 continues latching VM faults on homeMc
 * (0x08000000) and permanently blocks runtime 1->0->1 / post-shallow-wake zero-copy re-arm. */
static inline bool shouldReturnToHomeLinear(bool zcActive, bool hwVmid15,
                                            bool hwL1TlbOn, bool needFmtRestore) {
    return zcActive || hwVmid15 || hwL1TlbOn || needFmtRestore;
}

/* Issue #8: XNU IOPMrootDomain systemWillShutdown specifiers for shutdown / restart. */
static constexpr uint32_t kPowerMsgWillPowerOff = 0xe0000250u;
static constexpr uint32_t kPowerMsgWillRestart  = 0xe0000310u;

static inline bool isShutdownPowerSpecifier(uint32_t specifier) {
    return (specifier == kPowerMsgWillPowerOff) || (specifier == kPowerMsgWillRestart);
}

/* Issue #15: never re-light backlight on late IOKit unblank (setDarkPower(false) /
 * completeWakeReveal / forceWakeDisplay) once systemWillShutdown() or stop() has begun. */
static inline bool shouldRestoreBacklightAfterDark(bool shuttingDown, bool stopping) {
    return !shuttingDown && !stopping;
}

} /* namespace ninpia::display */

#endif /* NINPIA_DISPLAY_POLICIES_HPP */
