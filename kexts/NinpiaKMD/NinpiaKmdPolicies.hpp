/*
 * NinpiaKmdPolicies.hpp — Clean-room pure-C++ hardware policies for NinpiaKMD.kext:
 *   1. SMU 13.0.4 DPM range recovery & Mode 3 Race-to-Idle GPU frequency governor
 *   2. Deferred per-VMID GFXHUB TLB coalescing & 10 ms fast GFXOFF release timer
 *   3. Batched 2 MiB leaf-PT GPUVM walk + GFX11 AMDGPU_PTE_FRAG (64K..1M)
 *   4. Latency-guarded 64K..256K contiguous BO allocator with exponential backoff
 *   5. OSSSYS IH v6.0 interrupt ring drain / overflow / waiter wakeup logic
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_KMD_POLICIES_HPP
#define NINPIA_KMD_POLICIES_HPP

#include <stdint.h>

namespace ninpia::kmd {

/* ---- 1. SMU 13.0.4 DPM & Race-to-Idle Governor ---- */
struct ClkRange {
    int lo;
    int hi;
};

static inline ClkRange resolveDpmRange(uint32_t tblMin, uint32_t tblMax,
                                       uint16_t infraGfxMax, uint16_t curGfxClk,
                                       bool allowFallback, bool *usedFallbackOut = nullptr) {
    if (usedFallbackOut) *usedFallbackOut = false;
    if (tblMin >= 100u && tblMax <= 4000u && tblMin < tblMax)
        return ClkRange{static_cast<int>(tblMin), static_cast<int>(tblMax)};
    if (allowFallback && infraGfxMax >= 1200u && infraGfxMax <= 4000u) {
        const int hi = static_cast<int>(infraGfxMax);
        int lo = (curGfxClk >= 400u && curGfxClk <= 800u) ? static_cast<int>(curGfxClk) : 800;
        if (lo >= hi) lo = 400;
        if (usedFallbackOut) *usedFallbackOut = true;
        return ClkRange{lo, hi};
    }
    return ClkRange{0, 0};
}

static inline ClkRange clampClkRange(int reqMin, int reqMax, int dpmMin, int dpmMax) {
    int lo = (reqMin > 0) ? reqMin : dpmMin;
    int hi = (reqMax > 0) ? reqMax : dpmMax;
    if (lo < dpmMin) lo = dpmMin;
    if (lo > dpmMax) lo = dpmMax;
    if (hi < lo)     hi = lo;
    if (hi > dpmMax) hi = dpmMax;
    return ClkRange{lo, hi};
}

static inline int stepRaceGovernor(int cap, int busyPct, uint32_t subDelta,
                                   ClkRange idleR, ClkRange burstR,
                                   int upBusy, uint32_t burstSubs,
                                   int stepDown, int minBurstBusy,
                                   bool *boostedOut = nullptr, bool *droppedOut = nullptr) {
    if (boostedOut) *boostedOut = false;
    if (droppedOut) *droppedOut = false;
    if (burstR.hi < burstR.lo) burstR.hi = burstR.lo;
    if (idleR.hi < burstR.lo)  idleR.hi = burstR.lo;
    if (idleR.hi > burstR.hi)  idleR.hi = burstR.hi;
    if (cap <= 0 || cap > burstR.hi) cap = idleR.hi;
    if (cap < burstR.lo) cap = burstR.lo;
    if (busyPct < 0) busyPct = 0;
    if (upBusy < 10) upBusy = 10;
    if (burstSubs < 1u) burstSubs = 1u;
    if (minBurstBusy < 0) minBurstBusy = 0;
    if (minBurstBusy > upBusy) minBurstBusy = upBusy;
    const int sd = (stepDown > 0) ? stepDown : 300;
    const uint32_t hardBurst = (burstSubs <= (~0u / 3u)) ? (burstSubs * 3u) : ~0u;

    const bool burstHit = (minBurstBusy == 0)
                              ? (subDelta >= burstSubs)
                              : ((subDelta >= burstSubs && busyPct >= minBurstBusy) || (subDelta >= hardBurst));
    int want = cap;
    if (burstHit || busyPct >= upBusy) {
        want = burstR.hi;
        if (want > cap && boostedOut) *boostedOut = true;
    } else if (subDelta == 0u && busyPct < 25) {
        if (cap > idleR.hi) {
            want = cap - sd * 2;
            if (want < idleR.hi) want = idleR.hi;
            if (droppedOut) *droppedOut = true;
        } else {
            want = idleR.hi;
        }
    } else if (cap > idleR.hi) {
        want = cap - sd;
        if (want < idleR.hi) want = idleR.hi;
        if (want < cap && droppedOut) *droppedOut = true;
    } else {
        want = idleR.hi;
    }
    if (want < burstR.lo) want = burstR.lo;
    if (want > burstR.hi) want = burstR.hi;
    return want;
}

static inline int stepEcoGovernor(int cap, int busyPct, ClkRange r, int upBusy, int stepDown) {
    if (r.hi < r.lo) r.hi = r.lo;
    if (cap <= 0 || cap > r.hi) cap = r.lo;
    if (cap < r.lo) cap = r.lo;
    if (busyPct < 0) busyPct = 0;
    if (upBusy < 10) upBusy = 10;
    const int sd = (stepDown > 0) ? stepDown : 300;
    int want = cap;
    if (busyPct >= upBusy) {
        want = r.hi;
    } else if (busyPct < 25) {
        want = cap - sd;
        if (want < r.lo) want = r.lo;
    }
    if (want < r.lo) want = r.lo;
    if (want > r.hi) want = r.hi;
    return want;
}

/* ---- 2. Deferred TLB & 10ms Fast GFXOFF Timer ---- */
/* Official MIT gfxhub_v3_0_get_invalidate_req / mmhub_v3_0_1_get_invalidate_req (flush_type=0):
 * PER_VMID(0..15) | INVALIDATE_L2_PTES(19) | PDE0(20) | PDE1(21) | PDE2(22) | L1_PTES(23) */
static constexpr uint32_t kVmInvFullFlags =
    (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23); /* 0x00F80000u */

static inline uint32_t makeVmInvReq(uint32_t vmid) {
    return ((vmid < 16u) ? (1u << vmid) : 0xFFFFu) | kVmInvFullFlags;
}

/* Determine whether freeing a BO requires hardware TLB synchronization before
 * calling IOMemoryDescriptor::complete()/release().
 * CRITICAL: Even when GEM_VA(OP_UNMAP) already cleared bo.maps[] (mapCount == 0),
 * any BO that was ever mapped while TLB invalidation was deferred (tlbDirty or
 * mmTlbDirty) MUST remain wired until a hardware TLB invalidation completes! */
static inline bool boNeedsTlbSyncOnFree(uint32_t mapCount, bool everMapped,
                                        bool hasUntrackedMaps,
                                        bool tlbDirty, bool mmTlbDirty) {
    if (mapCount > 0u || hasUntrackedMaps)
        return true;
    return everMapped && (tlbDirty || mmTlbDirty);
}

/* Retired BOs and detached page-table pages may only be unwired once BOTH engines
 * have retired every sequence number observed before/during their unmap. */
