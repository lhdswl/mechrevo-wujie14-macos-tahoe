/*
 * NinpiaRings.cpp — Clean-room GFX / Compute / VCN 4.0.2 ring scheduler,
 *                   IH v6.0 MSI fence wakeups, and SQ_CMD wave-kill recovery.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaRings.hpp"
#include "NinpiaKmdService.hpp"
#include "NinpiaGpuVm.hpp"
#include "NinpiaSmuPm.hpp"
#include "ninpia/NinpiaAmdRegs.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>

namespace ninpia::kmd {

static constexpr uint32_t kPkt3AcquireMem    = 0xC0065800u;
static constexpr uint32_t kPkt3PfpSyncMe     = 0xC0004200u; /* PACKET3_PFP_SYNC_ME (0x42) */
static constexpr uint32_t kPkt3IbGfx         = 0xC0023F00u; /* PACKET3_INDIRECT_BUFFER (0x3F) */
static constexpr uint32_t kPkt3IbCompute     = 0xC0023F00u; /* PACKET3_INDIRECT_BUFFER (0x3F) */
static constexpr uint32_t kPkt3ReleaseMem    = 0xC0064900u;
static constexpr uint32_t kIbValidBit        = 1u << 23;    /* INDIRECT_BUFFER_VALID (Compute MEC) */
static constexpr uint32_t kGfx11GcrAll       = 0x0000C3B1u;

RingScheduler::RingScheduler(NinpiaKMD *kmd) : fKmd(kmd) {}
RingScheduler::~RingScheduler() { stop(); }

bool RingScheduler::init() {
    fQueueLock = IOLockAlloc();
    fVcnLock   = IOLockAlloc();
    fWaitLock  = IOLockAlloc();
    fIhLock    = IOLockAlloc();
    if (!fQueueLock || !fVcnLock || !fWaitLock || !fIhLock) return false;
    fHangCall = thread_call_allocate(onHangTimer, this);
    if (fHangCall) {
        uint64_t d = 0;
        clock_interval_to_deadline(500u, kMillisecondScale, &d);
        thread_call_enter_delayed(fHangCall, d);
    }
    return true;
}

void RingScheduler::stop() {
    fStop = true;
    (void)registerHwVblCallback(nullptr, false);
    (void)setIrqFenceEnabled(false);
    if (fHangCall) {
        thread_call_cancel_wait(fHangCall);
        thread_call_free(fHangCall);
        fHangCall = nullptr;
    }
    if (fIhBuf) {
        fIhBuf->complete();
        OSSafeReleaseNULL(fIhBuf);
    }
    if (fIrqSrc && fIrqWl) {
        fIrqWl->removeEventSource(fIrqSrc);
        OSSafeReleaseNULL(fIrqSrc);
    }
    OSSafeReleaseNULL(fIrqWl);
    if (fIhLock)    { IOLockFree(fIhLock);    fIhLock = nullptr; }
    if (fWaitLock)  { IOLockFree(fWaitLock);  fWaitLock = nullptr; }
    if (fVcnLock)   { IOLockFree(fVcnLock);   fVcnLock = nullptr; }
    if (fQueueLock) { IOLockFree(fQueueLock); fQueueLock = nullptr; }
}

void RingScheduler::ringPut(GcQueue &q, uint32_t idx, uint32_t val) const {
    const uint32_t slot = static_cast<uint32_t>((q.wptr + idx) & (q.ringDw - 1u));
    volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + q.ringOff);
    ring[slot] = val;
}

uint64_t RingScheduler::readQueueFence(const GcQueue &q) const {
    if (!q.ready || !fKmd || !fKmd->hasBar0()) return 0ull;
    /* BAR0 is PAT=WC (uncached for CPU reads on x86_64) and GPU RELEASE_MEM writes through
     * coherent GL2/DF directly to VRAM, so read the 64-bit fence directly without hammering
     * NBIO HDP MMIO on every poll/wait/reap iteration. */
    __asm__ __volatile__("lfence" ::: "memory");
    volatile const uint32_t *fp = reinterpret_cast<volatile const uint32_t *>(fKmd->bar0Virt() + q.fenceOff);
    return static_cast<uint64_t>(fp[0]) | (static_cast<uint64_t>(fp[1]) << 32);
}

uint32_t RingScheduler::readVcnFence() const {
    if (!fVcnReady || !fKmd || !fKmd->hasBar0()) return 0u;
    __asm__ __volatile__("lfence" ::: "memory");
    volatile const uint32_t *vfp = reinterpret_cast<volatile const uint32_t *>(fKmd->bar0Virt() + fVcnFenceOff);
    return *vfp;
}

