/*
 * test_bfs_model_checker.cpp — Exhaustive Bounded State-Space BFS Verifier & Reverse-BFS Liveness Prover:
 *   Model 1: S0i3 GPE wake-safety, split willSleep/edpsuspend lid-reopen race, clamshell commit abort,
 *            register-level onQuiesce/amdPmCPUHalt/onActive GPE0_EN restore, and ninpia_s0ix_fsm liveness.
 *   Model 2: GPUVM pendingRetire, dual-hub (GFXHUB + MMHUB) TLB sync, hostImported sync-retire,
 *            split lock-drop ENG17 concurrency interleaving, and wake-rebind (hadVcnOff=false) MMHUB flush.
 *   Includes `--self-test-mutants` proving non-vacuous detection across 13 mutants (S1..S6, G1..G4).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "ninpia_s0ix_fsm.h"
#include "NinpiaClpcPolicy.h"
#include "NinpiaKmdPolicies.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct ParentInfo {
    uint64_t    parentKey{0ull};
    const char *action{nullptr};
    bool        hasParent{false};
};

struct BfsResult {
    bool        ok{true};
    uint64_t    statesVisited{0ull};
    uint64_t    edgesExplored{0ull};
    std::string failReason;
    std::vector<std::string> counterexample;
};

void printTrace(const std::string &title, const BfsResult &r) {
    std::fprintf(stderr, "COUNTEREXAMPLE [%s]: %s (visited=%llu, trace len=%zu)\n",
                 title.c_str(), r.failReason.c_str(),
                 static_cast<unsigned long long>(r.statesVisited), r.counterexample.size());
    for (size_t i = 0; i < r.counterexample.size(); i++) {
        std::fprintf(stderr, "  [%zu] %s\n", i, r.counterexample[i].c_str());
    }
}

/* ============================================================================
 * MODEL 1: S0i3 GPE / Lid-Reopen / Split edpsuspend / Daemon-Kernel BFS
 * ============================================================================ */

enum S0ixPhase : uint8_t {
    kPhaseAwake          = 0u,
    kPhaseWillSleepEdp   = 1u, /* Between willSleep entry (init_lids + gLidClosedAtSleep) and edpsuspend done */
    kPhaseDarkWakeLinger = 2u, /* Post-edpsuspend, pre-kernel S0i3 commit */
    kPhasePreHalt        = 3u, /* onSleep + onQuiesce completed, right before amdPmCPUHalt */
    kPhaseInHalt         = 4u, /* Inside BSP halt loop with live GPE0_EN */
    kPhaseWakeDarkWake   = 5u, /* onActive + onWake completed, awaiting daemon poll / FullWake */
};

enum S0ixWakeSrc : uint8_t {
    kWakeNone   = 0u,
    kWakeLidSci = 1u,
    kWakePwrBtn = 2u,
    kWakeXhcUsb = 3u,
    kWakeRtc    = 4u,
};

enum S0ixMutant : uint8_t {
    kS0ixMutantNone              = 0u,
    kS0ixMutantBypassGpeSafe     = 1u, /* M1a: skip ninpia_s0ix_effective_gpe_en guard -> violates S1 */
    kS0ixMutantNoLidAbort        = 2u, /* M1b: skip ninpia_s0ix_should_abort_halt_for_lid -> violates S2 */
    kS0ixMutantNoLidPromote      = 3u, /* M1c: drop saw_lid_closed && lidOpen promotion -> violates S3 */
    kS0ixMutantDropInitLidEdp    = 4u, /* M1d (P0-7): pass only read_lid_state() post-edpsuspend -> violates S3 */
    kS0ixMutantLeakStrictGpe     = 5u, /* M1e: forget to restore savedHaltGpe after strict halt -> violates S5 */
    kS0ixMutantBreakDwlLidRecov  = 6u, /* M1f: disable DarkWakeLinger lid_reopen_ticks recovery -> violates S6 */
    kS0ixMutantDropLidAbortSync  = 7u, /* M1g (P0-8): omit ninpia_s0ix_fsm_observe_lid_aborts -> violates S3 */
};

struct S0ixGpeConfig {
    const char *name;
    uint32_t    savedGpe;
    uint32_t    gpeMask;
    int         gpeOnly;
    int         gpioWake;
};

static constexpr S0ixGpeConfig kS0ixConfigs[6] = {
    {"full-s0i3-gpio7",      0x00010800u, 0x0000C908u, 1, 7},
    {"bare-4800-gpio7",      0x00010800u, 0x00004800u, 1, 7},
    {"bare-4800-gpio0-safe", 0x00010800u, 0x00004800u, 1, 0},
    {"extra-c908-gpio0",     0x00010800u, 0x0000C908u, 1, 0},
    {"empty-mask-gpio7",     0x00010800u, 0x00000000u, 1, 7},
    {"or-merge-gpeonly0",    0x00010000u, 0x00004800u, 0, 0},
};

/* Compact 2-bit symbolic encoding of live GPE0_EN register values for non-tautological S5 tracking:
 *   0 = cfg.savedGpe, 1 = cfg.savedGpe | cfg.gpeMask (post-onQuiesce), 2 = cfg.gpeMask (strict), 3 = corrupted */
enum GpeRegCode : uint8_t {
    kGpeRegSaved    = 0u,
    kGpeRegQuiesced = 1u,
    kGpeRegStrict   = 2u,
    kGpeRegCorrupt  = 3u,
};

static inline uint32_t decodeGpeReg(const S0ixGpeConfig &cfg, uint8_t code) {
    if (code == kGpeRegSaved)    return cfg.savedGpe;
    if (code == kGpeRegQuiesced) return cfg.savedGpe | cfg.gpeMask;
    if (code == kGpeRegStrict)   return cfg.gpeMask;
    return 0xDEADBEEFu;
}

static inline uint8_t encodeGpeReg(const S0ixGpeConfig &cfg, uint32_t val) {
    if (val == cfg.savedGpe)                return kGpeRegSaved;
    if (val == (cfg.savedGpe | cfg.gpeMask)) return kGpeRegQuiesced;
    if (val == cfg.gpeMask)                 return kGpeRegStrict;
    return kGpeRegCorrupt;
}

struct S0ixState {
    uint8_t phase{kPhaseAwake};
    uint8_t lidPhys{1u};
    uint8_t initLidClosed{0u};      /* ninpias0ixd init_lids captured at willSleep entry */
    uint8_t lidClosedAtSleep{0u};   /* kernel gLidClosedAtSleep */
    uint8_t haltAbortedForLid{0u};
    uint8_t wakeSrc{kWakeNone};
    uint8_t kernelSleeps{0u};       /* 0..2 */
    uint8_t kernelLidAborts{0u};    /* 0..2 (debug.ninpia_s0ix_lid_reopen_aborts) */
    uint8_t gpeRegCode{kGpeRegSaved};
    uint8_t gpeStrictApplied{0u};
    uint8_t wranglerAwake{1u};
    uint8_t displayLit{1u};
    /* Exact ninpia_s0ix_fsm fields */
    uint8_t fsmInSleep{0u};
    uint8_t fsmPrevSleeps{0u};      /* 0..2 */
    uint8_t fsmPrevLidAborts{0u};   /* 0..2 */
    uint8_t fsmSawLidClosed{0u};
    uint8_t elapsedBucket{0u};      /* 0=<1s, 1=1..2s, 2=>=2s */
    uint8_t fsmLidReopenTicks{0u};  /* 0..2 */
    uint8_t fsmWranglerTicks{0u};   /* 0..3 */
    uint8_t fsmPromoteActive{0u};