static inline bool canReleaseRetiredMemory(uint64_t retireGcSeq, uint64_t retireVcnSeq,
                                           uint64_t gcRetiredNow, uint64_t vcnRetiredNow) {
    if (retireGcSeq > 0ull && gcRetiredNow < retireGcSeq)
        return false;
    if (retireVcnSeq > 0ull && vcnRetiredNow < retireVcnSeq)
        return false;
    return true;
}

static inline uint32_t clampGfxoffDelayMs(int reqMs) {
    if (reqMs < 5)   return 5u;
    if (reqMs > 500) return 500u;
    return static_cast<uint32_t>(reqMs);
}

/* Adaptive GFXOFF release hysteresis (Build 108):
 * Prevents 17-60/s SMU AllowGfxOff/DisallowGfxOff mailbox thrashing during continuous 60/120 Hz
 * UI/video rendering when baseDelayMs (10 ms) < 1 frame (16.6 ms), while snapping straight back
 * to baseDelayMs (10 ms) the instant the GPU achieves a genuine >= 60 ms quiet sleep. */
static inline uint32_t evalAdaptiveGfxoffDelayMs(int baseDelayReqMs, uint64_t nowNs,
                                                 uint64_t lastAllowNs, uint32_t curEffMs) {
    const uint32_t base = clampGfxoffDelayMs(baseDelayReqMs);
    const uint32_t streamCap = (base >= 40u) ? base : 40u;
    uint32_t eff = (curEffMs < base) ? base : ((curEffMs > streamCap) ? streamCap : curEffMs);
    if (lastAllowNs == 0ull || nowNs <= lastAllowNs)
        return eff;
    const uint64_t sinceAllowMs = (nowNs - lastAllowNs) / 1000000ull;
    if (sinceAllowMs <= 35ull)
        return streamCap; /* woke inside 1-2 frames -> hold 40 ms to stop per-frame SMU thrash */
    if (sinceAllowMs >= 60ull)
        return base;      /* slept cleanly >= 60 ms -> restore instant 10 ms fast idle drop */
    return eff;
}

enum GfxoffAction : uint32_t {
    kGfxoffNoop     = 0u,
    kGfxoffAllowNow = 1u,
    kGfxoffRearm    = 2u,
};

struct GfxoffDecision {
    GfxoffAction action;
    uint32_t     rearmMs;
};

static inline GfxoffDecision evalGfxoffTimer(bool gfxoffEn, bool fastEn, bool pgOn,
                                             bool alreadyAllowed, bool canRun,
                                             int gfxRef, bool queueBusy,
                                             uint64_t nowNs, uint64_t lastUseNs,
                                             int delayMsReq, uint32_t retries, uint32_t maxRetries) {
    if (!gfxoffEn || !fastEn || !pgOn || alreadyAllowed || !canRun || gfxRef > 0)
        return GfxoffDecision{kGfxoffNoop, 0u};
    const uint32_t delayMs = clampGfxoffDelayMs(delayMsReq);
    const uint64_t delayNs = static_cast<uint64_t>(delayMs) * 1000000ull;
    if (queueBusy) {
        if (retries < maxRetries)
            return GfxoffDecision{kGfxoffRearm, delayMs};
        return GfxoffDecision{kGfxoffNoop, 0u};
    }
    if (nowNs > lastUseNs && (nowNs - lastUseNs) >= delayNs)
        return GfxoffDecision{kGfxoffAllowNow, 0u};
    uint64_t remNs = (lastUseNs + delayNs > nowNs) ? (lastUseNs + delayNs - nowNs) : 1000000ull;
    uint32_t remMs = static_cast<uint32_t>((remNs + 999999ull) / 1000000ull);
    if (remMs < 1u) remMs = 1u;
    if (remMs > delayMs) remMs = delayMs;
    return GfxoffDecision{kGfxoffRearm, remMs};
}

/* ---- 3. Batched 2 MiB Leaf-PT Walk & GFX11 PTE_FRAG ---- */
struct LeafFragStep {
    uint32_t pages;
    uint32_t fragBits; /* 0 = 4K, 4 = 64K, 6 = 256K, 8 = 1M */
};

static inline LeafFragStep nextLeafFragStep(uint64_t va, uint64_t pa,
                                            uint32_t remLeafPages, uint32_t segContigPages,
                                            bool fragEnabled) {
    uint32_t avail = (remLeafPages < segContigPages) ? remLeafPages : segContigPages;
    if (avail == 0u) return LeafFragStep{0u, 0u};
    if (!fragEnabled || avail < 16u) return LeafFragStep{1u, 0u};
    /* Largest power-of-2 fragment in {256 (1M), 64 (256K), 16 (64K)} co-aligned in VA & PA */
    static constexpr uint32_t kPageCounts[3] = {256u, 64u, 16u};
    static constexpr uint32_t kFragVals[3]   = {8u, 6u, 4u};
    for (int i = 0; i < 3; i++) {
        const uint64_t alignBytes = static_cast<uint64_t>(kPageCounts[i]) << 12;
        if (avail >= kPageCounts[i] && ((va | pa) & (alignBytes - 1ull)) == 0ull)
            return LeafFragStep{kPageCounts[i], kFragVals[i]};
    }
    return LeafFragStep{1u, 0u};
}

/* ---- 4. Latency-Guarded Contiguous BO Allocator + Exponential Backoff ---- */
static constexpr uint32_t kContigMinBytes      = 64u * 1024u;
static constexpr uint32_t kContigDefaultMaxKb  = 256u;
static constexpr uint32_t kContigHardMaxKb     = 1024u;
static constexpr uint64_t kContigSlowThreshNs  = 2000000ull; /* 2 ms */

struct ContigOutcome {
    bool     tripped;
    uint32_t nextStreak;
    uint64_t backoffUntilNs;
};

static inline bool shouldTryContigBo(bool enabled, uint64_t sizeBytes, int maxKbReq,
                                     uint64_t nowNs, uint64_t backoffUntilNs) {
    if (!enabled || sizeBytes < kContigMinBytes)
        return false;
    uint32_t maxKb = (maxKbReq <= 0) ? kContigDefaultMaxKb : static_cast<uint32_t>(maxKbReq);
    if (maxKb > kContigHardMaxKb) maxKb = kContigHardMaxKb;
    if (sizeBytes > static_cast<uint64_t>(maxKb) * 1024ull)
        return false;
    return nowNs >= backoffUntilNs;
}

static inline ContigOutcome evaluateContigAttempt(bool succeeded, uint64_t elapsedNs,
                                                  uint64_t nowNs, uint32_t priorStreak) {
    if (!succeeded || elapsedNs > kContigSlowThreshNs) {
        uint32_t streak = (priorStreak < 4u) ? (priorStreak + 1u) : 4u;
        uint64_t sec = 30ull << (streak - 1u); /* 30, 60, 120, 240 -> clamp 300 */
        if (sec > 300ull) sec = 300ull;
        return ContigOutcome{true, streak, nowNs + sec * 1000000000ull};
    }
    return ContigOutcome{false, 0u, 0ull};
}

