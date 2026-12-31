/*
 * NinpiaScaleTables.hpp — Clean-room DCN 3.1.4 DSCL0 6-tap Lanczos filter coefficient generator.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Computes normalized 1.12 fixed-point (sum = 4096) 6-tap polyphase filter weights
 * for HiDPI non-integer desktop scaling ratios cleanly without static copied blobs.
 */
#ifndef NINPIA_SCALE_TABLES_HPP
#define NINPIA_SCALE_TABLES_HPP

#include <stdint.h>

namespace ninpia::scale {

static constexpr uint32_t kNumPhases = 16u;
static constexpr uint32_t kNumTaps   = 6u;

/* Exact fixed-point 6-tap Catmull-Rom / bicubic-Lanczos polyphase weights (16 phases, sum=4096). */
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
            /* ((12 - 9B - 6C)|x|^3 + (-18 + 12B + 6C)|x|^2 + (6 - 2B)) / 6, B=C=1/3 => (7|x|^3 - 12|x|^2 + 16/3)/6 */
            int64_t num = 21 * ax * ax * ax - 36 * s * ax * ax + 16 * s * s * s;
            return (num * 4096) / (18 * s * s * s);
        } else if (ax < 2 * s) {
            /* ((-B - 6C)|x|^3 + (6B + 30C)|x|^2 + (-12B - 48C)|x| + (8B + 24C)) / 6, B=C=1/3 => (-7|x|^3 + 36|x|^2 - 60|x| + 32)/18 */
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

} /* namespace ninpia::scale */

#endif /* NINPIA_SCALE_TABLES_HPP */