void RingScheduler::publishSeq(uint64_t seq) {
    uint64_t cur = __atomic_load_n(&fSeqPublished, __ATOMIC_ACQUIRE);
    while (seq > cur &&
           !__atomic_compare_exchange_n(&fSeqPublished, &cur, seq, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
}

void RingScheduler::reapQueue(GcQueue &q) {
    const uint64_t done = readQueueFence(q);
    uint32_t h = __atomic_load_n(&q.head, __ATOMIC_RELAXED);
    const uint32_t t = __atomic_load_n(&q.tail, __ATOMIC_RELAXED);
    while (h != t && q.fseq[h & (kFifoDepth - 1u)] <= done) {
        q.doneEnd = q.fend[h & (kFifoDepth - 1u)];
        h++;
    }
    __atomic_store_n(&q.head, h, __ATOMIC_RELEASE);
}

void RingScheduler::reapVcn() {
    if (!fVcnReady) return;
    const uint32_t vdone = readVcnFence();
    uint32_t h = __atomic_load_n(&fVcnHead, __ATOMIC_RELAXED);
    const uint32_t t = __atomic_load_n(&fVcnTail, __ATOMIC_RELAXED);
    while (h != t && static_cast<uint32_t>(t - h) <= kFifoDepth) {
        const uint32_t idx = h & (kFifoDepth - 1u);
        const uint64_t s = __atomic_load_n(&fVcnFseq[idx], __ATOMIC_ACQUIRE);
        if (!vcnFenceReached(vdone, s))
            break;
        fVcnDoneEnd = fVcnFend[idx];
        h++;
    }
    __atomic_store_n(&fVcnHead, h, __ATOMIC_RELEASE);
}

bool RingScheduler::anyQueueBusy() const {
    for (uint32_t i = 0; i < kNumGcQueues; i++) {
        const GcQueue &q = fQueues[i];
        if (!q.ready) continue;
        const uint32_t h = __atomic_load_n(&q.head, __ATOMIC_ACQUIRE);
        const uint32_t t = __atomic_load_n(&q.tail, __ATOMIC_ACQUIRE);
        if (h != t && static_cast<uint32_t>(t - h) <= kFifoDepth) {
            const uint64_t latest = __atomic_load_n(&q.fseq[(t - 1u) & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE);
            if (readQueueFence(q) < latest)
                return true;
        }
    }
    /* Include VCN 4.0.2 unified ring so VCN-only workloads stay protected by the hang watchdog! */
    if (__atomic_load_n(&fVcnReady, __ATOMIC_ACQUIRE)) {
        const uint32_t vh = __atomic_load_n(&fVcnHead, __ATOMIC_ACQUIRE);
        const uint32_t vt = __atomic_load_n(&fVcnTail, __ATOMIC_ACQUIRE);
        if (vh != vt && static_cast<uint32_t>(vt - vh) <= kFifoDepth)
            return true;
    }
    return false;
}

void RingScheduler::syncSubmitBarrier(bool includeVcn) const {
    if (fQueueLock) {
        IOLockLock(fQueueLock);
        IOLockUnlock(fQueueLock);
    }
    if (includeVcn && fVcnLock) {
        IOLockLock(fVcnLock);
        IOLockUnlock(fVcnLock);
    }
}

void RingScheduler::triggerHangRecovery() {
    checkHangs();
}

uint64_t RingScheduler::queueSeqRetired(uint32_t qIdx) const {
    const uint64_t pub = __atomic_load_n(&fSeqPublished, __ATOMIC_ACQUIRE);
    if (qIdx >= kNumGcQueues)
        return pub;
    const GcQueue &q = fQueues[qIdx];
    if (!q.ready)
        return pub;
    uint32_t h = 0u, t = 0u;
    bool ok = false;
    for (int tries = 0; tries < 8; tries++) {
        h = __atomic_load_n(&q.head, __ATOMIC_ACQUIRE);
        t = __atomic_load_n(&q.tail, __ATOMIC_ACQUIRE);
        if (static_cast<uint32_t>(t - h) <= kFifoDepth) { ok = true; break; }
    }
    if (!ok)
        return 0ull; /* Torn read under reap contention: conservative retry, never false-retire */
    if (h != t) {
        const uint64_t done = readQueueFence(q);
        uint32_t cur = h;
        while (cur != t) {
            const uint64_t s = __atomic_load_n(&q.fseq[cur & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE);
            if (s > done) break;
            cur++;
        }
        if (cur != t) {
            const uint64_t oldest = __atomic_load_n(&q.fseq[cur & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE);
            const uint64_t ret = (oldest > 0ull) ? (oldest - 1ull) : 0ull;
            return (ret < pub) ? ret : pub;
        }
    }
    return pub;
}

uint64_t RingScheduler::gcSeqRetired() const {
    const uint64_t gr = queueSeqRetired(kQueueGfx);
    const uint64_t cr = queueSeqRetired(kQueueCompute);
    return (cr < gr) ? cr : gr;
}

uint64_t RingScheduler::vcnSeqRetired() const {
    uint64_t minActive = __atomic_load_n(&fSeqPublished, __ATOMIC_ACQUIRE);
    if (!fVcnReady || !fKmd || !fKmd->hasBar0())
        return minActive;
    uint32_t h = 0u, t = 0u;
    bool ok = false;
    for (int tries = 0; tries < 8; tries++) {
        h = __atomic_load_n(&fVcnHead, __ATOMIC_ACQUIRE);
        t = __atomic_load_n(&fVcnTail, __ATOMIC_ACQUIRE);
        if (static_cast<uint32_t>(t - h) <= kFifoDepth) { ok = true; break; }
    }
    if (!ok)
        return 0ull;
    if (h != t) {
        const uint32_t vdone = readVcnFence();
        uint32_t cur = h;
        while (cur != t) {
            const uint64_t s = __atomic_load_n(&fVcnFseq[cur & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE);
            if (!vcnFenceReached(vdone, s)) break;
            cur++;
        }
        if (cur != t) {
            const uint64_t oldest = __atomic_load_n(&fVcnFseq[cur & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE);
            const uint64_t ret = (oldest > 0ull) ? (oldest - 1ull) : 0ull;
            if (ret < minActive) minActive = ret;
        }
    }
    return minActive;
}

uint64_t RingScheduler::seqRetiredFor(uint64_t targetSeq, bool *isCompOut) const {
    /* Exact per-engine FIFO check (zero lossy ring-table wraparound, zero Gfx0/Comp0 HOL blocking):
     * 1. Check active VCN FIFO.
     * 2. Check active Gfx0 & Comp0 FIFOs independently so WindowServer on Gfx0 never waits on Comp0.
     * 3. If present on no engine with consistent snapshots & targetSeq <= fSeqPublished, retired! */
    if (isCompOut) *isCompOut = false;
    bool anyTorn = false;
    if (fVcnReady) {
        uint32_t h = 0u, t = 0u;
        bool ok = false;
        for (int tries = 0; tries < 8; tries++) {
            h = __atomic_load_n(&fVcnHead, __ATOMIC_ACQUIRE);
            t = __atomic_load_n(&fVcnTail, __ATOMIC_ACQUIRE);
            if (static_cast<uint32_t>(t - h) <= kFifoDepth) { ok = true; break; }
        }
        if (!ok) {
            anyTorn = true;
        } else {
            for (uint32_t cur = h; cur != t; cur++) {
                if (__atomic_load_n(&fVcnFseq[cur & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE) == targetSeq)
                    return vcnSeqRetired();
            }
        }
    }
    for (uint32_t i = 0; i < kNumGcQueues; i++) {
        const GcQueue &q = fQueues[i];
        if (!q.ready) continue;
        uint32_t h = 0u, t = 0u;
        bool ok = false;
        for (int tries = 0; tries < 8; tries++) {
            h = __atomic_load_n(&q.head, __ATOMIC_ACQUIRE);
            t = __atomic_load_n(&q.tail, __ATOMIC_ACQUIRE);
            if (static_cast<uint32_t>(t - h) <= kFifoDepth) { ok = true; break; }
        }
        if (!ok) {
            anyTorn = true;
        } else {
            for (uint32_t cur = h; cur != t; cur++) {
                if (__atomic_load_n(&q.fseq[cur & (kFifoDepth - 1u)], __ATOMIC_ACQUIRE) == targetSeq) {
                    if (isCompOut && i == kQueueCompute) *isCompOut = true;
                    return queueSeqRetired(i);
                }
            }
        }
    }
    if (anyTorn)
        return 0ull;
    const uint64_t pub = __atomic_load_n(&fSeqPublished, __ATOMIC_ACQUIRE);
    return (targetSeq <= pub) ? pub : gcSeqRetired();
}

uint64_t RingScheduler::seqRetired() const {
    const uint64_t gc = gcSeqRetired();
    if (!fVcnReady || __atomic_load_n(&fVcnStuck, __ATOMIC_ACQUIRE) != 0)
        return gc;
    const uint64_t vc = vcnSeqRetired();
    return (vc < gc) ? vc : gc;
}

IOReturn RingScheduler::adoptGcQueue(uint32_t qIdx, uint64_t ringOff, uint32_t ringDw,
                                     uint64_t wbOff, uint64_t dbByteOff, uint64_t wptr, uint64_t fenceOff) {
    if (qIdx >= kNumGcQueues || !fKmd || !fKmd->hasBar0() || ringDw < 64u || (ringDw & (ringDw - 1u)) != 0u)
        return kIOReturnBadArgument;
    if (ringOff + static_cast<uint64_t>(ringDw) * 4ull > fKmd->bar0Length() ||
        fenceOff + 8ull > fKmd->bar0Length() || wbOff + 32ull > fKmd->bar0Length())
        return kIOReturnBadArgument;
    IOLockLock(fQueueLock);
    if (fKmd->isSleeping()) {
        IOLockUnlock(fQueueLock);
        uint64_t dl = 0;
        clock_interval_to_deadline(10000u, kMillisecondScale, &dl);
        while (fKmd->isSleeping()) {
            if (mach_absolute_time() >= dl)
                return kIOReturnNotReady;
            IOLockLock(fWaitLock);
            int wr = THREAD_AWAKENED;
            if (fKmd->isSleeping())
                wr = IOLockSleepDeadline(fWaitLock, &fWaitChan, dl, THREAD_ABORTSAFE);
            IOLockUnlock(fWaitLock);
            if (wr == THREAD_INTERRUPTED)
                return kIOReturnAborted;
        }
        IOLockLock(fQueueLock);
        if (fKmd->isSleeping()) {
            IOLockUnlock(fQueueLock);
            return kIOReturnNotReady;
        }
    }
    GcQueue &q = fQueues[qIdx];
    q = {};
    q.ready = true;
    q.ringOff = ringOff;
    q.ringDw = ringDw;
    q.wbOff = wbOff;
    q.dbByteOff = dbByteOff;
    q.wptr = wptr;
    q.doneEnd = wptr;
    q.fenceOff = fenceOff;
    q.lastProgressAbs = mach_absolute_time();
    /* Clear bringup smoke-test sentinel (0xCAFE0001) so seq=1..N never false-retire! */
    *reinterpret_cast<volatile uint64_t *>(fKmd->bar0Virt() + fenceOff) = 0ull;
    __asm__ __volatile__("sfence" ::: "memory");
    fKmd->hdpFlush();
    IOLockUnlock(fQueueLock);
    if (fKmd->vm())
        fKmd->vm()->enableFaultDefaultPage();
    if (fKmd->hasMmio()) {
        ScopedGfxAwake awake(fKmd->pm());
        /* Always arm CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (0x8000) on GC queue adopt so a
         * UTCL1 fault on an IB fetch redirects to the fault default page instead of permanently
         * halting the GFX Command Processor. */
        const uint32_t cpDbg = fKmd->rreg(ninpia::regs::kGcCpDebug);
        if (needsCpDebugHaltDisable(cpDbg))
            fKmd->wreg(ninpia::regs::kGcCpDebug, cpDbg | ninpia::regs::kGcCpDebugUtcl1HaltDis);
        if (__atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE)) {
            fKmd->wreg(ninpia::regs::kGcCpIntCntlRing0,
                       fKmd->rreg(ninpia::regs::kGcCpIntCntlRing0) | ninpia::regs::kGcCpIntEopMask);
            fKmd->wreg(ninpia::regs::kGcCpMe1Pipe0IntCntl,
                       fKmd->rreg(ninpia::regs::kGcCpMe1Pipe0IntCntl) | ninpia::regs::kGcCpIntEopMask);
            fKmd->wreg(ninpia::regs::kGcCpMe1Pipe1IntCntl,
                       fKmd->rreg(ninpia::regs::kGcCpMe1Pipe1IntCntl) | ninpia::regs::kGcCpIntEopMask);
        }
    }
    IOLog("NinpiaKMD: adopted GC queue %u (ringOff=0x%llx dw=%u db=0x%llx)\n",
          qIdx, static_cast<unsigned long long>(ringOff), ringDw, static_cast<unsigned long long>(dbByteOff));
    return kIOReturnSuccess;
}

IOReturn RingScheduler::adoptVcnRing(bool enable) {
    if (!fKmd || !fKmd->hasMmio() || !fVcnLock) return kIOReturnNotReady;
    IOLockLock(fVcnLock);
    if (!enable) {
        fVcnReady = false;
        fVcnStuck = 0;
        fVcnLastVmid = 0;
        __atomic_store_n(&fVcnHead, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&fVcnTail, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(fVcnLock);
        return kIOReturnSuccess;
    }
    const uint32_t ps = fKmd->rreg(ninpia::regs::kVcnPowerStatus);
    /* Accept static-on (0), active (0x105/1), or DPG-idle (0x106/2); reject dead-bus 0xdeadbeef/0xFFFFFFFF */
    if (ps == 0xFFFFFFFFu || ps == 0xdeadbeefu || (ps & 3u) == 3u) {
        IOLockUnlock(fVcnLock);
        return kIOReturnNotReady;
    }
    const uint64_t rbLo = fKmd->rreg(ninpia::regs::kVcnRbBaseLo);
    const uint64_t rbHi = fKmd->rreg(ninpia::regs::kVcnRbBaseHi);
    const uint64_t rbMc = (rbHi << 32) | rbLo;
    const uint32_t rbSzReg = fKmd->rreg(ninpia::regs::kVcnRbSize);
    const uint32_t rbDw = (rbSzReg >= 64u && (rbSzReg & (rbSzReg - 1u)) == 0u) ? rbSzReg : 1024u;
    if (rbMc < fKmd->fbMcBase() || rbMc - fKmd->fbMcBase() + static_cast<uint64_t>(rbDw) * 4ull + 0x1000ull > fKmd->bar0Length()) {
        IOLockUnlock(fVcnLock);
        return kIOReturnBadArgument;
    }
    fVcnRingOff = rbMc - fKmd->fbMcBase();
    fVcnRingDw = rbDw;
    fVcnFenceOff = fVcnRingOff + static_cast<uint64_t>(rbDw) * 4ull;
    if (fKmd->hasBar0()) {
        *reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + fVcnFenceOff) = 0u;
        __asm__ __volatile__("sfence" ::: "memory");
        fKmd->hdpFlush();
    }
    fVcnWptr = fKmd->rreg(ninpia::regs::kVcnRbWptr) & (rbDw - 1u);
    fVcnWptrTotal = fVcnWptr;
    fVcnDoneEnd = fVcnWptr;
    fVcnLastVmid = 0;
    __atomic_store_n(&fVcnHead, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fVcnTail, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fVcnStuck, 0, __ATOMIC_RELEASE);
    fVcnReady = true;
    IOLockUnlock(fVcnLock);
    /* Always arm MMHUB 3.0.1 VM automatically when VCN 4.0.2 is adopted so VCN never
     * submits an IB with unprogrammed MMHUB VMID1..15 page tables! */
    if (fKmd->vm() && !fKmd->vm()->mmhubEnabled())
        fKmd->vm()->configureMmhubVm(true);
    IOLog("NinpiaKMD: adopted VCN 4.0.2 unified ring (off=0x%llx dw=%u ps=0x%x wptr=%u mmvm=%d)\n",
          static_cast<unsigned long long>(fVcnRingOff), fVcnRingDw, ps, fVcnWptr,
          (fKmd->vm() && fKmd->vm()->mmhubEnabled()) ? 1 : 0);
    return kIOReturnSuccess;
}

IOReturn RingScheduler::submitIbs(uint32_t clientId, const NinpiaSubmitIn &in,
                                  const NinpiaIbDesc *ibs, uint32_t numIbs, uint64_t *seqOut) {
    if (!fKmd || !fKmd->vm() || !ibs || numIbs == 0 || numIbs > NINPIA_MAX_IBS)
        return kIOReturnBadArgument;
    for (uint32_t i = 1; i < numIbs; i++) {
        if (ibs[i].ip_type != ibs[0].ip_type)
            return kIOReturnBadArgument;
    }
    if (fKmd->isSleeping() || fKmd->isSuspended()) {
        /* Pause submissions cleanly across the ~150 ms S0i3 resume window instead of failing */
        uint64_t deadlineAbs = 0;
        clock_interval_to_deadline(10000u, kMillisecondScale, &deadlineAbs);
        while (fKmd->isSleeping() || fKmd->isSuspended()) {
            if (mach_absolute_time() >= deadlineAbs)
                return kIOReturnNotReady;
            IOLockLock(fWaitLock);
            int wr = THREAD_AWAKENED;
            if (fKmd->isSleeping() || fKmd->isSuspended())
                wr = IOLockSleepDeadline(fWaitLock, &fWaitChan, deadlineAbs, THREAD_ABORTSAFE);
            IOLockUnlock(fWaitLock);
            if (wr == THREAD_INTERRUPTED)
                return kIOReturnAborted;
        }
    }

    if (!isValidSubmitIpType(ibs[0].ip_type))
        return kIOReturnBadArgument;
    const bool isVcn = (ibs[0].ip_type == NINPIA_IP_VCN_UNIFIED);
    const bool isGfx = (ibs[0].ip_type == NINPIA_IP_GFX);

    if (isVcn) {
        if (!fVcnReady || !fVcnLock || !fKmd->hasBar0() || __atomic_load_n(&fVcnStuck, __ATOMIC_ACQUIRE) != 0)
            return kIOReturnNotReady;
        const uint32_t needDw = vcnPacketDwords(numIbs);
        if (needDw + 64u > fVcnRingDw)
            return kIOReturnBadArgument;
        IOLockLock(fVcnLock);
        if (fKmd->isSleeping() || fKmd->isSuspended() || !fVcnReady) {
            IOLockUnlock(fVcnLock);
            return kIOReturnNotReady;
        }
        /* Wait for BOTH FIFO slot headroom AND VCN ring dword headroom (1024 dw = 16 single-IB frames) */
        for (int waitIter = 0; waitIter < 500; waitIter++) {
            reapVcn();
            const uint32_t pendingSlots = __atomic_load_n(&fVcnTail, __ATOMIC_RELAXED) -
                                          __atomic_load_n(&fVcnHead, __ATOMIC_RELAXED);
            const uint64_t usedDw = (fVcnWptrTotal >= fVcnDoneEnd) ? (fVcnWptrTotal - fVcnDoneEnd) : 0ull;
            if (pendingSlots < (kFifoDepth - 1u) && (usedDw + needDw) <= (fVcnRingDw - 64u))
                break;
            IOLockUnlock(fVcnLock);
            IOSleep(1);
            IOLockLock(fVcnLock);
            if (fKmd->isSleeping() || fKmd->isSuspended() || !fVcnReady ||
                __atomic_load_n(&fVcnStuck, __ATOMIC_ACQUIRE) != 0) {
                IOLockUnlock(fVcnLock);
                return kIOReturnNotReady;
            }
        }
        reapVcn();
        if ((__atomic_load_n(&fVcnTail, __ATOMIC_RELAXED) - __atomic_load_n(&fVcnHead, __ATOMIC_RELAXED)) >= (kFifoDepth - 1u) ||
            ((fVcnWptrTotal - fVcnDoneEnd) + needDw) > (fVcnRingDw - 64u)) {
            IOLockUnlock(fVcnLock);
            return kIOReturnNoResources;
        }
        uint32_t vmid = 0u;
        for (int attempt = 0; attempt < 40; attempt++) {
            uint64_t waitSeq = 0ull;
            IOReturn br = fKmd->vm()->tryBindClientVmid(clientId, true,
                                                        gfxSeqRetired(), compSeqRetired(), vcnSeqRetired(),
                                                        &vmid, &waitSeq);
            if (br == kIOReturnSuccess)
                break;
            if (br != kIOReturnBusy) {
                IOLockUnlock(fVcnLock);
                return br;
            }
            IOLockUnlock(fVcnLock);
            (void)waitSequence(waitSeq, 250000000ull, nullptr, nullptr, /*interruptible=*/false);
            IOLockLock(fVcnLock);
            if (fKmd->isSleeping() || fKmd->isSuspended() || !fVcnReady) {
                IOLockUnlock(fVcnLock);
                return kIOReturnNotReady;
            }
        }
        if (vmid == 0u) {
            IOLockUnlock(fVcnLock);
            return kIOReturnBusy;
        }
        for (uint32_t i = 0; i < numIbs; i++) {
            if (!isValidIbBytes(ibs[i].ib_bytes)) {
                IOLockUnlock(fVcnLock);
                return kIOReturnBadArgument;
            }
        }
        GpuVmManager::PtRetireList vcnRetire{};
        fKmd->vm()->flushTlbIfDirty(clientId, vmid, true,
                                    gfxSeqRetired(), compSeqRetired(), vcnSeqRetired(), &vcnRetire);
        if (vcnSerialize && fVcnLastVmid != 0u && fVcnLastVmid != vmid) {
            for (int w = 0; w < 100; w++) {
                if (fKmd->rreg(ninpia::regs::kVcnRbRptr) == fVcnWptr) break;
                if (w < 10) {
                    IODelay(50);
                } else {
                    IOLockUnlock(fVcnLock);
                    IOSleep(1);
                    IOLockLock(fVcnLock);
                    if (fKmd->isSleeping() || fKmd->isSuspended() || !fVcnReady) {
                        IOLockUnlock(fVcnLock);
                        return kIOReturnNotReady;
                    }
                }
            }
        }
        const uint64_t seq = __atomic_add_fetch(&fSeqEmitted, 1ull, __ATOMIC_ACQ_REL);
        const uint32_t mask = fVcnRingDw - 1u;
        volatile uint32_t *rb = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + fVcnRingOff);
        uint32_t pushedDw = 0u;
        auto vput = [&](uint32_t val) {
            rb[fVcnWptr & mask] = val;
            fVcnWptr = (fVcnWptr + 1u) & mask;
            pushedDw++;
        };
        /* Emit VCN 4.0.2 unified ring IB(s) + FENCE + TRAP + END + 64-dw NOP pad
         * (exact MIT vcn_v2_0_enc_ring_emit_* + vcn_v4_0_unified_ring_vm_funcs align_mask=0x3f). */
        for (uint32_t i = 0; i < numIbs; i++) {
            const uint32_t dwCnt = (ibs[i].ib_bytes + 3u) >> 2;
            const uint64_t ibVa = canonicalizeGpuVa48(ibs[i].va_start);
            vput(ninpia::regs::kVcnEncCmdIb);
            vput(vmid);
            vput(static_cast<uint32_t>(ibVa));
            vput(static_cast<uint32_t>(ibVa >> 32));
            vput(dwCnt);
        }
        const uint64_t fenceMc = fKmd->fbMcBase() + fVcnFenceOff;
        vput(ninpia::regs::kVcnEncCmdFence);
        vput(static_cast<uint32_t>(fenceMc));
        vput(static_cast<uint32_t>(fenceMc >> 32));
        vput(static_cast<uint32_t>(seq));
        vput(ninpia::regs::kVcnEncCmdTrap);
        vput(ninpia::regs::kVcnEncCmdEnd);
        const uint32_t padDw = vcnPadDwordsToAlign(fVcnWptr);
        for (uint32_t p = 0; p < padDw; p++)
            vput(ninpia::regs::kVcnEncCmdNop);
        fVcnWptrTotal += pushedDw;

        const uint32_t curTail = __atomic_load_n(&fVcnTail, __ATOMIC_RELAXED);
        const uint32_t vslot = curTail & (kFifoDepth - 1u);
        __atomic_store_n(&fVcnFseq[vslot], seq, __ATOMIC_RELEASE);
        fVcnFend[vslot] = fVcnWptrTotal;
        fVcnFtsAbs[vslot] = mach_absolute_time();
        __atomic_store_n(&fVcnTail, curTail + 1u, __ATOMIC_RELEASE);
        publishSeq(seq);

        __asm__ __volatile__("sfence" ::: "memory");
        fKmd->hdpFlush();
        fKmd->wreg(ninpia::regs::kVcnRbWptr, fVcnWptr);
        fVcnLastVmid = vmid;
        fVcnSubmits++;
        /* Record seq BEFORE releasing fVcnLock so no concurrent submit can evict vmid early! */
        fKmd->vm()->recordClientSeq(clientId, seq, GpuVmManager::kSeqVcn);
        IOLockUnlock(fVcnLock);
        if (vcnRetire.count > 0u)
            fKmd->vm()->releaseRetireList(vcnRetire);
        if (seqOut) *seqOut = seq;
        return kIOReturnSuccess;
    }

    const uint32_t qIdx = isGfx ? kQueueGfx : kQueueCompute;
    if (!fQueues[qIdx].ready || !fKmd->hasBar0() || !fKmd->hasDoorbell())
        return kIOReturnNotReady;
    for (uint32_t i = 0; i < numIbs; i++) {
        if (!isValidIbBytes(ibs[i].ib_bytes))
            return kIOReturnBadArgument;
    }

    const uint32_t estDw = (isGfx ? 10u : 28u) + numIbs * 4u + 8u;
    const uint32_t alignedCompDw = (estDw + kCompRingAlignMask) & ~kCompRingAlignMask;
    /* Do NOT wrap normal BAR2 doorbell submissions in ScopedGfxAwake: RDNA 3 hardware GFXOFF
     * wakes autonomously in <10 us on doorbell write and re-enters GFXOFF via RLC_PG_DELAY_3
     * without SMU DisallowGfxOff mailbox traffic. Any rare GC MMIO write inside
     * tryBindClientVmid() or flushTlbIfDirty() acquires its own ScopedGfxAwake. */
    IOLockLock(fQueueLock);
    if (fKmd->isSleeping() || fKmd->isSuspended()) {
        IOLockUnlock(fQueueLock);
        uint64_t dl = 0;
        clock_interval_to_deadline(10000u, kMillisecondScale, &dl);
        while (fKmd->isSleeping() || fKmd->isSuspended()) {
            if (mach_absolute_time() >= dl)
                return kIOReturnNotReady;
            IOLockLock(fWaitLock);
            int wr = THREAD_AWAKENED;
            if (fKmd->isSleeping() || fKmd->isSuspended())
                wr = IOLockSleepDeadline(fWaitLock, &fWaitChan, dl, THREAD_ABORTSAFE);
            IOLockUnlock(fWaitLock);
            if (wr == THREAD_INTERRUPTED)
                return kIOReturnAborted;
        }
        IOLockLock(fQueueLock);
        if (fKmd->isSleeping() || fKmd->isSuspended()) {
            IOLockUnlock(fQueueLock);
            return kIOReturnNotReady;
        }
    }
    GcQueue &q = fQueues[qIdx];
    uint32_t vmid = 0u;
    uint64_t rootPhys = 0ull;
    uint64_t vmGen = 0ull;
    GpuVmManager::PtRetireList submitRetire{};

    /* Atomically acquire BOTH ring headroom AND an exclusively bound VMID under fQueueLock.
     * Any ring-full wait or VMID eviction sleeps outside fQueueLock on fWaitLock/MSI (zero 500ms busy-spin!). */
    for (int bindAttempt = 0; bindAttempt < 40; bindAttempt++) {
        if (fKmd->isSleeping() || fKmd->isSuspended() || !q.ready) {
            IOLockUnlock(fQueueLock);
            if (submitRetire.count > 0u) fKmd->vm()->releaseRetireList(submitRetire);
            return kIOReturnNotReady;
        }
        reapQueue(q);
        uint64_t roomDl = 0;
        bool hasRoomDl = false;
        auto needRingDw = [&]() -> uint32_t {
            if (isGfx) return estDw;
            return computeRingWrapPadDwords(q.wptr, q.ringDw, alignedCompDw) + alignedCompDw;
        };
        while ((q.tail - q.head) >= (kFifoDepth - 1u) ||
               (q.wptr - q.doneEnd) + needRingDw() >= (q.ringDw - 32u)) {
            if (!hasRoomDl) {
                clock_interval_to_deadline(500u, kMillisecondScale, &roomDl);
                hasRoomDl = true;
            }
            if (mach_absolute_time() >= roomDl)
                break;
            IOLockUnlock(fQueueLock);
            uint64_t sliceDl = 0;
            clock_interval_to_deadline(2u, kMillisecondScale, &sliceDl);
            if (sliceDl > roomDl) sliceDl = roomDl;
            IOLockLock(fWaitLock);
            (void)IOLockSleepDeadline(fWaitLock, &fWaitChan, sliceDl, THREAD_UNINT);
            IOLockUnlock(fWaitLock);
            IOLockLock(fQueueLock);
            if (fKmd->isSleeping() || fKmd->isSuspended() || !q.ready) {
                IOLockUnlock(fQueueLock);
                if (submitRetire.count > 0u) fKmd->vm()->releaseRetireList(submitRetire);
                return kIOReturnNotReady;
            }
            reapQueue(q);
        }
        if ((q.tail - q.head) >= (kFifoDepth - 1u) ||
            (q.wptr - q.doneEnd) + needRingDw() >= (q.ringDw - 32u)) {
            IOLockUnlock(fQueueLock);
            if (submitRetire.count > 0u) fKmd->vm()->releaseRetireList(submitRetire);
            return kIOReturnNoResources;
        }
        uint64_t waitSeq = 0ull;
        IOReturn br = fKmd->vm()->tryBindClientVmid(clientId, false,
                                                    gfxSeqRetired(), compSeqRetired(), vcnSeqRetired(),
                                                    &vmid, &waitSeq, &rootPhys, &vmGen, &submitRetire);
        if (br == kIOReturnSuccess)
            break;
        if (br != kIOReturnBusy) {
            IOLockUnlock(fQueueLock);
            if (submitRetire.count > 0u) fKmd->vm()->releaseRetireList(submitRetire);
            return br;
        }
        IOLockUnlock(fQueueLock);
        (void)waitSequence(waitSeq, 250000000ull, nullptr, nullptr, /*interruptible=*/false);
        IOLockLock(fQueueLock);
        if (fKmd->isSleeping() || fKmd->isSuspended() || !q.ready) {
            IOLockUnlock(fQueueLock);
            if (submitRetire.count > 0u) fKmd->vm()->releaseRetireList(submitRetire);
            return kIOReturnNotReady;
        }
    }
    if (vmid == 0u) {
        IOLockUnlock(fQueueLock);
        if (submitRetire.count > 0u) fKmd->vm()->releaseRetireList(submitRetire);
        return kIOReturnBusy;
    }

    fKmd->vm()->flushTlbIfDirty(clientId, vmid, false,
                                gfxSeqRetired(), compSeqRetired(), vcnSeqRetired(), &submitRetire);

    const uint64_t seq = __atomic_add_fetch(&fSeqEmitted, 1ull, __ATOMIC_ACQ_REL);
    uint32_t k = 0;

    /* On Comp0 (MEC), never allow a submission to straddle the ring wrap boundary. */
    if (!isGfx) {
        const uint32_t wrapPad = computeRingWrapPadDwords(q.wptr, q.ringDw, alignedCompDw);
        for (uint32_t p = 0; p < wrapPad; p++)
            ringPut(q, k++, kPkt3NopPad);
    }

    /* Compute MEC in-ring VM flush (official MIT gfx_v11_0_ring_emit_vm_flush on ENG1):
     * CPU MMIO ENG17 does not reliably sync MEC UTCL1 across VMID reuse or True S0i3 wake.
     * Only rewrite CTX_BASE_LO/HI (with WR_CONFIRM) when the VMID owner changed, avoiding
     * concurrent CTX_BASE register writes while Gfx0 runs on the same client VMID. */
    if (!isGfx && vmid >= GpuVmManager::kFirstVmid &&
        vmid < GpuVmManager::kFirstVmid + GpuVmManager::kNumVmids && rootPhys != 0ull) {
        const uint32_t vi = vmid - GpuVmManager::kFirstVmid;
        if (needsComputeRingVmFlush(q.seenClient[vi], q.seenGen[vi], clientId, vmGen)) {
            if (q.seenClient[vi] != clientId) {
                const uint64_t base = (rootPhys & 0x0000FFFFFFFFF000ull) | ninpia::regs::kPdeSysFlags;
                ringPut(q, k++, 0xC0033700u); /* PACKET3_WRITE_DATA, dst=register(0), WR_CONFIRM(1<<20) */
                ringPut(q, k++, 0x00100000u);
                ringPut(q, k++, ninpia::regs::kGcVmCtx0BaseLo + 2u * vmid);
                ringPut(q, k++, 0u);
                ringPut(q, k++, static_cast<uint32_t>(base));
                ringPut(q, k++, 0xC0033700u);
                ringPut(q, k++, 0x00100000u);
                ringPut(q, k++, ninpia::regs::kGcVmCtx0BaseLo + 2u * vmid + 1u);
                ringPut(q, k++, 0u);
                ringPut(q, k++, static_cast<uint32_t>(base >> 32));
            }
            ringPut(q, k++, 0xC0053C00u); /* PACKET3_WAIT_REG_MEM */
            ringPut(q, k++, 0x00000043u); /* reg space, OP=1 (wr_wait_wr_reg), FUNC=3 (==) */
            ringPut(q, k++, ninpia::regs::kGcVmInvEng1Req);
            ringPut(q, k++, ninpia::regs::kGcVmInvEng1Ack);
            ringPut(q, k++, makeVmInvReq(vmid));
            ringPut(q, k++, 1u << vmid);
            ringPut(q, k++, 0x20u);
            q.seenClient[vi] = clientId;
            q.seenGen[vi] = vmGen;
        }
    }
    /* Pre-IB GFX11 GL2/L1 cache sync */
    if ((isGfx && (gfxAcquireMask & 1)) || (!isGfx && computeAcquire)) {
        ringPut(q, k++, kPkt3AcquireMem);
        ringPut(q, k++, 0u);
        ringPut(q, k++, 0xFFFFFFFFu);
        ringPut(q, k++, 0x00FFFFFFu);
        ringPut(q, k++, 0u);
        ringPut(q, k++, 0u);
        ringPut(q, k++, 10u);
        ringPut(q, k++, kGfx11GcrAll);
        if (isGfx && (gfxAcquireMask & 2)) {
            ringPut(q, k++, kPkt3PfpSyncMe);
            ringPut(q, k++, 0u);
        }
    }
    for (uint32_t i = 0; i < numIbs; i++) {
        const uint32_t dwCnt = (ibs[i].ib_bytes + 3u) >> 2;
        const uint32_t ctrl  = (dwCnt & 0xFFFFFu) | (vmid << 24) | (isGfx ? 0u : kIbValidBit);
        const uint64_t ibVa  = canonicalizeGpuVa48(ibs[i].va_start);
        ringPut(q, k++, isGfx ? kPkt3IbGfx : kPkt3IbCompute);
        ringPut(q, k++, static_cast<uint32_t>(ibVa & 0xFFFFFFFCull));
        ringPut(q, k++, static_cast<uint32_t>(ibVa >> 32));
        ringPut(q, k++, ctrl);
    }
    /* EOP RELEASE_MEM fence write (+ GL2_INV + optional MSI EOP IRQ: INT_SEL(2) = 2<<24) */
    const uint64_t fenceMc = fKmd->fbMcBase() + q.fenceOff;
    const uint32_t evCtrl = (isGfx && (gfxAcquireMask & 4)) ? 0x06703514u : 0x06603514u;
    const uint32_t dataSel = fIhActive ? 0x42000000u : 0x40000000u; /* DATA_SEL(2) | INT_SEL(2) */
    ringPut(q, k++, kPkt3ReleaseMem);
    ringPut(q, k++, evCtrl);
    ringPut(q, k++, dataSel);
    ringPut(q, k++, static_cast<uint32_t>(fenceMc));
    ringPut(q, k++, static_cast<uint32_t>(fenceMc >> 32));
    ringPut(q, k++, static_cast<uint32_t>(seq));
    ringPut(q, k++, static_cast<uint32_t>(seq >> 32));
    ringPut(q, k++, 0u);

    /* Pad Comp0 submissions to an exact 256-dw MEC chunk boundary (align_mask = 0xff). */
    if (!isGfx) {
        const uint32_t alignPad = computeRingAlignPadDwords(q.wptr + k);
        for (uint32_t p = 0; p < alignPad; p++)
            ringPut(q, k++, kPkt3NopPad);
    }

    q.wptr += k;
    const uint32_t curTail = __atomic_load_n(&q.tail, __ATOMIC_RELAXED);
    const uint32_t slot = curTail & (kFifoDepth - 1u);
    __atomic_store_n(&q.fseq[slot], seq, __ATOMIC_RELEASE);
    q.fend[slot] = q.wptr;
    q.fvmid[slot] = vmid;
    q.ftsAbs[slot] = mach_absolute_time();
    __atomic_store_n(&q.tail, curTail + 1u, __ATOMIC_RELEASE);
    /* Publish seq ONLY after q.fseq[slot] and q.tail are visible so gcSeqRetired() can never
     * observe an empty queue and falsely report this newly submitted IB as retired! */
    publishSeq(seq);

    /* Record client seq BEFORE unlocking fQueueLock so VMID eviction sees this in-flight IB! */
    fKmd->vm()->recordClientSeq(clientId, seq, isGfx ? GpuVmManager::kSeqGfx : GpuVmManager::kSeqCompute);
    if (!isGfx) {
        __atomic_fetch_add(&fCompSubmits, 1ull, __ATOMIC_RELAXED);
        if (!__atomic_load_n(&fCompIrqProven, __ATOMIC_ACQUIRE)) {
            /* Mark solo Comp0 proof probe ONLY when Gfx0 is idle so a Gfx0 EOP IRQ cannot false-prove Comp0 */
            reapQueue(fQueues[kQueueGfx]);
            if (fQueues[kQueueGfx].head == fQueues[kQueueGfx].tail) {
                __atomic_store_n(&fCompSoloSeq, seq, __ATOMIC_RELEASE);
                __atomic_store_n(&fCompSoloPending, true, __ATOMIC_RELEASE);
            }
        }
    } else if (__atomic_load_n(&fCompSoloPending, __ATOMIC_ACQUIRE)) {
        /* Gfx0 became active before the Comp0 probe fired; cancel solo proof until next quiet window */
        __atomic_store_n(&fCompSoloPending, false, __ATOMIC_RELEASE);
    }

    __asm__ __volatile__("sfence" ::: "memory");
    fKmd->hdpFlush();
    volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + q.wbOff + 16u);
    wb[0] = static_cast<uint32_t>(q.wptr);
    wb[1] = static_cast<uint32_t>(q.wptr >> 32);
    __asm__ __volatile__("sfence" ::: "memory");
    fKmd->hdpFlush();
    __asm__ __volatile__("mfence" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(fKmd->doorbellVirt() + q.dbByteOff) = q.wptr;
    IOLockUnlock(fQueueLock);

    /* Release retired BOs / recycle 4 KiB PT pages strictly OUTSIDE fQueueLock */
    if (submitRetire.count > 0u)
        fKmd->vm()->releaseRetireList(submitRetire);
    if (fKmd->pm()) fKmd->pm()->recordSubmit();
    if (seqOut) *seqOut = seq;
    (void)in;
    return kIOReturnSuccess;
}

IOReturn RingScheduler::waitSequence(uint64_t targetSeq, uint64_t timeoutNs,
                                     uint64_t *retiredOut, bool *timedOutOut, bool interruptible) {
    if (targetSeq == NINPIA_SEQ_LATEST)
        targetSeq = seqEmitted();
    if (timeoutNs > NINPIA_WAIT_CAP_NS)
        timeoutNs = NINPIA_WAIT_CAP_NS;
    uint64_t deadlineAbs = 0;
    uint64_t timeoutAbs = 0;
    nanoseconds_to_absolutetime(timeoutNs, &timeoutAbs);
    deadlineAbs = mach_absolute_time() + timeoutAbs;

    bool timedOut = false;
    bool aborted = false;
    bool isCompWait = false;
    while (seqRetiredFor(targetSeq, &isCompWait) < targetSeq) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadlineAbs) {
            timedOut = true;
            break;
        }
        const bool msiProven = isMsiProvenSinceWake(
            fIhActive,
            __atomic_load_n(&fIrqCount, __ATOMIC_RELAXED),
            __atomic_load_n(&fWakeIrqBase, __ATOMIC_ACQUIRE));
        const uint32_t sleepUs = (msiProven && (!isCompWait || __atomic_load_n(&fCompIrqProven, __ATOMIC_ACQUIRE)))
                                     ? static_cast<uint32_t>(clampIhFallbackUs(irqFallbackUs))
                                     : static_cast<uint32_t>(waitPollUs > 0 ? waitPollUs : 50);
        uint64_t wakeAbs = 0;
        clock_interval_to_deadline(sleepUs, kMicrosecondScale, &wakeAbs);
        if (wakeAbs > deadlineAbs) wakeAbs = deadlineAbs;
        IOLockLock(fWaitLock);
        int wr = THREAD_AWAKENED;
        if (seqRetiredFor(targetSeq) < targetSeq) {
            wr = IOLockSleepDeadline(fWaitLock, &fWaitChan, wakeAbs,
                                     interruptible ? THREAD_ABORTSAFE : THREAD_UNINT);
        }
        IOLockUnlock(fWaitLock);
        if (interruptible && wr == THREAD_INTERRUPTED) {
            aborted = true;
            break;
        }
    }
    if (retiredOut) *retiredOut = seqRetiredFor(targetSeq);
    if (timedOutOut) *timedOutOut = timedOut;
    return aborted ? kIOReturnAborted : kIOReturnSuccess;
}

bool RingScheduler::killWavesBurst(uint32_t qIdx, uint64_t targetSeq, uint32_t vmid, bool allWaves) {
    if (qIdx >= kNumGcQueues || !fKmd || !fKmd->hasMmio() || !fKmd->pm()) return false;
    const GcQueue &q = fQueues[qIdx];
    const int burstMs = (hangBurstMs > 0 && hangBurstMs <= 200) ? hangBurstMs : 50;
    uint64_t budgetAbs = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(burstMs) * 1000000ull, &budgetAbs);
    const uint64_t deadline = mach_absolute_time() + budgetAbs;
    const uint32_t sqVal = encodeSqCmdKill(vmid, allWaves);
    uint32_t pulses = 0;
    uint32_t grbm = 0, fst = 0, falo = 0, fahi = 0;
    {
        ScopedGfxAwake awake(fKmd->pm());
        while (!fStop && !fKmd->isSleeping() && !fKmd->isSuspended()) {
            if (readQueueFence(q) >= targetSeq)
                break;
            fKmd->pm()->rlcEnterSafeMode();
            fKmd->wreg(ninpia::regs::kGcSqCmd, sqVal);
            fKmd->pm()->rlcExitSafeMode();
            pulses++;
            if (readQueueFence(q) >= targetSeq)
                break;
            if (mach_absolute_time() >= deadline)
                break;
            if ((pulses % 40u) == 0u)
                IOSleep(1);
            else
                IODelay(25);
        }
        grbm = fKmd->rreg(ninpia::regs::kGcGrbmStatus);
        fst  = fKmd->rreg(ninpia::regs::kGcVmL2ProtFaultStatus);
        falo = fKmd->rreg(ninpia::regs::kGcVmL2ProtFaultAddrLo);
        fahi = fKmd->rreg(ninpia::regs::kGcVmL2ProtFaultAddrHi);
    }
    const bool ok = (readQueueFence(q) >= targetSeq);
    if (pulses > 0u) {
        __atomic_fetch_add(&fHangKills, 1, __ATOMIC_RELAXED);
        if (ok) __atomic_fetch_add(&fHangRecovered, 1, __ATOMIC_RELAXED);
        IOLog("NinpiaKMD: SQ_CMD kill q=%u seq=%llu vmid=%u all=%d sq=0x%08x pulses=%u -> %s (grbm=0x%08x fault=0x%08x addr=0x%x_%08x)\n",
              qIdx, static_cast<unsigned long long>(targetSeq), vmid, allWaves ? 1 : 0,
              sqVal, pulses, ok ? "RECOVERED" : "STILL_STUCK", grbm, fst, fahi, falo);
    }
    ihCheckOverflow();
    return ok;
}

bool RingScheduler::tryRecoverLostAck(uint32_t qIdx, uint64_t targetSeq, uint32_t vmid) {
    if (qIdx >= kNumGcQueues || !fKmd || !fKmd->hasMmio() || !fKmd->pm()) return false;
    const GcQueue &q = fQueues[qIdx];
    {
        ScopedGfxAwake awake(fKmd->pm());
        if (fKmd->rreg(ninpia::regs::kGcVmInvEng0StartLo) != 0xFFFFFFFFu ||
            fKmd->rreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * 1u) != 0xFFFFFFFFu ||
            fKmd->rreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * 17u) != 0xFFFFFFFFu) {
            for (uint32_t e = 0; e < 18u; e++) {
                fKmd->wreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * e, 0xFFFFFFFFu);
                fKmd->wreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * e + 1u, 0x0000001Fu);
            }
        }
        /* Re-pulse Compute ENG1 invalidation if RLC CG/PG cleared ENG1_ACK mid-WAIT_REG_MEM */
        if (qIdx == kQueueCompute && vmid < 16u) {
            fKmd->wreg(ninpia::regs::kGcVmInvEng1Req, makeVmInvReq(vmid));
            for (int w = 0; w < 200; w++) {
                if (readQueueFence(q) >= targetSeq) break;
                IODelay(25);
            }
        }
    }
    const bool ok = (readQueueFence(q) >= targetSeq);
    if (ok) {
        __atomic_fetch_add(&fHangRecovered, 1, __ATOMIC_RELAXED);
        IOLog("NinpiaKMD: lost-ACK unwedge recovered q=%u seq=%llu vmid=%u\n",
              qIdx, static_cast<unsigned long long>(targetSeq), vmid);
    }
    ihCheckOverflow();
    return ok;
}