/* ---- 5. OSSSYS IH v6.0 Ring Drain & Overflow Policy ---- */
static constexpr uint32_t kIhRingBytes            = 4096u;
static constexpr uint32_t kIhRingMask             = kIhRingBytes - 1u;
static constexpr uint32_t kIhIvBytes              = 32u;
/* On AMD OSSSYS IH v6.0: IH_RB_WPTR__RB_OVERFLOW is bit 0 (0x1u), while
 * IH_RB_CNTL__WPTR_OVERFLOW_CLEAR is bit 31 (1u << 31). */
static constexpr uint32_t kIhWptrOverflowBit      = 1u << 0;
static constexpr uint32_t kIhCntlWptrOverflowClr  = 1u << 31;
static constexpr int      kIhDefaultFallbackUs    = 16000;

static inline uint32_t ihAdvanceRptr(uint32_t rptr) {
    return (rptr + kIhIvBytes) & kIhRingMask;
}

static inline bool ihHasOverflow(uint32_t wptrRaw) {
    return (wptrRaw & kIhWptrOverflowBit) != 0u;
}

static inline uint32_t ihCleanWptr(uint32_t wptrRaw) {
    return (wptrRaw & ~(kIhIvBytes - 1u)) & kIhRingMask;
}

static inline int clampIhFallbackUs(int reqUs) {
    if (reqUs < 250)   return 250;
    if (reqUs > 50000) return 50000;
    return reqUs;
}

/* OSSSYS IH v6.0 32-byte IV classification for DCN 3.1.4 OTG0..3 VUPDATE_NO_LOCK:
 * SOC21_IH_CLIENTID_DCN == 0x04; src_id 0x57..0x5A map to heads 0..3.
 * CRITICAL MSI-PROOF ISOLATION: DCN VBL IVs MUST NOT increment GC/Comp0 fIrqCount or wake
 * GPU fence waiters, otherwise 120 Hz display VBLs falsely prove dead GPU EOP MSIs after S0i3! */
struct IhIvClass {
    bool     isDcnVbl;
    uint32_t dcnHead;
};

static inline IhIvClass classifyIhIvDw0(uint32_t dw0) {
    const uint32_t clientId = dw0 & 0xFFu;
    const uint32_t srcId    = (dw0 >> 8) & 0xFFu;
    if (clientId == 0x04u && srcId >= 0x57u && srcId <= 0x5Au) {
        return IhIvClass{true, srcId - 0x57u};
    }
    return IhIvClass{false, 0u};
}

static inline bool shouldWakeGpuOnIhDrain(bool sawNonDcnIv, bool sawOverflow,
                                          bool sawEmptyPass, uint32_t dcnVblMask) {
    return sawNonDcnIv || sawOverflow || (sawEmptyPass && dcnVblMask == 0u);
}

/* Safe RMW encoders for OTG[h]_OTG_GLOBAL_SYNC_STATUS (0x5049 + h*0x80):
 * strips all W1C clear bits (0x00410410) before toggling VUPDATE_NO_LOCK_INT_EN (bit 12)
 * or asserting VUPDATE_NO_LOCK_EVENT_CLEAR (bit 16). */
static inline uint32_t encodeOtgVblIrqAck(uint32_t cur) {
    return (cur & ~0x00410410u) | (1u << 16);
}

static inline uint32_t encodeOtgVblIrqEnable(uint32_t cur) {
    return (cur & ~0x00410410u) | (1u << 12);
}

static inline uint32_t encodeOtgVblIrqDisable(uint32_t cur) {
    return (cur & ~(0x00410410u | (1u << 12))) | (1u << 16);
}

/* ---- 6. Multi-Client VMID Eviction Victim Selection ---- */
struct VmidSlotPick {
    bool     ready;   /* true = slot is empty or retired and can be claimed now; false = wait on waitSeq */
    uint32_t slot;
    uint64_t waitSeq;
};

static inline VmidSlotPick selectVmidSlot(const uint32_t *owners, const uint64_t *slotLastSeq,
                                          uint32_t numSlots, uint32_t rrCursor, uint64_t seqRetiredNow) {
    if (!owners || !slotLastSeq || numSlots == 0u)
        return VmidSlotPick{false, 0u, 0ull};
    const uint32_t start = rrCursor % numSlots;
    /* Pass 1: prefer an empty slot */
    for (uint32_t i = 0; i < numSlots; i++) {
        const uint32_t idx = (start + i) % numSlots;
        if (owners[idx] == 0u)
            return VmidSlotPick{true, idx, 0ull};
    }
    /* Pass 2: prefer any slot whose owner has already retired on hardware */
    for (uint32_t i = 0; i < numSlots; i++) {
        const uint32_t idx = (start + i) % numSlots;
        if (slotLastSeq[idx] <= seqRetiredNow)
            return VmidSlotPick{true, idx, 0ull};
    }
    /* Pass 3: all slots busy — wait for the slot with the earliest in-flight sequence */
    uint32_t best = start;
    uint64_t minSeq = slotLastSeq[start];
    for (uint32_t i = 1; i < numSlots; i++) {
        const uint32_t idx = (start + i) % numSlots;
        if (slotLastSeq[idx] < minSeq) {
            minSeq = slotLastSeq[idx];
            best = idx;
        }
    }
    return VmidSlotPick{false, best, minSeq};
}

/* ---- 7. VCN 4.0.2 Unified Ring Alignment & Per-Engine Fence Isolation ---- */
static constexpr uint32_t kVcnRingAlignMask = 0x3Fu; /* 64 dwords (256 B) per MIT vcn_v4_0_unified_ring_vm_funcs */

enum EngineClass : uint8_t {
    kEngineUnknown = 0u,
    kEngineGc      = 1u, /* GFX + Compute queues */
    kEngineVcn     = 2u, /* VCN 4.0.2 unified ring */
};

static inline uint32_t vcnPadDwordsToAlign(uint32_t wptr) {
    return (64u - (wptr & kVcnRingAlignMask)) & kVcnRingAlignMask;
}

static inline uint32_t vcnPacketDwords(uint32_t numIbs) {
    return ((numIbs * 5u + 6u) + kVcnRingAlignMask) & ~kVcnRingAlignMask;
}

static inline uint64_t canonicalizeGpuVa48(uint64_t va) {
    return (va & (1ull << 47)) ? (va | 0xFFFF000000000000ull) : (va & 0x0000FFFFFFFFFFFFull);
}

/* Validate a 48-bit AMD GFX11 GPUVM mapping range:
 *  - page-aligned gpuVa & mapSize, non-zero mapSize <= maxMapBytes (default 8 GiB, up to 32 GiB on 64 GiB RAM),
 *  - no 64-bit or 48-bit wrap, accepts canonical low/high halves and un-sign-extended 48-bit VAs,
 *    while rejecting garbage upper 16 bits or crossing the canonical hole across bit 47. */
