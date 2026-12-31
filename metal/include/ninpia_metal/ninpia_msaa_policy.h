/*
 * ninpia_msaa_policy.h — Pure C GFX11 Programmable MSAA Sample Positions &
 *                     Metal 3.2 MTLLogState Validation Policy (v68).
 *
 * Zero Objective-C / Metal / IOKit dependencies so host ASan+UBSan unit tests
 * verify every coordinate clamp, 4-bit two's-complement register pack,
 * distance-sorted centroid priority, and MAX_SAMPLE_DIST bound deterministically.
 */
#ifndef NINPIA_METAL_MSAA_POLICY_H
#define NINPIA_METAL_MSAA_POLICY_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NINPIA_MSAA_MAX_SAMPLES 8u
#define NINPIA_LOG_STATE_MIN_BUFFER_BYTES 1024LL
#define NINPIA_LOG_STATE_MAX_BUFFER_BYTES (128LL * 1024LL * 1024LL)

typedef struct ninpia_custom_msaa_t {
    uint32_t sample_count;    /* 1, 2, 4, or 8 */
    uint32_t sample_locs[2];  /* PA_SC_AA_SAMPLE_LOCS_X*Y*_0 (s0..3) and _1 (s4..7) */
    uint64_t centroid_prio;   /* PA_SC_CENTROID_PRIORITY_{0,1}: 16 x 4-bit sample indices */
    uint32_t max_sample_dist; /* PA_SC_AA_CONFIG.MAX_SAMPLE_DIST (0..8) */
} ninpia_custom_msaa_t;

static inline bool ninpia_msaa_valid_sample_count(uint32_t samples) {
    return samples == 1u || samples == 2u || samples == 4u || samples == 8u;
}

/* Convert Metal sub-pixel coordinate in [0.0, 15.0/16.0] (pixel center = 0.5)
 * to GFX11 signed 4-bit offset in [-8, +7] (0 = pixel center). */
static inline int32_t ninpia_msaa_coord_to_s4(float c) {
    if (!(c == c)) {
        return 0; /* NaN -> pixel center */
    }
    if (c < 0.0f) c = 0.0f;
    if (c > 0.9375f) c = 0.9375f;
    int32_t q = (int32_t)floorf(c * 16.0f + 0.5f) - 8;
    if (q < -8) q = -8;
    if (q > 7) q = 7;
    return q;
}

/* Pack 4 (x, y) signed 4-bit sample offsets into one PA_SC_AA_SAMPLE_LOCS dword
 * matching GFX11_FILL_SREG(s0x, s0y, s1x, s1y, s2x, s2y, s3x, s3y). */
static inline uint32_t ninpia_msaa_pack_s4_quad(const int32_t sx[4], const int32_t sy[4]) {
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        w |= ((uint32_t)(sx[i] & 0xF)) << (i * 8u);
        w |= ((uint32_t)(sy[i] & 0xF)) << (i * 8u + 4u);
    }
    return w;
}

/* Default Metal/GFX11 sample positions (pixel center = 0.5, 1/16th grid) matching
 * GFX11_SAMPLE_LOCS_{1X,2X,4X,8X} bit-for-bit. xy_out has length 2 * sample_count. */
static inline bool ninpia_msaa_default_positions(uint32_t sample_count, float *xy_out) {
    if (!xy_out || !ninpia_msaa_valid_sample_count(sample_count)) {
        return false;
    }
    if (sample_count == 1u) {
        xy_out[0] = 0.5f;   xy_out[1] = 0.5f;
    } else if (sample_count == 2u) {
        /* Matches GFX11_SAMPLE_LOCS_2X = GFX11_FILL_SREG(4, 4, -4, -4, ...) */
        xy_out[0] = 0.75f;  xy_out[1] = 0.75f;
        xy_out[2] = 0.25f;  xy_out[3] = 0.25f;
    } else if (sample_count == 4u) {
        /* Matches GFX11_SAMPLE_LOCS_4X = GFX11_FILL_SREG(-2, -6, 6, -2, -6, 2, 2, 6) */
        xy_out[0] = 0.375f; xy_out[1] = 0.125f;
        xy_out[2] = 0.875f; xy_out[3] = 0.375f;
        xy_out[4] = 0.125f; xy_out[5] = 0.625f;
        xy_out[6] = 0.625f; xy_out[7] = 0.875f;
    } else {
        /* Matches GFX11_SAMPLE_LOCS_8X_{0,1} */
        xy_out[0]  = 0.5625f; xy_out[1]  = 0.3125f;
        xy_out[2]  = 0.4375f; xy_out[3]  = 0.6875f;
        xy_out[4]  = 0.8125f; xy_out[5]  = 0.5625f;
        xy_out[6]  = 0.3125f; xy_out[7]  = 0.1875f;
        xy_out[8]  = 0.1875f; xy_out[9]  = 0.8125f;
        xy_out[10] = 0.0625f; xy_out[11] = 0.4375f;
        xy_out[12] = 0.6875f; xy_out[13] = 0.9375f;
        xy_out[14] = 0.9375f; xy_out[15] = 0.0625f;
    }
    return true;
}