void RingScheduler::ihCheckOverflow() {
    if (!__atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE) || !fIhWptrCpu || !fKmd ||
        fKmd->isSleeping() || fKmd->isSuspended()) {
        return;
    }
    __asm__ __volatile__("lfence" ::: "memory");
    if (ihHasOverflow(*fIhWptrCpu))
        drainIhRing();
}

void RingScheduler::checkHangs() {
    if (hangTimeoutMs <= 0 || !fQueueLock || !fKmd ||
        fKmd->isSleeping() || fKmd->isSuspended() || (fKmd->pm() && fKmd->pm()->isPmPaused())) {
        return;
    }
    /* Serialize concurrent checkHangs() calls from onHangTimer() and destroyClient() */
    if (__atomic_exchange_n(&fHangInProgress, true, __ATOMIC_ACQ_REL))
        return;
    __atomic_fetch_add(&fHangActive, 1, __ATOMIC_ACQ_REL);
    if (fStop || fKmd->isSleeping() || fKmd->isSuspended() || (fKmd->pm() && fKmd->pm()->isPmPaused())) {
        __atomic_fetch_sub(&fHangActive, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&fHangInProgress, false, __ATOMIC_RELEASE);
        return;
    }
    ihCheckOverflow();
    uint64_t threshAbs = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(hangTimeoutMs) * 1000000ull, &threshAbs);
    const uint64_t now = mach_absolute_time();

    uint32_t killQ = 0;
    uint32_t killVmid = 0;
    uint64_t killSeq = 0;
    uint32_t killPasses = 0;
    bool killAll = false;
    bool needKill = false;
    bool vcnTimedOut = false;
    IOLockLock(fQueueLock);
    if (!fKmd->isSleeping() && !fKmd->isSuspended()) {
        for (uint32_t i = 0; i < kNumGcQueues; i++) {
            GcQueue &q = fQueues[i];
            if (!q.ready) continue;
            reapQueue(q);
            const uint64_t done = readQueueFence(q);
            if (q.head == q.tail || done != q.lastDone) {
                q.lastDone = done;
                q.lastProgressAbs = now;
                q.killedSeq = 0ull;
                q.killPasses = 0u;
                continue;
            }
            if (q.lastProgressAbs == 0ull)
                q.lastProgressAbs = now;
            if (now > q.lastProgressAbs && (now - q.lastProgressAbs) >= threshAbs) {
                const uint32_t s = q.head & (kFifoDepth - 1u);
                killQ = i;
                killVmid = q.fvmid[s];
                killSeq = q.fseq[s];
                if (q.killedSeq == killSeq) {
                    if (q.killPasses >= 16u)
                        continue; /* Cap retries so permanently wedged queue never storms SQ_CMD */
                    q.killPasses++;
                } else {
                    q.killedSeq = killSeq;
                    q.killPasses = 1u;
                }
                killPasses = q.killPasses;
                killAll = shouldEscalateHangKillAll(killQ, killPasses, killVmid, GpuVmManager::kFirstVmid);
                needKill = true;
                break;
            }
        }
    }
    IOLockUnlock(fQueueLock);

    if (fVcnReady && fVcnLock && !fKmd->isSleeping() && !fKmd->isSuspended()) {
        IOLockLock(fVcnLock);
        if (fVcnReady && !fKmd->isSleeping() && !fKmd->isSuspended()) {
            reapVcn();
            const uint32_t vh = __atomic_load_n(&fVcnHead, __ATOMIC_RELAXED);
            const uint32_t vt = __atomic_load_n(&fVcnTail, __ATOMIC_RELAXED);
            if (vh != vt && static_cast<uint32_t>(vt - vh) <= kFifoDepth) {
                const uint32_t vs = vh & (kFifoDepth - 1u);
                if (now > fVcnFtsAbs[vs] && (now - fVcnFtsAbs[vs]) >= threshAbs) {
                    if (__atomic_exchange_n(&fVcnStuck, 1, __ATOMIC_ACQ_REL) == 0) {
                        vcnTimedOut = true;
                        IOLog("NinpiaKMD: VCN 4.0.2 fence timeout (seq=%llu done=%u rptr=%u wptr=%u st=0x%x mm_fault=0x%x)\n",
                              static_cast<unsigned long long>(fVcnFseq[vs]),
                              readVcnFence(),
                              fKmd->rreg(ninpia::regs::kVcnRbRptr),
                              fVcnWptr,
                              fKmd->rreg(ninpia::regs::kVcnStatus),
                              fKmd->rreg(ninpia::regs::kMmVmFaultStatus));
                    }
                }
            }
        }
        IOLockUnlock(fVcnLock);
    }

    if (needKill && !fKmd->isSleeping() && !fKmd->isSuspended()) {
        bool recovered = killWavesBurst(killQ, killSeq, killVmid, killAll);
        if (!recovered && !fKmd->isSleeping() && !fKmd->isSuspended()) {
            __atomic_fetch_add(&fLostFences, 1ull, __ATOMIC_RELAXED);
            recovered = tryRecoverLostAck(killQ, killSeq, killVmid);
        }
        if (!recovered && shouldQuarantineHungQueue(killQ, killPasses) &&
            !fKmd->isSleeping() && !fKmd->isSuspended()) {
            IOLockLock(fQueueLock);
            GcQueue &qd = fQueues[killQ];
            if (qd.ready) {
                if (readQueueFence(qd) >= killSeq) {
                    reapQueue(qd);
                    recovered = true;
                } else {
                    const uint32_t h0 = __atomic_load_n(&qd.head, __ATOMIC_RELAXED);
                    const uint32_t t0 = __atomic_load_n(&qd.tail, __ATOMIC_RELAXED);
                    for (uint32_t c = h0; c != t0; c++)
                        __atomic_store_n(&qd.fseq[c & (kFifoDepth - 1u)], 0ull, __ATOMIC_RELEASE);
                    __atomic_store_n(&qd.head, t0, __ATOMIC_RELEASE);
                    qd.doneEnd = qd.wptr;
                    qd.ready = false;
                    __atomic_store_n(&fCompIrqProven, false, __ATOMIC_RELEASE);
                    __atomic_store_n(&fCompSoloPending, false, __ATOMIC_RELEASE);
                    IOLog("NinpiaKMD: Comp0 unrecoverable hang (seq=%llu vmid=%u) -> quarantined offline so Gfx0 stays healthy\n",
                          static_cast<unsigned long long>(killSeq), killVmid);
                }
            }
            IOLockUnlock(fQueueLock);
            IOLockLock(fWaitLock);
            IOLockWakeup(fWaitLock, &fWaitChan, false);
            IOLockUnlock(fWaitLock);
        } else if (recovered) {
            IOLockLock(fWaitLock);
            IOLockWakeup(fWaitLock, &fWaitChan, false);
            IOLockUnlock(fWaitLock);
        }
    } else if (vcnTimedOut) {
        IOLockLock(fWaitLock);
        IOLockWakeup(fWaitLock, &fWaitChan, false);
        IOLockUnlock(fWaitLock);
    }
    __atomic_fetch_sub(&fHangActive, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&fHangInProgress, false, __ATOMIC_RELEASE);
}