static inline bool isValidGpuVaRange(uint64_t gpuVa, uint64_t mapSize,
                                     uint64_t maxMapBytes = (8ull << 30)) {
    if (maxMapBytes < (1ull << 30))
        maxMapBytes = (8ull << 30);
    if ((gpuVa & 4095ull) != 0ull || (mapSize & 4095ull) != 0ull ||
        mapSize == 0ull || mapSize > maxMapBytes) {
        return false;
    }
    if (mapSize > (UINT64_MAX - gpuVa))
        return false;
    const uint64_t hi16 = gpuVa >> 48;
    if (hi16 != 0ull && hi16 != 0xFFFFull)
        return false;
    const uint64_t va48 = gpuVa & 0x0000FFFFFFFFFFFFull;
    if (hi16 == 0xFFFFull && (va48 & (1ull << 47)) == 0ull)
        return false;
    if (mapSize > ((1ull << 48) - va48))
        return false;
    const uint64_t end48 = va48 + mapSize - 1ull;
    if (((va48 ^ end48) & (1ull << 47)) != 0ull)
        return false;
    return true;
}

static inline bool vcnFenceReached(uint32_t hwDone32, uint64_t targetSeq) {
    return static_cast<int32_t>(hwDone32 - static_cast<uint32_t>(targetSeq)) >= 0;
}

static inline uint64_t selectEngineRetiredSeq(EngineClass eng, uint64_t gcRet, uint64_t vcnRet) {
    return (eng == kEngineVcn) ? vcnRet : gcRet;
}

/* ---- 8. GFX11 SQ_CMD Soft Recovery, Compute In-Ring VM Flush & S0i3 VMID Rebind ---- */
/* Official MIT gfx_v11_0_ring_soft_recovery (SQ_CMD):
 *   CMD(3:0) = 3 (KILL), MODE(6:4) = 1 (BROADCAST), CHECK_VMID(7) = 1, VM_ID(31:28) = vmid */
static inline uint32_t encodeSqCmdKill(uint32_t vmid, bool allWaves) {
    return 0x13u | (allWaves ? 0u : (0x80u | ((vmid & 0xFu) << 28)));
}

/* Compute MEC pipe caches VMID page-table bases; emit in-ring ENG1 VM flush whenever
 * the bound client or monotonic 64-bit page-table generation changed, or after S0i3 wake reset. */
static inline bool needsComputeRingVmFlush(uint32_t seenClient, uint64_t seenGen,
                                           uint32_t clientId, uint64_t vmGen) {
    return (seenClient == 0u) || (seenClient != clientId) || (seenGen != vmGen);
}

/* S0i3 wake VMID rebind predicate: re-program whenever forced, base drifted, or CNTL
 * differs from full ENABLE_CONTEXT|DEPTH=3|ALL_FAULT_ENABLE_DEFAULT (0x01FFFE07u). */
static inline bool shouldRebindVmidOnWake(bool forceRebind,
                                          uint32_t curLo, uint32_t curHi,
                                          uint32_t wantLo, uint32_t wantHi,
                                          uint32_t curCntl, uint32_t wantCntl) {
    return forceRebind || (curLo != wantLo) || (curHi != wantHi) || (curCntl != wantCntl);
}

/* ---- 9. IB Size Validation, VCN DPG-Idle Wake Detection & PTE_FRAG Overlap Splitting ---- */
static constexpr uint32_t kMaxIbBytes = 0x3FFFFCu; /* 20-bit dword count max (4 MiB - 4 B) */

static inline bool isValidIbBytes(uint32_t ibBytes) {
    return ibBytes > 0u && ibBytes <= kMaxIbBytes && (ibBytes & 3u) == 0u;
}

/* Under VCN 4.0.2 DPG-idle (UVD_POWER_STATUS == 0x105), VCN core registers are power-gated and
 * may return 0 or 0xdeadbeef for rb_base_lo even while the ring & firmware are healthy.
 * Only declare VCN lost when power status is dead (0xFFFFFFFF / 0xdeadbeef) or power is active
 * (not DPG-idle) while rb_base_lo is zeroed. */
static inline bool isVcnLostOnWake(uint32_t vps, uint32_t vrb) {
    if (vps == 0xFFFFFFFFu || vps == 0xdeadbeefu)
        return true;
    const bool isDpgIdle = ((vps & 0x105u) == 0x105u) || ((vps & 0xFFu) == 0x05u);
    if (isDpgIdle)
        return false;
    return vrb == 0u;
}

/* Multiplicative hash bucket for 4 KiB physical page-table addresses (power-of-two table size) */
static inline uint32_t ptHashBucket(uint64_t pa, uint32_t tableSize) {
    if (tableSize == 0u) return 0u;
    return static_cast<uint32_t>(((pa >> 12) * 2654435761ull) >> 19) & (tableSize - 1u);
}

/* Strip PTE_FRAG bits from any surviving sibling PTEs of an existing super-fragment that
 * straddles [startIdx .. startIdx + count) inside a 512-entry 2 MiB leaf page table.
 * Returns true if any sibling PTE outside [startIdx, startIdx + count) was modified. */
static inline bool stripLeafFragOverlaps(uint64_t *entries, uint32_t startIdx, uint32_t count,
                                         uint64_t validMask, uint32_t fragShift,
                                         uint32_t *outFlushStart = nullptr,
                                         uint32_t *outFlushEnd = nullptr) {
    if (!entries || count == 0u || startIdx >= 512u)
        return false;
    const uint32_t endIdx = (startIdx + count <= 512u) ? (startIdx + count) : 512u;
    const uint64_t fragClearMask = ~(0x1Full << fragShift);
    bool touched = false;
    uint32_t minIdx = startIdx;
    uint32_t maxIdx = endIdx;
    for (uint32_t idx = startIdx; idx < endIdx; idx++) {
        const uint64_t ent = entries[idx];
        if ((ent & validMask) == 0ull)
            continue;
        const uint32_t fb = static_cast<uint32_t>((ent >> fragShift) & 0x1Fu);
        if (fb == 0u)
            continue;
        const uint32_t fragPages = (fb < 9u) ? (1u << fb) : 512u;
        const uint32_t fragBase = idx & ~(fragPages - 1u);
        const uint32_t fragEnd  = (fragBase + fragPages <= 512u) ? (fragBase + fragPages) : 512u;
        if (fragBase < startIdx || fragEnd > endIdx) {
            for (uint32_t s = fragBase; s < fragEnd; s++) {
                if (s < startIdx || s >= endIdx) {
                    if ((entries[s] & validMask) != 0ull && ((entries[s] >> fragShift) & 0x1Fu) != 0u) {
                        entries[s] &= fragClearMask;
                        touched = true;
                    }
                }
            }
            if (fragBase < minIdx) minIdx = fragBase;
            if (fragEnd > maxIdx)  maxIdx = fragEnd;
        }
    }
    if (outFlushStart) *outFlushStart = minIdx;
    if (outFlushEnd)   *outFlushEnd = maxIdx;
    return touched;
}

/* ---- 10. CP_DEBUG UTCL1 Halt-Disable, PCIe MSI Cap Layout, Post-Wake MSI Proof & Fault Decode ---- */
static constexpr uint32_t kCpDebugUtcl1HaltDisable = (1u << 15); /* 0x8000 */

static inline bool needsCpDebugHaltDisable(uint32_t cpDebugVal) {
    return (cpDebugVal & kCpDebugUtcl1HaltDisable) == 0u;
}

