/*
 * test_ninpia_kmd_unit.cpp — ASan+UBSan unit test suite for all NinpiaKMD policies.
 * SPDX-License-Identifier: MIT
 */
#include "NinpiaKmdPolicies.hpp"
#include <cassert>
#include <cstdio>

int main() {
    using namespace ninpia::kmd;

    /* 1. SMU DPM recovery + Race-to-Idle desktop anti-oscillation */
    {
        bool fb = false;
        auto r1 = resolveDpmRange(800, 2700, 2700, 800, true, &fb);
        assert(r1.lo == 800 && r1.hi == 2700 && !fb);
        auto r2 = resolveDpmRange(0, 0, 2700, 800, false, &fb);
        assert(r2.lo == 0 && r2.hi == 0 && !fb);
        auto r3 = resolveDpmRange(0, 0, 2700, 800, true, &fb);
        assert(r3.lo == 800 && r3.hi == 2700 && fb);

        ClkRange idleR = clampClkRange(0, 1000, 800, 2700);
        ClkRange burstR = clampClkRange(0, 1500, 800, 2700);
        bool b = false, d = false;
        int cap = stepRaceGovernor(0, 28, 55, idleR, burstR, 55, 48, 300, 40, &b, &d);
        assert(cap == 1000 && !b && !d);
        cap = stepRaceGovernor(cap, 45, 50, idleR, burstR, 55, 48, 300, 40, &b, &d);
        assert(cap == 1500 && b && !d);
        cap = stepRaceGovernor(cap, 10, 0, idleR, burstR, 55, 48, 300, 40, &b, &d);
        assert(cap == 1000 && !b && d);

        /* Mode 2 Eco governor: idles at lo, boosts on busy >= upBusy, steps down on busy < 25 */
        ClkRange ecoR = clampClkRange(0, 1200, 800, 2700);
        int eco = stepEcoGovernor(0, 10, ecoR, 55, 200);
        assert(eco == 800);
        eco = stepEcoGovernor(eco, 60, ecoR, 55, 200);
        assert(eco == 1200);
        eco = stepEcoGovernor(eco, 35, ecoR, 55, 200); /* deadband 25..54 holds */
        assert(eco == 1200);
        eco = stepEcoGovernor(eco, 10, ecoR, 55, 200);
        assert(eco == 1000);
        eco = stepEcoGovernor(eco, 10, ecoR, 55, 200);
        assert(eco == 800);
    }

    /* 2. Full L1/L2 PTE+PDE0..2 VM TLB invalidation & Fast GFXOFF timer */
    {
        assert(makeVmInvReq(8u) == 0x00F80100u);
        assert(makeVmInvReq(0u) == 0x00F80001u);
        assert(makeVmInvReq(16u) == 0x00F8FFFFu);
        auto g1 = evalGfxoffTimer(true, true, true, false, true, 0, false, 20000000ull, 5000000ull, 10, 0, 4);
        assert(g1.action == kGfxoffAllowNow);
        auto g2 = evalGfxoffTimer(true, true, true, false, true, 0, true, 20000000ull, 5000000ull, 10, 0, 4);
        assert(g2.action == kGfxoffRearm && g2.rearmMs == 10u);
        auto g3 = evalGfxoffTimer(true, true, true, false, true, 1, false, 20000000ull, 5000000ull, 10, 0, 4);
        assert(g3.action == kGfxoffNoop);
        /* Delay guard: only 4 ms elapsed with 10 ms delay must NOT allow GFXOFF yet */
        auto g4 = evalGfxoffTimer(true, true, true, false, true, 0, false, 9000000ull, 5000000ull, 10, 0, 4);
        assert(g4.action == kGfxoffRearm && g4.rearmMs >= 5u && g4.rearmMs <= 7u);

        /* DMA-UAF prevention: GEM_VA(UNMAP) + BO_FREE with deferred TLB MUST still sync TLB even when mapCount==0! */
        assert(!boNeedsTlbSyncOnFree(0u, false, false, true,  true));  /* never mapped -> safe immediate free */
        assert(!boNeedsTlbSyncOnFree(0u, true,  false, false, false)); /* already flushed TLB -> safe */
        assert( boNeedsTlbSyncOnFree(0u, true,  false, true,  false)); /* UNMAP deferred GFX TLB -> MUST sync! */
        assert( boNeedsTlbSyncOnFree(0u, true,  false, false, true));  /* UNMAP deferred MMHUB TLB -> MUST sync! */
        assert( boNeedsTlbSyncOnFree(1u, true,  false, false, false)); /* still mapped -> MUST sync! */
        assert( boNeedsTlbSyncOnFree(0u, true,  true,  false, false)); /* untracked sparse maps -> MUST sync! */
        /* Retired BOs/PTs may only be unwired once BOTH GC and VCN have retired their sequences */
        assert( canReleaseRetiredMemory(100ull, 50ull, 100ull, 50ull));
        assert(!canReleaseRetiredMemory(100ull, 50ull,  99ull, 50ull));
        assert(!canReleaseRetiredMemory(100ull, 50ull, 100ull, 49ull));
        assert( canReleaseRetiredMemory(0ull,   0ull,    0ull,  0ull));
    }

    /* 3. Batched leaf-PT + GFX11 PTE_FRAG */
    {
        auto s1 = nextLeafFragStep(0x100000ull, 0x200000ull, 512, 256, true);
        assert(s1.pages == 256u && s1.fragBits == 8u);
        auto s2 = nextLeafFragStep(0x40000ull, 0x80000ull, 128, 64, true);
        assert(s2.pages == 64u && s2.fragBits == 6u);
        auto s3 = nextLeafFragStep(0x10000ull, 0x20000ull, 32, 16, true);
        assert(s3.pages == 16u && s3.fragBits == 4u);
        auto s4 = nextLeafFragStep(0x11000ull, 0x20000ull, 32, 16, true);
        assert(s4.pages == 1u && s4.fragBits == 0u);
    }

    /* 4. Contig BO allocator & exponential backoff */
    {
        assert(shouldTryContigBo(true, 256 * 1024, 256, 1000ull, 0ull));
        assert(!shouldTryContigBo(true, 512 * 1024, 256, 1000ull, 0ull));
        auto c1 = evaluateContigAttempt(true, 3000000ull, 1000000000ull, 0u);
        assert(c1.tripped && c1.nextStreak == 1u && c1.backoffUntilNs == 31000000000ull);
        auto c2 = evaluateContigAttempt(false, 500000ull, 32000000000ull, c1.nextStreak);
        assert(c2.tripped && c2.nextStreak == 2u && c2.backoffUntilNs == 92000000000ull);
    }

    /* 5. IH v6.0 ring math (IH_RB_WPTR__RB_OVERFLOW is bit 0, NOT bit 31!) */
    {
        assert(ihAdvanceRptr(4064u) == 0u);
        assert(ihHasOverflow(0x00000021u));
        assert(!ihHasOverflow(0x00000020u));
        assert(!ihHasOverflow(0x80000020u));
        assert(ihCleanWptr(0x00000021u) == 0x20u);
        assert(ihCleanWptr(0x00001FE1u) == 0xFE0u);
        assert(kIhCntlWptrOverflowClr == (1u << 31));
        assert(clampIhFallbackUs(100) == 250 && clampIhFallbackUs(99999) == 50000);
    }

    /* 6. Multi-client VMID eviction victim selection */
    {
        const uint32_t owners1[8] = {1, 2, 0, 4, 5, 6, 7, 8};
        const uint64_t seqs1[8]   = {10, 11, 0, 12, 13, 14, 15, 16};
        auto p1 = selectVmidSlot(owners1, seqs1, 8u, 0u, 5ull);
        assert(p1.ready && p1.slot == 2u && p1.waitSeq == 0ull);

        const uint32_t owners2[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        const uint64_t seqs2[8]   = {20, 18, 10, 22, 25, 24, 19, 21};
        auto p2 = selectVmidSlot(owners2, seqs2, 8u, 3u, 15ull);
        assert(p2.ready && p2.slot == 2u && p2.waitSeq == 0ull);

        auto p3 = selectVmidSlot(owners2, seqs2, 8u, 0u, 5ull);
        assert(!p3.ready && p3.slot == 2u && p3.waitSeq == 10ull);
    }

    /* 7. VCN 4.0.2 64-dw alignment, 48-bit VA canonicalization & per-engine retirement isolation */
    {
        assert(vcnPadDwordsToAlign(0u) == 0u);
        assert(vcnPadDwordsToAlign(11u) == 53u);
        assert(((11u + vcnPadDwordsToAlign(11u)) & kVcnRingAlignMask) == 0u);
        assert(vcnPadDwordsToAlign(64u) == 0u);
        assert(vcnPacketDwords(1u) == 64u);
        assert(vcnPacketDwords(12u) == 128u);
        assert(canonicalizeGpuVa48(0x0000800012340000ull) == 0xFFFF800012340000ull);
        assert(canonicalizeGpuVa48(0x0000000100000000ull) == 0x0000000100000000ull);
        assert(vcnFenceReached(346u, 346ull));
        assert(vcnFenceReached(350u, 346ull));
        assert(!vcnFenceReached(345u, 346ull));
        /* 32-bit wrap-around check */
        assert(vcnFenceReached(2u, 0xFFFFFFFFull));
        assert(!vcnFenceReached(0xFFFFFFFEu, 0xFFFFFFFFull));
        /* Stuck VCN seq=346 (vcnRet=345) must NEVER poison GFX seq=347 (gcRet=347)! */
        assert(selectEngineRetiredSeq(kEngineGc, 347ull, 345ull) == 347ull);
        assert(selectEngineRetiredSeq(kEngineVcn, 347ull, 345ull) == 345ull);
    }

    /* 8. GFX11 SQ_CMD soft-recovery encoding, Compute ENG1 VM flush & S0i3 VMID rebind */
    {
        /* Broadcast kill all waves: CMD=3 | MODE=1 -> 0x13 */
        assert(encodeSqCmdKill(10u, true)  == 0x00000013u);
        /* VMID-targeted kill (VMID 10): CMD=3 | MODE=1 | CHECK_VMID=1 | VM_ID=10<<28 -> 0xA0000093 */
        assert(encodeSqCmdKill(10u, false) == 0xA0000093u);
        assert(encodeSqCmdKill(8u,  false) == 0x80000093u);
        assert(encodeSqCmdKill(15u, false) == 0xF0000093u);

        /* Compute MEC in-ring VM flush: triggers on cold/post-S0i3 reset, client switch, or gen bump */
        assert(needsComputeRingVmFlush(0u, 0u, 1u, 1u));
        assert(needsComputeRingVmFlush(1u, 5u, 2u, 5u));
        assert(needsComputeRingVmFlush(1u, 5u, 1u, 6u));
        assert(!needsComputeRingVmFlush(1u, 5u, 1u, 5u));

        /* S0i3 VMID rebind detects forceRebind, base drift, AND missing *_FAULT_ENABLE_DEFAULT bits! */
        assert(shouldRebindVmidOnWake(true,  0x1007u, 0x1u, 0x1007u, 0x1u, 0x01FFFE07u, 0x01FFFE07u));
        assert(shouldRebindVmidOnWake(false, 0x1007u, 0x1u, 0x1007u, 0x1u, 0x00555407u, 0x01FFFE07u));
        assert(shouldRebindVmidOnWake(false, 0x2007u, 0x1u, 0x1007u, 0x1u, 0x01FFFE07u, 0x01FFFE07u));
        assert(!shouldRebindVmidOnWake(false, 0x1007u, 0x1u, 0x1007u, 0x1u, 0x01FFFE07u, 0x01FFFE07u));

        /* 48-bit GFX11 canonical GPUVM range validator (must accept BOTH low half & 0xFFFF8000... high half!) */
        assert(isValidGpuVaRange(0x0000000000100000ull, 0x10000ull));      /* canonical low VA */
        assert(isValidGpuVaRange(0xFFFF800000000000ull, 0x013D0000ull));   /* canonical high VA (Metal IOSurface!) */
        assert(isValidGpuVaRange(0xFFFFFFFFF0000000ull, 0x0FFE0000ull));   /* top of canonical high VA */
        assert(isValidGpuVaRange(0x0000800000000000ull, 0x01000000ull));   /* un-sign-extended 48-bit high VA */
        assert(!isValidGpuVaRange(0xFFFF800000000001ull, 0x1000ull));      /* unaligned VA */
        assert(!isValidGpuVaRange(0xFFFF800000000000ull, 0x1001ull));      /* unaligned size */
        assert(!isValidGpuVaRange(0xFFFF800000000000ull, 0ull));           /* zero size */
        assert(!isValidGpuVaRange(0xFFFF800000000000ull, (8ull << 30) + 4096ull)); /* > 8 GiB */
        assert(!isValidGpuVaRange(0x1234800000000000ull, 0x1000ull));      /* garbage upper 16 bits */
        assert(!isValidGpuVaRange(0xFFFF000000100000ull, 0x1000ull));      /* 0xFFFF prefix with bit47=0 */
        assert(!isValidGpuVaRange(0x00007FFFFFFFF000ull, 0x2000ull));      /* crosses canonical hole bit47 0->1 */
        assert(!isValidGpuVaRange(0xFFFFFFFFFFFFF000ull, 0x2000ull));      /* wraps 64-bit UINT64_MAX */
    }

    /* 9. IB size bounds, VCN DPG-idle wake detection, PT hash bucket & PTE_FRAG overlap stripping */
    {
        assert(isValidIbBytes(4u));
        assert(isValidIbBytes(kMaxIbBytes));
        assert(!isValidIbBytes(0u));
        assert(!isValidIbBytes(6u));
        assert(!isValidIbBytes(kMaxIbBytes + 4u));

        /* VCN DPG-idle (0x105 / 0x05) is healthy even when rb_base_lo reads 0 while power-gated */
        assert(!isVcnLostOnWake(0x105u, 0u));
        assert(!isVcnLostOnWake(0x105u, 0x80023b00u));
        assert(!isVcnLostOnWake(0x005u, 0u));
        assert(!isVcnLostOnWake(0x101u, 0x80023b00u));
        assert( isVcnLostOnWake(0x101u, 0u));
        assert( isVcnLostOnWake(0xFFFFFFFFu, 0x80023b00u));
        assert( isVcnLostOnWake(0xdeadbeefu, 0x80023b00u));

        /* PT hash bucket stays strictly within power-of-two table bounds */
        for (uint64_t p = 0; p < 64; p++) {
            uint32_t b = ptHashBucket((0x100000000ull + (p << 12)), 8192u);
            assert(b < 8192u);
        }

        /* Partial overwrite / unmap inside a 64K (16-page, frag=4) fragment MUST strip sibling frag bits */
        uint64_t leaf[512];
        for (uint32_t i = 0; i < 512u; i++) leaf[i] = 0ull;
        constexpr uint64_t kValid = 1ull;
        constexpr uint32_t kFragShift = 7u;
        for (uint32_t i = 32u; i < 48u; i++) {
            leaf[i] = ((0x200000ull + (static_cast<uint64_t>(i) << 12)) & ~0xFFFull) | kValid | (4ull << kFragShift);
        }
        uint32_t fs = 0, fe = 0;
        /* Unmapping/overwriting [36..40) inside [32..48) must strip frag=4 from [32..36) and [40..48) */
        bool stripped = stripLeafFragOverlaps(leaf, 36u, 4u, kValid, kFragShift, &fs, &fe);
        assert(stripped && fs == 32u && fe == 48u);
        for (uint32_t i = 32u; i < 36u; i++) assert(((leaf[i] >> kFragShift) & 0x1Fu) == 0u);
        for (uint32_t i = 40u; i < 48u; i++) assert(((leaf[i] >> kFragShift) & 0x1Fu) == 0u);
        /* Full aligned range [64..80) needs no sibling strip */
        for (uint32_t i = 64u; i < 80u; i++) {
            leaf[i] = ((0x400000ull + (static_cast<uint64_t>(i) << 12)) & ~0xFFFull) | kValid | (4ull << kFragShift);
        }
        assert(!stripLeafFragOverlaps(leaf, 64u, 16u, kValid, kFragShift, &fs, &fe));
    }

    /* 10. CP_DEBUG UTCL1 halt-disable, PCIe MSI cap sizing, post-wake MSI proof & GFX11 fault decode */
    {
        assert(needsCpDebugHaltDisable(0x00000000u));
        assert(needsCpDebugHaltDisable(0x00007FFFu));
        assert(!needsCpDebugHaltDisable(0x00008000u));
        assert(!needsCpDebugHaltDisable(0x12348001u));

        assert(msiCapWritableDwords(0x0001u) == 3u); /* 32-bit, no PVM */
        assert(msiCapWritableDwords(0x0101u) == 4u); /* 32-bit + PVM */
        assert(msiCapWritableDwords(0x0081u) == 4u); /* 64-bit, no PVM */
        assert(msiCapWritableDwords(0x0181u) == 5u); /* 64-bit + PVM */

        assert(!isMsiProvenSinceWake(false, 100ull, 50ull));
        assert(!isMsiProvenSinceWake(true,  1143939ull, 1143939ull)); /* post-wake before 1st IRQ */
        assert( isMsiProvenSinceWake(true,  1143940ull, 1143939ull)); /* proven after 1st post-wake IRQ */

        /* Exact 2026-12-30 overnight S0i3 fault signature: VMID=10, CID=4 (CPF), RW=0, PERM=0x8 (EXEC) */
        const auto d = decodeGfx11FaultStatus(0x00a00880u);
        assert(d.vmid == 10u && d.cid == 4u && d.rw == 0u && d.atomic == 0u &&
               d.mappingErr == 0u && d.permFaults == 0x8u && d.walkerErr == 0u && d.moreFaults == 0u);
    }

    /* 11. Adaptive SMU idle polling backoff (White-Mac 250 -> 500 -> 1000 -> 2000 ms) */
    {
        /* Paused/sleeping always holds 250 ms and resets idle streak */
        auto p = evalSmuPollPeriodMs(250u, true, false, 50u, true, true, 0, 5u);
        assert(p.nextMs == 250u && p.nextIdleStreak == 0u);
        /* Race burst snaps to 50 ms and clears streak */
        p = evalSmuPollPeriodMs(250u, false, true, 50u, true, true, 0, 3u);
        assert(p.nextMs == 50u && p.nextIdleStreak == 0u);
        /* GFXOFF quiescent backoff ladder: 0->500, 1->1000, 2->2000, 3+->2000 */
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, 0, 0u);
        assert(p.nextMs == 500u && p.nextIdleStreak == 1u);
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, 0, p.nextIdleStreak);
        assert(p.nextMs == 1000u && p.nextIdleStreak == 2u);
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, 0, p.nextIdleStreak);
        assert(p.nextMs == 2000u && p.nextIdleStreak == 3u);
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, 0, 8u);
        assert(p.nextMs == 2000u && p.nextIdleStreak == 8u);
        /* Light desktop busy (1..8% at min DPM floor) caps gently at 1000 ms; busy > 8% or GFXOFF disallowed snaps back to 250 ms */
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, 5, 4u);
        assert(p.nextMs == 1000u && p.nextIdleStreak == 2u);
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, 12, 4u);
        assert(p.nextMs == 250u && p.nextIdleStreak == 0u);
        p = evalSmuPollPeriodMs(250u, false, false, 50u, true, false, 0, 4u);
        assert(p.nextMs == 250u && p.nextIdleStreak == 0u);
        /* Backoff disabled stays at base */
        p = evalSmuPollPeriodMs(250u, false, false, 50u, false, true, 0, 4u);
        assert(p.nextMs == 250u && p.nextIdleStreak == 0u);
    }

    /* 12. Adaptive GFXOFF hysteresis (stops 60 Hz SMU thrash, restores 10 ms on quiet sleep) */
    {
        /* No prior allow -> keep base */
        assert(evalAdaptiveGfxoffDelayMs(10, 50000000ull, 0ull, 10u) == 10u);
        /* Woke within 16 ms of AllowGfxOff (60 Hz UI stream) -> stretch to 40 ms */
        assert(evalAdaptiveGfxoffDelayMs(10, 116000000ull, 100000000ull, 10u) == 40u);
        /* Mid-gap (45 ms) preserves 40 ms hysteresis */
        assert(evalAdaptiveGfxoffDelayMs(10, 145000000ull, 100000000ull, 40u) == 40u);
        /* Genuine quiet sleep >= 60 ms -> snaps straight back to 10 ms */
        assert(evalAdaptiveGfxoffDelayMs(10, 180000000ull, 100000000ull, 40u) == 10u);
        /* Explicit user base > 40 ms is respected */
        assert(evalAdaptiveGfxoffDelayMs(100, 116000000ull, 100000000ull, 100u) == 100u);
    }

    /* 13. Build 109 Batch VM_MAP / UNMAP / BO_FREE validation (Selector 14) */
    {
        uint32_t ops[4]     = {5u, 5u, 5u, 5u};
        uint32_t handles[4] = {1u, 2u, 3u, 4u};
        uint64_t vas[4]     = {0, 0, 0, 0};
        uint64_t szs[4]     = {0, 0, 0, 0};
        auto s1 = classifyVmBatch(4u, 0u, ops, handles, vas, szs, 16u, 4096u);
        assert(s1.valid && s1.allBoFree && s1.hasBoFree && !s1.hasMap && !s1.hasUnmap);
        /* Reject count=0, count>16, non-zero flags, handle=0 */
        assert(!classifyVmBatch(0u, 0u, ops, handles, vas, szs, 16u, 4096u).valid);
        assert(!classifyVmBatch(17u, 0u, ops, handles, vas, szs, 16u, 4096u).valid);
        assert(!classifyVmBatch(4u, 1u, ops, handles, vas, szs, 16u, 4096u).valid);
        handles[2] = 0u;
        auto sBadH = classifyVmBatch(4u, 0u, ops, handles, vas, szs, 16u, 4096u);
        assert(!sBadH.valid && sBadH.firstBadIdx == 2u);
        /* Reject mixing BO_FREE + VM_MAP in a single batch */
        handles[2] = 3u;
        ops[1] = 1u;
        vas[1] = 0xFFFF800000000000ull;
        szs[1] = 65536ull;
        assert(!classifyVmBatch(4u, 0u, ops, handles, vas, szs, 16u, 4096u).valid);
        /* Valid mixed MAP + UNMAP batch */
        uint32_t mops[2] = {1u, 2u};
        uint32_t mh[2]   = {10u, 11u};
        uint64_t mva[2]  = {0xFFFF800000000000ull, 0xFFFF800000100000ull};
        uint64_t msz[2]  = {65536ull, 65536ull};
        auto sMap = classifyVmBatch(2u, 0u, mops, mh, mva, msz, 16u, 4096u);
        assert(sMap.valid && !sMap.allBoFree && sMap.hasMap && sMap.hasUnmap);
        /* Unaligned VA in batch rejected with exact index */
        mva[1] = 0xFFFF800000100001ull;
        auto sBadVa = classifyVmBatch(2u, 0u, mops, mh, mva, msz, 16u, 4096u);
        assert(!sBadVa.valid && sBadVa.firstBadIdx == 1u);
    }

    /* 14. VCN 4.0.2 Active VCLK/DCLK Boost Retry + Idle VCLK > 1000 MHz Watchdog */
    {
        /* Active level 1 -> apply (1200<<16 | 900) */
        auto d1 = evalVcnBoostStep(1, true, false, 0u, 800u, 0u, 0u, 0u);
        assert(d1.action == kVcnBoostApply && d1.arg == ((1200u << 16) | 900u) && !d1.isWatchdog);
        /* Mid-stream level change 1 -> 2 -> immediately re-apply (1600<<16 | 1200) */
        auto d2 = evalVcnBoostStep(2, true, true, (1200u << 16) | 900u, 2400u, 0u, 0u, 0u);
        assert(d2.action == kVcnBoostApply && d2.arg == ((1600u << 16) | 1200u));
        /* Same level while active -> noop */
        auto d3 = evalVcnBoostStep(2, true, true, (1600u << 16) | 1200u, 2400u, 0u, 0u, 0u);
        assert(d3.action == kVcnBoostNoop);
        /* Idle while boosted -> release with retries up to kVcnReleaseMaxRetries */
        auto dRel = evalVcnBoostStep(2, false, true, (1600u << 16) | 1200u, 2400u, 0u, 0u, 0u);
        assert(dRel.action == kVcnBoostRelease && dRel.arg == 0u && !dRel.isWatchdog);
        auto dRel7 = evalVcnBoostStep(2, false, true, (1600u << 16) | 1200u, 2400u, 0u, kVcnReleaseMaxRetries - 1u, 0u);
        assert(dRel7.action == kVcnBoostRelease && !dRel7.isWatchdog);
        /* Exhausted fast retries falls back to watchdog cadence rather than spamming */
        auto dExh = evalVcnBoostStep(2, false, true, (1600u << 16) | 1200u, 2400u, 0u, kVcnReleaseMaxRetries, 0u);
        assert(dExh.action == kVcnBoostNoop && dExh.nextIdleHighTicks == 1u);
        /* Idle at nominal 800 MHz never triggers watchdog */
        auto dNom = evalVcnBoostStep(0, false, false, 0u, 800u, 10u, 0u, 0u);
        assert(dNom.action == kVcnBoostNoop && dNom.nextIdleHighTicks == 0u);
        /* Idle stuck > 1000 MHz for 3 ticks fires watchdog release, then respects cooldown */
        auto w1 = evalVcnBoostStep(0, false, false, 0u, 2400u, 0u, 0u, 0u);
        assert(w1.action == kVcnBoostNoop && w1.nextIdleHighTicks == 1u);
        auto w2 = evalVcnBoostStep(0, false, false, 0u, 2400u, 1u, 0u, 0u);
        assert(w2.action == kVcnBoostNoop && w2.nextIdleHighTicks == 2u);
        auto w3 = evalVcnBoostStep(0, false, false, 0u, 2400u, 2u, 0u, 0u);
        assert(w3.action == kVcnBoostRelease && w3.arg == 0u && w3.isWatchdog);
        auto wCd = evalVcnBoostStep(0, false, false, 0u, 2400u, 2u, 0u, 4u);
        assert(wCd.action == kVcnBoostNoop && !wCd.isWatchdog);
    }

    /* 15. Two-Tier Light-Desktop SMU Poll Backoff + Submit Delta Normalization */
    {
        /* Pure silent idle -> 500 -> 1000 -> 2000 ms */
        auto p1 = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 0, 800, 800, 0u);
        assert(p1.nextMs == 500u && p1.nextIdleStreak == 1u);
        auto p2 = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 0, 800, 800, 1u);
        assert(p2.nextMs == 1000u && p2.nextIdleStreak == 2u);
        auto p3 = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 0, 800, 800, 2u);
        assert(p3.nextMs == 2000u && p3.nextIdleStreak == 3u);
        /* Light low-clock desktop (busy 7% @ 800 MHz) -> gently backs off 500 -> 1000 ms max */
        auto l1 = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 7, 800, 800, 0u);
        assert(l1.nextMs == 500u && l1.nextIdleStreak == 1u);
        auto l2 = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 7, 800, 800, 1u);
        assert(l2.nextMs == 1000u && l2.nextIdleStreak == 2u);
        auto l3 = evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 7, 800, 800, 2u);
        assert(l3.nextMs == 1000u && l3.nextIdleStreak == 2u);
        /* High clock (> dpmMin+50) or vcnBoosted or !gfxoffAllowed never backs off */
        assert(evalSmuPollPeriodMs(250u, false, false, 50u, true, true, false, 7, 1100, 800, 1u).nextMs == 250u);
        assert(evalSmuPollPeriodMs(250u, false, false, 50u, true, true, true,  0, 800,  800, 1u).nextMs == 250u);
        assert(evalSmuPollPeriodMs(250u, false, false, 50u, true, false, false, 0, 800, 800, 1u).nextMs == 250u);
        /* Submit-delta normalization prevents 1000 ms poll from causing false hardBurst */
        assert(normalizeSubmitDelta(40u, 250u, 250u) == 40u);
        assert(normalizeSubmitDelta(40u, 250u, 1000u) == 10u);
        assert(normalizeSubmitDelta(1u,  250u, 2000u) == 1u);
    }

    /* 16. Lazy Empty-PT Retention Watermark */
    {
        assert(!shouldReclaimEmptyPt(0u));
        assert(!shouldReclaimEmptyPt(1200u));
        assert(!shouldReclaimEmptyPt(kPtReclaimWatermark - 1u));
        assert(shouldReclaimEmptyPt(kPtReclaimWatermark));
        assert(shouldReclaimEmptyPt(4096u));
    }

    /* 17. Hardware Async Compute (Comp0) Isolation & Safety Policies (Build 110) */
    {
        /* Strict ip_type whitelist */
        assert(isValidSubmitIpType(0u));
        assert(isValidSubmitIpType(1u));
        assert(isValidSubmitIpType(7u));
        assert(!isValidSubmitIpType(2u));
        assert(!isValidSubmitIpType(6u));
        assert(!isValidSubmitIpType(99u));

        /* 3-engine retired memory safety (never unwire while Comp0 OR Gfx0 OR VCN in flight) */
        assert(canReleaseRetiredMemory3(10u, 20u, 5u, 10u, 20u, 5u));
        assert(!canReleaseRetiredMemory3(10u, 20u, 5u, 9u, 20u, 5u));
        assert(!canReleaseRetiredMemory3(10u, 20u, 5u, 10u, 19u, 5u));
        assert(!canReleaseRetiredMemory3(10u, 20u, 5u, 10u, 20u, 4u));
        assert(canReleaseRetiredMemory3(10u, 0u, 0u, 10u, 0u, 0u));

        /* Dual-queue (Gfx0 + Comp0) GFXHUB VMID eviction safety */
        const uint32_t owners[4] = {1u, 2u, 3u, 4u};
        const uint64_t gfxSeq[4]  = {100u, 105u, 110u, 120u};
        const uint64_t compSeq[4] = {200u,  90u, 150u, 115u};
        /* Slot 1 retired on BOTH Gfx0(<=105) and Comp0(<=100), while slot 0 still busy on Comp0(200)! */
        auto pFree = selectGcVmidSlot(owners, gfxSeq, compSeq, 4u, 0u, 105u, 100u);
        assert(pFree.ready && pFree.slot == 1u && pFree.waitSeq == 0ull);
        /* All slots busy on at least one queue -> wait for earliest unretired seq (slot 0 gfx=100 vs slot 1 gfx=105) */
        auto pBusy = selectGcVmidSlot(owners, gfxSeq, compSeq, 4u, 0u, 95u, 95u);
        assert(!pBusy.ready && pBusy.slot == 0u && pBusy.waitSeq == 100u);
        /* Gfx0 retired everywhere (>=120) but Comp0 still in flight on all slots -> picks min Comp0 seq (slot 1 = 102) */
        const uint64_t compBusy[4] = {200u, 102u, 150u, 115u};
        auto pCompBusy = selectGcVmidSlot(owners, gfxSeq, compBusy, 4u, 0u, 120u, 100u);
        assert(!pCompBusy.ready && pCompBusy.slot == 1u && pCompBusy.waitSeq == 102u);

        /* Comp0 EOP MSI proof & wait sleep selection */
        assert(!shouldMarkCompIrqProven(false, true, 50u, 50u));
        assert(!shouldMarkCompIrqProven(true, false, 50u, 50u));
        assert(!shouldMarkCompIrqProven(true, true, 49u, 50u));
        assert(shouldMarkCompIrqProven(true, true, 50u, 50u));
        /* Gfx wait uses 16 ms fallback once MSI proven, while Comp0 stays on 250 us fast poll until Comp0 MSI proven */
        assert(selectWaitSleepUs(true, 10u, 5u, false, false, 16000, 250) == 16000u);
        assert(selectWaitSleepUs(true, 10u, 5u, true,  false, 16000, 250) == 250u);
        assert(selectWaitSleepUs(true, 10u, 5u, true,  true,  16000, 250) == 16000u);
        assert(selectWaitSleepUs(true, 5u,  5u, true,  true,  16000, 250) == 250u);

        /* S0i3 wake timeout disables optional Comp0 (0) without disabling Gfx0 (1) */
        assert(shouldDisableQueueOnWakeTimeout(0u));
        assert(!shouldDisableQueueOnWakeTimeout(1u));
    }

    /* 18. Comp0 MEC Ring Alignment, Wraparound Guard & Strict Hang Isolation (Build 111) */
    {
        /* Wraparound pad prevents MEC packet from straddling end of ring */
        assert(computeRingWrapPadDwords(0ull, 4096u, 256u) == 0u);
        assert(computeRingWrapPadDwords(3840ull, 4096u, 256u) == 0u);
        assert(computeRingWrapPadDwords(3900ull, 4096u, 256u) == 196u);
        assert(computeRingWrapPadDwords(1000ull, 1024u, 256u) == 24u);
        assert(computeRingWrapPadDwords(768ull, 1024u, 256u) == 0u);
        /* 256-dw align_mask=0xff chunk alignment */
        assert(computeRingAlignPadDwords(0ull) == 0u);
        assert(computeRingAlignPadDwords(8ull) == 248u);
        assert(computeRingAlignPadDwords(256ull) == 0u);
        assert(computeRingAlignPadDwords(257ull) == 255u);
        assert(computeRingAlignPadDwords(4096ull) == 0u);
        /* Comp0 (q=0) NEVER escalates to global SQ_CMD killAll, whereas Gfx0 (q=1) still does on pass >= 2 */
        assert(!shouldEscalateHangKillAll(0u, 1u, 9u, 8u));
        assert(!shouldEscalateHangKillAll(0u, 2u, 9u, 8u));
        assert(!shouldEscalateHangKillAll(0u, 5u, 0u, 8u));
        assert(!shouldEscalateHangKillAll(1u, 1u, 9u, 8u));
        assert(shouldEscalateHangKillAll(1u, 2u, 9u, 8u));
        assert(shouldEscalateHangKillAll(1u, 1u, 0u, 8u));
        /* Comp0 quarantines offline after 2 failed passes; Gfx0 never self-disables */
        assert(!shouldQuarantineHungQueue(0u, 1u));
        assert(shouldQuarantineHungQueue(0u, 2u));
        assert(!shouldQuarantineHungQueue(1u, 2u));
        assert(!shouldQuarantineHungQueue(1u, 16u));
    }

    /* 19. Dynamic Unified Memory (UMA/GTT) Pool & >= 2 GB Reported VRAM Policy */
    {
        const auto p16 = computeUmaPools(16ull << 30, 0);
        assert(p16.gttCap == (12ull << 30));
        assert(p16.gttMaxBo == (8ull << 30));
        assert(p16.sysWiredCap == ((16ull << 30) * 4ull) / 5ull);

        const auto p32 = computeUmaPools(32ull << 30, 0);
        assert(p32.gttCap == (24ull << 30));
        assert(p32.gttMaxBo == (16ull << 30));
        assert(p32.sysWiredCap >= p32.gttCap);

        const auto p64 = computeUmaPools(64ull << 30, 0);
        assert(p64.gttCap == (48ull << 30));
        assert(p64.gttMaxBo == (32ull << 30));
        assert(isValidGpuVaRange(0xFFFF800000000000ull, 16ull << 30, p32.gttMaxBo));
        assert(!isValidGpuVaRange(0xFFFF800000000000ull, (16ull << 30) + 4096ull, p32.gttMaxBo));

        /* Explicit sysctl override clamping [2048..49152] MiB */
        const auto pOv = computeUmaPools(16ull << 30, 6144);
        assert(pOv.gttCap == (6144ull << 20) && pOv.gttMaxBo == (4096ull << 20));
        assert(computeUmaPools(16ull << 30, 512).gttCap == (2048ull << 20));
        assert(computeUmaPools(16ull << 30, 99999).gttCap == (49152ull << 20));

        /* Reported VRAM: 2048 MB floor on 512M/1G BIOS UMA, preserves real 2G/4G/8G UMA, honors override */
        assert(computeReportedVramMb(512ull << 20, 0)  == 2048u);
        assert(computeReportedVramMb(1024ull << 20, 0) == 2048u);
        assert(computeReportedVramMb(2048ull << 20, 0) == 2048u);
        assert(computeReportedVramMb(4096ull << 20, 0) == 4096u);
        assert(computeReportedVramMb(8192ull << 20, 0) == 8192u);
        assert(computeReportedVramMb(512ull << 20, 4096) == 4096u);
    }

    /* 20. GFX11.0.3 Hardware WGP/CU Fuse Topology Decoding (780M 12-CU / 760M 8-CU / 740M 4-CU) */
    {
        assert(makeGrbmGfxIndexSeSa(0u, 0u) == 0x40000000u);
        assert(makeGrbmGfxIndexSeSa(0u, 1u) == 0x40000100u);

        /* Full Phoenix1 Radeon 780M: 1 SE, 2 SA active, 0 inactive WGPs -> 12 CU, bitmap [0x3F, 0x3F] */
        const uint32_t cfg780[2] = {0x00000000u, 0x00000000u};
        const auto t780 = decodeGfx11PhoenixCuTopology(0x15BFu, 0x00000000u, cfg780);
        assert(t780.fromHw && t780.activeCu == 12u);
        assert(t780.cuBitmap[0] == 0x3Fu && t780.cuBitmap[1] == 0x3Fu);
        assert(t780.numCuPerSh == 6u && t780.numRbPipes == 4u && t780.enabledRbMask == 0xFu);

        /* Harvested Phoenix1 Radeon 760M: WGP2 disabled on each SA (inactive=0x4 << 16) -> 8 CU, [0x0F, 0x0F] */
        const uint32_t cfg760[2] = {0x00040000u, 0x00040000u};
        const auto t760 = decodeGfx11PhoenixCuTopology(0x15BFu, 0x00000000u, cfg760);
        assert(t760.fromHw && t760.activeCu == 8u);
        assert(t760.cuBitmap[0] == 0x0Fu && t760.cuBitmap[1] == 0x0Fu);

        /* Asymmetric harvested 760M: WGP1 disabled on SA0 (0x2), WGP0 disabled on SA1 (0x1) -> 8 CU, [0x33, 0x3C] */
        const uint32_t cfg760Asym[2] = {0x00020000u, 0x00010000u};
        const auto t760Asym = decodeGfx11PhoenixCuTopology(0x1900u, 0x00000000u, cfg760Asym);
        assert(t760Asym.fromHw && t760Asym.activeCu == 8u);
        assert(t760Asym.cuBitmap[0] == 0x33u && t760Asym.cuBitmap[1] == 0x3Cu);

        /* Phoenix2 Radeon 740M (0x15C8): 2 WGPs/SA max, WGP1 disabled on each SA -> 4 CU, [0x3, 0x3], 2 RB */
        const uint32_t cfg740[2] = {0x00020000u, 0x00020000u};
        const auto t740 = decodeGfx11PhoenixCuTopology(0x15C8u, 0x00000000u, cfg740);
        assert(t740.fromHw && t740.activeCu == 4u);
        assert(t740.cuBitmap[0] == 0x3u && t740.cuBitmap[1] == 0x3u);
        assert(t740.numCuPerSh == 4u && t740.numRbPipes == 2u && t740.enabledRbMask == 0x3u);

        /* Phoenix2 740M with SA1 fused off (SA_DISABLE bit 1 = 0x200) and SA0 full (2 WGPs = 4 CU) */
        const uint32_t cfg740Sa1Off[2] = {0x00000000u, 0xFFFFFFFFu};
        const auto t740Sa = decodeGfx11PhoenixCuTopology(0x15C8u, 0x00000200u, cfg740Sa1Off);
        assert(t740Sa.fromHw && t740Sa.activeCu == 4u);
        assert(t740Sa.cuBitmap[0] == 0xFu && t740Sa.cuBitmap[1] == 0x0u);

        /* Power-gated / invalid MMIO (0xFFFFFFFF) MUST fail cleanly with fromHw=false */
        const uint32_t cfgDead[2] = {0xFFFFFFFFu, 0x00000000u};
        assert(!decodeGfx11PhoenixCuTopology(0x15BFu, 0xFFFFFFFFu, cfg780).fromHw);
        assert(!decodeGfx11PhoenixCuTopology(0x15BFu, 0x00000000u, cfgDead).fromHw);
        const uint32_t cfgAllOff[2] = {0xFFFF0000u, 0xFFFF0000u};
        assert(!decodeGfx11PhoenixCuTopology(0x15BFu, 0x00000000u, cfgAllOff).fromHw);

        /* Cold fallback matches expected SKU defaults */
        assert(defaultPhoenixCuTopology(0x15BFu, 0xC7u).activeCu == 12u);
        assert(defaultPhoenixCuTopology(0x15BFu, 0xC6u).activeCu == 8u);
        assert(defaultPhoenixCuTopology(0x15C8u, 0xC1u).activeCu == 4u);
    }

    /* 21. RAM-Scaled GPUVM PT Pool Config & Submit TLB Double-Flush Elimination (Build 113) */
    {
        /* 16 GiB RAM (12 GiB GTT) -> 16,384 PTs (32 GiB VA ceiling), hash 32768, watermark 12288 */
        const auto pt16 = computePtPoolConfig(12ull << 30);
        assert(pt16.maxPtPages == 16384u);
        assert(pt16.hashSize == 32768u && (pt16.hashSize & (pt16.hashSize - 1u)) == 0u);
        assert(pt16.maxPtPages <= 65535u); /* Fits uint16_t hash index */
        assert(pt16.reclaimWatermark == 12288u && pt16.reclaimWatermark < pt16.maxPtPages);
        assert(pt16.cacheCap == 1024u);
        assert(!shouldReclaimEmptyPt(12287u, pt16.reclaimWatermark));
        assert(shouldReclaimEmptyPt(12288u, pt16.reclaimWatermark));

        /* 32 GiB+ RAM (24 GiB GTT) -> 32,768 PTs (64 GiB VA ceiling), hash 65536 */
        const auto pt32 = computePtPoolConfig(24ull << 30);
        assert(pt32.maxPtPages == 32768u);
        assert(pt32.hashSize == 65536u && (pt32.hashSize & (pt32.hashSize - 1u)) == 0u);
        assert(pt32.maxPtPages <= 65535u);
        assert(pt32.reclaimWatermark == 24576u);

        /* Submit TLB decision: avoid redundant second ENG17 flush when pendingRetire was already flushed */
        const auto aDirtyReady = decideSubmitTlbAction(true, true, true, false);
        assert(aDirtyReady.needHwFlush && aDirtyReady.drainRetire);
        const auto aDirtyWait = decideSubmitTlbAction(true, true, false, false);
        assert(aDirtyWait.needHwFlush && !aDirtyWait.drainRetire);
        /* Next submit: tlbDirty=false, retireReady=true, retireTlbFlushed=true -> drain WITHOUT HW flush! */
        const auto aAlreadyFlushed = decideSubmitTlbAction(false, true, true, true);
        assert(!aAlreadyFlushed.needHwFlush && aAlreadyFlushed.drainRetire);
        /* Safety: if pendingRetire was NOT flushed yet (e.g. post-sleep reset), MUST still HW flush! */
        const auto aUnflushed = decideSubmitTlbAction(false, true, true, false);
        assert(aUnflushed.needHwFlush && aUnflushed.drainRetire);
        /* Nothing dirty and retire not ready -> complete no-op */
        const auto aNoop = decideSubmitTlbAction(false, true, false, true);
        assert(!aNoop.needHwFlush && !aNoop.drainRetire);
    }

    /* 22. OSSSYS IH v6.0 DCN OTG VUPDATE_NO_LOCK Classification & MSI-Proof Isolation (Wave 3) */
    {
        /* SOC21_IH_CLIENTID_DCN (0x04) + src_id 0x57..0x5A -> heads 0..3 */
        for (uint32_t h = 0u; h < 4u; h++) {
            const uint32_t dw0 = 0x04u | ((0x57u + h) << 8);
            const auto cls = classifyIhIvDw0(dw0);
            assert(cls.isDcnVbl && cls.dcnHead == h);
        }
        /* Wrong client_id (e.g. 0x06 PCIE0, 0x0A GC, 0x12 VMC) or non-VUPDATE src_id MUST NOT match */
        assert(!classifyIhIvDw0(0x06u | (0x57u << 8)).isDcnVbl);
        assert(!classifyIhIvDw0(0x0Au | (0xB5u << 8)).isDcnVbl); /* GC EOP */
        assert(!classifyIhIvDw0(0x04u | (0x3Cu << 8)).isDcnVbl); /* VSTARTUP */
        assert(!classifyIhIvDw0(0x04u | (0x5Bu << 8)).isDcnVbl); /* OTG4 out of 4-head range */

        /* Pure DCN VBL IVs MUST NOT wake GPU waiters or advance fIrqCount */
        assert(!shouldWakeGpuOnIhDrain(false, false, false, 0x1u));
        assert(!shouldWakeGpuOnIhDrain(false, false, true,  0x1u));
        /* Non-DCN IVs, overflow, or genuine empty-ring GPU wake MUST wake GPU waiters */
        assert(shouldWakeGpuOnIhDrain(true,  false, false, 0x1u));
        assert(shouldWakeGpuOnIhDrain(false, true,  false, 0x1u));
        assert(shouldWakeGpuOnIhDrain(false, false, true,  0x0u));

        /* OTG_GLOBAL_SYNC_STATUS RMW encoders preserve unrelated bits while stripping W1C clear bits */
        const uint32_t sample = 0x00411411u; /* VSTARTUP_EN + VUPDATE_NO_LOCK_EN + all W1C bits set */
        assert(encodeOtgVblIrqAck(sample)     == 0x00011001u); /* preserves bit0 & bit12, sets ONLY bit16 */
        assert(encodeOtgVblIrqEnable(0x1u)    == 0x00001001u); /* sets bit12, preserves bit0, no W1C */
        assert(encodeOtgVblIrqDisable(sample) == 0x00010001u); /* clears bit12, sets bit16, preserves bit0 */
    }

    /* 23. GPUVM Host-Import Sync Retire & Cross-Hub (GFX+MMHUB) TLB Hardening (Build 114) */
    {
        /* Host-imported user-task BOs MUST NEVER defer complete()/release() into pendingRetire */
        assert(!canDeferBoRetire(true,  false, true,  false, 0u, 128u, 0ull, 4096ull, 128ull << 20));
        assert(!canDeferBoRetire(true,  true,  true,  false, 0u, 128u, 0ull, 4096ull, 128ull << 20));
        /* Untracked BOs, disabled defer, cap full, or byte limit exceeded -> cannot defer */
        assert(!canDeferBoRetire(true,  false, false, true,  0u, 128u, 0ull, 4096ull, 128ull << 20));
        assert(!canDeferBoRetire(false, false, false, false, 0u, 128u, 0ull, 4096ull, 128ull << 20));
        assert(!canDeferBoRetire(true,  false, false, false, 128u, 128u, 0ull, 4096ull, 128ull << 20));
        assert(!canDeferBoRetire(true,  false, false, false, 1u, 128u, 127ull << 20, 2ull << 20, 128ull << 20));
        /* Normal kernel-owned BO within cap -> safely deferred */
        assert(canDeferBoRetire(true,   false, false, false, 1u, 128u, 10ull << 20, 4ull << 20, 128ull << 20));
        assert(canDeferBoRetire(false,  true,  false, false, 1u, 128u, 200ull << 20, 4ull << 20, 128ull << 20));

        /* Dual-hub (GFXHUB + MMHUB) submit TLB coordinator */
        /* Single-hub client (otherBound=false): never requests peer flush */
        const auto dhSingle = decideDualHubSubmitTlbAction(true, false, true, true, true, false, false);
        assert(dhSingle.flushPrimary && !dhSingle.flushOther && dhSingle.drainRetire);
        /* Dual-hub client draining retire while peer hub is still dirty -> MUST flush BOTH hubs! */
        const auto dhBothDirty = decideDualHubSubmitTlbAction(true, true, true, true, true, false, false);
        assert(dhBothDirty.flushPrimary && dhBothDirty.flushOther && dhBothDirty.drainRetire);
        /* Dual-hub client draining retire when primary was already flushed but peer was not -> flush peer ONLY */
        const auto dhPeerOnly = decideDualHubSubmitTlbAction(false, true, false, true, true, true, false);
        assert(!dhPeerOnly.flushPrimary && dhPeerOnly.flushOther && dhPeerOnly.drainRetire);
        /* Dual-hub client when BOTH hubs already flushed & clean -> drain with ZERO extra HW flushes */
        const auto dhClean = decideDualHubSubmitTlbAction(false, true, false, true, true, true, true);
        assert(!dhClean.flushPrimary && !dhClean.flushOther && dhClean.drainRetire);
        /* Dual-hub client when retire not ready yet -> do NOT flush peer hub prematurely */
        const auto dhNotReady = decideDualHubSubmitTlbAction(true, true, true, true, false, false, false);
        assert(dhNotReady.flushPrimary && !dhNotReady.flushOther && !dhNotReady.drainRetire);
    }

    std::printf("PASS: test_ninpia_kmd_unit (SMU DPM+Race+IdleBackoff+VcnWatchdog, Adaptive GFXOFF, Batch VM sel14, RAM-Scaled PT Pool + Dual-Hub TLB + HostImport Sync Retire, IH v6.0 DCN VBL Isolation, Comp0 Isolation/VMID/MSI/Wake/WrapAlign/Quarantine, PTE_FRAG+Split, Contig Backoff, VMID Evict, VCN4 DPG/Isolation, GFX11 SQ_CMD/ENG1/S0i3-VMID/CanonVA/IB, CP_DEBUG/MSI/FaultDecode, Dynamic UMA/GTT + >=2GB VRAM + HW CU Fuse Topology)\n");
    return 0;
}