uint32_t RingScheduler::longestPendingMs() const {
    const uint64_t now = mach_absolute_time();
    uint64_t maxDtAbs = 0ull;
    for (uint32_t qi = 0; qi < kNumGcQueues; qi++) {
        const GcQueue &q = fQueues[qi];
        if (!q.ready) continue;
        uint32_t h = __atomic_load_n(&q.head, __ATOMIC_ACQUIRE);
        const uint32_t t = __atomic_load_n(&q.tail, __ATOMIC_ACQUIRE);
        if (h != t && static_cast<uint32_t>(t - h) <= kFifoDepth) {
            /* Skip already-retired fences whose head hasn't been reaped yet on an idle ring */
            const uint64_t done = readQueueFence(q);
            while (h != t && q.fseq[h & (kFifoDepth - 1u)] <= done)
                h++;
            if (h != t) {
                const uint64_t ts = q.ftsAbs[h & (kFifoDepth - 1u)];
                if (ts > 0ull && now > ts && (now - ts) > maxDtAbs)
                    maxDtAbs = now - ts;
            }
        }
    }
    if (fVcnReady) {
        uint32_t vh = __atomic_load_n(&fVcnHead, __ATOMIC_ACQUIRE);
        const uint32_t vt = __atomic_load_n(&fVcnTail, __ATOMIC_ACQUIRE);
        if (vh != vt && static_cast<uint32_t>(vt - vh) <= kFifoDepth) {
            const uint32_t vdone = readVcnFence();
            while (vh != vt && vcnFenceReached(vdone, fVcnFseq[vh & (kFifoDepth - 1u)]))
                vh++;
            if (vh != vt) {
                const uint64_t ts = fVcnFtsAbs[vh & (kFifoDepth - 1u)];
                if (ts > 0ull && now > ts && (now - ts) > maxDtAbs)
                    maxDtAbs = now - ts;
            }
        }
    }
    if (maxDtAbs == 0ull) return 0u;
    uint64_t dtNs = 0ull;
    absolutetime_to_nanoseconds(maxDtAbs, &dtNs);
    return static_cast<uint32_t>(dtNs / 1000000ull);
}