/* Standard PCIe 3.0 MSI capability writable dword count from Message Control register:
 * bit 7 = 64-bit address capable, bit 8 = Per-Vector Masking capable. */
static inline uint32_t msiCapWritableDwords(uint16_t msiCtl) {
    const bool is64 = (msiCtl & 0x0080u) != 0u;
    const bool pvm  = (msiCtl & 0x0100u) != 0u;
    if (is64) return pvm ? 5u : 4u; /* +4 AddrLo, +8 AddrHi, +12 Data, (+16 Mask) */
    return pvm ? 4u : 3u;           /* +4 Addr, +8 Data, (+12 Mask) */
}

/* Require at least one post-wake MSI delivery before relying on long 16 ms fallback sleeps,
 * so if PCIe MSI ever stalled after S0i3 wake, waitSequence() stays on 50 us fast polling. */
static inline bool isMsiProvenSinceWake(bool ihActive, uint64_t irqCount, uint64_t wakeIrqBase) {
    return ihActive && (irqCount > wakeIrqBase);
}

struct Gfx11FaultDecoded {
    uint32_t vmid;
    uint32_t cid;
    uint32_t rw;
    uint32_t atomic;
    uint32_t mappingErr;
    uint32_t permFaults;
    uint32_t walkerErr;
    uint32_t moreFaults;
};

static inline Gfx11FaultDecoded decodeGfx11FaultStatus(uint32_t status) {
    Gfx11FaultDecoded d{};
    d.moreFaults = status & 0x1u;
    d.walkerErr  = (status >> 1) & 0x7u;
    d.permFaults = (status >> 4) & 0xFu;
    d.mappingErr = (status >> 8) & 0x1u;
    d.cid        = (status >> 9) & 0x1FFu;
    d.rw         = (status >> 18) & 0x1u;
    d.atomic     = (status >> 19) & 0x1u;
    d.vmid       = (status >> 20) & 0xFu;
    return d;
}

/* ---- 11. Adaptive SMU Idle Polling Backoff (White-Mac 250 -> 500 -> 1000 -> 2000 ms) ---- */
struct SmuPollDecision {
    uint32_t nextMs;
    uint32_t nextIdleStreak;
};

static inline SmuPollDecision evalSmuPollPeriodMs(uint32_t basePeriodMs,
                                                  bool pausedOrSleeping,
                                                  bool raceBurstActive,
                                                  uint32_t raceFastMs,
                                                  bool idleBackoffEn,
                                                  bool gfxoffReadyAndAllowed,
                                                  bool vcnBoosted,
                                                  int gpuBusyPct,
                                                  int curGfxclkMhz,
                                                  int dpmMinMhz,
                                                  uint32_t curIdleStreak) {
    const uint32_t base = (basePeriodMs >= 50u) ? basePeriodMs : 250u;
    if (pausedOrSleeping) {
        return {250u, 0u};
    }
    if (raceBurstActive) {
        const uint32_t fast = (raceFastMs >= 50u && raceFastMs < base) ? raceFastMs : 50u;
        return {fast, 0u};
    }
    if (idleBackoffEn && gfxoffReadyAndAllowed && !vcnBoosted) {
        if (gpuBusyPct <= 0) {
            const uint32_t nextStreak = (curIdleStreak < 8u) ? (curIdleStreak + 1u) : 8u;
            uint32_t target = base;
            if (nextStreak == 1u)      target = 500u;
            else if (nextStreak == 2u) target = 1000u;
            else                       target = 2000u;
            return {(target > base) ? target : base, nextStreak};
        }
        /* Light low-clock desktop (1..8% busy at min DPM floor ~800 MHz): gently back off up to 1000 ms */
        const int minFloor = (dpmMinMhz > 0) ? dpmMinMhz : 800;
        if (gpuBusyPct <= 8 && (curGfxclkMhz <= 0 || curGfxclkMhz <= minFloor + 50)) {
            const uint32_t nextStreak = (curIdleStreak < 2u) ? (curIdleStreak + 1u) : 2u;
            const uint32_t target = (nextStreak == 1u) ? 500u : 1000u;
            return {(target > base) ? target : base, nextStreak};
        }
    }
    return {base, 0u};
}

static inline SmuPollDecision evalSmuPollPeriodMs(uint32_t basePeriodMs,
                                                  bool pausedOrSleeping,
                                                  bool raceBurstActive,
                                                  uint32_t raceFastMs,
                                                  bool idleBackoffEn,
                                                  bool gfxoffReadyAndAllowed,
                                                  int gpuBusyPct,
                                                  uint32_t curIdleStreak) {
    return evalSmuPollPeriodMs(basePeriodMs, pausedOrSleeping, raceBurstActive, raceFastMs,
                               idleBackoffEn, gfxoffReadyAndAllowed, false, gpuBusyPct,
                               0, 800, curIdleStreak);
}

/* Normalize submission delta over a backed-off poll interval back to basePeriodMs
 * so 500/1000/2000 ms idle polls never falsely accumulate into a Race-to-Idle hardBurst. */