/* Build GFX11 hardware PA_SC_AA_SAMPLE_LOCS, distance-sorted PA_SC_CENTROID_PRIORITY,
 * and PA_SC_AA_CONFIG.MAX_SAMPLE_DIST from Metal MTLSamplePosition xy pairs. */
static inline bool ninpia_msaa_build_custom_state(uint32_t sample_count,
                                               const float *xy_pairs,
                                               uint32_t pair_count,
                                               ninpia_custom_msaa_t *out) {
    if (!out) return false;
    out->sample_count    = 0u;
    out->sample_locs[0]  = 0u;
    out->sample_locs[1]  = 0u;
    out->centroid_prio   = 0ull;
    out->max_sample_dist = 0u;

    if (!xy_pairs || !ninpia_msaa_valid_sample_count(sample_count) || pair_count != sample_count) {
        return false;
    }

    int32_t sx[NINPIA_MSAA_MAX_SAMPLES] = {0};
    int32_t sy[NINPIA_MSAA_MAX_SAMPLES] = {0};
    uint32_t dist2[NINPIA_MSAA_MAX_SAMPLES] = {0};
    uint32_t order[NINPIA_MSAA_MAX_SAMPLES] = {0};
    uint32_t max_dist = 0u;

    for (uint32_t i = 0u; i < sample_count; ++i) {
        sx[i] = ninpia_msaa_coord_to_s4(xy_pairs[i * 2u + 0u]);
        sy[i] = ninpia_msaa_coord_to_s4(xy_pairs[i * 2u + 1u]);
        const uint32_t ax = (sx[i] < 0) ? (uint32_t)(-sx[i]) : (uint32_t)sx[i];
        const uint32_t ay = (sy[i] < 0) ? (uint32_t)(-sy[i]) : (uint32_t)sy[i];
        if (ax > max_dist) max_dist = ax;
        if (ay > max_dist) max_dist = ay;
        dist2[i] = ax * ax + ay * ay;
        order[i] = i;
    }

    /* Stable insertion sort ascending by squared distance from pixel center (0, 0). */
    for (uint32_t i = 1u; i < sample_count; ++i) {
        const uint32_t idx = order[i];
        const uint32_t d = dist2[idx];
        uint32_t j = i;
        while (j > 0u && dist2[order[j - 1u]] > d) {
            order[j] = order[j - 1u];
            --j;
        }
        order[j] = idx;
    }

    uint64_t prio = 0ull;
    for (uint32_t slot = 0u; slot < 16u; ++slot) {
        const uint64_t sidx = (uint64_t)(order[slot % sample_count] & 0xFu);
        prio |= (sidx << (slot * 4u));
    }

    out->sample_count    = sample_count;
    out->sample_locs[0]  = ninpia_msaa_pack_s4_quad(&sx[0], &sy[0]);
    out->sample_locs[1]  = (sample_count == 8u) ? ninpia_msaa_pack_s4_quad(&sx[4], &sy[4]) : 0u;
    out->centroid_prio   = prio;
    out->max_sample_dist = (max_dist > 8u) ? 8u : max_dist;
    return true;
}

static inline bool ninpia_msaa_custom_equal(const ninpia_custom_msaa_t *a, const ninpia_custom_msaa_t *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return a->sample_count == b->sample_count &&
           a->sample_locs[0] == b->sample_locs[0] &&
           a->sample_locs[1] == b->sample_locs[1] &&
           a->centroid_prio == b->centroid_prio &&
           a->max_sample_dist == b->max_sample_dist;
}

/* Validate MTLLogStateDescriptor.bufferSize per Apple Metal 3.2 spec (>= 1 KiB, <= 128 MiB). */
static inline bool ninpia_log_state_validate_size(int64_t buffer_size) {
    return buffer_size >= NINPIA_LOG_STATE_MIN_BUFFER_BYTES &&
           buffer_size <= NINPIA_LOG_STATE_MAX_BUFFER_BYTES;
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_METAL_MSAA_POLICY_H */
