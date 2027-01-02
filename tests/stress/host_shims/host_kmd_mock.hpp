/*
 * host_kmd_mock.hpp — Pre-included host-only mock for NinpiaKMD, RingScheduler, and SmuPmEngine.
 *
 * Pre-included via `-include` when compiling production `kexts/NinpiaKMD/NinpiaGpuVm.cpp`
 * verbatim on macOS x86_64 host under TSan and ASan+UBSan.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_KMD_MOCK_HPP
#define NINPIA_HOST_KMD_MOCK_HPP

/* Suppress kernel-only IOService headers when NinpiaGpuVm.cpp includes them */
#define NINPIA_KMD_SERVICE_HPP
#define NINPIA_RINGS_HPP
#define NINPIA_SMU_PM_HPP

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "ninpia/NinpiaAmdRegs.h"
#include "ninpia/NinpiaKmdAbi.h"
#include "NinpiaKmdPolicies.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sched.h>
#include <unordered_map>

class NinpiaKMD;

namespace ninpia::kmd {

class SmuPmEngine {
public:
    void gfxAcquire() {
        const int32_t prev = awakeRef_.fetch_add(1, std::memory_order_acq_rel);
        if (prev < 0) {
            std::fprintf(stderr, "FATAL: SmuPmEngine::gfxAcquire negative ref (%d)\n", prev);
            std::abort();
        }
        totalAcquires_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void gfxRelease() {
        const int32_t prev = awakeRef_.fetch_sub(1, std::memory_order_acq_rel);
        if (prev <= 0) {
            std::fprintf(stderr, "FATAL: SmuPmEngine::gfxRelease underflow (prev=%d)\n", prev);
            std::abort();
        }
    }

    int32_t awakeRef() const { return awakeRef_.load(std::memory_order_acquire); }
    uint64_t totalAcquires() const { return totalAcquires_.load(std::memory_order_relaxed); }

private:
    std::atomic<int32_t>  awakeRef_{0};
    std::atomic<uint64_t> totalAcquires_{0};
};

class ScopedGfxAwake {
public:
    explicit ScopedGfxAwake(SmuPmEngine *pm) : fPm(pm) {
        if (fPm) fPm->gfxAcquire();
    }
    ~ScopedGfxAwake() {
        if (fPm) fPm->gfxRelease();
    }
    ScopedGfxAwake(const ScopedGfxAwake &) = delete;
    ScopedGfxAwake &operator=(const ScopedGfxAwake &) = delete;

private:
    SmuPmEngine *fPm;
};

class RingScheduler {
public:
    int hangTimeoutMs{1000};

    uint64_t gfxSeqRetired() const { return gfxRet_.load(std::memory_order_acquire); }
    uint64_t compSeqRetired() const { return compRet_.load(std::memory_order_acquire); }
    uint64_t vcnSeqRetired() const { return vcnRet_.load(std::memory_order_acquire); }

    uint64_t nextSeq(uint8_t queueKind) {
        const uint64_t s = seqGen_.fetch_add(1ull, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> g(seqMapMu_);
            seqQueue_[s & (kSeqRingCap - 1u)] = {s, queueKind};
        }
        auto bump = [](std::atomic<uint64_t> &dst, uint64_t v) {
            uint64_t cur = dst.load(std::memory_order_relaxed);
            while (cur < v && !dst.compare_exchange_weak(cur, v, std::memory_order_release, std::memory_order_relaxed)) {}
        };
        if (queueKind == 1u) bump(compEmitted_, s);
        else if (queueKind == 2u) bump(vcnEmitted_, s);
        else bump(gfxEmitted_, s);
        return s;
    }

    uint64_t gfxSeqEmitted() const { return gfxEmitted_.load(std::memory_order_acquire); }
    uint64_t compSeqEmitted() const { return compEmitted_.load(std::memory_order_acquire); }
    uint64_t vcnSeqEmitted() const { return vcnEmitted_.load(std::memory_order_acquire); }