static inline uint32_t normalizeSubmitDelta(uint32_t rawDelta, uint32_t basePeriodMs, uint32_t actualPollMs) {
    if (rawDelta == 0u || basePeriodMs == 0u || actualPollMs <= basePeriodMs)
        return rawDelta;
    const uint64_t scaled = (static_cast<uint64_t>(rawDelta) * basePeriodMs + actualPollMs - 1u) / actualPollMs;
    return (scaled > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(scaled);
}

/* ---- 11b. VCN 4.0.2 Active VCLK/DCLK Boost Retry + Idle VCLK Watchdog ---- */
enum VcnBoostAction : uint8_t {
    kVcnBoostNoop    = 0u,
    kVcnBoostApply   = 1u,
    kVcnBoostRelease = 2u,
};

struct VcnBoostDecision {
    VcnBoostAction action;
    uint32_t       arg;
    uint32_t       nextIdleHighTicks;
    bool           isWatchdog;
};

static constexpr uint32_t kVcnReleaseMaxRetries   = 8u;
static constexpr uint32_t kVcnWatchdogVclkThresh  = 1000u; /* Phoenix idle DPM0 VCLK <= 800 MHz */
static constexpr uint32_t kVcnWatchdogMinTicks    = 3u;
static constexpr uint32_t kVcnWatchdogCooldownTks = 8u;

static inline VcnBoostDecision evalVcnBoostStep(int pmVcnBoost,
                                                bool vcnActive,
                                                bool currentlyBoosted,
                                                uint32_t appliedArg,
                                                uint32_t curVclkMhz,
                                                uint32_t idleHighTicks,
                                                uint32_t releaseRetries,
                                                uint32_t watchdogCooldownTicks) {
    if (pmVcnBoost > 0 && vcnActive) {
        const uint32_t vclkFloor = (pmVcnBoost >= 2) ? 1600u : 1200u;
        const uint32_t dclkFloor = (pmVcnBoost >= 2) ? 1200u : 900u;
        const uint32_t wantArg   = (vclkFloor << 16) | dclkFloor;
        if (!currentlyBoosted || appliedArg != wantArg) {
            return {kVcnBoostApply, wantArg, 0u, false};
        }
        return {kVcnBoostNoop, 0u, 0u, false};
    }
    if (currentlyBoosted) {
        if (releaseRetries < kVcnReleaseMaxRetries) {
            return {kVcnBoostRelease, 0u, 0u, false};
        }
        /* Exhausted fast retries: fall back to watchdog cooldown so a dead SMU isn't spammed */
    }
    if (!vcnActive && curVclkMhz > kVcnWatchdogVclkThresh) {
        const uint32_t nextTicks = (idleHighTicks < 64u) ? (idleHighTicks + 1u) : 64u;
        if (nextTicks >= kVcnWatchdogMinTicks && watchdogCooldownTicks == 0u) {
            return {kVcnBoostRelease, 0u, 0u, true};
        }
        return {kVcnBoostNoop, 0u, nextTicks, false};
    }
    return {kVcnBoostNoop, 0u, 0u, false};
}

/* ---- 11c. RAM-Scaled PT Pool, Lazy Empty-PT Retention & TLB Submit Policy ---- */
static constexpr uint32_t kPtReclaimWatermark = 3328u; /* legacy 4096-pool default */

struct PtPoolConfig {
    uint32_t maxPtPages;
    uint32_t hashSize;
    uint32_t reclaimWatermark;
    uint32_t cacheCap;
};

/* Scale GPUVM PT pool capacity to match dynamic UMA/GTT budget (1 leaf PT = 2 MiB VA):
 *   - <= 12 GiB GTT (16 GiB RAM) -> 16,384 PTs (32 GiB VA ceiling, ~704 KiB metadata, hash 32768)
 *   -  > 12 GiB GTT (>=32 GiB RAM) -> 32,768 PTs (64 GiB VA ceiling, ~1.4 MiB metadata, hash 65536)
 * uint16_t hash table indices support up to 65,535 PT slots cleanly (slot 0 reserved). */
static inline PtPoolConfig computePtPoolConfig(uint64_t gttCapBytes) {
    if (gttCapBytes > (12ull << 30)) {
        return PtPoolConfig{32768u, 65536u, 24576u, 1024u};
    }
    return PtPoolConfig{16384u, 32768u, 12288u, 1024u};
}

static inline bool shouldReclaimEmptyPt(uint64_t ptUsed, uint64_t watermark = kPtReclaimWatermark) {
    return ptUsed >= watermark;
}

struct SubmitTlbAction {
    bool needHwFlush;
    bool drainRetire;
};

/* Avoid redundant second ENG17 hardware TLB flush when pendingRetire was already covered by
 * an earlier flush on a previous submission and only waited for GPU sequence retirement. */
static inline SubmitTlbAction decideSubmitTlbAction(bool tlbDirty, bool hasPendingRetire,
                                                    bool retireReady, bool retireTlbFlushed) {
    if (tlbDirty) {
        return SubmitTlbAction{true, hasPendingRetire && retireReady};
    }
    if (hasPendingRetire && retireReady) {
        return SubmitTlbAction{!retireTlbFlushed, true};
    }
    return SubmitTlbAction{false, false};
}

/* Host-imported BOs wrap user-task virtual addresses (IOMemoryDescriptor::withAddressRange):
 * NEVER defer their complete()/release() into pendingRetire past freeBo() returning to userspace,
 * so user munmap()/IOSurface teardown can never race with delayed kernel unwire. */
static inline bool canDeferBoRetire(bool tlbDeferEnabled, bool sleeping,
                                    bool hostImported, bool hasUntrackedMaps,
                                    uint32_t pendingCount, uint32_t pendingCap,
                                    uint64_t pendingBytes, uint64_t boBytes,
                                    uint64_t maxRetireBytes) {
    if (hostImported || hasUntrackedMaps)
        return false;
    if (!tlbDeferEnabled && !sleeping)
        return false;
    if (pendingCount >= pendingCap)
        return false;
    if (!sleeping && (boBytes > maxRetireBytes || pendingBytes > maxRetireBytes - boBytes))
        return false;
    return true;
}

struct DualHubTlbAction {
    bool flushPrimary;
    bool flushOther;
    bool drainRetire;
};

/* Cross-hub (GFXHUB + MMHUB) submit TLB & retire coordinator: when a client holds VMIDs on
 * both hubs and pendingRetire is ready to drain, flush the peer hub too if its TLB is still
 * dirty/unflushed before unwiring any retired BO or PT pages. */
static inline DualHubTlbAction decideDualHubSubmitTlbAction(bool primaryDirty,
                                                            bool otherBound,
                                                            bool otherDirty,
                                                            bool hasPendingRetire,
                                                            bool retireReady,
                                                            bool primaryRetireFlushed,
                                                            bool otherRetireFlushed) {
    const SubmitTlbAction base = decideSubmitTlbAction(
        primaryDirty, hasPendingRetire, retireReady, primaryRetireFlushed);
    const bool flushOther = base.drainRetire && otherBound && (otherDirty || !otherRetireFlushed);
    return DualHubTlbAction{base.needHwFlush, flushOther, base.drainRetire};
}

/* ---- 12. Batch GPUVM Map/Unmap/BO-Free Validation (Build 109, Selector 14) ---- */
struct VmBatchSummary {
    bool     valid;
    bool     allBoFree;
    bool     hasBoFree;
    bool     hasUnmap;
    bool     hasMap;
    uint32_t firstBadIdx;
};

static inline VmBatchSummary classifyVmBatch(uint32_t count, uint32_t batchFlags,
                                             const uint32_t *ops, const uint32_t *handles,
                                             const uint64_t *gpuVas, const uint64_t *mapSizes,
                                             uint32_t maxOps, uint32_t maxBos) {
    VmBatchSummary s{};
    if (count == 0u || count > maxOps || batchFlags != 0u || !ops || !handles || !gpuVas || !mapSizes)
        return s;
    bool allFree = true;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t op = ops[i];
        if (op == 5u /* NINPIA_VM_OP_BO_FREE */) {
            if (handles[i] == 0u || handles[i] >= maxBos) {
                s.firstBadIdx = i;
                return s;
            }
            s.hasBoFree = true;
        } else if (op == 1u || op == 2u || op == 3u || op == 4u) {
            allFree = false;
            if (!isValidGpuVaRange(gpuVas[i], mapSizes[i])) {
                s.firstBadIdx = i;
                return s;
            }
            if (op == 2u || op == 3u) s.hasUnmap = true;
            else                      s.hasMap = true;
        } else {
            s.firstBadIdx = i;
            return s;
        }
    }
    /* Forbid mixing BO_FREE and VA_MAP/UNMAP inside a single batch to keep barrier semantics strict */
    if (s.hasBoFree && !allFree) {
        s.firstBadIdx = 0u;
        return s;
    }
    s.valid = true;
    s.allBoFree = allFree;
    return s;
}

/* ---- 13. Hardware Async Compute (Comp0) Queue Isolation & Safety (Build 110) ---- */
static inline bool isValidSubmitIpType(uint32_t ipType) {
    return (ipType == 0u /* NINPIA_IP_GFX */) ||
           (ipType == 1u /* NINPIA_IP_COMPUTE */) ||
           (ipType == 7u /* NINPIA_IP_VCN_UNIFIED */);
}

