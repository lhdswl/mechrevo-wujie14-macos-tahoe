/*
 * NinpiaScaleTables.hpp — Clean-room zero-FPU DCN 3.1.4 DSCL0 hardware polyphase scaler
 *                         and Mitchell-Netravali filter generator.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Computes exact DCN 3.1.4 DSCL0 hardware scale ratios (U5.19<<5), 4-tap H / 3-tap V initial
 * phases, and normalized 64-phase (33 symmetric phases) S1.12 (sum = 4096) coefficient RAM
 * dwords purely analytically in integer arithmetic — zero FPU/XMM, zero static copied blobs.
 */
#ifndef NINPIA_SCALE_TABLES_HPP
#define NINPIA_SCALE_TABLES_HPP

#include <stdint.h>

namespace ninpia::scale {

static constexpr uint32_t kNumPhases        = 16u;
static constexpr uint32_t kNumTaps          = 6u;
static constexpr uint32_t kDsclHalfPhases   = 33u; /* 64 symmetric phases: 0..32 programmed, 33..63 mirrored by HW */
static constexpr uint32_t kDsclCoefDwords   = kDsclHalfPhases * 2u; /* 2 tap-pairs (c0/c1, c2/c3) per phase */
static constexpr uint32_t kDsclTapCtrl4H3V  = 0x00003232u; /* 4-tap H (3+1), 3-tap V (2+1), RGB & chroma */
static constexpr uint32_t kDsclLbMemCtrl    = 0x00003F00u; /* Full line-buffer partition for up to 3840 wide */
static constexpr uint32_t kDsclTapSelHorz   = 0x00010000u; /* Auto-increment H filter phase 0 */
static constexpr uint32_t kDsclTapSelVert   = 0x00000000u; /* Auto-increment V filter phase 0 */
static constexpr uint32_t kDsclMaxSrcW      = 3840u;
static constexpr uint32_t kDsclMaxSrcH      = 2400u;
static constexpr uint64_t kDsclMaxLinearCap = 0x02600000ull; /* 38 MiB linear fallback cap */

/* Exact fixed-point 6-tap Catmull-Rom / bicubic polyphase weights (16 phases, sum=4096). */
struct TapSet {
    int16_t c[kNumTaps];
};

static inline TapSet computePhaseTaps(uint32_t phase) {
    /* Smooth Mitchell-Netravali (B=1/3, C=1/3) 4-tap core centered in 6-tap slot [1..4] */
    const int64_t t = static_cast<int64_t>(phase & 15u); /* t in [0..15] representing t/16 */
    const int64_t s = 16;
    auto evalWeight = [&](int64_t x16) -> int64_t {
        int64_t ax = x16 < 0 ? -x16 : x16;
        if (ax < s) {
            int64_t num = 21 * ax * ax * ax - 36 * s * ax * ax + 16 * s * s * s;
            return (num * 4096) / (18 * s * s * s);
        } else if (ax < 2 * s) {
            int64_t num = -7 * ax * ax * ax + 36 * s * ax * ax - 60 * s * s * ax + 32 * s * s * s;
            return (num * 4096) / (18 * s * s * s);
        }
        return 0;
    };
    TapSet out{};
    out.c[0] = 0;
    out.c[1] = static_cast<int16_t>(evalWeight(t + s));
    out.c[2] = static_cast<int16_t>(evalWeight(t));
    out.c[3] = static_cast<int16_t>(evalWeight(t - s));
    out.c[4] = static_cast<int16_t>(evalWeight(t - 2 * s));
    out.c[5] = 0;
    int32_t sum = out.c[0] + out.c[1] + out.c[2] + out.c[3] + out.c[4] + out.c[5];
    out.c[2] = static_cast<int16_t>(out.c[2] + (4096 - sum));
    return out;
}

/* Pack two signed 14-bit S1.12 taps (unity = 4096) into DCN 3.1.4 SCL_COEF_RAM_TAP_DATA format:
 *   bits [13:0]  = even tap (2's complement), bit 15 = EVEN_TAP_COEF_EN
 *   bits [29:16] = odd  tap (2's complement), bit 31 = ODD_TAP_COEF_EN */
static inline uint32_t encodeSclTapPair(int16_t evenTap, int16_t oddTap) {
    const uint32_t lo = (static_cast<uint32_t>(evenTap) & 0x3FFFu) | 0x8000u;
    const uint32_t hi = (static_cast<uint32_t>(oddTap)  & 0x3FFFu) | 0x8000u;
    return lo | (hi << 16);
}

static inline int16_t decodeSclTap(uint32_t raw14) {
    const uint32_t v = raw14 & 0x3FFFu;
    return (v & 0x2000u) ? static_cast<int16_t>(v | 0xC000u) : static_cast<int16_t>(v);
}

/* Pure-integer Mitchell-Netravali family kernel (B + 2C = 1, exact support [-2, +2], W(+-2) == 0).
 *   xQ6  : signed distance in 1/64-pixel units (64 == 1.0 pixel)
 *   bMil : B * 1000 in [333..900] (333 = crisp Mitchell-Netravali upscale; 600..800 = ring-free
 *          Retina downscale anti-aliasing toward Cubic B-Spline)
 * Returns unnormalized weight scaled by 65536. */
static inline int64_t evalMitchellFamilyQ16(int64_t xQ6, int64_t bMil) {
    int64_t ax = (xQ6 < 0) ? -xQ6 : xQ6;
    if (ax >= 128)
        return 0;
    const int64_t cMil = (1000 - bMil) / 2;
    const int64_t ax2 = ax * ax;
    const int64_t ax3 = ax2 * ax;
    /* Denominator: 6 * 1000 * 64^3 = 1,572,864,000; multiply numerator by 65536 -> divide by 24,000 */
    if (ax < 64) {
        const int64_t a3 = 12000 - 9 * bMil - 6 * cMil;
        const int64_t a2 = -18000 + 12 * bMil + 6 * cMil;
        const int64_t a0 = 6000 - 2 * bMil;
        const int64_t num = a3 * ax3 + a2 * 64 * ax2 + a0 * 262144;
        return num / 24000;
    }
    const int64_t a3 = -bMil - 6 * cMil;
    const int64_t a2 = 6 * bMil + 30 * cMil;
    const int64_t a1 = -12 * bMil - 48 * cMil;
    const int64_t a0 = 8 * bMil + 24 * cMil;
    const int64_t num = a3 * ax3 + a2 * 64 * ax2 + a1 * 4096 * ax + a0 * 262144;
    return num / 24000;
}

static inline void fillDsclCoefs(uint32_t outDwords[kDsclCoefDwords],
                                 uint32_t numTaps,
                                 uint32_t srcDim, uint32_t dstDim) {
    /* Select smooth anti-aliasing B parameter purely from scale ratio:
     *   upscaling (src <= dst)  : B = 0.333 (crisp Mitchell-Netravali)
     *   downscale (src > dst)   : smoothly blend toward B = 0.850 (ring-free Retina text) */
    int64_t bMil = 333;
    if (srcDim > dstDim && dstDim > 0u) {
        const int64_t excess = static_cast<int64_t>(((static_cast<uint64_t>(srcDim - dstDim) * 1000ull) / dstDim));
        bMil = 333 + (excess * 1400) / 1000;
        if (bMil > 850) bMil = 850;
    }

    for (uint32_t p = 0u; p < kDsclHalfPhases; p++) {
        const int64_t t = static_cast<int64_t>(p); /* phase in [0..32], units of 1/64 px */
        int64_t raw[4] = { 0, 0, 0, 0 };
        if (numTaps == 4u) {
            /* 4-tap H: x = [-(1+t), -t, +(1-t), +(2-t)] */
            raw[0] = evalMitchellFamilyQ16(-(64 + t), bMil);
            raw[1] = evalMitchellFamilyQ16(-t,        bMil);
            raw[2] = evalMitchellFamilyQ16(64 - t,    bMil);
            raw[3] = evalMitchellFamilyQ16(128 - t,   bMil);
        } else {
            /* 3-tap V: x = [-(0.5+t), +(0.5-t), +(1.5-t)], c3 = 0 */
            raw[0] = evalMitchellFamilyQ16(-(32 + t), bMil);
            raw[1] = evalMitchellFamilyQ16(32 - t,    bMil);
            raw[2] = evalMitchellFamilyQ16(96 - t,    bMil);
            raw[3] = 0;
        }
        const int64_t wSum = raw[0] + raw[1] + raw[2] + raw[3];
        int16_t q[4] = { 0, 0, 0, 0 };
        if (wSum > 0) {
            int32_t sum = 0;
            uint32_t peakIdx = 1u;
            int64_t peakVal = raw[1];
            for (uint32_t k = 0u; k < numTaps; k++) {
                const int64_t num = raw[k] * 4096;
                const int64_t v = (num >= 0) ? ((num + wSum / 2) / wSum) : ((num - wSum / 2) / wSum);
                int64_t clamped = v;
                if (clamped > 4096)  clamped = 4096;
                if (clamped < -4096) clamped = -4096;
                q[k] = static_cast<int16_t>(clamped);
                sum += q[k];
                if (raw[k] > peakVal) {
                    peakVal = raw[k];
                    peakIdx = k;
                }
            }
            /* Exact partition of unity (sum == 4096) on every phase */
            q[peakIdx] = static_cast<int16_t>(q[peakIdx] + (4096 - sum));
        } else {
            q[1] = 4096;
        }
        outDwords[p * 2u + 0u] = encodeSclTapPair(q[0], q[1]);
        outDwords[p * 2u + 1u] = encodeSclTapPair(q[2], q[3]);
    }
}

struct DsclPlan {
    bool     valid;
    bool     bypass;
    uint32_t srcW;
    uint32_t srcH;
    uint32_t dstW;
    uint32_t dstH;
    uint32_t pitchPx;
    uint32_t hRatio;
    uint32_t hInit;
    uint32_t vRatio;
    uint32_t vInit;
    uint32_t tapCtrl;
    uint32_t recoutSize;
    uint32_t viewportDim;
    uint32_t hCoefDwords[kDsclCoefDwords];
    uint32_t vCoefDwords[kDsclCoefDwords];
};

static inline uint32_t computeDsclRatioReg(uint32_t srcDim, uint32_t dstDim) {
    /* AMD DCN 3.1.4 SCL_*_FILTER_SCALE_RATIO: U5.19 stored in bits [23:5] (<< 5) */
    const uint64_t r19 = (static_cast<uint64_t>(srcDim) << 19) / dstDim;
    return static_cast<uint32_t>(r19 << 5);
}

static inline uint32_t computeDsclInitReg(uint32_t ratioU19, uint32_t taps) {
    /* AMD DCN 3.1.4 SCL_*_FILTER_INIT: init = (taps + 1)/2 + ratio/2 in U5.19,
     * encoded as INT[28:24] | FRAC[23:5] (<< 5) */
    const uint64_t initU19 = (static_cast<uint64_t>(taps + 1u) << 18) + (static_cast<uint64_t>(ratioU19) >> 1);
    const uint32_t intPart  = static_cast<uint32_t>((initU19 >> 19) & 0x1Fu);
    const uint32_t fracPart = static_cast<uint32_t>(initU19 & 0x7FFFFu);
    return (intPart << 24) | (fracPart << 5);
}

static inline DsclPlan buildDsclPlan(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH) {
    DsclPlan p{};
    if (srcW < 640u || srcH < 400u || dstW < 640u || dstH < 400u ||
        srcW > kDsclMaxSrcW || srcH > kDsclMaxSrcH || dstW > 8192u || dstH > 8192u) {
        return p;
    }
    const uint32_t pitchPx = (srcW + 63u) & ~63u;
    if (static_cast<uint64_t>(pitchPx) * srcH * 4ull > kDsclMaxLinearCap)
        return p;
    /* Keep scale ratio cleanly inside 4-tap H / 3-tap V hardware bounds [0.5x .. 1.75x] */
    if (srcW * 2u < dstW || srcH * 2u < dstH || srcW * 4u > dstW * 7u || srcH * 4u > dstH * 7u)
        return p;

    p.valid       = true;
    p.bypass      = (srcW == dstW && srcH == dstH);
    p.srcW        = srcW;
    p.srcH        = srcH;
    p.dstW        = dstW;
    p.dstH        = dstH;
    p.pitchPx     = pitchPx;
    p.tapCtrl     = kDsclTapCtrl4H3V;
    p.recoutSize  = (dstH << 16) | dstW;
    p.viewportDim = (srcH << 16) | srcW;
    if (p.bypass)
        return p;

    const uint32_t hRatio19 = static_cast<uint32_t>((static_cast<uint64_t>(srcW) << 19) / dstW);
    const uint32_t vRatio19 = static_cast<uint32_t>((static_cast<uint64_t>(srcH) << 19) / dstH);
    p.hRatio = hRatio19 << 5;
    p.vRatio = vRatio19 << 5;
    p.hInit  = computeDsclInitReg(hRatio19, 4u);
    p.vInit  = computeDsclInitReg(vRatio19, 3u);
    fillDsclCoefs(p.hCoefDwords, 4u, srcW, dstW);
    fillDsclCoefs(p.vCoefDwords, 3u, srcH, dstH);
    return p;
}

} /* namespace ninpia::scale */

#endif /* NINPIA_SCALE_TABLES_HPP */
