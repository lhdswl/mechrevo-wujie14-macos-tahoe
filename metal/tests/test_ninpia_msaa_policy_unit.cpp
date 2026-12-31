/*
 * test_ninpia_msaa_policy_unit.cpp — Host ASan+UBSan unit tests for v68 GFX11
 * Programmable MSAA Sample Positions & MTLLogStateDescriptor Validation Policy.
 */
#include "ninpia_metal/ninpia_msaa_policy.h"
#include "ninpia_metal/gfx11_gfx_regs.h"

#include <cassert>
#include <cmath>
#include <cstdio>

static void test_defaults_match_gfx11_bit_exact() {
    float xy[16] = {};
    ninpia_custom_msaa_t st{};

    /* 1x */
    assert(ninpia_msaa_default_positions(1u, xy));
    assert(ninpia_msaa_build_custom_state(1u, xy, 1u, &st));
    assert(st.sample_locs[0] == GFX11_SAMPLE_LOCS_1X);
    assert(st.sample_locs[1] == 0u);
    assert(st.centroid_prio == GFX11_CENTROID_PRIORITY_1X);
    assert(st.max_sample_dist == 0u);

    /* 2x */
    assert(ninpia_msaa_default_positions(2u, xy));
    assert(ninpia_msaa_build_custom_state(2u, xy, 2u, &st));
    assert(st.sample_locs[0] == GFX11_SAMPLE_LOCS_2X);
    assert(st.sample_locs[1] == 0u);
    assert(st.centroid_prio == GFX11_CENTROID_PRIORITY_2X);
    assert(st.max_sample_dist == 4u);

    /* 4x */
    assert(ninpia_msaa_default_positions(4u, xy));
    assert(ninpia_msaa_build_custom_state(4u, xy, 4u, &st));
    assert(st.sample_locs[0] == GFX11_SAMPLE_LOCS_4X);
    assert(st.sample_locs[1] == 0u);
    assert(st.centroid_prio == GFX11_CENTROID_PRIORITY_4X);
    assert(st.max_sample_dist == 6u);

    /* 8x */
    assert(ninpia_msaa_default_positions(8u, xy));
    assert(ninpia_msaa_build_custom_state(8u, xy, 8u, &st));
    assert(st.sample_locs[0] == GFX11_SAMPLE_LOCS_8X_0);
    assert(st.sample_locs[1] == GFX11_SAMPLE_LOCS_8X_1);
    assert(st.centroid_prio == GFX11_CENTROID_PRIORITY_8X);
    assert(st.max_sample_dist == 7u);
}

static void test_custom_centroid_sorting_and_clamping() {
    /* Place sample 3 closest to center (0.5, 0.5) and sample 0 farthest (0.0, 0.0 -> -8,-8) */
    const float custom4[8] = {
        0.0f,    0.0f,    /* s0: (-8, -8), dist2 = 128, max = 8 */
        0.9375f, 0.9375f, /* s1: (+7, +7), dist2 = 98 */
        0.25f,   0.5f,    /* s2: (-4,  0), dist2 = 16 */
        0.5f,    0.5f     /* s3: ( 0,  0), dist2 = 0  (closest!) */
    };
    ninpia_custom_msaa_t st{};
    assert(ninpia_msaa_build_custom_state(4u, custom4, 4u, &st));
    assert(st.max_sample_dist == 8u);
    /* Centroid priority ascending by dist2: s3 (0), s2 (16), s1 (98), s0 (128) -> 0x0123 repeated */
    assert(st.centroid_prio == 0x0123012301230123ULL);
    assert(st.sample_locs[0] == GFX11_FILL_SREG(-8, -8, 7, 7, -4, 0, 0, 0));

    /* NaN & out-of-range coordinates clamp safely without UB */
    const float edge2[4] = { NAN, -5.0f, 10.0f, 0.5f };
    ninpia_custom_msaa_t ste{};
    assert(ninpia_msaa_build_custom_state(2u, edge2, 2u, &ste));
    assert(ste.sample_locs[0] == GFX11_FILL_SREG(0, -8, 7, 0, 0, 0, 0, 0));
    assert(ste.max_sample_dist == 8u);

    /* Invalid sample counts / mismatched pair counts rejected */
    assert(!ninpia_msaa_build_custom_state(3u, custom4, 3u, &st));
    assert(!ninpia_msaa_build_custom_state(4u, custom4, 2u, &st));
    assert(!ninpia_msaa_build_custom_state(4u, nullptr, 4u, &st));

    /* Equality comparison */
    ninpia_custom_msaa_t st2 = ste;
    assert(ninpia_msaa_custom_equal(&ste, &st2));
    st2.sample_locs[0] ^= 1u;
    assert(!ninpia_msaa_custom_equal(&ste, &st2));
}

static void test_log_state_size_policy() {
    assert(!ninpia_log_state_validate_size(-1));
    assert(!ninpia_log_state_validate_size(0));
    assert(!ninpia_log_state_validate_size(1023));
    assert(ninpia_log_state_validate_size(1024));
    assert(ninpia_log_state_validate_size(64 * 1024));
    assert(ninpia_log_state_validate_size(128LL * 1024LL * 1024LL));
    assert(!ninpia_log_state_validate_size(128LL * 1024LL * 1024LL + 1));
}

int main() {
    test_defaults_match_gfx11_bit_exact();
    test_custom_centroid_sorting_and_clamping();
    test_log_state_size_policy();
    std::printf("PASS: test_ninpia_msaa_policy_unit (GFX11 1x/2x/4x/8x bit-exact defaults, custom locs/centroid/max_dist, NaN/OOB clamps, MTLLogState bounds)\n");
    return 0;
}