/* Retired BOs and detached PT pages may only be unwired once ALL THREE engines
 * (Gfx0, Comp0, VCN) have retired every sequence number observed before/during unmap. */
static inline bool canReleaseRetiredMemory3(uint64_t retireGfxSeq, uint64_t retireCompSeq,
                                            uint64_t retireVcnSeq,
                                            uint64_t gfxRetiredNow, uint64_t compRetiredNow,
                                            uint64_t vcnRetiredNow) {
    if (retireGfxSeq > 0ull && gfxRetiredNow < retireGfxSeq)
        return false;
    if (retireCompSeq > 0ull && compRetiredNow < retireCompSeq)
        return false;
    if (retireVcnSeq > 0ull && vcnRetiredNow < retireVcnSeq)
        return false;
    return true;
}

/* Dual-queue (Gfx0 + Comp0) GFXHUB VMID eviction victim selection:
 * never evicts a VMID while EITHER Gfx0 or Comp0 still has an unretired IB for its owner. */
static inline VmidSlotPick selectGcVmidSlot(const uint32_t *owners,
                                            const uint64_t *slotGfxSeq,
                                            const uint64_t *slotCompSeq,
                                            uint32_t numSlots, uint32_t rrCursor,
                                            uint64_t gfxRetiredNow, uint64_t compRetiredNow) {
    if (!owners || !slotGfxSeq || !slotCompSeq || numSlots == 0u)
        return VmidSlotPick{false, 0u, 0ull};
    const uint32_t start = rrCursor % numSlots;
    for (uint32_t i = 0; i < numSlots; i++) {
        const uint32_t idx = (start + i) % numSlots;
        if (owners[idx] == 0u)
            return VmidSlotPick{true, idx, 0ull};
    }
    for (uint32_t i = 0; i < numSlots; i++) {
        const uint32_t idx = (start + i) % numSlots;
        if (slotGfxSeq[idx] <= gfxRetiredNow && slotCompSeq[idx] <= compRetiredNow)
            return VmidSlotPick{true, idx, 0ull};
    }
    uint32_t best = start;
    uint64_t bestWait = UINT64_MAX;
    for (uint32_t i = 0; i < numSlots; i++) {
        const uint32_t idx = (start + i) % numSlots;
        uint64_t slotWait = UINT64_MAX;
        if (slotGfxSeq[idx] > gfxRetiredNow && slotGfxSeq[idx] < slotWait)
            slotWait = slotGfxSeq[idx];
        if (slotCompSeq[idx] > compRetiredNow && slotCompSeq[idx] < slotWait)
            slotWait = slotCompSeq[idx];
        if (slotWait < bestWait) {
            bestWait = slotWait;
            best = idx;
        }
    }
    return VmidSlotPick{false, best, (bestWait == UINT64_MAX) ? 0ull : bestWait};
}

/* Prove Comp0 EOP MSI only when an IH interrupt fires while a solo Comp0 submission retired. */
static inline bool shouldMarkCompIrqProven(bool ihActive, bool compSoloPending,
                                           uint64_t compDoneNow, uint64_t compSoloSeq) {
    return ihActive && compSoloPending && compSoloSeq > 0ull && compDoneNow >= compSoloSeq;
}

/* Select waitSequence() sleep slice: Comp0 stays on fast waitPollUs until Comp0 MSI is
 * independently proven after boot/wake, avoiding 16 ms stalls if MEC EOP IRQ isn't firing. */
static inline uint32_t selectWaitSleepUs(bool ihActive, uint64_t irqCount, uint64_t wakeIrqBase,
                                         bool isCompWait, bool compIrqProven,
                                         int irqFallbackUs, int waitPollUs) {
    const bool msiOk = isMsiProvenSinceWake(ihActive, irqCount, wakeIrqBase) &&
                       (!isCompWait || compIrqProven);
    if (msiOk)
        return static_cast<uint32_t>(clampIhFallbackUs(irqFallbackUs));
    return static_cast<uint32_t>(waitPollUs > 0 ? waitPollUs : 50);
}

/* On S0i3 wake timeout, take optional Comp0 (qIdx==0) offline immediately so a dead MEC pipe
 * never strands a wake fence or stalls Gfx0; Gfx0 (qIdx==1) stays eligible for Stage 2 retry. */
static inline bool shouldDisableQueueOnWakeTimeout(uint32_t qIdx) {
    return qIdx == 0u;
}

/* ---- 14. Comp0 MEC Ring Alignment, Wraparound Guard & Strict Hang Isolation (Build 111) ---- */
static constexpr uint32_t kCompRingAlignMask = 0xFFu;       /* 256 dwords per MIT gfx_v11_0_ring_funcs_compute */
static constexpr uint32_t kPkt3NopPad        = 0xFFFF1000u; /* PACKET3(PACKET3_NOP, 0x3FFF) */

/* Never let a Comp0 MEC submission straddle the end of the power-of-two ring buffer:
 * if fewer than pktDw remain before wrap, pad the tail with single-dword NOPs. */
static inline uint32_t computeRingWrapPadDwords(uint64_t wptr, uint32_t ringDw, uint32_t pktDw) {
    if (ringDw == 0u || (ringDw & (ringDw - 1u)) != 0u || pktDw == 0u || pktDw > ringDw)
        return 0u;
    const uint32_t pos = static_cast<uint32_t>(wptr & (ringDw - 1u));
    const uint32_t rem = ringDw - pos;
    return (rem < pktDw) ? rem : 0u;
}

/* Pad Comp0 submissions to an exact 256-dword boundary (align_mask = 0xff) matching
 * MIT gfx_v11_0_ring_funcs_compute so MEC prefetch chunks never straddle ring wraparound. */
static inline uint32_t computeRingAlignPadDwords(uint64_t wptrAfter, uint32_t alignMask = kCompRingAlignMask) {
    if (alignMask == 0u || ((alignMask + 1u) & alignMask) != 0u)
        return 0u;
    const uint32_t mask = alignMask;
    return static_cast<uint32_t>(((mask + 1u) - (static_cast<uint32_t>(wptrAfter) & mask)) & mask);
}

/* NEVER escalate a Comp0 (qIdx==0) hang to global all-waves SQ_CMD killAll, which would
 * kill healthy WindowServer / app waves running on Gfx0 (qIdx==1). */
static inline bool shouldEscalateHangKillAll(uint32_t qIdx, uint32_t killPasses,
                                             uint32_t killVmid, uint32_t firstVmid) {
    if (qIdx == 0u)
        return false;
    return (killPasses >= 2u) || (killVmid < firstVmid);
}

/* After 2 failed per-VMID recovery passes on optional Comp0 (qIdx==0), quarantine Comp0
 * offline immediately and drain its stranded FIFO so Gfx0, GPUVM BO freeing, and GFXOFF
 * power management stay 100% healthy. */
static inline bool shouldQuarantineHungQueue(uint32_t qIdx, uint32_t killPasses) {
    return (qIdx == 0u) && (killPasses >= 2u);
}

