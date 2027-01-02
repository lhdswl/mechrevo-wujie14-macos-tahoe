/*
 * test_s0ix_display_prop.cpp — 100,000-step randomized property-based tests for:
 *   Part A: ninpia_s0ix_fsm.h + NinpiaClpcPolicy.h S0i3 lid/GPE guards (100,000 steps + 100,000 GPE/lid tuples)
 *   Part B: NinpiaDisplayPolicies.hpp + NinpiaScaleTables.hpp (100,000 stateful display-pipe steps)
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "ninpia_s0ix_fsm.h"
#include "NinpiaClpcPolicy.h"
#include "NinpiaDisplayPolicies.hpp"
#include "NinpiaScaleTables.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

namespace {

struct Rng64 {
    uint64_t state;
    explicit Rng64(uint64_t seed) : state(seed ? seed : 0xD1B54A32D192ED03ull) {}
    uint64_t next() {
        uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return x * 0x2545F4914F6CDD1Dull;
    }
    uint64_t range(uint64_t n) { return (n > 0u) ? (next() % n) : 0ull; }
    bool chance(uint32_t num, uint32_t den) { return (next() % den) < num; }
};

uint64_t getSeed() {
    if (const char *env = std::getenv("NINPIA_STRESS_SEED")) {
        char *end = nullptr;
        uint64_t v = std::strtoull(env, &end, 0);
        if (end && end != env && v != 0ull) return v;
    }
    return 0xC0FFEE20270101ull;
}

#define PROP_CHECK(cond, fmt, ...)                                                                 \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "PROP FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
            std::abort();                                                                          \
        }                                                                                          \
    } while (0)

/* ---- Part A: 100,000-step ninpia_s0ix_fsm + S0i3 kernel GPE/lid property test ---- */
void runS0ixFsmPropertyTest(uint64_t seed) {
    Rng64 rng(seed ^ 0x5013501350135013ull);
    NinpiaS0ixFsm f;
    ninpia_s0ix_fsm_init(&f);

    uint64_t nowMs = 1000ull;
    int kernelSleeps = 0;
    /* Sticky Markov environment state so multi-tick debounce windows (lid_reopen_ticks>=2,
     * wrangler_awake_ticks>=3) are realistically exercised alongside noisy lid bounces. */
    unsigned long curLids = 0x81ul;
    int curWrPwr = 4;
    int curGpuSlp = 0;
    int curOtgLit = 0;

    uint64_t cntEnter = 0, cntResleep = 0, cntWillNot = 0, cntPoweredOn = 0;
    uint64_t cntPromote = 0, cntPromoteZeroStsLid = 0, cntStayDw = 0;
    uint64_t cntRecLid = 0, cntRecWrangler = 0, cntRecWillNot = 0, cntProbe = 0;

    static constexpr uint32_t kSteps = 100000u;
    for (uint32_t step = 0; step < kSteps; step++) {
        /* Monotonic clock with occasional same-ms or 500ms/2000ms jumps */
        nowMs += rng.chance(1, 10) ? 0ull : (rng.chance(4, 5) ? 500ull : 2000ull);
        const uint64_t ev = rng.range(100u);

        if (ev < 10u) {
            /* Enter sleep or DarkWake re-sleep (mirrors ninpias0ixd.c:965-985) */
            const unsigned long lids = rng.chance(1, 2) ? (rng.chance(1, 2) ? 0x00ul : 0x80ul)
                                                        : (rng.chance(1, 2) ? 0x01ul : 0x81ul);
            curLids = lids;
            curWrPwr = 0;
            curGpuSlp = 0;
            curOtgLit = 0;
            if (!f.in_s0i3_sleep) {
                ninpia_s0ix_fsm_enter_sleep(&f, kernelSleeps, lids, nowMs);
                PROP_CHECK(f.in_s0i3_sleep == 1, "step=%u: enter_sleep failed to set in_s0i3_sleep", step);
                PROP_CHECK(f.saw_lid_closed == (((lids & 1ul) == 0ul) ? 1 : 0),
                           "step=%u: enter_sleep saw_lid_closed mismatch", step);
                PROP_CHECK(f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0 && f.promote_active == 0,
                           "step=%u: enter_sleep dirty counters", step);
                cntEnter++;
            } else {
                /* DarkWake re-sleep via shared ninpia_s0ix_fsm_resleep() helper */
                const int prevSaw = f.saw_lid_closed;
                ninpia_s0ix_fsm_resleep(&f, kernelSleeps, lids, nowMs);
                PROP_CHECK(!prevSaw || f.saw_lid_closed == 1, "step=%u: resleep lost saw_lid_closed", step);
                PROP_CHECK(f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0 && f.promote_active == 0,
                           "step=%u: resleep dirty counters", step);
                cntResleep++;
            }
        } else if (ev < 15u) {
            const int wasIn = f.in_s0i3_sleep;
            const NinpiaS0ixAction act = ninpia_s0ix_fsm_on_will_not_sleep(&f);
            if (wasIn) {
                PROP_CHECK(act == NINPIA_S0IX_ACT_RECOVER_ABORTED, "step=%u: willNotSleep missed recover", step);
                PROP_CHECK(f.in_s0i3_sleep == 0 && f.saw_lid_closed == 0 &&
                           f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0 && f.promote_active == 0,
                           "step=%u: willNotSleep failed to reset FSM", step);
                cntRecWillNot++;
            } else {
                PROP_CHECK(act == NINPIA_S0IX_ACT_NONE, "step=%u: awake willNotSleep not idempotent", step);
            }
            cntWillNot++;
        } else if (ev < 20u) {
            const int wasIn = f.in_s0i3_sleep;
            const int rc = ninpia_s0ix_fsm_on_powered_on(&f);
            PROP_CHECK(rc == wasIn, "step=%u: on_powered_on rc=%d != wasIn=%d", step, rc, wasIn);
            PROP_CHECK(f.in_s0i3_sleep == 0 && f.saw_lid_closed == 0 &&
                       f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0 && f.promote_active == 0,
                       "step=%u: on_powered_on dirty state", step);
            if (rc) cntPoweredOn++;
        } else {
            /* Poll tick with sticky Markov transitions + occasional noisy glitches */
            if (f.in_s0i3_sleep && rng.chance(1, 7)) {
                kernelSleeps += 1 + static_cast<int>(rng.range(2u));
            }
            if (rng.chance(1, 8)) {
                curLids = rng.chance(1, 2) ? (rng.chance(1, 2) ? 0x00ul : 0x80ul)
                                           : (rng.chance(1, 2) ? 0x01ul : 0x81ul);
            }
            if (rng.chance(1, 8)) {
                curWrPwr = rng.chance(3, 5) ? static_cast<int>(3u + rng.range(2u)) : (static_cast<int>(rng.range(4u)) - 1);
            }
            if (rng.chance(1, 8)) curGpuSlp = rng.chance(1, 5) ? 1 : 0;
            if (rng.chance(1, 8)) curOtgLit = rng.chance(1, 5) ? 1 : 0;
            const int curSleeps = kernelSleeps;
            const unsigned long lids = curLids;
            const int gpuSlp = curGpuSlp;
            const int wrPwr = curWrPwr;
            const int otgLit = curOtgLit;
            const unsigned long w0 = rng.chance(1, 5) ? 0x4001ul : (rng.chance(1, 2) ? 0x4000ul : 0ul);
            const unsigned long pm1 = rng.chance(1, 5) ? 0x0100ul : 0ul;
            const unsigned long gpe0 = rng.chance(1, 5) ? (rng.chance(1, 2) ? 0x800ul : 0x008ul) : 0ul;

            const NinpiaS0ixFsm pre = f;
            const int probe = ninpia_s0ix_fsm_should_probe_otg0(&f, curSleeps, lids, gpuSlp, wrPwr, nowMs);

            /* Invariant 1 (bidirectional): exact OTG0 MMIO probe gating */
            const bool expectProbe =
                pre.in_s0i3_sleep && (curSleeps <= pre.prev_sleeps) && !gpuSlp &&
                ((lids & 1ul) != 0ul) && (nowMs >= pre.will_sleep_ms + 1000ull) &&
                (pre.saw_lid_closed || (wrPwr >= 3 && nowMs >= pre.will_sleep_ms + 2000ull));
            PROP_CHECK((probe != 0) == expectProbe,
                       "step=%u: OTG0 probe mismatch got=%d expect=%d", step, probe, expectProbe ? 1 : 0);
            if (probe) cntProbe++;

            const NinpiaS0ixAction act = ninpia_s0ix_fsm_on_poll_tick(
                &f, curSleeps, lids, gpuSlp, wrPwr, otgLit, w0, pm1, gpe0, nowMs);

            /* Invariant 2: Awake idempotency */
            if (!pre.in_s0i3_sleep) {
                PROP_CHECK(act == NINPIA_S0IX_ACT_NONE && f.in_s0i3_sleep == 0,
                           "step=%u: awake poll tick returned act=%d", step, act);
                continue;
            }

            /* Invariant 3: Never wake screen in backpack (lid closed) */
            if ((lids & 1ul) == 0ul) {
                PROP_CHECK(act != NINPIA_S0IX_ACT_PROMOTE_DARKWAKE && act != NINPIA_S0IX_ACT_RECOVER_ABORTED,
                           "step=%u: backpack screen wake act=%d with lids=0x%lx!", step, act, lids);
                PROP_CHECK(f.saw_lid_closed == 1 && f.lid_reopen_ticks == 0,
                           "step=%u: closed lid did not latch saw_lid_closed / clear lid_reopen_ticks", step);
            }

            /* Invariant 4: Post-S0i3 kernel sleep advancement branch */
            if (curSleeps > pre.prev_sleeps) {
                PROP_CHECK(f.prev_sleeps == curSleeps, "step=%u: prev_sleeps not advanced", step);
                PROP_CHECK(f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0,
                           "step=%u: debounce counters not cleared after sleep advance", step);
                const bool lidOpen = (lids & 1ul) != 0ul;
                const bool sawClosed = (pre.saw_lid_closed != 0) || !lidOpen;
                const bool lidOpened = sawClosed && lidOpen;
                const bool stsWake = ((w0 & 1ul) != 0ul) || ((pm1 & 0x100ul) != 0ul) || ((gpe0 & 0x808ul) != 0ul);
                if (lidOpen && (lidOpened || stsWake)) {
                    PROP_CHECK(act == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE && f.promote_active == 1,
                               "step=%u: failed to promote user/lid-reopen DarkWake!", step);
                    cntPromote++;
                    if (lidOpened && !stsWake) cntPromoteZeroStsLid++;
                } else {
                    PROP_CHECK(act == NINPIA_S0IX_ACT_STAY_DARKWAKE,
                               "step=%u: spurious DarkWake promotion!", step);
                    cntStayDw++;
                }
            } else {
                /* Pre-S0i3 darkwakelinger branch */
                if (gpuSlp || otgLit || nowMs < pre.will_sleep_ms + 1000ull) {
                    PROP_CHECK(act == NINPIA_S0IX_ACT_NONE &&
                               f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0,
                               "step=%u: darkwakelinger guard violated", step);
                } else if (act == NINPIA_S0IX_ACT_RECOVER_ABORTED) {
                    PROP_CHECK((lids & 1ul) != 0ul && !gpuSlp && !otgLit,
                               "step=%u: invalid aborted recovery preconditions", step);
                    PROP_CHECK(f.in_s0i3_sleep == 0 && f.saw_lid_closed == 0 &&
                               f.lid_reopen_ticks == 0 && f.wrangler_awake_ticks == 0 && f.promote_active == 0,
                               "step=%u: aborted recovery failed to reset state", step);
                    if (pre.saw_lid_closed && pre.lid_reopen_ticks == 1) cntRecLid++;
                    else cntRecWrangler++;
                } else {
                    PROP_CHECK(act == NINPIA_S0IX_ACT_NONE, "step=%u: unexpected pre-S0i3 act=%d", step, act);
                    PROP_CHECK(f.lid_reopen_ticks >= 0 && f.lid_reopen_ticks <= 1,
                               "step=%u: lid_reopen_ticks out of bounds (%d)", step, f.lid_reopen_ticks);
                    PROP_CHECK(f.wrangler_awake_ticks >= 0 && f.wrangler_awake_ticks <= 2,
                               "step=%u: wrangler_awake_ticks out of bounds (%d)", step, f.wrangler_awake_ticks);
                }
            }
        }
    }

    /* Coverage self-assertion: prove every branch & recovery path was heavily hit */
    PROP_CHECK(cntEnter > 500 && cntResleep > 500 && cntWillNot > 1000 && cntPromote > 500 && cntPromoteZeroStsLid > 200 &&
               cntStayDw > 500 && cntRecWillNot > 500 && cntRecLid > 200 && cntRecWrangler > 100 &&
               cntPoweredOn > 500 && cntProbe > 1000,
               "PartA low coverage: enter=%llu resleep=%llu prom=%llu promZero=%llu stay=%llu wn=%llu recLid=%llu recWr=%llu pwrOn=%llu probe=%llu",
               static_cast<unsigned long long>(cntEnter), static_cast<unsigned long long>(cntResleep),
               static_cast<unsigned long long>(cntPromote), static_cast<unsigned long long>(cntPromoteZeroStsLid),
               static_cast<unsigned long long>(cntStayDw), static_cast<unsigned long long>(cntRecWillNot),
               static_cast<unsigned long long>(cntRecLid), static_cast<unsigned long long>(cntRecWrangler),
               static_cast<unsigned long long>(cntPoweredOn), static_cast<unsigned long long>(cntProbe));

    /* 100,000 randomized tuples for kernel GPE wake-safety & lid-abort helpers */
    uint64_t gpeStrictCnt = 0, gpeFallbackCnt = 0, lidAbortCnt = 0;
    for (uint32_t i = 0; i < kSteps; i++) {
        const uint32_t savedGpe = static_cast<uint32_t>(rng.next());
        static constexpr uint32_t kMasks[6] = {0u, 0x4800u, 0x0800u, 0x4000u, 0xC908u, 0x00014800u};
        const uint32_t gpeMask = rng.chance(3, 4) ? kMasks[rng.range(6u)] : static_cast<uint32_t>(rng.next());
        const int gpeOnly = rng.chance(1, 2) ? 1 : 0;
        const int gpioWake = rng.chance(1, 2) ? static_cast<int>(rng.range(8u)) : 0;

        bool strict = false;
        const uint32_t eff = ninpia_s0ix_effective_gpe_en(savedGpe, gpeMask, gpeOnly, gpioWake, &strict);
        PROP_CHECK((eff & gpeMask) == gpeMask, "GPE: eff dropped requested gpeMask bits!");
        const bool isBare = (gpeMask & ~0x4800u) == 0u;
        if (isBare && gpioWake == 0) {
            PROP_CHECK(!strict && eff == (savedGpe | gpeMask),
                       "GPE WAKE-SAFETY VIOLATION: bare mask=0x%x gpio=0 stripped saved=0x%x -> eff=0x%x!",
                       gpeMask, savedGpe, eff);
        }
        if (gpeMask == 0u || gpeOnly == 0) {
            PROP_CHECK(!strict && eff == (savedGpe | gpeMask), "GPE: unexpected strict when mask=0 or gpeOnly=0");
        }
        if (strict) {
            PROP_CHECK(eff == gpeMask && gpeOnly != 0 && gpeMask != 0u && (!isBare || gpioWake != 0),
                       "GPE: strict invariant broken");
            gpeStrictCnt++;
        } else {
            PROP_CHECK(eff == (savedGpe | gpeMask), "GPE: non-strict did not OR-merge savedGpe");
            gpeFallbackCnt++;
        }

        const bool closedAtSleep = rng.chance(1, 2);
        const uint8_t ecByte = rng.chance(1, 8) ? 0xFFu : static_cast<uint8_t>(rng.next() & 0xFFu);
        const bool abortHalt = ninpia_s0ix_should_abort_halt_for_lid(closedAtSleep, ecByte);
        const bool expectAbort = closedAtSleep && (ecByte != 0xFFu) && ((ecByte & 1u) != 0u);
        PROP_CHECK(abortHalt == expectAbort, "LID-ABORT mismatch closed=%d ec=0x%02x got=%d",
                   closedAtSleep ? 1 : 0, ecByte, abortHalt ? 1 : 0);
        PROP_CHECK(!(ninpia_s0ix_is_ec_lid_closed(ecByte) && ninpia_s0ix_is_ec_lid_open(ecByte)),
                   "EC lid closed & open simultaneously!");
        if (ecByte == 0xFFu) {
            PROP_CHECK(!ninpia_s0ix_is_ec_lid_closed(ecByte) && !ninpia_s0ix_is_ec_lid_open(ecByte),
                       "EC 0xFF must be neither closed nor open");
        }
        if (abortHalt) lidAbortCnt++;
    }
    PROP_CHECK(gpeStrictCnt > 10000 && gpeFallbackCnt > 10000 && lidAbortCnt > 10000, "PartA kernel helper low coverage");

    std::printf("  [PASS] Part A: ninpia_s0ix_fsm + S0i3 GPE/Lid (%u steps + %u tuples; prom=%llu promZero=%llu recLid=%llu recWr=%llu gpeStrict=%llu gpeFb=%llu)\n",
                kSteps, kSteps, static_cast<unsigned long long>(cntPromote),
                static_cast<unsigned long long>(cntPromoteZeroStsLid),
                static_cast<unsigned long long>(cntRecLid),
                static_cast<unsigned long long>(cntRecWrangler),
                static_cast<unsigned long long>(gpeStrictCnt),
                static_cast<unsigned long long>(gpeFallbackCnt));
}

