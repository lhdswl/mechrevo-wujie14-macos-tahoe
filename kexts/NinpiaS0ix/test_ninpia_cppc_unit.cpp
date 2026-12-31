/*
 * test_ninpia_cppc_unit.cpp — ASan+UBSan unit tests for NinpiaCppcPolicy.h.
 * SPDX-License-Identifier: MIT
 */
#include "NinpiaCppcPolicy.h"
#include <cassert>
#include <cstdio>

int main() {
    const uint64_t cap1 = (206ull << 24) | (145ull << 16) | (46ull << 8) | 15ull;
    NinpiaCppcCapFields f = ninpia_cppc_decode_cap1(cap1);
    assert(f.highest == 206 && f.nominal == 145 && f.lowest_nonlinear == 46 && f.lowest == 15);

    /* Initial request when max==0 seeds highest/lowest_nonlinear while preserving EPP */
    uint64_t initReq = ninpia_cppc_build_initial_req(0x80000000ull, cap1);
    assert((initReq & 0xFFu) == 206u);
    assert(((initReq >> 8) & 0xFFu) == 46u);
    assert(((initReq >> 24) & 0xFFu) == 128u);

    /* Existing non-zero max preserved verbatim */
    assert(ninpia_cppc_build_initial_req(0x40002EC0ull, cap1) == 0x40002EC0ull);

    /* Selective apply: keep max/min (-1), update EPP=192 */
    uint64_t r2 = ninpia_cppc_apply_req(initReq, cap1, -1, -1, 192);
    assert((r2 & 0xFFu) == 206u);
    assert(((r2 >> 8) & 0xFFu) == 46u);
    assert(((r2 >> 24) & 0xFFu) == 192u);

    /* Explicit cap + ownMin (0) */
    uint64_t r3 = ninpia_cppc_apply_req(r2, cap1, 152, 0, 136);
    assert((r3 & 0xFFu) == 152u);
    assert(((r3 >> 8) & 0xFFu) == 46u);
    assert(((r3 >> 24) & 0xFFu) == 136u);

    /* Bounds & ordering invariant: lowest <= min <= max <= highest */
    uint64_t rInv = ninpia_cppc_apply_req(r3, cap1, 80, 140, 192);
    assert((rInv & 0xFFu) == 80u);
    assert(((rInv >> 8) & 0xFFu) == 80u); /* min clamped down to max */
    uint64_t rLow = ninpia_cppc_apply_req(r3, cap1, 5, 1, 128);
    assert((rLow & 0xFFu) == 15u);        /* max clamped up to lowest */
    assert(((rLow >> 8) & 0xFFu) == 15u); /* min clamped up to lowest */
    uint64_t rHi = ninpia_cppc_apply_req(r3, cap1, 250, 220, 64);
    assert((rHi & 0xFFu) == 206u);        /* max clamped down to highest */
    assert(((rHi >> 8) & 0xFFu) == 206u); /* min clamped down to highest */

    /* Boost toggle */
    uint64_t hwcr = 0x1000ull;
    uint64_t dis = ninpia_cppc_toggle_boost(hwcr, 0);
    assert((dis & NINPIA_HWCR_CPB_DIS_BIT) != 0ull);
    assert(ninpia_cppc_toggle_boost(dis, 1) == hwcr);

    /* Effective clock MHz */
    assert(ninpia_cppc_eff_mhz(5000000ull, 4000000ull, 3800u) == 4750u);
    assert(ninpia_cppc_eff_mhz(0ull, 0ull, 3800u) == 0u);

    std::printf("PASS: test_ninpia_cppc_unit (CAP1 decode, init/apply REQ, CPB boost, APERF/MPERF)\n");
    return 0;
}