void RingScheduler::drainIhRing() {
    if (!__atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE) || !fIhWptrCpu || !fKmd || !fKmd->hasMmio())
        return;
    uint32_t dcnVblMask = 0u;
    uint32_t dcnVblCount = 0u;
    bool sawNonDcnIv = false;
    bool sawOverflow = false;
    bool sawEmptyPass = false;

    IOLockLock(fIhLock);
    if (!__atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(fIhLock);
        return;
    }
    /* Bounded RPTR_REARM re-read loop (up to 8 passes) so IVs arriving mid-RPTR write never stall MSIs */
    for (int pass = 0; pass < 8; pass++) {
        __asm__ __volatile__("lfence" ::: "memory");
        uint32_t rawWptr = *fIhWptrCpu;
        if (ihHasOverflow(rawWptr))
            rawWptr = fKmd->rreg(ninpia::regs::kIhRbWptr);
        const uint32_t cleanWptr = ihCleanWptr(rawWptr);
        if (ihHasOverflow(rawWptr)) {
            fIhRptr = ihAdvanceRptr(cleanWptr);
            const uint32_t cntl0 = fKmd->rreg(ninpia::regs::kIhRbCntl) & ~kIhCntlWptrOverflowClr;
            fKmd->wreg(ninpia::regs::kIhRbCntl, cntl0);
            fKmd->wreg(ninpia::regs::kIhRbCntl, cntl0 | kIhCntlWptrOverflowClr);
            fKmd->wreg(ninpia::regs::kIhRbCntl, cntl0);
            *fIhWptrCpu = cleanWptr;
            fKmd->wreg(ninpia::regs::kIhRbRptr, fIhRptr);
            __atomic_fetch_add(&fIrqOverflows, 1ull, __ATOMIC_RELAXED);
            sawOverflow = true;
            /* Acknowledge any armed level-triggered DCN OTG VBL interrupts so they never stick after overflow */
            const uint32_t armMask = __atomic_load_n(&fDcnVblArmMask, __ATOMIC_ACQUIRE);
            if (armMask != 0u) {
                for (uint32_t h = 0u; h < 4u; h++) {
                    if ((armMask & (1u << h)) == 0u)
                        continue;
                    const uint32_t reg = ninpia::regs::kDcnOtg0GlobalSyncStatus + h * ninpia::regs::kDcnOtgStride;
                    const uint32_t cur = fKmd->rreg(reg);
                    if (cur != 0xFFFFFFFFu && (cur & ninpia::regs::kDcnOtgVupdateNoLockIntEn)) {
                        fKmd->wreg(reg, encodeOtgVblIrqAck(cur));
                        dcnVblMask |= (1u << h);
                    }
                }
            }
            break;
        }
        if (fIhRptr == cleanWptr) {
            if (pass == 0) {
                fKmd->wreg(ninpia::regs::kIhRbRptr, fIhRptr);
                sawEmptyPass = true;
            }
            break;
        }
        uint32_t curRptr = fIhRptr;
        uint32_t passDcnMask = 0u;
        uint32_t safety = 0u;
        while (curRptr != cleanWptr && safety < (kIhRingBytes / kIhIvBytes)) {
            const uint32_t dw0 = fIhCpu ? *reinterpret_cast<const volatile uint32_t *>(fIhCpu + curRptr) : 0u;
            const IhIvClass cls = classifyIhIvDw0(dw0);
            if (cls.isDcnVbl) {
                passDcnMask |= (1u << cls.dcnHead);
                dcnVblCount++;
            } else {
                sawNonDcnIv = true;
            }
            curRptr = ihAdvanceRptr(curRptr);
            safety++;
        }
        if (passDcnMask != 0u) {
            dcnVblMask |= passDcnMask;
            for (uint32_t h = 0u; h < 4u; h++) {
                if ((passDcnMask & (1u << h)) == 0u)
                    continue;
                const uint32_t reg = ninpia::regs::kDcnOtg0GlobalSyncStatus + h * ninpia::regs::kDcnOtgStride;
                const uint32_t cur = fKmd->rreg(reg);
                if (cur != 0xFFFFFFFFu)
                    fKmd->wreg(reg, encodeOtgVblIrqAck(cur));
            }
        }
        fIhRptr = cleanWptr;
        fKmd->wreg(ninpia::regs::kIhRbRptr, fIhRptr);
    }

    if (dcnVblCount > 0u)
        __atomic_fetch_add(&fDcnVblIrqs, dcnVblCount, __ATOMIC_RELAXED);

    /* MSI-proof isolation: NEVER advance fIrqCount / fCompIrqProven on pure DCN VBL IVs! */
    const bool wakeGpu = shouldWakeGpuOnIhDrain(sawNonDcnIv, sawOverflow, sawEmptyPass, dcnVblMask);
    if (wakeGpu) {
        if (sawNonDcnIv || sawOverflow)
            __atomic_fetch_add(&fIrqCount, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&fIrqEpoch, 1ull, __ATOMIC_RELEASE);
        if ((sawNonDcnIv || sawOverflow) &&
            __atomic_load_n(&fCompSoloPending, __ATOMIC_ACQUIRE) && fQueues[kQueueCompute].ready) {
            const uint64_t soloSeq = __atomic_load_n(&fCompSoloSeq, __ATOMIC_ACQUIRE);
            if (shouldMarkCompIrqProven(true, true, readQueueFence(fQueues[kQueueCompute]), soloSeq)) {
                __atomic_store_n(&fCompIrqProven, true, __ATOMIC_RELEASE);
                __atomic_store_n(&fCompSoloPending, false, __ATOMIC_RELEASE);
            }
        }
    }
    NinpiaHwVblFn vblCb = nullptr;
    if (dcnVblMask != 0u) {
        vblCb = __atomic_load_n(&fHwVblCb, __ATOMIC_ACQUIRE);
        if (vblCb)
            __atomic_fetch_add(&fHwVblInFlight, 1, __ATOMIC_ACQ_REL);
    }
    IOLockUnlock(fIhLock);

    if (vblCb) {
        vblCb(dcnVblMask);
        __atomic_fetch_sub(&fHwVblInFlight, 1, __ATOMIC_ACQ_REL);
    }
    if (wakeGpu) {
        IOLockLock(fWaitLock);
        IOLockWakeup(fWaitLock, &fWaitChan, false);
        IOLockUnlock(fWaitLock);
    }
}