    void advanceRetired(uint64_t gfxSeq, uint64_t compSeq, uint64_t vcnSeq) {
        auto bump = [](std::atomic<uint64_t> &dst, uint64_t v) {
            uint64_t cur = dst.load(std::memory_order_relaxed);
            while (cur < v && !dst.compare_exchange_weak(cur, v, std::memory_order_release, std::memory_order_relaxed)) {}
        };
        bump(gfxRet_, gfxSeq);
        bump(compRet_, compSeq);
        bump(vcnRet_, vcnSeq);
    }

    void advanceRetiredCapped(uint64_t lagGfx, uint64_t lagComp, uint64_t lagVcn) {
        const uint64_t ge = gfxEmitted_.load(std::memory_order_acquire);
        const uint64_t ce = compEmitted_.load(std::memory_order_acquire);
        const uint64_t ve = vcnEmitted_.load(std::memory_order_acquire);
        advanceRetired(ge > lagGfx ? (ge - lagGfx) : 0ull,
                       ce > lagComp ? (ce - lagComp) : 0ull,
                       ve > lagVcn ? (ve - lagVcn) : 0ull);
    }

    void retireAll() {
        advanceRetired(gfxEmitted_.load(std::memory_order_acquire),
                       compEmitted_.load(std::memory_order_acquire),
                       vcnEmitted_.load(std::memory_order_acquire));
    }

    void armHoldNextWait() {
        releaseHeldWait_.store(false, std::memory_order_release);
        waitHeld_.store(false, std::memory_order_release);
        holdNextWait_.store(true, std::memory_order_release);
    }
    bool isWaitHeld() const { return waitHeld_.load(std::memory_order_acquire); }
    void releaseHeldWait() { releaseHeldWait_.store(true, std::memory_order_release); }

    IOReturn waitSequence(uint64_t targetSeq, uint64_t timeoutNs,
                          uint64_t *retiredOut, bool *timedOutOut, bool interruptible = true) {
        (void)timeoutNs;
        (void)interruptible;
        if (targetSeq == 0ull) {
            if (retiredOut) *retiredOut = 0ull;
            if (timedOutOut) *timedOutOut = false;
            return kIOReturnSuccess;
        }
        bool hold = true;
        if (holdNextWait_.compare_exchange_strong(hold, false, std::memory_order_acq_rel)) {
            waitHeld_.store(true, std::memory_order_release);
            while (!releaseHeldWait_.load(std::memory_order_acquire)) {
                sched_yield();
            }
            waitHeld_.store(false, std::memory_order_release);
        }
        uint8_t qKind = 0u;
        {
            std::lock_guard<std::mutex> g(seqMapMu_);
            const auto &e = seqQueue_[targetSeq & (kSeqRingCap - 1u)];
            if (e.seq == targetSeq) qKind = e.qKind;
        }
        if (autoRetireInWait_.load(std::memory_order_acquire)) {
            /* Advance ONLY the specific queue owning targetSeq (never mask missing Comp0/VCN waits!) */
            if (qKind == 1u)      advanceRetired(0ull, targetSeq, 0ull);
            else if (qKind == 2u) advanceRetired(0ull, 0ull, targetSeq);
            else                  advanceRetired(targetSeq, 0ull, 0ull);
        } else {
            /* Spin-yield waiting for concurrent GPU-retire thread (bounded to avoid test deadlock) */
            for (uint32_t spins = 0u; spins < 500000u; spins++) {
                if (isRetiredFor(qKind, targetSeq)) break;
                sched_yield();
            }
            if (!isRetiredFor(qKind, targetSeq)) {
                if (timedOutOut) *timedOutOut = true;
                if (retiredOut) *retiredOut = currentFor(qKind);
                return kIOReturnSuccess;
            }
        }
        if (retiredOut) *retiredOut = currentFor(qKind);
        if (timedOutOut) *timedOutOut = false;
        return kIOReturnSuccess;
    }