/* ---- 15. Dynamic Unified Memory (UMA/GTT) Pool & Reported VRAM Policy ---- */
struct UmaPools {
    uint64_t gttCap;
    uint64_t gttMaxBo;
    uint64_t sysWiredCap;
};

/* Apple Silicon-style dynamic unified memory budget scaled to physical RAM (max_mem):
 *   - 16 GiB RAM -> 12 GiB GTT cap,  8 GiB max BO, 12.8 GiB wired guard
 *   - 32 GiB RAM -> 24 GiB GTT cap, 16 GiB max BO, 25.6 GiB wired guard
 *   - 64 GiB RAM -> 48 GiB GTT cap, 32 GiB max BO, 51.2 GiB wired guard
 * Optional debug.ninpia_uma_budget_mb (>0) overrides budget within [2048..49152] MiB. */
static inline UmaPools computeUmaPools(uint64_t physRamBytes, int umaBudgetOverrideMb = 0) {
    uint64_t phys = physRamBytes;
    if (phys < (4ull << 30))
        phys = 16ull << 30;
    uint64_t budget = 0ull;
    if (umaBudgetOverrideMb > 0) {
        uint64_t mb = static_cast<uint64_t>(umaBudgetOverrideMb);
        if (mb < 2048ull)  mb = 2048ull;
        if (mb > 49152ull) mb = 49152ull;
        budget = mb << 20;
    } else {
        budget = (phys >= (8ull << 30)) ? ((phys * 3ull) / 4ull) : ((phys * 2ull) / 3ull);
        if (budget < (4ull << 30))  budget = 4ull << 30;
        if (budget > (48ull << 30)) budget = 48ull << 30;
    }
    budget &= ~((1ull << 20) - 1ull);
    uint64_t maxBo = (budget * 2ull) / 3ull;
    if (maxBo < (1ull << 30)) maxBo = 1ull << 30;
    maxBo &= ~((1ull << 20) - 1ull);
    uint64_t sysCap = (phys * 4ull) / 5ull;
    if (sysCap < budget)
        sysCap = budget;
    return UmaPools{budget, maxBo, sysCap};
}

/* Report >= 2048 MiB (2 GB) VRAM to macOS / OpenGL / QuartzCore / creative apps even when
 * BIOS UMA is 512 MiB, while preserving larger 2G/4G/8G BIOS UMA and optional ninpia_vram_mb=. */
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

/* ---- 16. GFX11.0.3 (Phoenix1 / Phoenix2 / Hawk Point) Hardware WGP/CU Fuse Decoding ---- */
struct GpuCuTopology {
    uint32_t numShaderEngines;
    uint32_t numShaderArraysPerSe;
    uint32_t numCuPerSh;
    uint32_t numRbPipes;
    uint32_t enabledRbMask;
    uint32_t activeCu;
    uint32_t cuBitmap[2];
    bool     fromHw;
};

static inline uint32_t makeGrbmGfxIndexSeSa(uint32_t se, uint32_t sa) {
    /* INSTANCE_BROADCAST_WRITES (bit 30) | SE_INDEX[23:16] | SA_INDEX[15:8] */
    return 0x40000000u | ((se & 0xFFu) << 16) | ((sa & 0xFFu) << 8);
}

/* Decode active WGP/CU topology from GFX11.0.3 hardware fuse registers
 * (CC_GC_SA_UNIT_DISABLE | GC_USER_SA_UNIT_DISABLE and per-SA
 *  CC_GC_SHADER_ARRAY_CONFIG | GC_USER_SHADER_ARRAY_CONFIG), matching Linux
 * gfx_v11_0_get_wgp_active_bitmap_per_sh() / gfx_v11_0_get_cu_active_bitmap_per_sh().
 * Returns fromHw=false if any register reads 0xFFFFFFFF (power-gated) or yields 0 active CUs. */
static inline GpuCuTopology decodeGfx11PhoenixCuTopology(uint16_t pciDevId,
                                                         uint32_t saUnitDisable,
                                                         const uint32_t saShaderCfg[2]) {
    const bool isPhoenix2 = (pciDevId == 0x15C8u);
    const uint32_t maxSa = 2u;
    const uint32_t maxWgpPerSa = isPhoenix2 ? 2u : 3u;
    const uint32_t numCuPerSh = maxWgpPerSa * 2u;
    const uint32_t numRb = isPhoenix2 ? 2u : 4u;
    const uint32_t rbMask = isPhoenix2 ? 0x3u : 0xFu;

    GpuCuTopology t{1u, maxSa, numCuPerSh, numRb, rbMask, 0u, {0u, 0u}, false};
    if (saUnitDisable == 0xFFFFFFFFu)
        return t;

    const uint32_t saDisabledBits = (saUnitDisable >> 8) & 0xFFFFu;
    const uint32_t wgpMask = (1u << maxWgpPerSa) - 1u;
    uint32_t totalCu = 0u;
    for (uint32_t sa = 0u; sa < maxSa; sa++) {
        if (((saDisabledBits >> sa) & 1u) != 0u) {
            t.cuBitmap[sa] = 0u;
            continue;
        }
        if (saShaderCfg[sa] == 0xFFFFFFFFu)
            return GpuCuTopology{1u, maxSa, numCuPerSh, numRb, rbMask, 0u, {0u, 0u}, false};
        const uint32_t inactiveWgps = (saShaderCfg[sa] >> 16) & 0xFFFFu;
        const uint32_t activeWgps = (~inactiveWgps) & wgpMask;
        uint32_t cuBits = 0u;
        for (uint32_t w = 0u; w < maxWgpPerSa; w++) {
            if (((activeWgps >> w) & 1u) != 0u) {
                cuBits |= (3u << (2u * w));
                totalCu += 2u;
            }
        }
        t.cuBitmap[sa] = cuBits;
    }
    if (totalCu < 2u || totalCu > maxSa * numCuPerSh)
        return GpuCuTopology{1u, maxSa, numCuPerSh, numRb, rbMask, 0u, {0u, 0u}, false};
    t.activeCu = totalCu;
    t.fromHw = true;
    return t;
}

static inline GpuCuTopology defaultPhoenixCuTopology(uint16_t pciDevId, uint8_t pciRevId) {
    if (pciDevId == 0x15C8u) {
        return GpuCuTopology{1u, 2u, 4u, 2u, 0x3u, 4u, {0x3u, 0x3u}, false};
    }
    const bool rev760 = (pciDevId == 0x15BFu) &&
                        (pciRevId == 0xC2u || pciRevId == 0xC6u || pciRevId == 0xC8u ||
                         pciRevId == 0xD2u || pciRevId == 0xD6u || pciRevId == 0xD8u);
    if (rev760) {
        return GpuCuTopology{1u, 2u, 6u, 4u, 0xFu, 8u, {0xFu, 0xFu}, false};
    }
    return GpuCuTopology{1u, 2u, 6u, 4u, 0xFu, 12u, {0x3Fu, 0x3Fu}, false};
}

} /* namespace ninpia::kmd */

#endif /* NINPIA_KMD_POLICIES_HPP */