    uint64_t pack() const {
        uint64_t k = 0ull;
        uint32_t sh = 0u;
        k |= (static_cast<uint64_t>(phase & 7u) << sh); sh += 3u;
        k |= (static_cast<uint64_t>(lidPhys & 1u) << sh++);
        k |= (static_cast<uint64_t>(initLidClosed & 1u) << sh++);
        k |= (static_cast<uint64_t>(lidClosedAtSleep & 1u) << sh++);
        k |= (static_cast<uint64_t>(haltAbortedForLid & 1u) << sh++);
        k |= (static_cast<uint64_t>(wakeSrc & 7u) << sh); sh += 3u;
        k |= (static_cast<uint64_t>(kernelSleeps & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(kernelLidAborts & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(gpeRegCode & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(gpeStrictApplied & 1u) << sh++);
        k |= (static_cast<uint64_t>(wranglerAwake & 1u) << sh++);
        k |= (static_cast<uint64_t>(displayLit & 1u) << sh++);
        k |= (static_cast<uint64_t>(fsmInSleep & 1u) << sh++);
        k |= (static_cast<uint64_t>(fsmPrevSleeps & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(fsmPrevLidAborts & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(fsmSawLidClosed & 1u) << sh++);
        k |= (static_cast<uint64_t>(elapsedBucket & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(fsmLidReopenTicks & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(fsmWranglerTicks & 3u) << sh); sh += 2u;
        k |= (static_cast<uint64_t>(fsmPromoteActive & 1u) << sh++);
        return k;
    }

    NinpiaS0ixFsm toFsm() const {
        NinpiaS0ixFsm f{};
        f.in_s0i3_sleep = fsmInSleep;
        f.prev_sleeps = fsmPrevSleeps;
        f.prev_lid_aborts = fsmPrevLidAborts;
        f.saw_lid_closed = fsmSawLidClosed;
        f.will_sleep_ms = 10000ull;
        f.lid_reopen_ticks = fsmLidReopenTicks;
        f.wrangler_awake_ticks = fsmWranglerTicks;
        f.promote_active = fsmPromoteActive;
        return f;
    }

    void fromFsm(const NinpiaS0ixFsm &f) {
        fsmInSleep = static_cast<uint8_t>(f.in_s0i3_sleep ? 1u : 0u);
        fsmPrevSleeps = static_cast<uint8_t>(f.prev_sleeps & 3u);
        fsmPrevLidAborts = static_cast<uint8_t>(f.prev_lid_aborts & 3u);
        fsmSawLidClosed = static_cast<uint8_t>(f.saw_lid_closed ? 1u : 0u);
        fsmLidReopenTicks = static_cast<uint8_t>(f.lid_reopen_ticks & 3u);
        fsmWranglerTicks = static_cast<uint8_t>(f.wrangler_awake_ticks & 3u);
        fsmPromoteActive = static_cast<uint8_t>(f.promote_active ? 1u : 0u);
    }

    uint64_t nowMs() const {
        if (elapsedBucket == 0u) return 10500ull;
        if (elapsedBucket == 1u) return 11500ull;
        return 12500ull;
    }

    std::string describe() const {
        char buf[280];
        std::snprintf(buf, sizeof(buf),
                      "ph=%u lid=%u initCl=%u kLidCl=%u lidAb=%u abCnt=%u/%u wsrc=%u slp=%u/%u gpe=%u/%u disp=%u wr=%u sawCl=%u el=%u lrt=%u wrt=%u prom=%u",
                      phase, lidPhys, initLidClosed, lidClosedAtSleep, haltAbortedForLid,
                      kernelLidAborts, fsmPrevLidAborts, wakeSrc,
                      kernelSleeps, fsmPrevSleeps, gpeRegCode, gpeStrictApplied, displayLit, wranglerAwake,
                      fsmSawLidClosed, elapsedBucket, fsmLidReopenTicks, fsmWranglerTicks, fsmPromoteActive);
        return std::string(buf);
    }
};

BfsResult runS0ixBfsForConfig(const S0ixGpeConfig &cfg, bool ecValid, S0ixMutant mutant) {
    BfsResult res;
    std::unordered_map<uint64_t, ParentInfo> parents;
    std::unordered_map<uint64_t, S0ixState> statesByKey;
    /* Strict automatic lid-open recovery edges ONLY (no fake free will_not_sleep / dw_wrangler_wake / manual pwrBtn) */
    std::unordered_map<uint64_t, std::vector<uint64_t>> revAutoRecoveryEdges;
    std::deque<S0ixState> q;

    auto buildTrace = [&](uint64_t endKey, const char *lastAct, const S0ixState &badSt) {
        std::vector<std::string> rev;
        rev.push_back(std::string(lastAct) + " -> " + badSt.describe());
        uint64_t cur = endKey;
        while (true) {
            auto it = parents.find(cur);
            if (it == parents.end() || !it->second.hasParent) {
                if (statesByKey.count(cur)) rev.push_back("INIT -> " + statesByKey[cur].describe());
                break;
            }
            rev.push_back(std::string(it->second.action) + " -> " + statesByKey[cur].describe());
            cur = it->second.parentKey;
        }
        res.counterexample.assign(rev.rbegin(), rev.rend());
    };

    for (uint8_t initLid = 0u; initLid <= 1u; initLid++) {
        S0ixState s{};
        s.phase = kPhaseAwake;
        s.lidPhys = initLid;
        s.wranglerAwake = initLid;
        s.displayLit = 1u;
        s.gpeRegCode = kGpeRegSaved;
        const uint64_t k = s.pack();
        if (!parents.count(k)) {
            parents[k] = {0ull, "INIT", false};
            statesByKey[k] = s;
            q.push_back(s);
        }
    }

    auto ecByteFor = [&](uint8_t lidPhys) -> uint8_t {
        if (!ecValid) return 0xFFu;
        return lidPhys ? 0x81u : 0x80u;
    };

    auto pushEdge = [&](const S0ixState &src, const S0ixState &dst, const char *act, bool isAutoRecovery) {
        res.edgesExplored++;
        const uint64_t sk = src.pack();
        const uint64_t dk = dst.pack();
        if (isAutoRecovery) {
            revAutoRecoveryEdges[dk].push_back(sk);
        }
        if (!parents.count(dk)) {
            parents[dk] = {sk, act, true};
            statesByKey[dk] = dst;
            q.push_back(dst);
        }
    };

    const uint32_t gpeAddedMask = cfg.gpeMask & ~cfg.savedGpe;

    while (!q.empty()) {
        const S0ixState s = q.front();
        q.pop_front();
        res.statesVisited++;
        const uint64_t sk = s.pack();

        /* 1. Physical lid transitions in ANY phase (including mid-edpsuspend!) */
        if (s.lidPhys == 0u) {
            S0ixState n = s;
            n.lidPhys = 1u;
            pushEdge(s, n, "lid_open", false);
        } else {
            S0ixState n = s;
            n.lidPhys = 0u;
            n.wranglerAwake = 0u;
            pushEdge(s, n, "lid_close", false);
        }

        /* 2a. AWAKE -> WILL_SLEEP_EDP (willSleep entry: kernel latches gLidClosedAtSleep, daemon saves init_lids) */
        if (s.phase == kPhaseAwake && s.kernelSleeps < 2u) {
            S0ixState n = s;
            n.phase = kPhaseWillSleepEdp;
            n.displayLit = 0u;
            n.wranglerAwake = 0u;
            n.haltAbortedForLid = 0u;
            n.wakeSrc = kWakeNone;
            n.elapsedBucket = 0u;
            n.initLidClosed = (s.lidPhys == 0u) ? 1u : 0u;
            n.lidClosedAtSleep = ninpia_s0ix_is_ec_lid_closed(ecByteFor(s.lidPhys)) ? 1u : 0u;
            pushEdge(s, n, "will_sleep_entry", false);
        }

        /* 2b. WILL_SLEEP_EDP -> DARKWAKELINGER (edpsuspend completes -> ninpia_s0ix_fsm_enter_sleep!) */
        if (s.phase == kPhaseWillSleepEdp) {
            S0ixState n = s;
            n.phase = kPhaseDarkWakeLinger;
            const unsigned long initLids = s.initLidClosed ? 0x80ul : 0x81ul;
            const unsigned long curLids = s.lidPhys ? 0x81ul : 0x80ul;
            /* Fixed ninpias0ixd.c (P0-7) passes (initLids & curLids); Mutant M1d passes only curLids */
            const unsigned long passLids = (mutant == kS0ixMutantDropInitLidEdp) ? curLids : (initLids & curLids);
            NinpiaS0ixFsm f = n.toFsm();
            ninpia_s0ix_fsm_enter_sleep(&f, n.kernelSleeps, passLids, 10000ull);
            ninpia_s0ix_fsm_set_lid_aborts(&f, n.kernelLidAborts);
            n.fromFsm(f);
            pushEdge(s, n, "edpsuspend_done", s.lidPhys == 1u);
        }

        /* 3. DARKWAKELINGER transitions */
        if (s.phase == kPhaseDarkWakeLinger) {
            if (s.elapsedBucket < 2u) {
                S0ixState n = s;
                n.elapsedBucket = static_cast<uint8_t>(s.elapsedBucket + 1u);
                pushEdge(s, n, "time_advance", s.lidPhys == 1u);
            }
            if (s.lidPhys == 1u && s.wranglerAwake == 0u) {
                S0ixState n = s;
                n.wranglerAwake = 1u;
                /* Not auto-recovery (requires user HID action) */
                pushEdge(s, n, "wrangler_wake", false);
            }
            /* kIOMessageSystemWillNotSleep (macOS optional abort — NOT counted as auto-recovery for S6!) */
            {
                S0ixState n = s;
                NinpiaS0ixFsm f = n.toFsm();
                const NinpiaS0ixAction act = ninpia_s0ix_fsm_on_will_not_sleep(&f);
                if (act != NINPIA_S0IX_ACT_RECOVER_ABORTED) {
                    res.ok = false;
                    res.failReason = "WillNotSleep failed to return RECOVER_ABORTED during DarkWakeLinger";
                    buildTrace(sk, "will_not_sleep", n);
                    return res;
                }
                n.fromFsm(f);
                n.phase = kPhaseAwake;
                n.displayLit = 1u;
                n.initLidClosed = 0u;
                n.lidClosedAtSleep = 0u;
                n.haltAbortedForLid = 0u;
                n.wranglerAwake = n.lidPhys;
                pushEdge(s, n, "will_not_sleep", false);
            }
            /* Daemon 500ms poll tick during DarkWakeLinger */
            {
                S0ixState n = s;
                NinpiaS0ixFsm f = n.toFsm();
                const unsigned long lids = s.lidPhys ? 0x81ul : 0x80ul;
                const int wrPwr = s.wranglerAwake ? 4 : 0;
                const int probe = ninpia_s0ix_fsm_should_probe_otg0(&f, s.kernelSleeps, lids, 0, wrPwr, s.nowMs());
                if (s.lidPhys == 0u && probe != 0) {
                    res.ok = false;
                    res.failReason = "S4 violation: probed OTG0 MMIO while lid closed!";
                    buildTrace(sk, "poll_dwl", n);
                    return res;
                }
                NinpiaS0ixAction act = ninpia_s0ix_fsm_on_poll_tick(
                    &f, s.kernelSleeps, lids, 0, wrPwr, 0, 0ul, 0ul, 0ul, s.nowMs());
                if (mutant == kS0ixMutantBreakDwlLidRecov &&
                    act == NINPIA_S0IX_ACT_RECOVER_ABORTED && s.fsmSawLidClosed && !s.wranglerAwake) {
                    /* Mutant M1f: suppress lid_reopen_ticks recovery in DarkWakeLinger */
                    f = s.toFsm();
                    act = NINPIA_S0IX_ACT_NONE;
                }
                n.fromFsm(f);
                if (s.lidPhys == 0u && (act == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE || act == NINPIA_S0IX_ACT_RECOVER_ABORTED)) {
                    res.ok = false;
                    res.failReason = "S4 violation: woke screen in backpack during DarkWakeLinger!";
                    buildTrace(sk, "poll_dwl", n);
                    return res;
                }
                if (act == NINPIA_S0IX_ACT_RECOVER_ABORTED) {
                    n.phase = kPhaseAwake;
                    n.displayLit = 1u;
                    n.initLidClosed = 0u;
                    n.lidClosedAtSleep = 0u;
                }
                pushEdge(s, n, "poll_dwl", s.lidPhys == 1u);
            }
            /* Kernel sleep commit (setPowerState(0) + onSleep + onQuiesce -> PRE_HALT) */
            if (s.kernelSleeps < 2u) {
                S0ixState n = s;
                n.phase = kPhasePreHalt;
                n.kernelSleeps = static_cast<uint8_t>(s.kernelSleeps + 1u);
                /* Mirrors NinpiaS0ix.cpp:2094: setPowerState(0) also latches lidClosedAtSleep if lid closed late */
                if (ninpia_s0ix_is_ec_lid_closed(ecByteFor(s.lidPhys)))
                    n.lidClosedAtSleep = 1u;
                const uint32_t gpeNow = decodeGpeReg(cfg, s.gpeRegCode);
                n.gpeRegCode = encodeGpeReg(cfg, gpeNow | gpeAddedMask);
                pushEdge(s, n, "on_quiesce", false);
            }
        }

        /* 4. KERNEL_PRE_HALT -> pre-halt lid abort OR KERNEL_IN_HALT (also check GPU-sleeping poll safety) */
        if (s.phase == kPhasePreHalt) {
            /* Daemon poll while GPU sleeping must never probe OTG0 or trigger aborted recovery */
            {
                NinpiaS0ixFsm f = s.toFsm();
                const unsigned long lids = s.lidPhys ? 0x81ul : 0x80ul;
                if (ninpia_s0ix_fsm_should_probe_otg0(&f, s.fsmPrevSleeps, lids, 1, 4, s.nowMs()) != 0 ||
                    ninpia_s0ix_fsm_on_poll_tick(&f, s.fsmPrevSleeps, lids, 1, 4, 0, 0, 0, 0, s.nowMs()) ==
                        NINPIA_S0IX_ACT_RECOVER_ABORTED) {
                    res.ok = false;
                    res.failReason = "S4 violation: probed OTG0 or recovered while GPU sleeping!";
                    buildTrace(sk, "poll_gpu_sleeping", s);
                    return res;
                }
            }

            const uint8_t ecNow = ecByteFor(s.lidPhys);
            const bool abortPre = (mutant == kS0ixMutantNoLidAbort)
                                      ? false
                                      : ninpia_s0ix_should_abort_halt_for_lid(s.lidClosedAtSleep != 0u, ecNow);
            if (abortPre) {
                /* Pre-halt abort -> onActive strips gpeAddedMask -> verify exact savedGpe register (S5) */
                const uint32_t gpeAfterActive = decodeGpeReg(cfg, s.gpeRegCode) & ~gpeAddedMask;
                if (gpeAfterActive != cfg.savedGpe) {
                    res.ok = false;
                    res.failReason = "S5 violation: onActive failed to restore GPE0_EN after pre-halt abort!";
                    buildTrace(sk, "pre_halt_abort", s);
                    return res;
                }
                S0ixState n = s;
                n.phase = kPhaseWakeDarkWake;
                n.haltAbortedForLid = 1u;
                if (n.kernelLidAborts < 2u) n.kernelLidAborts++;
                n.wakeSrc = kWakeNone;
                n.lidClosedAtSleep = 0u;
                n.gpeRegCode = encodeGpeReg(cfg, gpeAfterActive);
                n.gpeStrictApplied = 0u;
                pushEdge(s, n, "pre_halt_lid_abort", s.lidPhys == 1u);
            } else {
                if (s.lidClosedAtSleep != 0u && ecValid && s.lidPhys == 1u) {
                    res.ok = false;
                    res.failReason = "S2 violation: entered KERNEL_IN_HALT with clamshell lid already open!";
                    buildTrace(sk, "enter_halt", s);
                    return res;
                }
                const uint32_t savedHaltGpe = decodeGpeReg(cfg, s.gpeRegCode);
                bool strictApplied = false;
                uint32_t effGpe = 0u;
                if (mutant == kS0ixMutantBypassGpeSafe) {
                    strictApplied = (cfg.gpeOnly != 0 && cfg.gpeMask != 0u);
                    effGpe = strictApplied ? cfg.gpeMask : (savedHaltGpe | cfg.gpeMask);
                } else {
                    effGpe = ninpia_s0ix_effective_gpe_en(
                        savedHaltGpe, cfg.gpeMask, cfg.gpeOnly, cfg.gpioWake, &strictApplied);
                }
                const bool bareMask = (cfg.gpeMask & ~0x4800u) == 0u;
                if (bareMask && cfg.gpioWake == 0 && (effGpe & cfg.savedGpe) != cfg.savedGpe) {
                    res.ok = false;
                    res.failReason = "S1 violation: bare gpe_mask + gpio_wake=0 stripped saved XHC/USB wake GPEs!";
                    buildTrace(sk, "enter_halt_gpe", s);
                    return res;
                }
                if (effGpe == 0u && cfg.gpioWake == 0) {
                    res.ok = false;
                    res.failReason = "S1 violation: entered KERNEL_IN_HALT with zero wake sources!";
                    buildTrace(sk, "enter_halt_gpe", s);
                    return res;
                }
                S0ixState n = s;
                n.phase = kPhaseInHalt;
                n.gpeRegCode = encodeGpeReg(cfg, effGpe);
                n.gpeStrictApplied = strictApplied ? 1u : 0u;
                /* PreHalt is a transient kernel state directly preceding amdPmCPUHalt (never rests);
                 * on_quiesce (DarkWakeLinger->PreHalt) stays false so DarkWakeLinger cannot borrow halt wake. */
                pushEdge(s, n, "enter_halt", s.lidPhys == 1u);
            }
        }

        /* 5. KERNEL_IN_HALT -> wake transitions with genuine register-level GPE0_EN restore check (S5) */
        if (s.phase == kPhaseInHalt) {
            const uint32_t liveGpe = decodeGpeReg(cfg, s.gpeRegCode);
            const uint32_t savedHaltGpe = cfg.savedGpe | cfg.gpeMask;
            /* amdPmCPUHalt exit: restore savedHaltGpe if strictApplied (omitted under Mutant M1e!) */
            uint32_t gpeAfterHalt = liveGpe;
            if (s.gpeStrictApplied && mutant != kS0ixMutantLeakStrictGpe) {
                gpeAfterHalt = savedHaltGpe;
            }
            /* onActive: strip gpeAddedMask */
            const uint32_t gpeAfterActive = gpeAfterHalt & ~gpeAddedMask;
            if (gpeAfterActive != cfg.savedGpe) {
                res.ok = false;
                res.failReason = "S5 violation: GPE0_EN register drifted after halt+onActive exit!";
                buildTrace(sk, "halt_exit_gpe", s);
                return res;
            }

            auto emitWake = [&](S0ixWakeSrc wsrc, bool lidAb, const char *act, bool isAutoRec) {
                S0ixState n = s;
                n.phase = kPhaseWakeDarkWake;
                n.wakeSrc = wsrc;
                n.haltAbortedForLid = lidAb ? 1u : 0u;
                if (lidAb && n.kernelLidAborts < 2u) n.kernelLidAborts++;
                n.lidClosedAtSleep = 0u;
                n.gpeRegCode = encodeGpeReg(cfg, gpeAfterActive);
                n.gpeStrictApplied = 0u;
                pushEdge(s, n, act, isAutoRec);
            };

            const uint8_t ecNow = ecByteFor(s.lidPhys);
            if (mutant != kS0ixMutantNoLidAbort &&
                ninpia_s0ix_should_abort_halt_for_lid(s.lidClosedAtSleep != 0u, ecNow)) {
                emitWake(kWakeNone, true, "halt_lid_abort", s.lidPhys == 1u);
            }
            if ((liveGpe & 0x4800u) != 0u && s.lidPhys == 1u) {
                emitWake(kWakeLidSci, false, "wake_lid_sci", true);
            }
            if (cfg.gpioWake != 0) {
                emitWake(kWakePwrBtn, false, "wake_pwr_btn", false);
            }
            if ((liveGpe & 0x10000u) != 0u) {
                emitWake(kWakeXhcUsb, false, "wake_xhc_usb", false);
            }
            emitWake(kWakeRtc, false, "wake_dark_noise", false);
        }

        /* 6. KERNEL_WAKE_DARKWAKE -> daemon poll, HasPoweredOn, or DarkWake re-sleep */
        if (s.phase == kPhaseWakeDarkWake) {
            {
                S0ixState n = s;
                NinpiaS0ixFsm f = n.toFsm();
                const unsigned long lids = s.lidPhys ? 0x81ul : 0x80ul;
                const unsigned long w0 = (s.wakeSrc == kWakePwrBtn) ? 0x4001ul : 0ul;
                const unsigned long pm1 = (s.wakeSrc == kWakePwrBtn) ? 0x0100ul : 0ul;
                const unsigned long gpe0 = (s.wakeSrc == kWakeLidSci) ? 0x0800ul : 0ul;
                const int wrPwr = s.wranglerAwake ? 4 : 0;

                const int probe = ninpia_s0ix_fsm_should_probe_otg0(&f, s.kernelSleeps, lids, 0, wrPwr, s.nowMs());
                if (s.lidPhys == 0u && probe != 0) {
                    res.ok = false;
                    res.failReason = "S4 violation: OTG0 probed during DarkWake while lid closed!";
                    buildTrace(sk, "poll_wake", n);
                    return res;
                }

                NinpiaS0ixAction act = NINPIA_S0IX_ACT_NONE;
                if (s.kernelSleeps > f.prev_sleeps && mutant != kS0ixMutantDropLidAbortSync) {
                    ninpia_s0ix_fsm_observe_lid_aborts(&f, s.kernelLidAborts);
                }
                if (mutant == kS0ixMutantNoLidPromote && s.kernelSleeps > f.prev_sleeps) {
                    f.prev_sleeps = s.kernelSleeps;
                    f.lid_reopen_ticks = 0;
                    f.wrangler_awake_ticks = 0;
                    const int userWake = ((w0 & 1ul) != 0ul) || ((pm1 & 0x100ul) != 0ul) || ((gpe0 & 0x808ul) != 0ul);
                    if (userWake && (lids & 1ul) != 0ul) {
                        f.promote_active = 1;
                        act = NINPIA_S0IX_ACT_PROMOTE_DARKWAKE;
                    } else {
                        act = NINPIA_S0IX_ACT_STAY_DARKWAKE;
                    }
                } else {
                    act = ninpia_s0ix_fsm_on_poll_tick(
                        &f, s.kernelSleeps, lids, 0, wrPwr, 0, w0, pm1, gpe0, s.nowMs());
                }
                n.fromFsm(f);

                if (s.lidPhys == 0u && (act == NINPIA_S0IX_ACT_PROMOTE_DARKWAKE || act == NINPIA_S0IX_ACT_RECOVER_ABORTED)) {
                    res.ok = false;
                    res.failReason = "S4 violation: promoted/recovered screen while lid closed in DarkWake!";
                    buildTrace(sk, "poll_wake", n);
                    return res;
                }
                if (s.haltAbortedForLid != 0u && s.lidPhys == 1u && s.kernelSleeps > s.fsmPrevSleeps &&
                    act != NINPIA_S0IX_ACT_PROMOTE_DARKWAKE) {
                    res.ok = false;
                    res.failReason = "S3 violation: lid-reopen sleep-commit abort did NOT immediately promote DarkWake!";
                    buildTrace(sk, "poll_wake_lid_abort", n);
                    return res;
                }
                if (act == NINPIA_S0IX_ACT_RECOVER_ABORTED) {
                    n.phase = kPhaseAwake;
                    n.displayLit = 1u;
                    n.initLidClosed = 0u;
                    n.haltAbortedForLid = 0u;
                }
                pushEdge(s, n, "poll_wake", s.lidPhys == 1u);
            }
            if (s.fsmPromoteActive != 0u) {
                S0ixState n = s;
                NinpiaS0ixFsm f = n.toFsm();
                const int rc = ninpia_s0ix_fsm_on_powered_on(&f);
                if (rc != 1) {
                    res.ok = false;
                    res.failReason = "HasPoweredOn after PROMOTE_DARKWAKE did not trigger recovery!";
                    buildTrace(sk, "powered_on", n);
                    return res;
                }
                n.fromFsm(f);
                n.phase = kPhaseAwake;
                n.displayLit = 1u;
                n.initLidClosed = 0u;
                n.haltAbortedForLid = 0u;
                n.wranglerAwake = n.lidPhys;
                pushEdge(s, n, "powered_on", s.lidPhys == 1u);
            }
            if (s.fsmPromoteActive == 0u && s.lidPhys == 0u && s.kernelSleeps < 2u &&
                s.fsmPrevSleeps == s.kernelSleeps) {
                S0ixState n = s;
                n.phase = kPhaseDarkWakeLinger;
                n.elapsedBucket = 0u;
                NinpiaS0ixFsm f = n.toFsm();
                ninpia_s0ix_fsm_resleep(&f, s.kernelSleeps, 0x80ul, 10000ull);
                ninpia_s0ix_fsm_set_lid_aborts(&f, s.kernelLidAborts);
                n.fromFsm(f);
                n.lidClosedAtSleep = ninpia_s0ix_is_ec_lid_closed(ecByteFor(0u)) ? 1u : 0u;
                n.haltAbortedForLid = 0u;
                n.wakeSrc = kWakeNone;
                pushEdge(s, n, "darkwake_resleep", false);
            }
            if (s.lidPhys == 1u && s.elapsedBucket < 2u) {
                S0ixState n = s;
                n.elapsedBucket = static_cast<uint8_t>(s.elapsedBucket + 1u);
                pushEdge(s, n, "dw_time_advance", true);
            }
        }
    }

    /* S6 (Tight Reverse-BFS Liveness): Using ONLY automatic lid-open recovery edges (zero free
     * will_not_sleep / dw_wrangler_wake / manual power-button rescues!), prove that EVERY reachable
     * lid-open dark state where the user opened a closed lid OR woke Wrangler OR promoted DarkWake
     * automatically recovers to AWAKE + displayLit==1! */
    std::unordered_set<uint64_t> canAutoRecover;
    std::deque<uint64_t> rq;
    for (const auto &kv : statesByKey) {
        if (kv.second.phase == kPhaseAwake && kv.second.displayLit == 1u) {
            canAutoRecover.insert(kv.first);
            rq.push_back(kv.first);
        }
    }
    while (!rq.empty()) {
        const uint64_t cur = rq.front();
        rq.pop_front();
        auto it = revAutoRecoveryEdges.find(cur);
        if (it == revAutoRecoveryEdges.end()) continue;
        for (uint64_t pred : it->second) {
            if (canAutoRecover.insert(pred).second) {
                rq.push_back(pred);
            }
        }
    }
    for (const auto &kv : statesByKey) {
        const S0ixState &st = kv.second;
        /* Exclude KERNEL_PRE_HALT/KERNEL_IN_HALT only when EC is dead (ecValid=false) and GPE has no LID bit */
        const bool userReopenedClosedLid =
            (st.lidPhys == 1u) && (st.fsmSawLidClosed != 0u || st.initLidClosed != 0u);
        const bool userWokeActive =
            (st.lidPhys == 1u) && (st.wranglerAwake != 0u || st.fsmPromoteActive != 0u);
        const bool inHardwareHaltWithoutLidWake =
            (st.phase == kPhasePreHalt || st.phase == kPhaseInHalt) &&
            (!ecValid || st.lidClosedAtSleep == 0u) && ((cfg.gpeMask & 0x4800u) == 0u);
        if (st.displayLit == 0u && (userReopenedClosedLid || userWokeActive) &&
            !inHardwareHaltWithoutLidWake && !canAutoRecover.count(kv.first)) {
            res.ok = false;
            res.failReason = "S6 LIVENESS violation: lid-open dark state permanently stranded without automatic recovery!";
            buildTrace(kv.first, "stranded", st);
            return res;
        }
    }
    return res;
}

/* ============================================================================
 * MODEL 2: GPUVM pendingRetire + Dual-Hub TLB + Wake-Rebind + Lock-Drop BFS
 * ============================================================================ */

enum BoLife : uint8_t {
    kBoAllocUnmapped = 0u,
    kBoMapped        = 1u,
    kBoUnmapped      = 2u,
    kBoPendingRetire = 3u,
    kBoUnwired       = 4u,
};

enum GpuVmMutant : uint8_t {
    kVmMutantNone             = 0u,
    kVmMutantDeferHostImport  = 1u, /* M2a: allow hostImported BO1 into pendingRetire -> violates G3 */
    kVmMutantSkipPeerMmFlush  = 2u, /* M2b: skip peer MMHUB flush on GFXHUB retire drain -> violates G2 */
    kVmMutantNoInFlightGuard  = 3u, /* M2c: pre-fix lock-drop ENG17 race -> violates G2 */
    kVmMutantIgnoreCompRetire = 4u, /* M2d: ignore Comp0 sequence in canReleaseRetiredMemory3 -> violates G1 */
    kVmMutantWakeSkipMmFlush  = 5u, /* M2e (P0-1): rebindActiveGfxVmidsAfterWake(hadVcnOff=false) skips MMHUB flush -> violates G2 */
    kVmMutantBlockRetireDrain = 6u, /* M2f: block submit retire drain -> violates G4 liveness */
};

struct GpuVmState {
    uint8_t life[2]{kBoAllocUnmapped, kBoAllocUnmapped};
    uint8_t everMapped[2]{0u, 0u};
    uint8_t gfxTlb[2]{0u, 0u};
    uint8_t mmTlb[2]{0u, 0u};
    uint8_t inGfx[2]{0u, 0u};
    uint8_t inComp[2]{0u, 0u};
    uint8_t inVcn[2]{0u, 0u};

    uint8_t gfxBound{0u};
    uint8_t mmBound{0u};
    uint8_t tlbDirty{0u};
    uint8_t mmTlbDirty{0u};
    uint8_t prTlbFlushed{0u};
    uint8_t prMmTlbFlushed{0u};
    uint8_t prWaitGfx{0u};
    uint8_t prWaitComp{0u};
    uint8_t prWaitVcn{0u};
    uint8_t gfxInFlight{0u};
    uint8_t mmInFlight{0u};
    uint8_t clientGfxBusy{0u};
    uint8_t clientCompBusy{0u};
    uint8_t clientVcnBusy{0u};

    uint32_t pendingCount() const {
        return (life[0] == kBoPendingRetire ? 1u : 0u) + (life[1] == kBoPendingRetire ? 1u : 0u);
    }

    uint64_t pack() const {
        uint64_t k = 0ull;
        uint32_t sh = 0u;
        for (int i = 0; i < 2; i++) {
            k |= (static_cast<uint64_t>(life[i] & 7u) << sh); sh += 3u;
            k |= (static_cast<uint64_t>(everMapped[i] & 1u) << sh++);
            k |= (static_cast<uint64_t>(gfxTlb[i] & 1u) << sh++);
            k |= (static_cast<uint64_t>(mmTlb[i] & 1u) << sh++);
            k |= (static_cast<uint64_t>(inGfx[i] & 1u) << sh++);
            k |= (static_cast<uint64_t>(inComp[i] & 1u) << sh++);
            k |= (static_cast<uint64_t>(inVcn[i] & 1u) << sh++);
        }
        k |= (static_cast<uint64_t>(gfxBound & 1u) << sh++);
        k |= (static_cast<uint64_t>(mmBound & 1u) << sh++);
        k |= (static_cast<uint64_t>(tlbDirty & 1u) << sh++);
        k |= (static_cast<uint64_t>(mmTlbDirty & 1u) << sh++);
        k |= (static_cast<uint64_t>(prTlbFlushed & 1u) << sh++);
        k |= (static_cast<uint64_t>(prMmTlbFlushed & 1u) << sh++);
        k |= (static_cast<uint64_t>(prWaitGfx & 1u) << sh++);
        k |= (static_cast<uint64_t>(prWaitComp & 1u) << sh++);
        k |= (static_cast<uint64_t>(prWaitVcn & 1u) << sh++);
        k |= (static_cast<uint64_t>(gfxInFlight & 1u) << sh++);
        k |= (static_cast<uint64_t>(mmInFlight & 1u) << sh++);
        k |= (static_cast<uint64_t>(clientGfxBusy & 1u) << sh++);
        k |= (static_cast<uint64_t>(clientCompBusy & 1u) << sh++);
        k |= (static_cast<uint64_t>(clientVcnBusy & 1u) << sh++);
        return k;
    }

    std::string describe() const {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "BO0(l=%u gTlb=%u mTlb=%u dma=%u%u%u) BO1(l=%u gTlb=%u mTlb=%u dma=%u%u%u) "
                      "bnd=%u%u dty=%u%u prFl=%u%u inFl=%u%u prW=%u%u%u cBusy=%u%u%u",
                      life[0], gfxTlb[0], mmTlb[0], inGfx[0], inComp[0], inVcn[0],
                      life[1], gfxTlb[1], mmTlb[1], inGfx[1], inComp[1], inVcn[1],
                      gfxBound, mmBound, tlbDirty, mmTlbDirty, prTlbFlushed, prMmTlbFlushed,
                      gfxInFlight, mmInFlight, prWaitGfx, prWaitComp, prWaitVcn,
                      clientGfxBusy, clientCompBusy, clientVcnBusy);
        return std::string(buf);
    }
};

BfsResult runGpuVmBfs(bool tlbDeferEnabled, GpuVmMutant mutant) {
    using namespace ninpia::kmd;
    BfsResult res;
    std::unordered_map<uint64_t, ParentInfo> parents;
    std::unordered_map<uint64_t, GpuVmState> statesByKey;
    /* Strict retire-drain progress edges ONLY (never allow unrelated free_bo1 to rescue stranded pendingRetire) */
    std::unordered_map<uint64_t, std::vector<uint64_t>> revDrainEdges;
    std::deque<GpuVmState> q;

    auto buildTrace = [&](uint64_t endKey, const char *lastAct, const GpuVmState &badSt) {
        std::vector<std::string> rev;
        rev.push_back(std::string(lastAct) + " -> " + badSt.describe());
        uint64_t cur = endKey;
        while (true) {
            auto it = parents.find(cur);
            if (it == parents.end() || !it->second.hasParent) {
                if (statesByKey.count(cur)) rev.push_back("INIT -> " + statesByKey[cur].describe());
                break;
            }
            rev.push_back(std::string(it->second.action) + " -> " + statesByKey[cur].describe());
            cur = it->second.parentKey;
        }
        res.counterexample.assign(rev.rbegin(), rev.rend());
    };

    auto checkSafety = [&](const GpuVmState &st, uint64_t srcKey, const char *act) -> bool {
        if (st.life[1] == kBoPendingRetire) {
            res.ok = false;
            res.failReason = "G3 violation: hostImported BO1 deferred into pendingRetire!";
            buildTrace(srcKey, act, st);
            return false;
        }
        for (int i = 0; i < 2; i++) {
            if (st.life[i] == kBoUnwired) {
                if (st.inGfx[i] || st.inComp[i] || st.inVcn[i]) {
                    res.ok = false;
                    res.failReason = (i == 0) ? "G1 violation: BO0 unwired while GPU DMA still in flight!"
                                              : "G1 violation: BO1 unwired while GPU DMA still in flight!";
                    buildTrace(srcKey, act, st);
                    return false;
                }
                if ((st.gfxBound && st.gfxTlb[i]) || (st.mmBound && st.mmTlb[i])) {
                    res.ok = false;
                    res.failReason = (i == 0) ? "G2 violation: BO0 unwired while HW TLB still cached!"
                                              : "G2 violation: BO1 unwired while HW TLB still cached!";
                    buildTrace(srcKey, act, st);
                    return false;
                }
            }
        }
        return true;
    };

    auto clearNonMappedGfxTlb = [](GpuVmState &n) {
        n.gfxInFlight = 0u;
        for (int i = 0; i < 2; i++) {
            if (n.life[i] != kBoMapped) n.gfxTlb[i] = 0u;
        }
    };
    auto clearNonMappedMmTlb = [](GpuVmState &n) {
        n.mmInFlight = 0u;
        for (int i = 0; i < 2; i++) {
            if (n.life[i] != kBoMapped) n.mmTlb[i] = 0u;
        }
    };
    auto drainPendingToUnwired = [](GpuVmState &n) {
        for (int i = 0; i < 2; i++) {
            if (n.life[i] == kBoPendingRetire) n.life[i] = kBoUnwired;
        }
        n.prTlbFlushed = 0u;
        n.prMmTlbFlushed = 0u;
        n.prWaitGfx = 0u;
        n.prWaitComp = 0u;
        n.prWaitVcn = 0u;
    };

    GpuVmState init{};
    const uint64_t ik = init.pack();
    parents[ik] = {0ull, "INIT", false};
    statesByKey[ik] = init;
    q.push_back(init);

    auto emit = [&](const GpuVmState &src, const GpuVmState &dst, const char *act, bool isDrainProgress) -> bool {
        res.edgesExplored++;
        const uint64_t sk = src.pack();
        if (!checkSafety(dst, sk, act)) return false;
        const uint64_t dk = dst.pack();
        if (isDrainProgress) revDrainEdges[dk].push_back(sk);
        if (!parents.count(dk)) {
            parents[dk] = {sk, act, true};
            statesByKey[dk] = dst;
            q.push_back(dst);
        }
        return true;
    };

    while (!q.empty()) {
        const GpuVmState s = q.front();
        q.pop_front();
        res.statesVisited++;

        /* 1. Bind GFXHUB or MMHUB VMID */
        if (!s.gfxBound) {
            GpuVmState n = s;
            n.gfxBound = 1u;
            n.tlbDirty = 0u;
            clearNonMappedGfxTlb(n);
            if (!emit(s, n, "bind_gfx", true)) return res;
        }
        if (!s.mmBound) {
            GpuVmState n = s;
            n.mmBound = 1u;
            n.mmTlbDirty = 0u;
            clearNonMappedMmTlb(n);
            if (!emit(s, n, "bind_mmhub", true)) return res;
        }

        /* 2. Map BO[i] */
        for (int i = 0; i < 2; i++) {
            if (s.life[i] == kBoAllocUnmapped) {
                GpuVmState n = s;
                n.life[i] = kBoMapped;
                n.everMapped[i] = 1u;
                if (n.mmBound) n.mmTlbDirty = 1u;
                if (tlbDeferEnabled) {
                    n.tlbDirty = 1u;
                } else if (n.gfxBound) {
                    n.tlbDirty = 0u;
                    clearNonMappedGfxTlb(n);
                }
                if (!emit(s, n, (i == 0) ? "map_bo0" : "map_bo1", false)) return res;
            }
        }

        /* 3. Explicit OP_UNMAP BO[i] */
        for (int i = 0; i < 2; i++) {
            if (s.life[i] == kBoMapped) {
                GpuVmState n = s;
                n.inGfx[0] = n.inGfx[1] = 0u;
                n.inComp[0] = n.inComp[1] = 0u;
                n.inVcn[0] = n.inVcn[1] = 0u;
                n.clientGfxBusy = n.clientCompBusy = n.clientVcnBusy = 0u;
                n.prWaitGfx = n.prWaitComp = n.prWaitVcn = 0u;
                n.life[i] = kBoUnmapped;
                n.prTlbFlushed = 0u;
                n.prMmTlbFlushed = 0u;
                if (n.mmBound) n.mmTlbDirty = 1u;
                if (tlbDeferEnabled) {
                    n.tlbDirty = 1u;
                } else {
                    if (n.gfxBound) { n.tlbDirty = 0u; clearNonMappedGfxTlb(n); }
                    if (n.mmBound)  { n.mmTlbDirty = 0u; clearNonMappedMmTlb(n); }
                    if (n.pendingCount() > 0u) drainPendingToUnwired(n);
                }
                if (!emit(s, n, (i == 0) ? "unmap_bo0" : "unmap_bo1", false)) return res;
            }
        }

        /* 4. Complete split in-flight ENG17 hardware TLB flush */
        if (s.gfxInFlight) {
            GpuVmState n = s;
            clearNonMappedGfxTlb(n);
            if (!emit(s, n, "complete_hw_gfx_flush", true)) return res;
        }
        if (s.mmInFlight) {
            GpuVmState n = s;
            clearNonMappedMmTlb(n);
            if (!emit(s, n, "complete_hw_mm_flush", true)) return res;
        }

        /* 5. Retire GPU engines independently (Gfx0, Comp0, VCN) */
        if (s.clientGfxBusy || s.prWaitGfx) {
            GpuVmState n = s;
            n.clientGfxBusy = 0u; n.prWaitGfx = 0u; n.inGfx[0] = n.inGfx[1] = 0u;
            if (!emit(s, n, "retire_gfx", true)) return res;
        }
        if (s.clientCompBusy || s.prWaitComp) {
            GpuVmState n = s;
            n.clientCompBusy = 0u; n.prWaitComp = 0u; n.inComp[0] = n.inComp[1] = 0u;
            if (!emit(s, n, "retire_comp", true)) return res;
        }
        if (s.clientVcnBusy || s.prWaitVcn) {
            GpuVmState n = s;
            n.clientVcnBusy = 0u; n.prWaitVcn = 0u; n.inVcn[0] = n.inVcn[1] = 0u;
            if (!emit(s, n, "retire_vcn", true)) return res;
        }

        /* 6. Submit / flushTlbIfDirty on GFXHUB (Gfx0 / Comp0) and MMHUB (VCN) */
        auto doSubmit = [&](bool isMm, bool isComp, const char *actName) -> bool {
            if (isMm ? !s.mmBound : !s.gfxBound) return true;
            GpuVmState n = s;
            const uint64_t rG = s.prWaitGfx ? 1ull : 0ull;
            const uint64_t rC = s.prWaitComp ? 1ull : 0ull;
            const uint64_t rV = s.prWaitVcn ? 1ull : 0ull;
            const uint64_t nowG = s.clientGfxBusy ? 0ull : 1ull;
            const uint64_t nowC = (mutant == kVmMutantIgnoreCompRetire) ? 1ull : (s.clientCompBusy ? 0ull : 1ull);
            const uint64_t nowV = s.clientVcnBusy ? 0ull : 1ull;
            const bool retireReady = canReleaseRetiredMemory3(rG, rC, rV, nowG, nowC, nowV);

            const bool useInFlightGuard = (mutant != kVmMutantNoInFlightGuard);
            const bool effGfxDirty   = (s.tlbDirty != 0u) || (useInFlightGuard && s.gfxInFlight != 0u);
            const bool effMmDirty    = (s.mmTlbDirty != 0u) || (useInFlightGuard && s.mmInFlight != 0u);
            const bool effGfxFlushed = (s.prTlbFlushed != 0u) && (!useInFlightGuard || s.gfxInFlight == 0u);
            const bool effMmFlushed  = (s.prMmTlbFlushed != 0u) && (!useInFlightGuard || s.mmInFlight == 0u);

            DualHubTlbAction act = isMm
                ? decideDualHubSubmitTlbAction(effMmDirty, s.gfxBound != 0u, effGfxDirty,
                                               s.pendingCount() > 0u, retireReady,
                                               effMmFlushed, effGfxFlushed)
                : decideDualHubSubmitTlbAction(effGfxDirty, s.mmBound != 0u, effMmDirty,
                                               s.pendingCount() > 0u, retireReady,
                                               effGfxFlushed, effMmFlushed);
            if (mutant == kVmMutantSkipPeerMmFlush)  act.flushOther = false;
            if (mutant == kVmMutantBlockRetireDrain) act.drainRetire = false;

            if (!act.drainRetire && act.flushPrimary) {
                if (isMm) {
                    n.mmTlbDirty = 0u;
                    n.mmInFlight = 1u;
                    if (n.pendingCount() > 0u) n.prMmTlbFlushed = 1u;
                } else {
                    n.tlbDirty = 0u;
                    n.gfxInFlight = 1u;
                    if (n.pendingCount() > 0u) n.prTlbFlushed = 1u;
                }
            } else {
                if (act.flushPrimary) {
                    if (isMm) { n.mmTlbDirty = 0u; clearNonMappedMmTlb(n); }
                    else      { n.tlbDirty = 0u;   clearNonMappedGfxTlb(n); }
                }
                if (act.flushOther) {
                    if (isMm) { n.tlbDirty = 0u;   clearNonMappedGfxTlb(n); }
                    else      { n.mmTlbDirty = 0u; clearNonMappedMmTlb(n); }
                }
                if (act.drainRetire) {
                    drainPendingToUnwired(n);
                }
            }

            for (int i = 0; i < 2; i++) {
                if (n.life[i] == kBoMapped) {
                    if (isMm)        { n.mmTlb[i] = 1u;  n.inVcn[i] = 1u; }
                    else if (isComp) { n.gfxTlb[i] = 1u; n.inComp[i] = 1u; }
                    else             { n.gfxTlb[i] = 1u; n.inGfx[i] = 1u; }
                }
            }
            if (isMm)        n.clientVcnBusy = 1u;
            else if (isComp) n.clientCompBusy = 1u;
            else             n.clientGfxBusy = 1u;

            return emit(s, n, actName, act.drainRetire);
        };
        if (!doSubmit(false, false, "submit_gfx")) return res;
        if (!doSubmit(false, true,  "submit_comp")) return res;
        if (!doSubmit(true,  false, "submit_vcn")) return res;

        /* 7. rebindActiveGfxVmidsAfterWake(hadVcnOff=false): rings drained pre-sleep, MMHUB survived! */
        if (s.gfxBound && !s.clientGfxBusy && !s.clientCompBusy && !s.clientVcnBusy) {
            GpuVmState n = s;
            n.tlbDirty = 0u;
            clearNonMappedGfxTlb(n);
            const bool needMm = (mutant != kVmMutantWakeSkipMmFlush) && n.mmBound &&
                                (n.mmTlbDirty || n.mmInFlight || (n.pendingCount() > 0u && !n.prMmTlbFlushed));
            if (needMm) {
                n.mmTlbDirty = 0u;
                clearNonMappedMmTlb(n);
            }
            if (n.pendingCount() > 0u) drainPendingToUnwired(n);
            if (!emit(s, n, "wake_rebind_vcn_on", false)) return res;
        }

        /* 8. sweepEmptyPtsLocked() — detaches unmapped leaf PT directly into pendingRetire while waves live */
        if (s.life[0] == kBoUnmapped && (s.clientGfxBusy || s.clientCompBusy || s.clientVcnBusy)) {
            GpuVmState n = s;
            n.life[0] = kBoPendingRetire;
            n.tlbDirty = 1u;
            if (n.mmBound) n.mmTlbDirty = 1u;
            n.prTlbFlushed = 0u;
            n.prMmTlbFlushed = 0u;
            if (n.clientGfxBusy)  { n.prWaitGfx = 1u;  n.inGfx[0] = 1u; }
            if (n.clientCompBusy) { n.prWaitComp = 1u; n.inComp[0] = 1u; }
            if (n.clientVcnBusy)  { n.prWaitVcn = 1u;  n.inVcn[0] = 1u; }
            if (!emit(s, n, "sweep_empty_pt", false)) return res;
        }

        /* 9. freeBo(i) — NOT marked as drain-rescue edge for G4 */
        for (int i = 0; i < 2; i++) {
            if (s.life[i] == kBoAllocUnmapped || s.life[i] == kBoMapped || s.life[i] == kBoUnmapped) {
                GpuVmState n = s;
                const uint32_t mapCount = (s.life[i] == kBoMapped) ? 1u : 0u;
                const bool wasMapped = (mapCount > 0u) || (s.everMapped[i] != 0u);
                const bool isHostImported = (i == 1);

                if (wasMapped) {
                    n.inGfx[0] = n.inGfx[1] = 0u;
                    n.inComp[0] = n.inComp[1] = 0u;
                    n.inVcn[0] = n.inVcn[1] = 0u;
                    n.clientGfxBusy = n.clientCompBusy = n.clientVcnBusy = 0u;
                    n.prWaitGfx = n.prWaitComp = n.prWaitVcn = 0u;
                    if (mapCount > 0u) {
                        n.life[i] = kBoUnmapped;
                        n.tlbDirty = 1u;
                        if (n.mmBound) n.mmTlbDirty = 1u;
                        n.prTlbFlushed = 0u;
                        n.prMmTlbFlushed = 0u;
                    }
                }

                const bool useInFlightGuard = (mutant != kVmMutantNoInFlightGuard);
                const bool effGfxDirty = (n.tlbDirty != 0u) || (useInFlightGuard && n.gfxInFlight != 0u);
                const bool effMmDirty  = (n.mmTlbDirty != 0u) || (useInFlightGuard && n.mmInFlight != 0u);
                const bool needTlbSync = boNeedsTlbSyncOnFree(mapCount, wasMapped, false, effGfxDirty, effMmDirty);

                if (!needTlbSync) {
                    n.life[i] = kBoUnwired;
                } else {
                    const bool defer = canDeferBoRetire(
                        tlbDeferEnabled, false,
                        (mutant == kVmMutantDeferHostImport) ? false : isHostImported,
                        false, n.pendingCount(), 128u, 0ull, 4096ull, 128ull << 20);
                    if (defer) {
                        n.tlbDirty = 1u;
                        if (n.mmBound) n.mmTlbDirty = 1u;
                        n.life[i] = kBoPendingRetire;
                        n.prTlbFlushed = 0u;
                        n.prMmTlbFlushed = 0u;
                    } else {
                        if (n.gfxBound) { n.tlbDirty = 0u; clearNonMappedGfxTlb(n); }
                        if (n.mmBound)  { n.mmTlbDirty = 0u; clearNonMappedMmTlb(n); }
                        drainPendingToUnwired(n);
                        n.life[i] = kBoUnwired;
                    }
                }
                if (!emit(s, n, (i == 0) ? "free_bo0" : "free_bo1", false)) return res;
            }
        }
    }

    /* G4 (Tight Reverse-BFS Liveness): Every reachable state with pendingRetire > 0 MUST drain
     * purely via normal retire + bind/submit (zero reliance on unrelated free_bo or destroyClient!). */
    std::unordered_set<uint64_t> canDrain;
    std::deque<uint64_t> rq;
    for (const auto &kv : statesByKey) {
        if (kv.second.pendingCount() == 0u) {
            canDrain.insert(kv.first);
            rq.push_back(kv.first);
        }
    }
    while (!rq.empty()) {
        const uint64_t cur = rq.front();
        rq.pop_front();
        auto it = revDrainEdges.find(cur);
        if (it == revDrainEdges.end()) continue;
        for (uint64_t pred : it->second) {
            if (canDrain.insert(pred).second) {
                rq.push_back(pred);
            }
        }
    }
    for (const auto &kv : statesByKey) {
        if (kv.second.pendingCount() > 0u && !canDrain.count(kv.first)) {
            res.ok = false;
            res.failReason = "G4 LIVENESS violation: pendingRetire BO permanently stranded without submit drain!";
            buildTrace(kv.first, "stranded_retire", kv.second);
            return res;
        }
    }
    return res;
}

int runSelfTestMutants() {
    std::printf("=== BFS Mutation-Testing Gate (--self-test-mutants, 13 mutants) ===\n");
    int killed = 0;

    auto checkKill = [&](const char *name, const BfsResult &r) -> bool {
        if (r.ok) {
            std::fprintf(stderr, "FAIL: Mutant %s SURVIVED!\n", name);
            return false;
        }
        std::printf("  [KILLED] %s: %s (trace=%zu)\n", name, r.failReason.c_str(), r.counterexample.size());
        killed++;
        return true;
    };

    if (!checkKill("M1a (bypass GPE wake-safety)",             runS0ixBfsForConfig(kS0ixConfigs[2], true, kS0ixMutantBypassGpeSafe))) return 1;
    if (!checkKill("M1b (disable lid-reopen halt abort)",      runS0ixBfsForConfig(kS0ixConfigs[0], true, kS0ixMutantNoLidAbort))) return 1;
    if (!checkKill("M1c (drop lid_opened DarkWake promote)",   runS0ixBfsForConfig(kS0ixConfigs[0], true, kS0ixMutantNoLidPromote))) return 1;
    if (!checkKill("M1d (P0-7 drop init_lids in edpsuspend)",  runS0ixBfsForConfig(kS0ixConfigs[0], true, kS0ixMutantDropInitLidEdp))) return 1;
    if (!checkKill("M1e (leak strict GPE0_EN after halt)",     runS0ixBfsForConfig(kS0ixConfigs[0], true, kS0ixMutantLeakStrictGpe))) return 1;
    if (!checkKill("M1f (break DarkWakeLinger lid recovery)",  runS0ixBfsForConfig(kS0ixConfigs[0], true, kS0ixMutantBreakDwlLidRecov))) return 1;
    if (!checkKill("M1g (P0-8 drop lid_reopen_aborts sync)",   runS0ixBfsForConfig(kS0ixConfigs[0], true, kS0ixMutantDropLidAbortSync))) return 1;

    if (!checkKill("M2a (defer hostImported BO)",              runGpuVmBfs(true, kVmMutantDeferHostImport))) return 1;
    if (!checkKill("M2b (skip peer MMHUB flush)",              runGpuVmBfs(true, kVmMutantSkipPeerMmFlush))) return 1;
    if (!checkKill("M2c (pre-fix lock-drop ENG17 race)",       runGpuVmBfs(true, kVmMutantNoInFlightGuard))) return 1;
    if (!checkKill("M2d (ignore Comp0 sequence retire)",       runGpuVmBfs(true, kVmMutantIgnoreCompRetire))) return 1;
    if (!checkKill("M2e (P0-1 wake-rebind skip MMHUB flush)",  runGpuVmBfs(true, kVmMutantWakeSkipMmFlush))) return 1;
    if (!checkKill("M2f (block pendingRetire submit drain)",   runGpuVmBfs(true, kVmMutantBlockRetireDrain))) return 1;

    std::printf("PASS: test_bfs_model_checker --self-test-mutants (%d/13 mutants killed with minimal counterexamples)\n",
                killed);
    return 0;
}

} /* namespace */

int main(int argc, char **argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--self-test-mutants") == 0) {
        return runSelfTestMutants();
    }

    std::printf("=== test_bfs_model_checker (Bounded Exhaustive State-Space BFS) ===\n");

    uint64_t m1States = 0ull, m1Edges = 0ull;
    for (uint32_t c = 0; c < 6u; c++) {
        for (int ec = 0; ec <= 1; ec++) {
            auto r = runS0ixBfsForConfig(kS0ixConfigs[c], ec != 0, kS0ixMutantNone);
            if (!r.ok) {
                std::string label = std::string("Model1:") + kS0ixConfigs[c].name + (ec ? ":ecOK" : ":ecFF");
                printTrace(label, r);
                return 1;
            }
            m1States += r.statesVisited;
            m1Edges += r.edgesExplored;
        }
    }
    std::printf("  [PASS] Model 1 (S0i3 GPE/Lid-Reopen/Split-edpsuspend/Daemon-Kernel, 12 configs): %llu reachable states, %llu edges, S1..S6 PROVEN\n",
                static_cast<unsigned long long>(m1States), static_cast<unsigned long long>(m1Edges));

    uint64_t m2States = 0ull, m2Edges = 0ull;
    for (int def = 0; def <= 1; def++) {
        auto r = runGpuVmBfs(def != 0, kVmMutantNone);
        if (!r.ok) {
            std::string label = std::string("Model2:tlbDefer=") + (def ? "1" : "0");
            printTrace(label, r);
            return 1;
        }
        m2States += r.statesVisited;
        m2Edges += r.edgesExplored;
    }
    std::printf("  [PASS] Model 2 (GPUVM pendingRetire + Dual-Hub TLB + Wake-Rebind + HostImport, defer=0/1): %llu reachable states, %llu edges, G1..G4 PROVEN\n",
                static_cast<unsigned long long>(m2States), static_cast<unsigned long long>(m2Edges));

    std::printf("PASS: test_bfs_model_checker (total %llu reachable states, %llu transitions exhaustively verified)\n",
                static_cast<unsigned long long>(m1States + m2States),
                static_cast<unsigned long long>(m1Edges + m2Edges));
    return 0;
}