    void syncSubmitBarrier(bool includeVcn) const {
        {
            std::lock_guard<std::mutex> g(gcSubmitMu_);
        }
        if (includeVcn) {
            std::lock_guard<std::mutex> g(vcnSubmitMu_);
        }
        submitBarriers_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void triggerHangRecovery() {
        hangRecoveries_.fetch_add(1ull, std::memory_order_relaxed);
        retireAll();
    }

    void invalidateVmidSeen(uint32_t vmid) {
        (void)vmid;
        vmidInvalidations_.fetch_add(1ull, std::memory_order_relaxed);
    }

    /* Submitter locks (acquired by host test submit threads to mirror RingScheduler::submitIbs) */
    std::mutex &gcSubmitMutex() const { return gcSubmitMu_; }
    std::mutex &vcnSubmitMutex() const { return vcnSubmitMu_; }

    void setAutoRetireInWait(bool v) { autoRetireInWait_.store(v, std::memory_order_release); }
    uint64_t hangRecoveries() const { return hangRecoveries_.load(std::memory_order_relaxed); }
    uint64_t submitBarriers() const { return submitBarriers_.load(std::memory_order_relaxed); }

    void reset() {
        seqGen_.store(1ull, std::memory_order_release);
        gfxEmitted_.store(0ull, std::memory_order_release);
        compEmitted_.store(0ull, std::memory_order_release);
        vcnEmitted_.store(0ull, std::memory_order_release);
        gfxRet_.store(0ull, std::memory_order_release);
        compRet_.store(0ull, std::memory_order_release);
        vcnRet_.store(0ull, std::memory_order_release);
        holdNextWait_.store(false, std::memory_order_release);
        waitHeld_.store(false, std::memory_order_release);
        releaseHeldWait_.store(false, std::memory_order_release);
        hangRecoveries_.store(0ull, std::memory_order_release);
        submitBarriers_.store(0ull, std::memory_order_release);
        vmidInvalidations_.store(0ull, std::memory_order_release);
        std::lock_guard<std::mutex> g(seqMapMu_);
        for (auto &e : seqQueue_) e = {};
    }

private:
    static constexpr uint32_t kSeqRingCap = 65536u;
    struct SeqEntry { uint64_t seq{0}; uint8_t qKind{0}; };

    bool isRetiredFor(uint8_t qKind, uint64_t target) const {
        if (qKind == 1u) return compRet_.load(std::memory_order_acquire) >= target;
        if (qKind == 2u) return vcnRet_.load(std::memory_order_acquire) >= target;
        return gfxRet_.load(std::memory_order_acquire) >= target;
    }

    uint64_t currentFor(uint8_t qKind) const {
        if (qKind == 1u) return compRet_.load(std::memory_order_acquire);
        if (qKind == 2u) return vcnRet_.load(std::memory_order_acquire);
        return gfxRet_.load(std::memory_order_acquire);
    }

    std::atomic<uint64_t> seqGen_{1ull};
    std::atomic<uint64_t> gfxEmitted_{0ull};
    std::atomic<uint64_t> compEmitted_{0ull};
    std::atomic<uint64_t> vcnEmitted_{0ull};
    std::atomic<uint64_t> gfxRet_{0ull};
    std::atomic<uint64_t> compRet_{0ull};
    std::atomic<uint64_t> vcnRet_{0ull};
    std::atomic<bool>     autoRetireInWait_{true};
    std::atomic<bool>     holdNextWait_{false};
    std::atomic<bool>     waitHeld_{false};
    std::atomic<bool>     releaseHeldWait_{false};
    mutable std::atomic<uint64_t> hangRecoveries_{0ull};
    mutable std::atomic<uint64_t> submitBarriers_{0ull};
    mutable std::atomic<uint64_t> vmidInvalidations_{0ull};
    mutable std::mutex gcSubmitMu_;
    mutable std::mutex vcnSubmitMu_;
    mutable std::mutex seqMapMu_;
    SeqEntry seqQueue_[kSeqRingCap]{};
};

} /* namespace ninpia::kmd */

class NinpiaKMD {
public:
    NinpiaKMD() {
        for (uint32_t i = 0; i < 16u; i++) {
            gfxFlushStarted_[i].store(0ull, std::memory_order_relaxed);
            gfxFlushCompleted_[i].store(0ull, std::memory_order_relaxed);
            mmFlushStarted_[i].store(0ull, std::memory_order_relaxed);
            mmFlushCompleted_[i].store(0ull, std::memory_order_relaxed);
        }
    }