int RingScheduler::registerHwVblCallback(NinpiaHwVblFn cb, bool queryOnly) {
    if (!queryOnly) {
        if (fIhLock) IOLockLock(fIhLock);
        __atomic_store_n(&fHwVblCb, cb, __ATOMIC_RELEASE);
        if (fIhLock) IOLockUnlock(fIhLock);
        if (cb == nullptr) {
            for (int i = 0; i < 200 && __atomic_load_n(&fHwVblInFlight, __ATOMIC_ACQUIRE) != 0; i++)
                IOSleep(1);
        }
    }
    if (!fKmd || fKmd->isSleeping() || fKmd->isSuspended())
        return 0;
    return __atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE) ? 1 : 0;
}

int RingScheduler::setDcnVblIrqEnabled(uint32_t head, bool enable) {
    if (head >= 4u || !fIhLock || !fKmd || !fKmd->hasMmio())
        return -1;
    IOLockLock(fIhLock);
    const uint32_t reg = ninpia::regs::kDcnOtg0GlobalSyncStatus + head * ninpia::regs::kDcnOtgStride;
    if (!enable) {
        __atomic_fetch_and(&fDcnVblArmMask, ~(1u << head), __ATOMIC_ACQ_REL);
        if (!fKmd->isSleeping() && !fKmd->isSuspended()) {
            const uint32_t cur = fKmd->rreg(reg);
            if (cur != 0xFFFFFFFFu)
                fKmd->wreg(reg, encodeOtgVblIrqDisable(cur));
        }
        IOLockUnlock(fIhLock);
        return 0;
    }
    if (fKmd->isSleeping() || fKmd->isSuspended() || !__atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(fIhLock);
        return 0;
    }
    const uint32_t cur = fKmd->rreg(reg);
    if (cur == 0xFFFFFFFFu) {
        IOLockUnlock(fIhLock);
        return -1;
    }
    /* Clear stale event first, then unmask VUPDATE_NO_LOCK_INT_EN (bit 12) under fIhLock */
    fKmd->wreg(reg, encodeOtgVblIrqAck(cur));
    const uint32_t cur2 = fKmd->rreg(reg);
    if (cur2 != 0xFFFFFFFFu) {
        fKmd->wreg(reg, encodeOtgVblIrqEnable(cur2));
        __atomic_fetch_or(&fDcnVblArmMask, (1u << head), __ATOMIC_ACQ_REL);
        IOLockUnlock(fIhLock);
        return 1;
    }
    IOLockUnlock(fIhLock);
    return -1;
}

