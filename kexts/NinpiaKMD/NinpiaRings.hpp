/*
 * NinpiaRings.hpp — Clean-room GFX / Compute / VCN 4.0.2 ring scheduler,
 *                   IH v6.0 MSI fence interrupts, and SQ_CMD hang soft-recovery.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_RINGS_HPP
#define NINPIA_RINGS_HPP

#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread_call.h>
#include <stdint.h>
#include "ninpia/NinpiaKmdAbi.h"
#include "ninpia/NinpiaDisplayLink.h"
#include "NinpiaKmdPolicies.hpp"

class NinpiaKMD;

namespace ninpia::kmd {

class RingScheduler {
public:
    static constexpr uint32_t kQueueCompute = 0u;
    static constexpr uint32_t kQueueGfx     = 1u;
    static constexpr uint32_t kNumGcQueues  = 2u;
    static constexpr uint32_t kFifoDepth    = 64u;

    explicit RingScheduler(NinpiaKMD *kmd);
    ~RingScheduler();

    bool init();
    void stop();

    IOReturn adoptGcQueue(uint32_t qIdx, uint64_t ringOff, uint32_t ringDw,
                          uint64_t wbOff, uint64_t dbByteOff, uint64_t wptr, uint64_t fenceOff);
    IOReturn adoptVcnRing(bool enable);
    IOReturn submitIbs(uint32_t clientId, const NinpiaSubmitIn &in,
                       const NinpiaIbDesc *ibs, uint32_t numIbs, uint64_t *seqOut);
    IOReturn waitSequence(uint64_t targetSeq, uint64_t timeoutNs,
                          uint64_t *retiredOut, bool *timedOutOut, bool interruptible = true);

    bool     gcReady() const { return fQueues[kQueueGfx].ready || fQueues[kQueueCompute].ready; }
    bool     gfxReady() const { return fQueues[kQueueGfx].ready; }
    bool     compReady() const { return fQueues[kQueueCompute].ready; }
    bool     vcnReady() const { return fVcnReady; }
    bool     anyQueueBusy() const;
    void     lockGcQueues() const { if (fQueueLock) IOLockLock(fQueueLock); }
    void     unlockGcQueues() const { if (fQueueLock) IOLockUnlock(fQueueLock); }
    bool     anyQueueBusyLocked() const { return anyQueueBusy(); }
    void     syncSubmitBarrier(bool includeVcn) const;
    void     triggerHangRecovery();
    uint64_t seqEmitted() const { return __atomic_load_n(&fSeqPublished, __ATOMIC_ACQUIRE); }
    uint64_t queueSeqRetired(uint32_t qIdx) const;
    uint64_t gfxSeqRetired() const { return queueSeqRetired(kQueueGfx); }
    uint64_t compSeqRetired() const { return queueSeqRetired(kQueueCompute); }
    uint64_t gcSeqRetired() const;
    uint64_t vcnSeqRetired() const;
    uint64_t seqRetiredFor(uint64_t targetSeq, bool *isCompOut = nullptr) const;
    uint64_t seqRetired() const;

    /* IH v6.0 MSI fence interrupts & True S0i3 sleep/wake queue management */
    IOReturn setIrqFenceEnabled(bool enable);
    bool     irqFenceActive() const { return fIhActive; }
    int      registerHwVblCallback(NinpiaHwVblFn cb, bool queryOnly);
    int      setDcnVblIrqEnabled(uint32_t head, bool enable);
    uint64_t dcnVblIrqs() const { return __atomic_load_n(&fDcnVblIrqs, __ATOMIC_RELAXED); }
    uint32_t dcnVblArmMask() const { return __atomic_load_n(&fDcnVblArmMask, __ATOMIC_ACQUIRE); }
    void     drainForSleep(uint32_t timeoutMs, bool *hadIrqOut);
    void     nudgeDoorbellsOnWake();
    bool     probeQueueWake(uint32_t qIdx, int maxWaitMs);
    void     resetVmSeenOnWake();
    void     invalidateVmidSeen(uint32_t vmid);
    void     resetQueuesOnColdReset();
    void     notifyResumeWaiters();
    void     rearmIrqOnWake();

    /* Telemetry */
    int hangKills() const { return fHangKills; }
    int hangRecovered() const { return fHangRecovered; }
    uint64_t lostFences() const { return __atomic_load_n(&fLostFences, __ATOMIC_RELAXED); }
    uint32_t longestPendingMs() const;
    uint64_t irqCount() const { return __atomic_load_n(&fIrqCount, __ATOMIC_RELAXED); }
    uint64_t irqOverflows() const { return __atomic_load_n(&fIrqOverflows, __ATOMIC_RELAXED); }
    uint64_t vcnSubmits() const { return fVcnSubmits; }
    int vcnStuck() const { return fVcnStuck; }
    uint32_t vcnWptr() const { return fVcnWptr; }
    uint64_t compSubmits() const { return __atomic_load_n(&fCompSubmits, __ATOMIC_RELAXED); }
    bool     compIrqProven() const { return __atomic_load_n(&fCompIrqProven, __ATOMIC_ACQUIRE); }
    uint64_t compWptr() const { return fQueues[kQueueCompute].wptr; }
    uint64_t compFenceDone() const { return readQueueFence(fQueues[kQueueCompute]); }

    /* Tunables */
    int gfxAcquireMask{7};    /* 1=ACQUIRE_MEM(0xc3b1) 2=PFP_SYNC_ME 4=REL_GL2_INV */
    int computeAcquire{1};
    int vcnSerialize{1};      /* 1=drain on MMHUB VMID switch */
    int hangTimeoutMs{3000};
    int hangBurstMs{50};
    int waitPollUs{250};
    int irqFallbackUs{kIhDefaultFallbackUs};