    bool hasMmio() const { return hasMmio_.load(std::memory_order_acquire); }
    bool isSleeping() const { return sleeping_.load(std::memory_order_acquire); }
    void setHasMmio(bool v) { hasMmio_.store(v, std::memory_order_release); }
    void setSleeping(bool v) { sleeping_.store(v, std::memory_order_release); }

    ninpia::kmd::RingScheduler *rings() const { return const_cast<ninpia::kmd::RingScheduler *>(&rings_); }
    ninpia::kmd::SmuPmEngine   *pm() const { return const_cast<ninpia::kmd::SmuPmEngine *>(&pm_); }

    uint32_t rreg(uint32_t dwordReg) const {
        if (dwordReg == ninpia::regs::kMmVmInvEng17Sem) {
            bool expected = false;
            if (mmSemHeld_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                return 1u;
            }
            return 0u;
        }
        std::lock_guard<std::mutex> g(regMu_);
        auto it = regs_.find(dwordReg);
        return (it != regs_.end()) ? it->second : 0u;
    }

    void wreg(uint32_t dwordReg, uint32_t val) const {
        if (dwordReg == ninpia::regs::kGcVmInvEng17Req) {
            const uint32_t vmidMask = val & 0xFFFFu;
            /* Verify full L1+L2+PDE0..2 invalidation flags (kVmInvFullFlags) */
            if ((val & ninpia::kmd::kVmInvFullFlags) != ninpia::kmd::kVmInvFullFlags) {
                std::fprintf(stderr, "FATAL: incomplete GFXHUB ENG17 req=0x%08x\n", val);
                std::abort();
            }
            for (uint32_t v = 0; v < 16u; v++) {
                if (vmidMask & (1u << v))
                    gfxFlushStarted_[v].fetch_add(1ull, std::memory_order_acq_rel);
            }
            /* Optional deterministic rendezvous latch for concurrency race testing */
            bool hold = true;
            if (holdNextGfxFlush_.compare_exchange_strong(hold, false, std::memory_order_acq_rel)) {
                gfxFlushHeld_.store(true, std::memory_order_release);
                while (!releaseHeldGfxFlush_.load(std::memory_order_acquire)) {
                    sched_yield();
                }
                gfxFlushHeld_.store(false, std::memory_order_release);
            } else if (yieldInTlbFlush_.load(std::memory_order_acquire)) {
                sched_yield();
            }
            {
                std::lock_guard<std::mutex> g(regMu_);
                regs_[dwordReg] = val;
                regs_[ninpia::regs::kGcVmInvEng17Ack] = vmidMask;
            }
            for (uint32_t v = 0; v < 16u; v++) {
                if (vmidMask & (1u << v))
                    gfxFlushCompleted_[v].fetch_add(1ull, std::memory_order_release);
            }
            return;
        }
        if (dwordReg == ninpia::regs::kMmVmInvEng17Req) {
            if (!mmSemHeld_.load(std::memory_order_acquire)) {
                std::fprintf(stderr, "FATAL: MMHUB ENG17 REQ issued without holding HW semaphore!\n");
                std::abort();
            }
            const uint32_t vmidMask = val & 0xFFFFu;
            if ((val & ninpia::kmd::kVmInvFullFlags) != ninpia::kmd::kVmInvFullFlags) {
                std::fprintf(stderr, "FATAL: incomplete MMHUB ENG17 req=0x%08x\n", val);
                std::abort();
            }
            for (uint32_t v = 0; v < 16u; v++) {
                if (vmidMask & (1u << v))
                    mmFlushStarted_[v].fetch_add(1ull, std::memory_order_acq_rel);
            }
            bool hold = true;
            if (holdNextMmFlush_.compare_exchange_strong(hold, false, std::memory_order_acq_rel)) {
                mmFlushHeld_.store(true, std::memory_order_release);
                while (!releaseHeldMmFlush_.load(std::memory_order_acquire)) {
                    sched_yield();
                }
                mmFlushHeld_.store(false, std::memory_order_release);
            } else if (yieldInTlbFlush_.load(std::memory_order_acquire)) {
                sched_yield();
            }
            {
                std::lock_guard<std::mutex> g(regMu_);
                regs_[dwordReg] = val;
                regs_[ninpia::regs::kMmVmInvEng17Ack] = vmidMask;
            }
            for (uint32_t v = 0; v < 16u; v++) {
                if (vmidMask & (1u << v))
                    mmFlushCompleted_[v].fetch_add(1ull, std::memory_order_release);
            }
            return;
        }
        if (dwordReg == ninpia::regs::kMmVmInvEng17Sem) {
            if (val == 0u) {
                mmSemHeld_.store(false, std::memory_order_release);
            }
            return;
        }
        std::lock_guard<std::mutex> g(regMu_);
        regs_[dwordReg] = val;
    }