/* ---- Part B: 100,000-step stateful NinpiaDisplayPolicies + NinpiaScaleTables property test ---- */
void runDisplayPoliciesPropertyTest(uint64_t seed) {
    using namespace ninpia::display;
    using namespace ninpia::scale;

    Rng64 rng(seed ^ 0xD15A1AD15A1A0001ull);

    /* Stateful display-pipe environment across 4 heads */
    bool darkPower = false;
    bool stopping = false;
    bool shuttingDown = false;
    bool gpuSleeping = false;
    bool mmioSafe = true;
    int  wakeCurtain = kWakeCurtainOff;
    bool pendingReveal = false;
    bool modeSwitching = false;
    uint32_t modeEpoch = 1u;
    uint32_t panelW = 2880u, panelH = 1800u, nativeMilliHz = 120000u, modeMilliHz = 120000u;
    uint32_t liveW = 2880u, liveH = 1800u, baseVTotal = 1889u;
    uint64_t nowNs = 10000000000ull;
    uint64_t lastFlipNs = nowNs;
    uint64_t drrWakeGraceEndNs = 0ull;
    uint64_t blWakeGraceEndNs = 0ull;

    bool drrEnabled = true;
    bool vblRelaxEnabled = true;
    bool hwVblEnabled = true;
    bool kmdIhActive = true;
    bool psrEnabled = false;
    bool psrActive = false;
    bool psrTripped = false;
    bool asyncBusy = false;
    bool zcActive = true;
    bool zcVmReady = true;
    uint64_t liveVblSeq = 1u;
    uint64_t flipVblSeq = 1u;
    uint32_t consecTimeouts = 0u;

    /* 4-head x 5-slot ZC tables */
    ZcSlotMeta zcSlots[kZcMaxHeads][kZcMaxSlots]{};
    uint64_t lastFlippedVa[kZcMaxHeads]{};
    uint64_t earliestInuseVa[kZcMaxHeads]{};
    uint64_t zcTick = 1ull;

    /* DisplaySwapchainRing + exact std::deque reference oracle */
    DisplaySwapchainRing swapRing{};
    swapRing.clear();
    std::deque<uint32_t> swapOracle;

    /* Static 4-head disjointness check once up front */
    for (uint32_t a = 0; a < kZcTotalSlots; a++) {
        const uint64_t vaA = zcSlotVa(a);
        PROP_CHECK(vaA >= kZcVaBase && vaA + kZcSlotBytes <= kZcVaBase + kZcVaSpanBytes, "ZC slot out of span");
        for (uint32_t b = a + 1u; b < kZcTotalSlots; b++) {
            const uint64_t vaB = zcSlotVa(b);
            PROP_CHECK(vaA + kZcSlotBytes <= vaB || vaB + kZcSlotBytes <= vaA, "ZC slots %u and %u overlap!", a, b);
        }
    }

    uint64_t cntDrrDrop = 0, cntVblRelax = 0, cntHwVblArm = 0, cntZcEvict = 0, cntZcHit = 0;
    uint64_t cntSwapRecord = 0, cntModeSwitch = 0, cntBlonAllow = 0, cntDsclChecks = 0, cntOgamCsc = 0;

    static constexpr uint32_t kSteps = 100000u;
    for (uint32_t step = 0; step < kSteps; step++) {
        nowNs += 5000000ull + rng.range(300000000ull); /* +5..305 ms */
        const uint64_t ev = rng.range(100u);

        if (ev < 10u) {
            /* Power / S0i3 curtain / shutdown / wake transition */
            const uint32_t sub = static_cast<uint32_t>(rng.range(6u));
            if (sub == 0u) {
                const int prevCurtain = wakeCurtain;
                wakeCurtain = clampWakeCurtainMode(static_cast<int>(rng.range(4u)) - 1);
                const bool resetHw = shouldResetHwOnCurtainDrop(prevCurtain, wakeCurtain);
                PROP_CHECK(resetHw == ((wakeCurtain == kWakeCurtainOff) && (prevCurtain == kWakeCurtainFull)),
                           "step=%u: shouldResetHwOnCurtainDrop mismatch", step);
                PROP_CHECK(wakeCurtainBlocksBlon(wakeCurtain) == (wakeCurtain != kWakeCurtainOff),
                           "step=%u: wakeCurtainBlocksBlon mismatch", step);
                PROP_CHECK(wakeCurtainBlocksScanout(wakeCurtain) == (wakeCurtain == kWakeCurtainFull),
                           "step=%u: wakeCurtainBlocksScanout mismatch", step);
                PROP_CHECK(shouldArmDeflashReveal(wakeCurtain) == (wakeCurtain == kWakeCurtainOff),
                           "step=%u: shouldArmDeflashReveal mismatch", step);
                if (wakeCurtain == kWakeCurtainOff && prevCurtain != kWakeCurtainOff) {
                    drrWakeGraceEndNs = nowNs + kDrrWakeGraceNs;
                    blWakeGraceEndNs = nowNs + kBlWakeZeroGraceNs;
                }
            } else if (sub == 1u) {
                const bool wasDark = darkPower;
                darkPower = rng.chance(1, 3);
                gpuSleeping = darkPower && rng.chance(1, 2);
                const bool dirty = shouldDirtyZcOnWake(wasDark, zcActive, zcVmReady);
                if (!wasDark && zcActive && zcVmReady) {
                    PROP_CHECK(!dirty, "step=%u: redundant wake dirtied active VMID15!", step);
                }
                if (wasDark) {
                    PROP_CHECK(dirty, "step=%u: dark->awake failed to dirty ZC!", step);
                }
            } else if (sub == 2u) {
                shuttingDown = rng.chance(1, 8);
                stopping = rng.chance(1, 8);
                const bool allowBl = shouldRestoreBacklightAfterDark(shuttingDown, stopping);
                PROP_CHECK(allowBl == (!shuttingDown && !stopping),
                           "step=%u: Issue #15 backlight restore violated!", step);
            } else if (sub == 3u) {
                pendingReveal = rng.chance(1, 4);
                mmioSafe = rng.chance(9, 10);
                kmdIhActive = rng.chance(4, 5);
                hwVblEnabled = rng.chance(4, 5);
            } else if (sub == 4u) {
                drrEnabled = rng.chance(4, 5);
                vblRelaxEnabled = rng.chance(1, 2);
                psrEnabled = rng.chance(1, 5);
                psrTripped = rng.chance(1, 10);
            } else {
                const uint32_t spec = rng.chance(1, 3) ? kPowerMsgWillPowerOff
                                                       : (rng.chance(1, 2) ? kPowerMsgWillRestart : 0xe0000280u);
                const bool isSd = isShutdownPowerSpecifier(spec);
                PROP_CHECK(isSd == (spec == kPowerMsgWillPowerOff || spec == kPowerMsgWillRestart),
                           "step=%u: isShutdownPowerSpecifier mismatch", step);
            }
        } else if (ev < 20u) {
            /* Mode switch + DSCL0 scaler plan + universal mode table check (incl. 3:2 & toggle flags) */
            static constexpr uint32_t kPanels[5][3] = {
                {2880u, 1800u, 120000u},
                {2560u, 1600u, 165000u},
                {1920u, 1200u,  60000u},
                {1920u, 1080u, 144000u},
                {3000u, 2000u,  90000u}, /* 3:2 panel */
            };
            const uint32_t pi = static_cast<uint32_t>(rng.range(5u));
            panelW = kPanels[pi][0];
            panelH = kPanels[pi][1];
            nativeMilliHz = kPanels[pi][2];
            baseVTotal = panelH + 89u;
            const bool allowDual = rng.chance(4, 5);
            const bool allowScaled = rng.chance(4, 5);
            BuiltinModeSpec tbl[kMaxBuiltinModes]{};
            const uint32_t nModes = buildBuiltinModeTable(panelW, panelH, nativeMilliHz, true, allowDual, tbl, allowScaled);
            PROP_CHECK(nModes >= 1u && nModes <= kMaxBuiltinModes && tbl[0].isNative && tbl[0].isDefault,
                       "step=%u: invalid builtin mode table n=%u", step, nModes);
            if (!allowScaled) {
                PROP_CHECK(nModes == ((allowDual && nativeMilliHz >= 90000u) ? 2u : 1u),
                           "step=%u: allowScaled=false emitted extra modes (%u)", step, nModes);
            }
            const BuiltinModeSpec &chosen = tbl[rng.range(nModes)];
            modeSwitching = rng.chance(1, 4);
            modeEpoch++;
            liveW = chosen.w;
            liveH = chosen.h;
            modeMilliHz = chosen.refreshMilliHz;

            /* Verify DSCL0 plan, 33-phase unity filter conservation & drift detection */
            const DsclPlan dp = buildDsclPlan(liveW, liveH, panelW, panelH);
            PROP_CHECK(dp.valid, "step=%u: buildDsclPlan failed for mode table entry %ux%u -> %ux%u",
                       step, liveW, liveH, panelW, panelH);
            if (liveW == panelW && liveH == panelH) {
                PROP_CHECK(dp.bypass, "step=%u: native 1:1 mode not DSCL bypass", step);
            } else {
                PROP_CHECK(!dp.bypass, "step=%u: scaled mode falsely bypass", step);
                PROP_CHECK(!needsDsclReprogram(dp.viewportDim, dp.viewportDim, 0x101u,
                                               dp.hRatio, dp.hRatio, dp.vRatio, dp.vRatio,
                                               dp.tapCtrl, dp.tapCtrl, dp.recoutSize, dp.recoutSize,
                                               true, 0x16000000u, 0x16000000u),
                           "step=%u: matching DSCL0 regs falsely flagged reprogram", step);
                PROP_CHECK(needsDsclReprogram(dp.viewportDim, dp.viewportDim, 0x0u,
                                              dp.hRatio, dp.hRatio, dp.vRatio, dp.vRatio,
                                              dp.tapCtrl, dp.tapCtrl, dp.recoutSize, dp.recoutSize,
                                              false, 0u, 0u),
                           "step=%u: disabled DSCL0 missed reprogram", step);
                const uint32_t ph = static_cast<uint32_t>(rng.range(kDsclHalfPhases));
                const uint32_t h0 = dp.hCoefDwords[ph * 2u];
                const uint32_t h1 = dp.hCoefDwords[ph * 2u + 1u];
                const int32_t hSum = decodeSclTap(h0 & 0xFFFFu) + decodeSclTap(h0 >> 16) +
                                     decodeSclTap(h1 & 0xFFFFu) + decodeSclTap(h1 >> 16);
                PROP_CHECK(hSum == 4096, "step=%u: DSCL0 H tap sum=%d != 4096", step, hSum);
                const uint32_t v0 = dp.vCoefDwords[ph * 2u];
                const uint32_t v1 = dp.vCoefDwords[ph * 2u + 1u];
                const int32_t vSum = decodeSclTap(v0 & 0xFFFFu) + decodeSclTap(v0 >> 16) +
                                     decodeSclTap(v1 & 0xFFFFu) + decodeSclTap(v1 >> 16);
                PROP_CHECK(vSum == 4096 && decodeSclTap(v1 >> 16) == 0,
                           "step=%u: DSCL0 V tap sum=%d != 4096", step, vSum);
                cntDsclChecks++;
            }
            cntModeSwitch++;
        } else if (ev < 52u) {
            /* Zero-Copy VMID15 flip + slot selection + commit gate across all 4 heads */
            const uint32_t head = static_cast<uint32_t>(rng.range(kZcMaxHeads));
            const uint32_t globalBase = head * kZcMaxSlots;
            const uint32_t sw = rng.chance(4, 5) ? liveW : (liveW + 16u);
            const uint32_t sh = liveH;
            const uint32_t pitchPx = (sw + 63u) & ~63u;
            const uint32_t sbpr = rng.chance(9, 10) ? (pitchPx * 4u) : (sw * 4u + 4u);
            const uint64_t needBytes = (static_cast<uint64_t>(sh) * sbpr + 4095ull) & ~4095ull;
            const uint64_t allocBytes = rng.chance(9, 10) ? needBytes : (needBytes > 4096ull ? needBytes - 4096ull : 0ull);
            const uint32_t capEpoch = rng.chance(4, 5) ? modeEpoch : (modeEpoch - 1u);

            const bool canCommit = canCommitZcAfterPrepare(
                modeSwitching, capEpoch, modeEpoch, sw, sh, sbpr, allocBytes, liveW, liveH);
            if (modeSwitching || capEpoch != modeEpoch || sw != liveW || sh != liveH ||
                (sbpr & 255u) != 0u || allocBytes < needBytes || needBytes > kZcSlotBytes) {
                PROP_CHECK(!canCommit, "step=%u: canCommitZcAfterPrepare accepted stale/invalid surface!", step);
            } else {
                PROP_CHECK(canCommit, "step=%u: canCommitZcAfterPrepare rejected valid surface!", step);
            }

            if (canCommit) {
                const uint64_t pages = needBytes >> 12;
                const uint32_t sid = 1u + static_cast<uint32_t>(rng.range(12u));
                const uintptr_t tok = static_cast<uintptr_t>(0x10000u + (sid << 4) + (rng.chance(4, 5) ? 0u : 1u));

                /* Advance hardware EARLIEST_INUSE to randomly point at one of the head's slots or VMID0 */
                if (rng.chance(3, 4) && lastFlippedVa[head] != 0ull) {
                    const uint64_t va = lastFlippedVa[head];
                    const uint32_t lo = static_cast<uint32_t>(va & 0xFFFFFFFFu);
                    const uint32_t hi = (15u << 28) | static_cast<uint32_t>((va >> 32) & 0xFFFFu);
                    earliestInuseVa[head] = decodeEarliestInuseVa(lo, hi);
                    PROP_CHECK(earliestInuseVa[head] == va, "step=%u: decodeEarliestInuseVa mismatch", step);
                } else if (rng.chance(1, 3)) {
                    earliestInuseVa[head] = decodeEarliestInuseVa(0x00000000u, 0x00000080u); /* VMID 0 */
                    PROP_CHECK(earliestInuseVa[head] == 0ull, "step=%u: VMID0 decoded as non-zero!", step);
                }

                const ZcSlotChoice ch = pickZcSlot(
                    zcSlots[head], kZcMaxSlots, tok, sid, sw, sh, sbpr, pages,
                    earliestInuseVa[head], lastFlippedVa[head], globalBase);
                PROP_CHECK(ch.slot >= 0 && ch.slot < static_cast<int>(kZcMaxSlots),
                           "step=%u: pickZcSlot returned %d on 5-slot pool!", step, ch.slot);
                const uint64_t chosenBase = zcHeadSlotVa(head, static_cast<uint32_t>(ch.slot));
                const uint64_t chosenEnd = chosenBase + kZcSlotBytes;
                if (!ch.hit) {
                    /* CRITICAL SAFETY INVARIANT: miss/eviction MUST NEVER touch EARLIEST_INUSE or lastFlippedVa! */
                    PROP_CHECK(!(earliestInuseVa[head] >= chosenBase && earliestInuseVa[head] < chosenEnd),
                               "step=%u: pickZcSlot EVICTED active EARLIEST_INUSE slot %d on head %u!",
                               step, ch.slot, head);
                    PROP_CHECK(!(lastFlippedVa[head] >= chosenBase && lastFlippedVa[head] < chosenEnd),
                               "step=%u: pickZcSlot EVICTED active lastFlippedVa slot %d on head %u!",
                               step, ch.slot, head);
                    /* Verify exact LRU eviction order when all 5 slots were already occupied */
                    bool allValid = true;
                    for (uint32_t i = 0; i < kZcMaxSlots; i++) {
                        if (!zcSlots[head][i].valid) { allValid = false; break; }
                    }
                    if (allValid) {
                        for (uint32_t i = 0; i < kZcMaxSlots; i++) {
                            const uint64_t b = zcHeadSlotVa(head, i);
                            const bool prot = (earliestInuseVa[head] >= b && earliestInuseVa[head] < b + kZcSlotBytes) ||
                                              (lastFlippedVa[head] >= b && lastFlippedVa[head] < b + kZcSlotBytes);
                            if (!prot) {
                                PROP_CHECK(zcSlots[head][ch.slot].lastUseTick <= zcSlots[head][i].lastUseTick,
                                           "step=%u: pickZcSlot did not pick LRU slot!", step);
                            }
                        }
                    }
                    zcSlots[head][ch.slot] = {tok, sid, sw, sh, sbpr, pages, pages, ++zcTick, true};
                    cntZcEvict++;
                } else {
                    PROP_CHECK(zcSlots[head][ch.slot].valid && zcSlots[head][ch.slot].mdToken == tok &&
                               zcSlots[head][ch.slot].surfaceId == sid,
                               "step=%u: false ZC hit!", step);
                    zcSlots[head][ch.slot].lastUseTick = ++zcTick;
                    cntZcHit++;
                }
                /* Also check all-protected 2-slot edge -> MUST return -1 */
                if ((step & 255u) == 0u) {
                    ZcSlotMeta tiny[2]{
                        {1u, 1u, liveW, liveH, sbpr, pages, pages, 1ull, true},
                        {2u, 2u, liveW, liveH, sbpr, pages, pages, 2ull, true},
                    };
                    auto noSlot = pickZcSlot(tiny, 2u, 99u, 99u, liveW, liveH, sbpr, pages,
                                             zcSlotVa(0), zcSlotVa(1), 0u);
                    PROP_CHECK(noSlot.slot == -1 && !noSlot.hit, "step=%u: pickZcSlot evicted when all slots protected!", step);
                }
                lastFlippedVa[head] = chosenBase;
                lastFlipNs = nowNs;
            }
        } else if (ev < 68u) {
            /* WindowServer DisplaySwapchainRing vs Capture oracle check */
            if (rng.chance(1, 200)) {
                swapRing.clear();
                swapOracle.clear();
            } else {
                const uint32_t sid = rng.chance(1, 25) ? 0u : (1u + static_cast<uint32_t>(rng.range(64u)));
                const uint32_t prevSlot = swapRing.nextSlot;
                const bool wasPresent = std::find(swapOracle.begin(), swapOracle.end(), sid) != swapOracle.end();
                swapRing.record(sid);
                if (sid == 0u || wasPresent) {
                    PROP_CHECK(swapRing.nextSlot == prevSlot, "step=%u: duplicate/zero SID advanced nextSlot!", step);
                } else {
                    if (swapOracle.size() == kDisplaySwapRingCap) swapOracle.pop_front();
                    swapOracle.push_back(sid);
                    cntSwapRecord++;
                }
                /* Verify exact set equality between swapRing and swapOracle */
                PROP_CHECK(!swapRing.contains(0u), "step=%u: swapRing contains SID 0!", step);
                for (uint32_t q = 1u; q <= 64u; q++) {
                    const bool refHas = std::find(swapOracle.begin(), swapOracle.end(), q) != swapOracle.end();
                    PROP_CHECK(swapRing.contains(q) == refHas,
                               "step=%u: DisplaySwapchainRing diverged from FIFO oracle on sid=%u!", step, q);
                }
                /* Check classifySurfaceMarkStatus isolation for swapchain vs capture SID */
                const uint32_t probeSid = 1u + static_cast<uint32_t>(rng.range(80u)); /* 65..80 are capture-only */
                const bool isSwap = swapRing.contains(probeSid);
                const bool syncEn = rng.chance(9, 10);
                const uint32_t pend = rng.chance(1, 2) ? 1u : 0u;
                const int st = classifySurfaceMarkStatus(syncEn, probeSid, pend, isSwap);
                if (probeSid >= 65u) {
                    PROP_CHECK(st == kSurfMarkOk, "step=%u: capture SID %u misclassified as swapchain!", step, probeSid);
                }
                if (syncEn && pend == 1u && isSwap) {
                    PROP_CHECK(st == kSurfMarkDisplaySwapchain, "step=%u: live swapchain SID missed fast-path!", step);
                }
            }
        } else if (ev < 86u) {
            /* DRR + Idle VBL Relax + HW VBL + PSR1 + OTG Phase-Lock mutual exclusion & bounds */
            const uint64_t idleNs = (nowNs >= lastFlipNs) ? (nowNs - lastFlipNs) : 0ull;
            const bool suppressDrr = shouldSuppressDrrAutoDrop(wakeCurtain, nowNs, drrWakeGraceEndNs);
            if (wakeCurtain != kWakeCurtainOff || (drrWakeGraceEndNs != 0ull && nowNs < drrWakeGraceEndNs)) {
                PROP_CHECK(suppressDrr, "step=%u: DRR auto-drop not suppressed during curtain/grace!", step);
            }
            const DrrPlan dp = computeDrrPlan(drrEnabled, !suppressDrr, 0u, 48u,
                                              nativeMilliHz, modeMilliHz, baseVTotal, idleNs, 400u);
            PROP_CHECK(dp.vTotalMin == dp.vTotalMax && dp.vTotalMin >= baseVTotal &&
                       dp.vTotalMin <= baseVTotal * 3u && dp.effFrameNs > 0ull &&
                       dp.targetMilliHz <= nativeMilliHz,
                       "step=%u: DRR plan out of bounds", step);
            PROP_CHECK(dp.ctrlVal == (dp.drrActive ? kDrrCtrlEnable : kDrrCtrlBypass),
                       "step=%u: DRR ctrlVal mismatch", step);
            const bool drrDropped = dp.drrActive && (dp.targetMilliHz < modeMilliHz);
            if (drrDropped) {
                PROP_CHECK(!shouldUseStagedVbl(1, true, dp, modeMilliHz),
                           "step=%u: staged VBL not bypassed on DRR idle!", step);
                cntDrrDrop++;
            }

            asyncBusy = rng.chance(1, 5);
            const bool isPrimary = rng.chance(4, 5);
            const bool online = rng.chance(9, 10);
            const bool hasVblSlot = rng.chance(9, 10);
            const VblIdlePlan vp = evalIdleVblPeriodNs(
                vblRelaxEnabled, isPrimary, darkPower, stopping, wakeCurtain,
                drrEnabled, drrDropped, asyncBusy, idleNs, dp.effFrameNs);
            const bool expectRelax = vblRelaxEnabled && isPrimary && !darkPower && !stopping &&
                                     (wakeCurtain == kWakeCurtainOff) && drrEnabled && drrDropped &&
                                     !asyncBusy && (idleNs >= kVblIdleRelaxHoldNs) &&
                                     (dp.effFrameNs < kVblIdleRelaxPeriodNs);
            PROP_CHECK(vp.relaxed == expectRelax &&
                       vp.periodNs == (expectRelax ? kVblIdleRelaxPeriodNs : dp.effFrameNs),
                       "step=%u: VBL relaxation bidirectional mismatch!", step);
            if (vp.relaxed) cntVblRelax++;

            const uint32_t otg0Cntl = darkPower ? 0x0u : 0x11201u;
            const uint32_t dpg0Cntl = (wakeCurtain == kWakeCurtainFull) ? 0x1u : 0x0u;
            const bool pipeLive = isPipeLiveForScanout(mmioSafe, gpuSleeping, wakeCurtainBlocksScanout(wakeCurtain),
                                                       otg0Cntl, dpg0Cntl);
            const bool armHw = shouldArmHwVbl(hwVblEnabled, kmdIhActive, online, pipeLive,
                                              darkPower, stopping, wakeCurtain, vp.relaxed, hasVblSlot);
            const bool expectArmHw = hwVblEnabled && kmdIhActive && online && pipeLive &&
                                     !darkPower && !stopping && (wakeCurtain == kWakeCurtainOff) &&
                                     !vp.relaxed && hasVblSlot;
            PROP_CHECK(armHw == expectArmHw, "step=%u: shouldArmHwVbl bidirectional mismatch!", step);
            /* CRITICAL MUTUAL EXCLUSION: Battery 20 Hz vbl_relax MUST disarm HW VBL! */
            PROP_CHECK(!(armHw && vp.relaxed), "step=%u: HW VBL and 20Hz vbl_relax both active!", step);
            if (armHw) cntHwVblArm++;

            /* HW VBL stall watchdog & period selection */
            const uint64_t dtVbl = rng.range(kHwVblStaleNs * 2ull);
            const bool stalled = isHwVblStalled(armHw, nowNs, (nowNs > dtVbl) ? (nowNs - dtVbl) : 0ull);
            PROP_CHECK(stalled == (armHw && (nowNs > dtVbl) && (dtVbl > kHwVblStaleNs)),
                       "step=%u: isHwVblStalled mismatch!", step);
            PROP_CHECK(selectHwVblWatchdogNs(false) == kHwVblFirstProofNs &&
                       selectHwVblWatchdogNs(true) == kHwVblWatchdogNs,
                       "step=%u: selectHwVblWatchdogNs mismatch!", step);

            /* PSR1 policy check */
            const Psr1Action psrAct = evalPsr1Policy(
                psrEnabled, psrActive, psrTripped, true, darkPower, stopping,
                wakeCurtain, pendingReveal, pipeLive, drrDropped, asyncBusy, idleNs);
            if (psrAct == kPsr1Enter) {
                PROP_CHECK(psrEnabled && !psrTripped && !darkPower && !stopping &&
                           wakeCurtain == kWakeCurtainOff && !pendingReveal && pipeLive &&
                           !asyncBusy && drrDropped && idleNs >= kPsr1IdleEnterNs,
                           "step=%u: illegal PSR1 enter!", step);
                psrActive = true;
            } else if (psrAct == kPsr1Exit) {
                PROP_CHECK(psrActive, "step=%u: PSR1 exit when not active!", step);
                psrActive = false;
            }

            /* OTG phase-lock bounds + deadband stability check */
            const uint32_t vpos = rng.chance(1, 20) ? 0xFFFFu : static_cast<uint32_t>(rng.range(dp.vTotalMin + 10u));
            const uint32_t rawPos = rng.chance(1, 30) ? 0xFFFFFFFFu : ((0x100u << 16) | vpos);
            const uint64_t nextP = computeOtgPhaseLockNextPeriodNs(rawPos, dp.vTotalMin, dp.effFrameNs);
            const uint64_t minP = (dp.effFrameNs * 55ull) / 100ull;
            const uint64_t maxP = (dp.effFrameNs * 145ull) / 100ull;
            PROP_CHECK(nextP >= minP && nextP <= maxP, "step=%u: OTG phase-lock out of [55%%,145%%]!", step);
            uint32_t lockMax = dp.vTotalMin / 5u;
            if (lockMax < 240u) lockMax = 240u;
            if (lockMax > 450u) lockMax = 450u;
            if (rawPos != 0xFFFFFFFFu && dp.vTotalMin >= 500u && dp.vTotalMin <= 16384u &&
                vpos >= 96u && vpos <= lockMax) {
                PROP_CHECK(nextP == dp.effFrameNs, "step=%u: OTG phase-lock nudged inside deadband vpos=%u!", step, vpos);
            }

            /* Async Tx completion + bidirectional HW latch + HUBP settlement + bounded timeout */
            if (rng.chance(1, 2)) liveVblSeq++;
            const uint32_t flipCtrl = rng.chance(1, 2) ? 0x04100000u : 0x04100100u;
            const uint32_t fc0 = 100u;
            const uint32_t fc1 = rng.chance(1, 2) ? 101u : 100u;
            const bool latched = evalHwFlipLatched(pipeLive, lastFlippedVa[0], earliestInuseVa[0], flipCtrl, fc0, fc1);
            const bool expectLatched = !pipeLive ||
                ((lastFlippedVa[0] != 0ull)
                     ? ((earliestInuseVa[0] == lastFlippedVa[0]) || ((fc1 != fc0) && ((flipCtrl & kHubpFlipPendingMask) == 0u)))
                     : (fc1 != fc0));
            PROP_CHECK(latched == expectLatched, "step=%u: evalHwFlipLatched bidirectional mismatch!", step);
            const bool settled = isHubpFlipSettled(flipCtrl, fc0, fc1);
            PROP_CHECK(settled == (((flipCtrl & kHubpFlipPendingMask) == 0u) && (fc1 != fc0)),
                       "step=%u: isHubpFlipSettled mismatch!", step);
            const uint64_t txElapsed = rng.range(dp.effFrameNs * 3ull);
            const DisplayTxState txSt = evalDisplayTxComplete(
                darkPower, asyncBusy, true, flipVblSeq, liveVblSeq, txElapsed, dp.effFrameNs, latched);
            if (darkPower) PROP_CHECK(txSt == kTxDoneImmediate, "step=%u: darkPower did not complete immediately!", step);
            if (txSt == kTxDoneVsync) {
                PROP_CHECK(!darkPower && !asyncBusy && liveVblSeq != flipVblSeq && latched,
                           "step=%u: premature kTxDoneVsync!", step);
                flipVblSeq = liveVblSeq;
            }
            const bool skipP = shouldSkipPresentOnSurfTimeout(rng.chance(1, 2), zcActive, consecTimeouts);
            if (skipP) {
                PROP_CHECK(consecTimeouts < kMaxConsecutiveSurfSkips, "step=%u: unbounded surf skip!", step);
                consecTimeouts++;
            } else {
                consecTimeouts = 0u;
            }
        } else {
            /* BLON 4-reg gate + BL_PWM monotonicity + OGAM/CSC D65 + Issue #12 returnToHome */
            const uint32_t pwrseq = rng.chance(1, 2) ? 0x11u : (rng.chance(1, 2) ? 0x01u : 0xFFFFFFFFu);
            const uint32_t otg = rng.chance(1, 2) ? 0x1u : 0x0u;
            const uint32_t dp0 = rng.chance(1, 2) ? 0x1u : 0x0u;
            const uint32_t dpg = rng.chance(1, 3) ? 0x1u : 0x0u;
            const bool blOk = canEnablePanelBlon(pwrseq, otg, dp0, dpg, wakeCurtainBlocksBlon(wakeCurtain));
            const bool expectBlOk = !wakeCurtainBlocksBlon(wakeCurtain) && pwrseq != 0xFFFFFFFFu &&
                                    ((pwrseq & 0x10u) != 0u) && ((otg & 1u) != 0u) &&
                                    ((dp0 & 1u) != 0u) && ((dpg & 1u) == 0u);
            PROP_CHECK(blOk == expectBlOk, "step=%u: BLON 4-reg safety gate bidirectional mismatch!", step);
            if (blOk) cntBlonAllow++;

            /* Post-wake transient zero-brightness clobber guard (500ms grace window) */
            const bool isExpl = rng.chance(1, 3);
            const uint32_t blLvl = rng.chance(1, 2) ? 0u : (1u + static_cast<uint32_t>(rng.range(1024u)));
            const bool supZero = shouldSuppressZeroBrightness(
                isExpl, blLvl, darkPower, pendingReveal, nowNs, blWakeGraceEndNs);
            if (blLvl != 0u || isExpl) {
                PROP_CHECK(!supZero, "step=%u: explicit/non-zero brightness suppressed!", step);
            } else if (darkPower || pendingReveal || (blWakeGraceEndNs != 0ull && nowNs < blWakeGraceEndNs)) {
                PROP_CHECK(supZero, "step=%u: transient zero-brightness NOT suppressed during dark/reveal/grace!", step);
            } else {
                PROP_CHECK(!supZero, "step=%u: awake post-grace zero-brightness falsely suppressed!", step);
            }

            /* BL_PWM monotonicity + decodeBlPwmLevel round-trip */
            const uint32_t periodReg = (12u << 16) | 0x0FA0u;
            const uint32_t l1 = static_cast<uint32_t>(rng.range(1025u));
            const uint32_t l2 = l1 + static_cast<uint32_t>(rng.range(1025u - l1));
            const uint32_t d1 = computeBlPwmDuty(l1, periodReg);
            const uint32_t d2 = computeBlPwmDuty(l2, periodReg);
            PROP_CHECK(d1 <= d2 && d2 <= 0xFFFFu, "step=%u: BL_PWM non-monotonic l1=%u l2=%u", step, l1, l2);
            if (l1 >= 16u) {
                const uint32_t rt = decodeBlPwmLevel(0xC0000000u | d1, periodReg);
                const uint32_t diff = (rt > l1) ? (rt - l1) : (l1 - rt);
                PROP_CHECK(diff <= 1u, "step=%u: BL_PWM decode round-trip drift l1=%u rt=%u", step, l1, rt);
            }

            /* Issue #12: full 4-arg shouldReturnToHomeLinear + ZC VM/CTX15/Head init + pixel formats */
            const bool aZc = rng.chance(1, 2), aVmid = rng.chance(1, 2), aL1 = rng.chance(1, 2), aFmt = rng.chance(1, 2);
            PROP_CHECK(shouldReturnToHomeLinear(aZc, aVmid, aL1, aFmt) == (aZc || aVmid || aL1 || aFmt),
                       "step=%u: shouldReturnToHomeLinear mismatch!", step);
            PROP_CHECK(needsZcVmReinit(aZc, aVmid ? 0x8000u : 0x0u, 0x8000u) == (aZc || !aVmid),
                       "step=%u: needsZcVmReinit mismatch!", step);
            PROP_CHECK(needsZcCtx15Reinit(aZc, aVmid, 1u, 1u, 2u, 2u, 3u, 3u, aL1 ? 1u : 0u) == (!aZc || aVmid || aL1),
                       "step=%u: needsZcCtx15Reinit mismatch!", step);
            const uint32_t hIdx = static_cast<uint32_t>(rng.range(5u));
            const uint32_t cmask = static_cast<uint32_t>(rng.range(16u));
            PROP_CHECK(needsHeadZcInit(hIdx, cmask, 1u, aFmt ? 2u : 1u, aL1) ==
                           (hIdx < 4u && (aL1 || aFmt || ((cmask & (1u << hIdx)) == 0u))),
                       "step=%u: needsHeadZcInit mismatch!", step);

            /* 10-bit l10r narrowing & format gates */
            const uint32_t px10 = static_cast<uint32_t>(rng.next());
            const uint32_t n1 = narrowL10rPixel(px10);
            const uint64_t n2 = narrowL10rPair((static_cast<uint64_t>(px10) << 32) | px10);
            PROP_CHECK((n1 >> 24) == 0xFFu && n2 == ((static_cast<uint64_t>(n1) << 32) | n1),
                       "step=%u: narrowL10rPair/Pixel divergence!", step);
            PROP_CHECK(isPresentablePixelFormat(kPixelFormatBGRA) && isPresentablePixelFormat(kPixelFormatL10R) &&
                       isZcPixelFormat(kPixelFormatBGRA, false) && !isZcPixelFormat(kPixelFormatL10R, false) &&
                       isZcPixelFormat(kPixelFormatL10R, true) &&
                       dcnHwPixelFormatForIosurface(kPixelFormatL10R, true) == kDcnSurfPixFmtArgb2101010,
                       "step=%u: pixel format policy mismatch!", step);

            /* Geometry, isqrt64 exact floor-root property, refresh snap, VRAM, clamshell, WSAA, VSYNC sanitize */
            const uint64_t sqIn = rng.next() & 0xFFFFFFFFFFFFull;
            const uint64_t sqR = isqrt64(sqIn);
            PROP_CHECK(sqR * sqR <= sqIn && (sqR + 1ull) * (sqR + 1ull) > sqIn,
                       "step=%u: isqrt64(%llu) = %llu not exact floor sqrt!", step,
                       static_cast<unsigned long long>(sqIn), static_cast<unsigned long long>(sqR));
            const uint32_t vramMb = computeReportedVramMb(static_cast<uint64_t>(rng.range(9u)) << 30, 0);
            PROP_CHECK(vramMb >= 2048u, "step=%u: reported VRAM dropped below 2048 MB floor!", step);
            const uint32_t drrClamp = clampDrrIdleMs(static_cast<int>(rng.range(20000u)) - 500);
            PROP_CHECK(drrClamp >= kDrrIdleMinMs && drrClamp <= kDrrIdleMaxMs, "step=%u: clampDrrIdleMs OOB", step);
            PROP_CHECK(surfTableBucket(static_cast<uint32_t>(rng.next()), 256u) < 256u, "step=%u: surfTableBucket OOB", step);
            const uint32_t rawFc = static_cast<uint32_t>(rng.next());
            const uint32_t sanFc = sanitizeFlipControlForVsync(rawFc);
            PROP_CHECK(rawFc == 0xFFFFFFFFu ? (sanFc == 0xFFFFFFFFu) : ((sanFc & 1u) == 0u),
                       "step=%u: sanitizeFlipControlForVsync left bit0 set!", step);
            PROP_CHECK(computePanelOnlineForLid(aZc, aVmid) == !(aZc && aVmid), "step=%u: clamshell online mismatch", step);
            PROP_CHECK(isWsaaSleepValue(kWsaaSleep) && isWsaaActiveValue(kWsaaAccelerated) &&
                       isConnectionSyncOff(0x1u) && !isConnectionSyncOff(0x0u),
                       "step=%u: WSAA/sync helper mismatch", step);
            PROP_CHECK(shouldRescheduleVblOnDrrSnap(1000ull, 20000ull, 8333ull) &&
                       shouldRefreshSlowHwCache(500ull, 100ull, 250ull, true, false),
                       "step=%u: VBL snap / slow cache helper mismatch", step);
            if ((step % 100u) == 0u) {
                const auto gPanel = resolveBuiltinPanelGeometry(panelW, panelH, panelW * 4u, 32u, 0u, 0u);
                PROP_CHECK(gPanel.fromGop && gPanel.width == panelW && gPanel.height == panelH &&
                           gPanel.widthMm >= 100u && gPanel.heightMm >= 80u,
                           "step=%u: resolveBuiltinPanelGeometry mismatch", step);
                const uint32_t snapped = snapMeasuredRefreshMilliHz(12u, 100000000ull);
                PROP_CHECK(snapped == 120000u, "step=%u: snapMeasuredRefreshMilliHz mismatch", step);
                const uint64_t h0Off = resolveHead0VramOffset(0x400100000ull, 0x400000000ull, 0x10000000ull,
                                                              static_cast<uint64_t>(panelW) * panelH * 4ull);
                PROP_CHECK(h0Off == 0x100000ull || static_cast<uint64_t>(panelW) * panelH * 4ull + 0x100000ull > 0x02000000ull,
                           "step=%u: resolveHead0VramOffset unexpected", step);
            }

            /* CSC & OGAM invariants (with real extracted base gamma & bank alternation!) */
            const int preset = static_cast<int>(rng.range(6u)) - 1;
            const CscPlan cp = buildCscPlan(preset);
            PROP_CHECK(cp.valid && cp.preset >= 0 && cp.preset <= kCscPresetMax, "step=%u: bad CSC preset", step);
            PROP_CHECK(nextCscBankIsB(kCscModeCoefA << kCscModeCurShift) &&
                       !nextCscBankIsB(kCscModeCoefB << kCscModeCurShift),
                       "step=%u: nextCscBankIsB mismatch", step);
            if (cp.preset == kCscPresetSrgbCal || cp.preset == kCscPresetVivid12) {
                for (int r = 0; r < 3; r++) {
                    const int sum = static_cast<int16_t>(cp.coeff[r * 4]) +
                                    static_cast<int16_t>(cp.coeff[r * 4 + 1]) +
                                    static_cast<int16_t>(cp.coeff[r * 4 + 2]);
                    PROP_CHECK(sum == kCscS213Unity, "step=%u: CSC D65 white shift row=%d sum=%d", step, r, sum);
                }
            }
            if ((step % 50u) == 0u) {
                uint8_t ramp8[256];
                for (uint32_t k = 0; k < 256u; k++) ramp8[k] = static_cast<uint8_t>(k);
                uint32_t baseQ16[3][kGammaHwPoints + 1u]{};
                PROP_CHECK(extractBaseGammaQ16(1u, 256u, 8u, ramp8, baseQ16), "step=%u: extractBaseGammaQ16 failed", step);
                uint32_t sc[3]{};
                const uint32_t rgb = rng.chance(1, 5) ? 0u : static_cast<uint32_t>(rng.next() & 0xFFFFFFu);
                decodeRgb24Scales(rgb, sc);
                OgamPlan og{};
                fillComposedOgamPlan(og, sc[0], sc[1], sc[2], baseQ16, true);
                PROP_CHECK(og.valid && og.startXC12 == 0x17000u && og.endXC10 == 0x7C00u,
                           "step=%u: invalid OGAM plan", step);
                if (rgb == 0u || rgb == 0xFFFFFFu) {
                    PROP_CHECK(og.bypass && og.rgbEqual, "step=%u: identity OGAM not bypass+rgbEqual!", step);
                }
                /* Monotonic input ramp must produce non-decreasing encoded custom-float LUT */
                for (uint32_t ch = 0; ch < 3u; ch++) {
                    for (uint32_t k = 1u; k < kGammaHwPoints; k++) {
                        PROP_CHECK(og.lut[ch][k] >= og.lut[ch][k - 1u],
                                   "step=%u: OGAM LUT non-monotonic ch=%u k=%u", step, ch, k);
                    }
                }
                PROP_CHECK(nextOgamBankIsRamB(kGammaModeRamA << kGammaCtrlCurModeSh) &&
                           !nextOgamBankIsRamB((kGammaModeRamA << kGammaCtrlCurModeSh) | kGammaCtrlCurRamBBit),
                           "step=%u: nextOgamBankIsRamB mismatch", step);
                cntOgamCsc++;
            }
        }
    }

    PROP_CHECK(cntDrrDrop > 500 && cntVblRelax > 200 && cntHwVblArm > 500 && cntZcEvict > 500 &&
               cntZcHit > 500 && cntSwapRecord > 500 && cntModeSwitch > 1000 && cntBlonAllow > 500 &&
               cntDsclChecks > 500 && cntOgamCsc > 100,
               "PartB low coverage: drr=%llu relax=%llu hwvbl=%llu evict=%llu hit=%llu swap=%llu mode=%llu blon=%llu dscl=%llu ogam=%llu",
               static_cast<unsigned long long>(cntDrrDrop), static_cast<unsigned long long>(cntVblRelax),
               static_cast<unsigned long long>(cntHwVblArm), static_cast<unsigned long long>(cntZcEvict),
               static_cast<unsigned long long>(cntZcHit), static_cast<unsigned long long>(cntSwapRecord),
               static_cast<unsigned long long>(cntModeSwitch), static_cast<unsigned long long>(cntBlonAllow),
               static_cast<unsigned long long>(cntDsclChecks), static_cast<unsigned long long>(cntOgamCsc));

    std::printf("  [PASS] Part B: NinpiaDisplayPolicies + DSCL0 (%u steps; drrDrop=%llu vblRelax=%llu hwVbl=%llu zcHit=%llu zcEvict=%llu swapRec=%llu dscl=%llu)\n",
                kSteps, static_cast<unsigned long long>(cntDrrDrop),
                static_cast<unsigned long long>(cntVblRelax),
                static_cast<unsigned long long>(cntHwVblArm),
                static_cast<unsigned long long>(cntZcHit),
                static_cast<unsigned long long>(cntZcEvict),
                static_cast<unsigned long long>(cntSwapRecord),
                static_cast<unsigned long long>(cntDsclChecks));
}

} /* namespace */

int main() {
    const uint64_t seed = getSeed();
    std::printf("=== test_s0ix_display_prop (seed=0x%016llx) ===\n", static_cast<unsigned long long>(seed));
    runS0ixFsmPropertyTest(seed);
    runDisplayPoliciesPropertyTest(seed);
    std::printf("PASS: test_s0ix_display_prop (200,000+ randomized stateful property steps passed)\n");
    return 0;
}