/* Pure-hardware IH v6.0 disable/enable under fIhLock (NEVER touches IOWorkLoop/fIrqSrc,
 * eliminating IOWorkLoop/IOPCIDevice interrupt-gate deadlocks inside setPowerState(0/1)). */
void RingScheduler::ihDisableHwLocked() {
    __atomic_store_n(&fIhActive, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fCompIrqProven, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fCompSoloPending, false, __ATOMIC_RELEASE);
    const uint32_t armed = __atomic_exchange_n(&fDcnVblArmMask, 0u, __ATOMIC_ACQ_REL);
    if (fKmd && fKmd->hasMmio()) {
        if (armed != 0u) {
            for (uint32_t h = 0u; h < 4u; h++) {
                if ((armed & (1u << h)) == 0u) continue;
                const uint32_t reg = ninpia::regs::kDcnOtg0GlobalSyncStatus + h * ninpia::regs::kDcnOtgStride;
                const uint32_t cur = fKmd->rreg(reg);
                if (cur != 0xFFFFFFFFu)
                    fKmd->wreg(reg, encodeOtgVblIrqDisable(cur));
            }
        }
        const uint32_t c = fKmd->rreg(ninpia::regs::kIhRbCntl) & ~(1u | (1u << 17));
        fKmd->wreg(ninpia::regs::kIhRbCntl, c);
        fKmd->wreg(ninpia::regs::kIhRbRptr, 0u);
        fKmd->wreg(ninpia::regs::kIhRbWptr, 0u);
        fKmd->wreg(ninpia::regs::kIhRbCntl, 0u);
    }
    fIhRptr = 0u;
    if (fIhWptrCpu) {
        *fIhWptrCpu = 0u;
        __asm__ __volatile__("sfence" ::: "memory");
    }
}

void RingScheduler::ihEnableHwLocked() {
    if (!fKmd || !fKmd->hasMmio() || !fIhCpu || !fIhWptrCpu || !fIhRingPhys || !fIhWptrPhys)
        return;
    bzero(fIhCpu, 8192u);
    __asm__ __volatile__("sfence" ::: "memory");

    uint32_t cntl = fKmd->rreg(ninpia::regs::kIhRbCntl) & ~(1u | (1u << 17));
    fKmd->wreg(ninpia::regs::kIhRbCntl, cntl);
    fKmd->wreg(ninpia::regs::kIhRbRptr, 0u);
    fKmd->wreg(ninpia::regs::kIhRbWptr, 0u);

    fKmd->wreg(ninpia::regs::kNbioBifIntCntl2, static_cast<uint32_t>(fIhWptrPhys >> 8));
    /* Clear IH_DUMMY_RD_OVERRIDE(0) and IH_REQ_NONSNOOP_EN(3) per MIT nbio_v7_7 so PCIe
     * posted writes (RELEASE_MEM + IH_RB_WPTR) are strictly ordered before MSI delivery! */
    fKmd->wreg(ninpia::regs::kNbioBifIntCntl,
               fKmd->rreg(ninpia::regs::kNbioBifIntCntl) & ~((1u << 0) | (1u << 3)));
    fKmd->wreg(ninpia::regs::kIhChicken, fKmd->rreg(ninpia::regs::kIhChicken) | (1u << 4));

    fKmd->wreg(ninpia::regs::kIhRbBase, static_cast<uint32_t>(fIhRingPhys >> 8));
    fKmd->wreg(ninpia::regs::kIhRbBaseHi, static_cast<uint32_t>((fIhRingPhys >> 40) & 0xFFu));

    const uint32_t clearMask =
        (1u << 0) | (0x1Fu << 1) | (1u << 8) | (1u << 16) | (1u << 17) |
        (1u << 20) | (1u << 21) | (1u << 22) | (0xFu << 24) | (0x7u << 28) | (1u << 31);
    cntl = (fKmd->rreg(ninpia::regs::kIhRbCntl) & ~clearMask)
         | (2u << 28)  /* MC_SPACE = 2 (GPA system bus address) */
         | (1u << 31)  /* WPTR_OVERFLOW_CLEAR */
         | (1u << 16)  /* WPTR_OVERFLOW_ENABLE */
         | (10u << 1)  /* RB_SIZE = log2(4096 / 4) = 10 */
         | (1u << 8)   /* WPTR_WRITEBACK_ENABLE */
         | (1u << 20)  /* MC_SNOOP */
         | (1u << 21); /* RPTR_REARM (required for PCIe MSI) */
    fKmd->wreg(ninpia::regs::kIhRbCntl, cntl);

    fKmd->wreg(ninpia::regs::kIhRbWptrAddrLo, static_cast<uint32_t>(fIhWptrPhys & 0xFFFFFFFFu));
    fKmd->wreg(ninpia::regs::kIhRbWptrAddrHi, static_cast<uint32_t>((fIhWptrPhys >> 32) & 0xFFFFu));
    fKmd->wreg(ninpia::regs::kIhRbWptr, 0u);
    fKmd->wreg(ninpia::regs::kIhRbRptr, 0u);
    fKmd->wreg(ninpia::regs::kIhDoorbellRptr, 0u);
    fIhRptr = 0u;

    /* Keep bit 4 (SOC21_IH_CLIENTID_DCN) CLEAR so 120 Hz DCN VBL IVs are never storm-dropped */
    fKmd->wreg(ninpia::regs::kIhStormClient,
               (fKmd->rreg(ninpia::regs::kIhStormClient) & ~(1u << ninpia::regs::kIhClientIdDcn)) | (1u << 18));
    fKmd->wreg(ninpia::regs::kIhFloodCntl, fKmd->rreg(ninpia::regs::kIhFloodCntl) | (1u << 3));
    fKmd->wreg(ninpia::regs::kIhMsiStorm, (fKmd->rreg(ninpia::regs::kIhMsiStorm) & ~0xFFFu) | 3u);

    __atomic_store_n(&fIhActive, true, __ATOMIC_RELEASE);

    /* Toggle RB_ENABLE -> 0->1->0 WPTR_OVERFLOW_CLEAR -> ENABLE_INTR */
    const uint32_t tmp = (fKmd->rreg(ninpia::regs::kIhRbCntl) | 1u) & ~(1u << 31);
    fKmd->wreg(ninpia::regs::kIhRbCntl, tmp);
    fKmd->wreg(ninpia::regs::kIhRbCntl, tmp | (1u << 31));
    fKmd->wreg(ninpia::regs::kIhRbCntl, tmp | (1u << 17));

    /* Arm GC 11.0.1 CP EOP interrupts (BOTH bit 26 TIME_STAMP & bit 31 GENERIC2!) */
    fKmd->wreg(ninpia::regs::kGcCpIntCntlRing0,
               fKmd->rreg(ninpia::regs::kGcCpIntCntlRing0) | ninpia::regs::kGcCpIntEopMask);
    fKmd->wreg(ninpia::regs::kGcCpMe1Pipe0IntCntl,
               fKmd->rreg(ninpia::regs::kGcCpMe1Pipe0IntCntl) | ninpia::regs::kGcCpIntEopMask);
    fKmd->wreg(ninpia::regs::kGcCpMe1Pipe1IntCntl,
               fKmd->rreg(ninpia::regs::kGcCpMe1Pipe1IntCntl) | ninpia::regs::kGcCpIntEopMask);
}