    /* Hardware TLB Oracle inspection & deterministic race injection helpers */
    uint64_t gfxFlushCompleted(uint32_t vmid) const {
        return (vmid < 16u) ? gfxFlushCompleted_[vmid].load(std::memory_order_acquire) : 0ull;
    }
    uint64_t mmFlushCompleted(uint32_t vmid) const {
        return (vmid < 16u) ? mmFlushCompleted_[vmid].load(std::memory_order_acquire) : 0ull;
    }
    bool mmSemHeld() const { return mmSemHeld_.load(std::memory_order_acquire); }

    void setYieldInTlbFlush(bool v) { yieldInTlbFlush_.store(v, std::memory_order_release); }

    void armHoldNextGfxFlush() {
        releaseHeldGfxFlush_.store(false, std::memory_order_release);
        gfxFlushHeld_.store(false, std::memory_order_release);
        holdNextGfxFlush_.store(true, std::memory_order_release);
    }
    bool isGfxFlushHeld() const { return gfxFlushHeld_.load(std::memory_order_acquire); }
    void releaseHeldGfxFlush() { releaseHeldGfxFlush_.store(true, std::memory_order_release); }

    void armHoldNextMmFlush() {
        releaseHeldMmFlush_.store(false, std::memory_order_release);
        mmFlushHeld_.store(false, std::memory_order_release);
        holdNextMmFlush_.store(true, std::memory_order_release);
    }
    bool isMmFlushHeld() const { return mmFlushHeld_.load(std::memory_order_acquire); }
    void releaseHeldMmFlush() { releaseHeldMmFlush_.store(true, std::memory_order_release); }

    void corruptReg(uint32_t dwordReg, uint32_t val) {
        std::lock_guard<std::mutex> g(regMu_);
        regs_[dwordReg] = val;
    }

private:
    std::atomic<bool> hasMmio_{true};
    std::atomic<bool> sleeping_{false};
    mutable std::atomic<bool> mmSemHeld_{false};
    mutable std::atomic<bool> yieldInTlbFlush_{false};

    mutable std::atomic<bool> holdNextGfxFlush_{false};
    mutable std::atomic<bool> gfxFlushHeld_{false};
    mutable std::atomic<bool> releaseHeldGfxFlush_{false};

    mutable std::atomic<bool> holdNextMmFlush_{false};
    mutable std::atomic<bool> mmFlushHeld_{false};
    mutable std::atomic<bool> releaseHeldMmFlush_{false};

    mutable std::atomic<uint64_t> gfxFlushStarted_[16]{};
    mutable std::atomic<uint64_t> gfxFlushCompleted_[16]{};
    mutable std::atomic<uint64_t> mmFlushStarted_[16]{};
    mutable std::atomic<uint64_t> mmFlushCompleted_[16]{};

    mutable std::mutex regMu_;
    mutable std::unordered_map<uint32_t, uint32_t> regs_;

    ninpia::kmd::RingScheduler rings_{};
    ninpia::kmd::SmuPmEngine   pm_{};
};

#endif /* NINPIA_HOST_KMD_MOCK_HPP */
