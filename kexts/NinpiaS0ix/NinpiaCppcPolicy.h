/*
 * NinpiaCppcPolicy.h — Clean-room AMD64 CPPC MSR & CPB pure calculation helpers.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Follows AMD64 Architecture Programmer's Manual Vol. 2 (MSRs 0xC00102B0..B3,
 * HWCR 0xC0010015 bit 25 CpbDis, APERF/MPERF effective clock ratios).
 */
#ifndef NINPIA_CPPC_POLICY_H
#define NINPIA_CPPC_POLICY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_MSR_CPPC_CAP1      0xC00102B0u
#define NINPIA_MSR_CPPC_ENABLE    0xC00102B1u
#define NINPIA_MSR_CPPC_REQ       0xC00102B3u
#define NINPIA_MSR_HWCR           0xC0010015u
#define NINPIA_MSR_PSTATE_STAT    0xC0010063u
#define NINPIA_MSR_MPERF_RW       0x000000E7u
#define NINPIA_MSR_APERF_RW       0x000000E8u
#define NINPIA_MSR_MPERF_RO       0xC00000E7u
#define NINPIA_MSR_APERF_RO       0xC00000E8u
#define NINPIA_HWCR_CPB_DIS_BIT   (1ull << 25)

typedef struct NinpiaCppcCapFields {
    uint8_t lowest;
    uint8_t lowest_nonlinear;
    uint8_t nominal;
    uint8_t highest;
} NinpiaCppcCapFields;

static inline NinpiaCppcCapFields ninpia_cppc_decode_cap1(uint64_t cap1) {
    NinpiaCppcCapFields f;
    f.lowest           = (uint8_t)(cap1 & 0xFFu);
    f.lowest_nonlinear = (uint8_t)((cap1 >> 8) & 0xFFu);
    f.nominal          = (uint8_t)((cap1 >> 16) & 0xFFu);
    f.highest          = (uint8_t)((cap1 >> 24) & 0xFFu);
    return f;
}

static inline uint64_t ninpia_cppc_build_initial_req(uint64_t cur_req, uint64_t cap1) {
    if ((cur_req & 0xFFu) != 0u)
        return cur_req;
    NinpiaCppcCapFields f = ninpia_cppc_decode_cap1(cap1);
    uint64_t preserved_epp = cur_req & 0xFF000000ull;
    return preserved_epp | (uint64_t)f.highest | ((uint64_t)f.lowest_nonlinear << 8);
}

/* Update CPPC_REQ fields selectively: -1 keeps existing field, 0 uses core CAP1 default for min/max. */
static inline uint64_t ninpia_cppc_apply_req(uint64_t cur_req,
                                             uint64_t cap1,
                                             int req_max,
                                             int req_min,
                                             int req_epp) {
    NinpiaCppcCapFields f = ninpia_cppc_decode_cap1(cap1);
    uint64_t out = cur_req & ~0x00FF0000ull; /* desired_perf = 0 (autonomous) */

    if (req_max >= 0) {
        uint8_t v = (req_max == 0) ? f.highest : (uint8_t)(req_max > 255 ? 255 : req_max);
        if (f.highest > 0u && v > f.highest) v = f.highest;
        if (f.lowest > 0u && v < f.lowest) v = f.lowest;
        out = (out & ~0xFFull) | (uint64_t)v;
    }
    if (req_min >= 0) {
        uint8_t v = (req_min == 0) ? f.lowest_nonlinear : (uint8_t)(req_min > 255 ? 255 : req_min);
        if (f.highest > 0u && v > f.highest) v = f.highest;
        if (f.lowest > 0u && v < f.lowest) v = f.lowest;
        out = (out & ~0xFF00ull) | ((uint64_t)v << 8);
    }
    /* Guarantee min_perf <= max_perf so hardware never receives an inverted CPPC window */
    {
        uint8_t cur_max = (uint8_t)(out & 0xFFu);
        uint8_t cur_min = (uint8_t)((out >> 8) & 0xFFu);
        if (cur_max > 0u && cur_min > cur_max) {
            cur_min = cur_max;
            out = (out & ~0xFF00ull) | ((uint64_t)cur_min << 8);
        }
    }
    if (req_epp >= 0) {
        uint8_t v = (uint8_t)(req_epp > 255 ? 255 : req_epp);
        out = (out & ~0xFF000000ull) | ((uint64_t)v << 24);
    }
    return out;
}

static inline uint64_t ninpia_cppc_toggle_boost(uint64_t hwcr, int enable_boost) {
    return enable_boost ? (hwcr & ~NINPIA_HWCR_CPB_DIS_BIT) : (hwcr | NINPIA_HWCR_CPB_DIS_BIT);
}

static inline uint32_t ninpia_cppc_eff_mhz(uint64_t d_aperf, uint64_t d_mperf, uint32_t tsc_mhz) {
    if (d_mperf == 0ull || tsc_mhz == 0u)
        return 0u;
    /* Guard overflow: scale down if deltas are large */
    while (d_aperf > 0x000FFFFFFFFFFFFFull) {
        d_aperf >>= 4;
        d_mperf >>= 4;
    }
    if (d_mperf == 0ull)
        return 0u;
    return (uint32_t)((d_aperf * (uint64_t)tsc_mhz) / d_mperf);
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_CPPC_POLICY_H */