IOReturn RingScheduler::setIrqFenceEnabled(bool enable) {
    if (!fKmd || !fKmd->pciDevice() || !fKmd->hasMmio() || !fIhLock)
        return kIOReturnNotReady;
    if (!enable) {
        IOLockLock(fIhLock);
        ihDisableHwLocked();
        IOLockUnlock(fIhLock);
        if (fIrqSrc) fIrqSrc->disable();
        return kIOReturnSuccess;
    }
    if (__atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
    /* Allocate contiguous 8 KiB system-RAM buffer (page 0 = 4 KiB IH ring, page 1 = WPTR WB + BIF dummy).
     * Program IH_RB_CNTL MC_SPACE=2 (GPA system bus) | MC_SNOOP so OSSSYS IH v6.0 bypasses MMHUB VM
     * cleanly (zero MMHUB faults, zero HDP flush in ISR, native PCIe MSI wakeups). */
    if (!fIhBuf) {
        fIhBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
            8192u, 0x000000FFFFFFF000ull);
        if (!fIhBuf || fIhBuf->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(fIhBuf);
            return kIOReturnNoMemory;
        }
    }
    IOByteCount segLen = 0;
    const uint64_t pa = fIhBuf->getPhysicalSegment(0, &segLen);
    if (pa == 0ull || segLen < 8192u)
        return kIOReturnNoMemory;
    fIhRingPhys = pa;
    fIhWptrPhys = pa + 4096ull;
    fIhCpu = static_cast<uint8_t *>(fIhBuf->getBytesNoCopy());
    fIhWptrCpu = reinterpret_cast<volatile uint32_t *>(fIhCpu + 4096u);
    bzero(fIhCpu, 8192u);
    __asm__ __volatile__("sfence" ::: "memory");

    if (!fIrqWl) fIrqWl = IOWorkLoop::workLoop();
    if (!fIrqSrc && fIrqWl) {
        int msiIdx = -1;
        for (int idx = 0; idx < 8; idx++) {
            int itype = 0;
            if (fKmd->pciDevice()->getInterruptType(idx, &itype) == kIOReturnSuccess &&
                (itype & kIOInterruptTypePCIMessaged)) {
                msiIdx = idx;
                break;
            }
        }
        if (msiIdx >= 0) {
            fIrqSrc = IOInterruptEventSource::interruptEventSource(
                fKmd, onMsiInterrupt, fKmd->pciDevice(), msiIdx);
            if (fIrqSrc) {
                fIrqSrc->disable();
                fIrqWl->addEventSource(fIrqSrc);
            }
        }
    }
    if (fIrqSrc && fKmd->hasMmio()) {
        ScopedGfxAwake awake(fKmd->pm());
        fKmd->pciDevice()->setBusMasterEnable(true);
        IOLockLock(fIhLock);
        ihEnableHwLocked();
        IOLockUnlock(fIhLock);
        fIrqSrc->enable();
        IOLog("NinpiaKMD: OSSSYS IH v6.0 MSI fence armed (pa=0x%llx RB_CNTL=0x%x CP_R0=0x%x ME1P0=0x%x)\n",
              static_cast<unsigned long long>(pa),
              fKmd->rreg(ninpia::regs::kIhRbCntl),
              fKmd->rreg(ninpia::regs::kGcCpIntCntlRing0),
              fKmd->rreg(ninpia::regs::kGcCpMe1Pipe0IntCntl));
    } else {
        __atomic_store_n(&fIhActive, false, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE) ? kIOReturnSuccess : kIOReturnUnsupported;
}

void RingScheduler::drainForSleep(uint32_t timeoutMs, bool *hadIrqOut) {
    /* Serialize fSuspended under fQueueLock so any in-flight submitIbs() finishes ringing
     * its doorbell before sleep teardown begins and all new submits block cleanly. */
    if (fQueueLock) {
        IOLockLock(fQueueLock);
        if (fKmd) fKmd->setSuspended(true);
        IOLockUnlock(fQueueLock);
    } else if (fKmd) {
        fKmd->setSuspended(true);
    }
    if (fVcnLock) {
        IOLockLock(fVcnLock);
        IOLockUnlock(fVcnLock);
    }
    /* Wait up to 500 ms for any active hang-watchdog callback to exit */
    for (int i = 0; i < 500 && __atomic_load_n(&fHangActive, __ATOMIC_ACQUIRE) != 0; i++)
        IOSleep(1);

    const bool wasIrq = __atomic_load_n(&fIhActive, __ATOMIC_ACQUIRE);
    if (hadIrqOut) *hadIrqOut = wasIrq;
    const uint64_t target = __atomic_load_n(&fSeqPublished, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < timeoutMs && seqRetired() < target; i++)
        IOSleep(1);

    /* Mask IH hardware registers ONLY (keep fIrqSrc attached/enabled across sleep so
     * setPowerState(0) never deadlocks on IOWorkLoop/IOPCIDevice interrupt gates). */
    if (wasIrq && fIhLock) {
        IOLockLock(fIhLock);
        ihDisableHwLocked();
        IOLockUnlock(fIhLock);
    }
}

void RingScheduler::nudgeDoorbellsOnWake() {
    if (!fQueueLock || !fKmd || !fKmd->hasDoorbell()) return;
    IOLockLock(fQueueLock);
    for (int qi = 1; qi >= 0; qi--) {
        if (fQueues[qi].ready) {
            *reinterpret_cast<volatile uint64_t *>(fKmd->doorbellVirt() + fQueues[qi].dbByteOff) = fQueues[qi].wptr;
        }
    }
    __asm__ __volatile__("mfence" ::: "memory");
    IOLockUnlock(fQueueLock);
}

bool RingScheduler::probeQueueWake(uint32_t qIdx, int maxWaitMs) {
    if (qIdx >= kNumGcQueues || !fQueueLock || !fKmd || !fKmd->hasBar0() || !fKmd->hasDoorbell())
        return false;
    uint64_t wakeSeq = 0ull, wakeWptr = 0ull;
    uint64_t dbOff = 0ull;
    IOLockLock(fQueueLock);
    GcQueue &q = fQueues[qIdx];
    reapQueue(q);
    const uint32_t probeNeed = (qIdx == kQueueCompute)
                                   ? (computeRingWrapPadDwords(q.wptr, q.ringDw, 256u) + 256u)
                                   : 16u;
    if (q.ready && (q.tail - q.head) < (kFifoDepth - 1u) && (q.wptr + probeNeed - q.doneEnd) <= (q.ringDw - 16u)) {
        wakeSeq = __atomic_add_fetch(&fSeqEmitted, 1ull, __ATOMIC_ACQ_REL);
        const uint64_t fenceMc = fKmd->fbMcBase() + q.fenceOff;
        uint32_t k = 0;
        if (qIdx == kQueueCompute) {
            const uint32_t wrapPad = computeRingWrapPadDwords(q.wptr, q.ringDw, 256u);
            for (uint32_t p = 0; p < wrapPad; p++)
                ringPut(q, k++, kPkt3NopPad);
        }
        ringPut(q, k++, 0xC0064900u); /* PM4 RELEASE_MEM */
        ringPut(q, k++, 0x06603514u); /* CACHE_FLUSH_AND_INV_TS */
        ringPut(q, k++, 0x40000000u); /* DATA_SEL=2 (64-bit), no IRQ while IH paused */
        ringPut(q, k++, static_cast<uint32_t>(fenceMc));
        ringPut(q, k++, static_cast<uint32_t>(fenceMc >> 32));
        ringPut(q, k++, static_cast<uint32_t>(wakeSeq));
        ringPut(q, k++, static_cast<uint32_t>(wakeSeq >> 32));
        ringPut(q, k++, 0u);
        if (qIdx == kQueueCompute) {
            const uint32_t alignPad = computeRingAlignPadDwords(q.wptr + k);
            for (uint32_t p = 0; p < alignPad; p++)
                ringPut(q, k++, kPkt3NopPad);
        }
        q.wptr += k;
        wakeWptr = q.wptr;
        dbOff = q.dbByteOff;
        const uint32_t curTail = __atomic_load_n(&q.tail, __ATOMIC_RELAXED);
        const uint32_t slot = curTail & (kFifoDepth - 1u);
        __atomic_store_n(&q.fseq[slot], wakeSeq, __ATOMIC_RELEASE);
        q.fend[slot] = q.wptr;
        q.fvmid[slot] = 0u;
        q.ftsAbs[slot] = mach_absolute_time();
        __atomic_store_n(&q.tail, curTail + 1u, __ATOMIC_RELEASE);
        publishSeq(wakeSeq);
        __asm__ __volatile__("sfence" ::: "memory");
        (void)*reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + q.ringOff);
        fKmd->hdpFlush();
        volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + q.wbOff + 16u);
        wb[0] = static_cast<uint32_t>(q.wptr);
        wb[1] = static_cast<uint32_t>(q.wptr >> 32);
        __asm__ __volatile__("sfence" ::: "memory");
        (void)wb[0];
        fKmd->hdpFlush();
        __asm__ __volatile__("mfence" ::: "memory");
        *reinterpret_cast<volatile uint64_t *>(fKmd->doorbellVirt() + dbOff) = wakeWptr;
    }
    IOLockUnlock(fQueueLock);
    if (!wakeSeq) return false;

    bool retired = false;
    const int polls = maxWaitMs * 10;
    for (int w = 0; w < polls; w++) {
        if (readQueueFence(fQueues[qIdx]) >= wakeSeq) {
            retired = true;
            break;
        }
        if (w == 500 && fKmd->hasMmio()) {
            if ((fKmd->rreg(ninpia::regs::kNbioDoorbellAperEn) & 1u) == 0u)
                fKmd->wreg(ninpia::regs::kNbioDoorbellAperEn, 1u);
            __asm__ __volatile__("mfence" ::: "memory");
            *reinterpret_cast<volatile uint64_t *>(fKmd->doorbellVirt() + dbOff) = wakeWptr;
        }
        IODelay(100);
    }
    if (retired) {
        IOLockLock(fQueueLock);
        reapQueue(fQueues[qIdx]);
        IOLockUnlock(fQueueLock);
    } else if (shouldDisableQueueOnWakeTimeout(qIdx)) {
        IOLockLock(fQueueLock);
        GcQueue &qd = fQueues[qIdx];
        if (readQueueFence(qd) >= wakeSeq) {
            reapQueue(qd);
            retired = true;
        } else {
            /* Drain stranded probe & take half-dead Comp0 offline so Gfx0 never freezes on wake */
            const uint32_t h0 = __atomic_load_n(&qd.head, __ATOMIC_RELAXED);
            const uint32_t t0 = __atomic_load_n(&qd.tail, __ATOMIC_RELAXED);
            for (uint32_t c = h0; c != t0; c++)
                __atomic_store_n(&qd.fseq[c & (kFifoDepth - 1u)], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&qd.head, t0, __ATOMIC_RELEASE);
            qd.doneEnd = qd.wptr;
            qd.ready = false;
            IOLog("NinpiaKMD: Comp0 wake probe timed out (seq=%llu), taking Comp0 offline so Gfx0 stays healthy\n",
                  static_cast<unsigned long long>(wakeSeq));
        }
        IOLockUnlock(fQueueLock);
    }
    return retired;
}

void RingScheduler::resetVmSeenOnWake() {
    if (!fQueueLock) return;
    IOLockLock(fQueueLock);
    for (uint32_t q = 0; q < kNumGcQueues; q++) {
        for (uint32_t i = 0; i < 8u; i++) {
            fQueues[q].seenClient[i] = 0u;
            fQueues[q].seenGen[i] = 0ull;
        }
        fQueues[q].killedSeq = 0ull;
        fQueues[q].killPasses = 0u;
        fQueues[q].lastProgressAbs = mach_absolute_time();
    }
    IOLockUnlock(fQueueLock);
}

void RingScheduler::invalidateVmidSeen(uint32_t vmid) {
    if (!fQueueLock || vmid < GpuVmManager::kFirstVmid ||
        vmid >= GpuVmManager::kFirstVmid + GpuVmManager::kNumVmids) {
        return;
    }
    const uint32_t vi = vmid - GpuVmManager::kFirstVmid;
    IOLockLock(fQueueLock);
    for (uint32_t q = 0; q < kNumGcQueues; q++) {
        fQueues[q].seenClient[vi] = 0u;
        fQueues[q].seenGen[vi] = 0ull;
    }
    IOLockUnlock(fQueueLock);
}

void RingScheduler::resetQueuesOnColdReset() {
    if (fQueueLock) {
        IOLockLock(fQueueLock);
        for (uint32_t q = 0; q < kNumGcQueues; q++)
            fQueues[q] = {};
        IOLockUnlock(fQueueLock);
    }
    if (fVcnLock) {
        IOLockLock(fVcnLock);
        fVcnReady = false;
        fVcnStuck = 0;
        fVcnLastVmid = 0;
        __atomic_store_n(&fVcnHead, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&fVcnTail, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(fVcnLock);
    }
}

void RingScheduler::notifyResumeWaiters() {
    if (!fWaitLock) return;
    IOLockLock(fWaitLock);
    IOLockWakeup(fWaitLock, &fWaitChan, false);
    IOLockUnlock(fWaitLock);
}

void RingScheduler::rearmIrqOnWake() {
    if (!fKmd || !fKmd->hasMmio() || !fIrqSrc || !fIhLock || !fIhBuf)
        return;
    /* Require a fresh post-wake MSI IRQ before using long fallback sleeps in waitSequence(). */
    __atomic_store_n(&fWakeIrqBase, __atomic_load_n(&fIrqCount, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
    __atomic_store_n(&fCompIrqProven, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fCompSoloPending, false, __ATOMIC_RELEASE);
    ScopedGfxAwake awake(fKmd->pm());
    IOLockLock(fIhLock);
    ihEnableHwLocked();
    IOLockUnlock(fIhLock);
}

void RingScheduler::onMsiInterrupt(OSObject *owner, IOInterruptEventSource *, int) {
    NinpiaKMD *kmd = OSDynamicCast(NinpiaKMD, owner);
    if (kmd && kmd->rings())
        kmd->rings()->drainIhRing();
}

void RingScheduler::onHangTimer(thread_call_param_t p0, thread_call_param_t) {
    RingScheduler *me = static_cast<RingScheduler *>(p0);
    if (!me || me->fStop) return;
    const bool busy = me->anyQueueBusy();
    if (busy)
        me->checkHangs();
    if (!me->fStop) {
        /* Back off to 2000 ms while all queues are idle to avoid pointless CC6 wakeups */
        const uint32_t delayMs = (busy || me->anyQueueBusy()) ? 500u : 2000u;
        uint64_t d = 0;
        clock_interval_to_deadline(delayMs, kMillisecondScale, &d);
        thread_call_enter_delayed(me->fHangCall, d);
    }
}

} /* namespace ninpia::kmd */