private:
    struct GcQueue {
        bool     ready{false};
        uint64_t ringOff{0}, wbOff{0}, dbByteOff{0}, fenceOff{0};
        uint32_t ringDw{0};
        uint64_t wptr{0}, doneEnd{0};
        uint32_t head{0}, tail{0};
        uint64_t fseq[kFifoDepth]{};
        uint64_t fend[kFifoDepth]{};
        uint32_t fvmid[kFifoDepth]{};
        uint64_t ftsAbs[kFifoDepth]{};
        uint32_t seenClient[8]{};
        uint64_t seenGen[8]{};
        uint64_t lastDone{0};
        uint64_t lastProgressAbs{0};
        uint64_t killedSeq{0};
        uint32_t killPasses{0};
    };

    void     ringPut(GcQueue &q, uint32_t idx, uint32_t val) const;
    uint64_t readQueueFence(const GcQueue &q) const;
    uint32_t readVcnFence() const;
    void     publishSeq(uint64_t seq);
    void     reapQueue(GcQueue &q);
    void     reapVcn();
    void     checkHangs();
    bool     killWavesBurst(uint32_t qIdx, uint64_t targetSeq, uint32_t vmid, bool allWaves);
    bool     tryRecoverLostAck(uint32_t qIdx, uint64_t targetSeq, uint32_t vmid);
    void     ihCheckOverflow();
    void     drainIhRing();
    void     ihDisableHwLocked();
    void     ihEnableHwLocked();
    static void onHangTimer(thread_call_param_t p0, thread_call_param_t p1);
    static void onMsiInterrupt(OSObject *owner, IOInterruptEventSource *src, int count);

    NinpiaKMD *fKmd{nullptr};
    IOLock    *fQueueLock{nullptr};
    IOLock    *fVcnLock{nullptr};
    IOLock    *fWaitLock{nullptr};
    IOLock    *fIhLock{nullptr};
    char       fWaitChan{0};

    GcQueue    fQueues[kNumGcQueues]{};
    volatile uint64_t fSeqEmitted{0};
    volatile uint64_t fSeqPublished{0};

    /* VCN 4.0.2 unified ring state (FIFO-tracked under dedicated fVcnLock, isolated from GC queues) */
    bool     fVcnReady{false};
    uint64_t fVcnRingOff{0};
    uint32_t fVcnRingDw{1024u};
    uint64_t fVcnFenceOff{0};
    uint32_t fVcnWptr{0};
    uint64_t fVcnWptrTotal{0};
    uint64_t fVcnDoneEnd{0};
    uint32_t fVcnLastVmid{0};
    uint32_t fVcnHead{0};
    uint32_t fVcnTail{0};
    uint64_t fVcnFseq[kFifoDepth]{};
    uint64_t fVcnFend[kFifoDepth]{};
    uint64_t fVcnFtsAbs[kFifoDepth]{};
    uint64_t fVcnSubmits{0};
    int      fVcnStuck{0};

    /* IH v6.0 MSI */
    IOWorkLoop *fIrqWl{nullptr};
    IOInterruptEventSource *fIrqSrc{nullptr};
    IOBufferMemoryDescriptor *fIhBuf{nullptr};
    uint8_t  *fIhCpu{nullptr};
    volatile uint32_t *fIhWptrCpu{nullptr};
    uint64_t fIhRingPhys{0}, fIhWptrPhys{0};
    uint32_t fIhRptr{0};
    volatile bool fIhActive{false};
    volatile uint64_t fIrqCount{0};
    volatile uint64_t fWakeIrqBase{0};
    volatile uint64_t fIrqOverflows{0};
    volatile uint64_t fIrqEpoch{0};
    volatile uint64_t fDcnVblIrqs{0};
    volatile uint32_t fDcnVblArmMask{0};
    volatile NinpiaHwVblFn fHwVblCb{nullptr};
    volatile int32_t  fHwVblInFlight{0};
    volatile uint64_t fCompSubmits{0};
    volatile bool     fCompIrqProven{false};
    volatile bool     fCompSoloPending{false};
    volatile uint64_t fCompSoloSeq{0};

    /* Hang soft-recovery watchdog */
    thread_call_t fHangCall{nullptr};
    volatile bool fStop{false};
    volatile int32_t fHangActive{0};
    int fHangKills{0};
    int fHangRecovered{0};
    volatile bool fHangInProgress{false};
    volatile uint64_t fLostFences{0};
};

} /* namespace ninpia::kmd */

#endif /* NINPIA_RINGS_HPP */
