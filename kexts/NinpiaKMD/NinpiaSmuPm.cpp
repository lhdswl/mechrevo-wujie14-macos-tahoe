/*
 * NinpiaSmuPm.cpp — Clean-room AMD SMU 13.0.4 PM, DPM self-recovery, Fast GFXOFF & S0i3.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaSmuPm.hpp"
#include "NinpiaKmdService.hpp"
#include "NinpiaRings.hpp"
#include "NinpiaGpuVm.hpp"
#include "ninpia/NinpiaAmdRegs.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>

namespace ninpia::kmd {

SmuPmEngine::SmuPmEngine(NinpiaKMD *kmd) : fKmd(kmd) {}
SmuPmEngine::~SmuPmEngine() { stop(); }

bool SmuPmEngine::init() {
    fSmuLock = IOLockAlloc();
    fTblLock = IOLockAlloc();
    fGfxLock = IOLockAlloc();
    fRlcLock = IOLockAlloc();
    if (!fSmuLock || !fTblLock || !fGfxLock || !fRlcLock) return false;
    fPmCall = thread_call_allocate(pmTimerThunk, this);
    fGfxoffCall = thread_call_allocate(gfxoffTimerThunk, this);
    if (fPmCall) {
        uint64_t d = 0;
        clock_interval_to_deadline(250u, kMillisecondScale, &d);
        thread_call_enter_delayed(fPmCall, d);
    }
    return true;
}

void SmuPmEngine::stop() {
    fStop = true;
    if (fPmCall) {
        thread_call_cancel_wait(fPmCall);
        thread_call_free(fPmCall);
        fPmCall = nullptr;
    }
    if (fGfxoffCall) {
        thread_call_cancel_wait(fGfxoffCall);
        thread_call_free(fGfxoffCall);
        fGfxoffCall = nullptr;
    }
    if (fReady && fModeApplied && fTel.dpmMax > 0)
        setGfxClkRange(fTel.dpmMin, fTel.dpmMax);
    if (fRlcLock) { IOLockFree(fRlcLock); fRlcLock = nullptr; }
    if (fGfxLock) { IOLockFree(fGfxLock); fGfxLock = nullptr; }
    if (fTblLock) { IOLockFree(fTblLock); fTblLock = nullptr; }
    if (fSmuLock) { IOLockFree(fSmuLock); fSmuLock = nullptr; }
}

IOReturn SmuPmEngine::sendSmuMsg(uint32_t msg, uint32_t arg, uint32_t *respOut, uint32_t *argOut) {
    if (!fKmd || !fKmd->hasMmio() || !fSmuLock) return kIOReturnNotReady;
    IOLockLock(fSmuLock);
    if (__atomic_load_n(&fSmuUsed, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < 1000; i++) {
            if (fKmd->rreg(ninpia::regs::kSmuDrvRespReg) != 0u) break;
            IODelay(10);
        }
    }
    __atomic_store_n(&fSmuUsed, true, __ATOMIC_RELEASE);
    fKmd->wreg(ninpia::regs::kSmuDrvRespReg, 0u);
    fKmd->wreg(ninpia::regs::kSmuDrvArgReg, arg);
    fKmd->wreg(ninpia::regs::kSmuDrvMsgReg, msg);
    uint32_t resp = 0;
    for (int i = 0; i < 2000; i++) {
        resp = fKmd->rreg(ninpia::regs::kSmuDrvRespReg);
        if (resp != 0u) break;
        IODelay(10);
    }
    const uint32_t after = fKmd->rreg(ninpia::regs::kSmuDrvArgReg);
    IOLockUnlock(fSmuLock);
    if (respOut) *respOut = resp;
    if (argOut)  *argOut  = after;
    return (resp == ninpia::regs::kSmuResultOk) ? kIOReturnSuccess : kIOReturnError;
}

IOReturn SmuPmEngine::sendVbiosSmuMsg(uint32_t msg, uint32_t arg, uint32_t *respOut, uint32_t *argOut) {
    if (!fKmd || !fKmd->hasMmio() || !fSmuLock) return kIOReturnNotReady;
    IOLockLock(fSmuLock);
    fKmd->wreg(ninpia::regs::kSmuVbiosRespReg, 0u);
    fKmd->wreg(ninpia::regs::kSmuVbiosArgReg, arg);
    fKmd->wreg(ninpia::regs::kSmuVbiosMsgReg, msg);
    uint32_t resp = 0;
    for (int i = 0; i < 2000; i++) {
        resp = fKmd->rreg(ninpia::regs::kSmuVbiosRespReg);
        if (resp != 0u) break;
        IODelay(10);
    }
    const uint32_t after = fKmd->rreg(ninpia::regs::kSmuVbiosArgReg);
    IOLockUnlock(fSmuLock);
    if (respOut) *respOut = resp;
    if (argOut)  *argOut  = after;
    return (resp == ninpia::regs::kSmuResultOk) ? kIOReturnSuccess : kIOReturnError;
}

IOReturn SmuPmEngine::transferTable(uint32_t tableId, void *outBuf, uint32_t lenBytes) {
    if (!fKmd || !fKmd->hasBar0() || !fTblLock || ninpia::regs::kVramSmuTableOff + lenBytes > fKmd->bar0Length())
        return kIOReturnNotReady;
    IOLockLock(fTblLock);
    uint32_t resp = 0;
    if (sendSmuMsg(ninpia::regs::kSmuMsgTransferTable, tableId, &resp, nullptr) != kIOReturnSuccess) {
        fTel.errors++;
        IOLockUnlock(fTblLock);
        return kIOReturnError;
    }
    /* Invalidate HDP read cache & order MMIO reads after SMU DMA table write */
    fKmd->hdpInvalidate();
    __asm__ __volatile__("lfence" ::: "memory");
    volatile const uint32_t *src =
        reinterpret_cast<volatile const uint32_t *>(fKmd->bar0Virt() + ninpia::regs::kVramSmuTableOff);
    uint8_t *dst = static_cast<uint8_t *>(outBuf);
    for (uint32_t i = 0; i < lenBytes / 4u; i++) {
        const uint32_t w = src[i];
        memcpy(dst + i * 4u, &w, sizeof(w));
    }
    IOLockUnlock(fTblLock);
    return kIOReturnSuccess;
}

bool SmuPmEngine::loadDpmRange(const NinpiaSmu1304Metrics *fallbackMetrics, bool allowInfraFallback) {
    uint32_t dpm[ninpia::regs::kSmuDpmClocksBytes / 4u] = {};
    uint32_t lo = 0, hi = 0;
    if (transferTable(ninpia::regs::kSmuTableDpmClocks, dpm, sizeof(dpm)) == kIOReturnSuccess) {
        lo = dpm[ninpia::regs::kSmuDpmMinGfxOff / 4u];
        hi = dpm[ninpia::regs::kSmuDpmMinGfxOff / 4u + 1u];
        if (!(lo >= 100u && hi <= 4000u && lo < hi)) {
            IODelay(50);
            fKmd->hdpInvalidate();
            __asm__ __volatile__("lfence" ::: "memory");
            volatile const uint32_t *src =
                reinterpret_cast<volatile const uint32_t *>(fKmd->bar0Virt() + ninpia::regs::kVramSmuTableOff);
            lo = src[ninpia::regs::kSmuDpmMinGfxOff / 4u];
            hi = src[ninpia::regs::kSmuDpmMinGfxOff / 4u + 1u];
        }
    }
    bool usedFb = false;
    const uint16_t infraMax = fallbackMetrics ? fallbackMetrics->InfrastructureGfxMaxFreq : 0u;
    const uint16_t curClk = fallbackMetrics ? fallbackMetrics->GfxclkFrequency : 0u;
    const ClkRange r = resolveDpmRange(lo, hi, infraMax, curClk, allowInfraFallback, &usedFb);
    if (r.hi > r.lo && r.lo >= 100) {
        fTel.dpmMin = r.lo;
        fTel.dpmMax = r.hi;
        if (fallbackMetrics) {
            IOLog("NinpiaKMD: SMU GFX DPM recovered %d..%d MHz (%s)\n",
                  fTel.dpmMin, fTel.dpmMax, usedFb ? "metrics-fallback" : "dpmclocks-retry");
        }
        return true;
    }
    return false;
}

bool SmuPmEngine::setupDriverTable() {
    if (!fKmd || !fKmd->hasMmio() || !fKmd->hasBar0() || !fKmd->fbMcBase()) {
        fTel.state = -2;
        fDead = true;
        return false;
    }
    uint32_t resp = 0, ifVer = 0;
    if (sendSmuMsg(ninpia::regs::kSmuMsgGetDriverIfVersion, 0u, &resp, &ifVer) != kIOReturnSuccess ||
        ifVer != ninpia::regs::kSmuDriverIfVer) {
        fTel.state = -1;
        if (++fResets >= 5u) fDead = true;
        return false;
    }
    volatile uint32_t *page =
        reinterpret_cast<volatile uint32_t *>(fKmd->bar0Virt() + ninpia::regs::kVramSmuTableOff);
    for (uint32_t i = 0; i < 1024u; i++) page[i] = 0u;
    __asm__ __volatile__("sfence" ::: "memory");
    (void)page[0];
    fKmd->hdpFlush();

    const uint64_t mc = fKmd->fbMcBase() + ninpia::regs::kVramSmuTableOff;
    if (sendSmuMsg(ninpia::regs::kSmuMsgSetDramAddrHi, static_cast<uint32_t>(mc >> 32), nullptr, nullptr) != kIOReturnSuccess ||
        sendSmuMsg(ninpia::regs::kSmuMsgSetDramAddrLo, static_cast<uint32_t>(mc), nullptr, nullptr) != kIOReturnSuccess) {
        fTel.state = -3;
        if (++fResets >= 5u) fDead = true;
        return false;
    }
    (void)loadDpmRange(nullptr, false);
    fReady = true;
    fFails = 0;
    fTel.state = 1;
    IOLog("NinpiaKMD: SMU 13.0.4 ready (mc=0x%llx, GFX DPM %d..%d MHz)\n",
          static_cast<unsigned long long>(mc), fTel.dpmMin, fTel.dpmMax);
    return true;
}

bool SmuPmEngine::setGfxClkRange(int lo, int hi) {
    bool ok = false;
    if (lo > fTel.softMax && fTel.softMax > 0) {
        ok = (sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMaxGfxClk, static_cast<uint32_t>(hi), nullptr, nullptr) == kIOReturnSuccess) &&
             (sendSmuMsg(ninpia::regs::kSmuMsgSetHardMinGfxClk, static_cast<uint32_t>(lo), nullptr, nullptr) == kIOReturnSuccess);
    } else {
        ok = (sendSmuMsg(ninpia::regs::kSmuMsgSetHardMinGfxClk, static_cast<uint32_t>(lo), nullptr, nullptr) == kIOReturnSuccess) &&
             (sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMaxGfxClk, static_cast<uint32_t>(hi), nullptr, nullptr) == kIOReturnSuccess);
    }
    if (ok) {
        fTel.hardMin = lo;
        fTel.softMax = hi;
    }
    return ok;
}

void SmuPmEngine::runPolicy(const NinpiaSmu1304Metrics &m) {
    if (!fKmd || !fKmd->rings() || !fKmd->rings()->gcReady())
        return;
    /* Self-recover DPM range once GFX IMU is live */
    if (!fTel.dpmMax) {
        if (fDpmRetries < 4u && (fDpmLastTryTick == 0u || (fTicks - fDpmLastTryTick) >= 8u)) {
            fDpmLastTryTick = fTicks;
            fDpmRetries++;
            fTel.dpmRetries = static_cast<int>(fDpmRetries);
            (void)loadDpmRange(&m, fDpmRetries >= 4u);
        }
        if (!fTel.dpmMax) return;
    }
    const int mode = pmMode;
    if (mode == 0) {
        if (fModeApplied && setGfxClkRange(fTel.dpmMin, fTel.dpmMax))
            fModeApplied = 0;
        fCapMhz = 0;
        return;
    }
    const ClkRange r = clampClkRange(0, pmGfxMax, fTel.dpmMin, fTel.dpmMax);
    if (mode == 1) {
        if (fModeApplied != 1 || fTel.hardMin != r.lo || fTel.softMax != r.hi) {
            if (setGfxClkRange(r.lo, r.hi)) {
                fModeApplied = 1;
                fCapMhz = r.hi;
            }
        }
        return;
    }
    if (mode == 2) {
        /* Mode 2: Eco on-demand governor (idles at dpmMin, bursts to r.hi on busy >= pmUpBusy) */
        const int want = stepEcoGovernor(fCapMhz, m.GfxActivity / 100, r, pmUpBusy, pmStepDown);
        if (fModeApplied != 2 || fTel.hardMin != r.lo) {
            if (setGfxClkRange(r.lo, want)) {
                fModeApplied = 2;
                fCapMhz = want;
            }
        } else if (want != fTel.softMax) {
            if (sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMaxGfxClk, static_cast<uint32_t>(want), nullptr, nullptr) == kIOReturnSuccess) {
                fTel.softMax = want;
                fCapMhz = want;
            }
        }
        return;
    }
    /* Mode 3: Event-driven Race-to-Idle GPU DPM with desktop anti-oscillation */
    const uint32_t subNow = __atomic_load_n(&fSubmitCounter, __ATOMIC_RELAXED);
    const uint32_t rawDelta = (fModeApplied == 3) ? (subNow - fLastSubmits) : 0u;
    fLastSubmits = subNow;
    const uint32_t baseMs = (pmPeriodMs >= 50) ? static_cast<uint32_t>(pmPeriodMs) : 250u;
    const uint32_t subDelta = normalizeSubmitDelta(rawDelta, baseMs, fLastPollIntervalMs);
    const ClkRange idleR = clampClkRange(0, pmRaceIdleCap > 0 ? pmRaceIdleCap : 1200, fTel.dpmMin, r.hi);
    bool boosted = false, dropped = false;
    const int want = stepRaceGovernor(fCapMhz, m.GfxActivity / 100, subDelta, idleR, r,
                                      pmUpBusy, pmRaceBurstSubs > 0 ? static_cast<uint32_t>(pmRaceBurstSubs) : 6u,
                                      pmStepDown, pmRaceBurstBusy, &boosted, &dropped);
    if (fModeApplied != 3 || fTel.hardMin != r.lo) {
        if (setGfxClkRange(r.lo, want)) {
            fModeApplied = 3;
            fCapMhz = want;
        }
    } else if (want != fTel.softMax) {
        if (sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMaxGfxClk, static_cast<uint32_t>(want), nullptr, nullptr) == kIOReturnSuccess) {
            fTel.softMax = want;
            fCapMhz = want;
            if (boosted) fTel.raceBoosts++;
            if (dropped) fTel.raceDrops++;
        }
    }
}

void SmuPmEngine::rlcEnterSafeMode() {
    if (fRlcLock) IOLockLock(fRlcLock);
    if (!fKmd || !fKmd->hasMmio()) return;
    /* Official MIT gfx_v11_0: RLC_SAFE_MODE CMD(0)=1 | MESSAGE(1)=1 -> poll CMD==0 */
    fKmd->wreg(ninpia::regs::kGcRlcSafeMode, 0x3u);
    for (int i = 0; i < 1000; i++) {
        if ((fKmd->rreg(ninpia::regs::kGcRlcSafeMode) & 1u) == 0u) break;
        IODelay(10);
    }
}

void SmuPmEngine::rlcExitSafeMode() {
    if (fKmd && fKmd->hasMmio())
        fKmd->wreg(ninpia::regs::kGcRlcSafeMode, 0x1u);
    if (fRlcLock) IOLockUnlock(fRlcLock);
}

void SmuPmEngine::enableGfxPg() {
    if (fGfxPgOn || !fKmd || !fKmd->hasMmio()) return;
    if (fKmd->rings() && fKmd->rings()->anyQueueBusy()) return;
    /* Official MIT gfx_v11_0_set_powergating_state (GC 11.0.1 Phoenix):
     * Enable GFX_POWER_GATING_ENABLE(0)=1, ensure SMU_HANDSHAKE_DISABLE(23)=0,
     * and program RLC_PG_DELAY_3 = 0x1388 inside RLC safe mode BEFORE AllowGfxOff! */
    ScopedGfxAwake awake(this);
    rlcEnterSafeMode();
    uint32_t pg = fKmd->rreg(ninpia::regs::kGcRlcPgCntl);
    pg &= ~(1u << 23); /* clear SMU_HANDSHAKE_DISABLE */
    pg |= 1u;          /* set GFX_POWER_GATING_ENABLE */
    fKmd->wreg(ninpia::regs::kGcRlcPgCntl, pg);
    fKmd->wreg(ninpia::regs::kGcRlcPgDelay3, 0x1388u); /* RLC_PG_DELAY_3_DEFAULT_GC_11_0_1 */
    rlcExitSafeMode();
    fGfxPgOn = true;
    IOLog("NinpiaKMD: GC 11.0.1 RLC GFX PG armed (RLC_PG_CNTL=0x%x, DELAY_3=0x1388)\n", pg);
}

void SmuPmEngine::onCgSysctlChanged(int newVal) {
    if (newVal == 0) {
        if (fTel.cgState && fKmd && fKmd->hasMmio() && !fKmd->isSleeping() &&
            fKmd->rings() && fKmd->rings()->gcReady()) {
            fKmd->rings()->lockGcQueues();
            if (!fKmd->rings()->anyQueueBusyLocked()) {
                ScopedGfxAwake awake(this);
                rlcEnterSafeMode();
                fKmd->wreg(ninpia::regs::kGcRlcCgcgCglsCtrl, 0u);
                fKmd->wreg(ninpia::regs::kGcRlcCgcgCglsCtrl3d, 0u);
                fKmd->wreg(ninpia::regs::kGcSdma0RlcCgcgCtrl,
                           fKmd->rreg(ninpia::regs::kGcSdma0RlcCgcgCtrl) & ~(1u << 1));
                rlcExitSafeMode();
            }
            fKmd->rings()->unlockGcQueues();
        }
        fTel.cgState = 0;
    }
}

void SmuPmEngine::recordSubmit() {
    const uint32_t subNow = __atomic_add_fetch(&fSubmitCounter, 1u, __ATOMIC_RELAXED);
    const uint32_t curStreak = __atomic_load_n(&fIdlePollStreak, __ATOMIC_ACQUIRE);
    if (curStreak == 0u) return;
    /* In deep 2000 ms silent sleep (streak >= 3), snap back on the very first submission.
     * In mild 500/1000 ms low-clock desktop backoff (streak 1..2), require a real burst
     * (>= pmRaceBurstSubs / 3) so 1-4 Hz cursor/status-bar frames don't defeat backoff. */
    const uint32_t snapThresh = (pmRaceBurstSubs >= 12) ? static_cast<uint32_t>(pmRaceBurstSubs / 3) : 4u;
    const uint32_t sincePoll  = subNow - fLastSubmits;
    if (curStreak >= 3u || sincePoll >= snapThresh) {
        const uint32_t prevStreak = __atomic_exchange_n(&fIdlePollStreak, 0u, __ATOMIC_ACQ_REL);
        if (prevStreak >= 2u && fPmCall && !fStop && !isPmPaused() && !(fKmd && fKmd->isSleeping())) {
            const uint32_t baseMs = (pmPeriodMs >= 50) ? static_cast<uint32_t>(pmPeriodMs) : 250u;
            fLastPollIntervalMs = baseMs;
            fTel.pollCurMs = static_cast<int>(baseMs);
            uint64_t d = 0;
            clock_interval_to_deadline(baseMs, kMillisecondScale, &d);
            thread_call_enter_delayed(fPmCall, d);
        }
    }
}

void SmuPmEngine::runClockGating() {
    if (!pmCg || fTel.cgState || !fKmd || !fKmd->rings() || !fKmd->rings()->gcReady())
        return;
    if (fKmd->rings()->anyQueueBusy()) return;
    fKmd->rings()->lockGcQueues();
    if (fKmd->rings()->anyQueueBusyLocked() || !pmCg || fTel.cgState) {
        fKmd->rings()->unlockGcQueues();
        return;
    }
    ScopedGfxAwake awake(this);
    /* Ensure SDMA 6.0.1 is unhalted (HALT=0, TH1_RESET=0) with CTXEMPTY_INT_ENABLE=1
     * (MIT sdma_v6_0) BEFORE arming RLC CG/PG so SDMA0 asserts CGCG_FENCE on cold boot & S0i3 wake. */
    fKmd->wreg(ninpia::regs::kGcSdma0F32Cntl,
               fKmd->rreg(ninpia::regs::kGcSdma0F32Cntl) & ~((1u << 0) | (1u << 13)));
    fKmd->wreg(ninpia::regs::kGcSdma0Cntl,
               fKmd->rreg(ninpia::regs::kGcSdma0Cntl) | (1u << 28));
    rlcEnterSafeMode();
    /* Exact Phoenix GC 11.0.1 + SDMA 6.0.1 clock-gating registers (MIT gfx_v11_0):
     * Must enable BOTH CGCG/CGLS (0xEC49) AND 3D CGCG/CGLS (0xECC5 = 0x363F), plus
     * RLC_CGTT_MGCG_OVERRIDE = 0x000600C1, CP_RB_WPTR_POLL_CNTL = 0x00900100,
     * CP_INT_CNTL idle bits (0x003C0000), and SDMA0_RLC_CGCG_CTRL bit 1. */
    fKmd->wreg(ninpia::regs::kGcRlcCgttMgcgOverride, 0x000600C1u);
    fKmd->wreg(ninpia::regs::kGcRlcCgcgCglsCtrl,     0x0000363Fu);
    fKmd->wreg(ninpia::regs::kGcRlcCgcgCglsCtrl3d,   0x0000363Fu);
    fKmd->wreg(ninpia::regs::kGcCpRbWptrPollCntl,    0x00900100u);

    const bool ihOn = fKmd->rings() && fKmd->rings()->irqFenceActive();
    uint32_t cpR0 = fKmd->rreg(ninpia::regs::kGcCpIntCntlRing0) | ninpia::regs::kGcCpIntIdleEnableMask;
    if (ihOn) cpR0 |= ninpia::regs::kGcCpIntEopMask;
    fKmd->wreg(ninpia::regs::kGcCpIntCntl,
               fKmd->rreg(ninpia::regs::kGcCpIntCntl) | ninpia::regs::kGcCpIntIdleEnableMask);
    fKmd->wreg(ninpia::regs::kGcCpIntCntlRing0, cpR0);
    if (ihOn) {
        fKmd->wreg(ninpia::regs::kGcCpMe1Pipe0IntCntl,
                   fKmd->rreg(ninpia::regs::kGcCpMe1Pipe0IntCntl) | ninpia::regs::kGcCpIntEopMask);
        fKmd->wreg(ninpia::regs::kGcCpMe1Pipe1IntCntl,
                   fKmd->rreg(ninpia::regs::kGcCpMe1Pipe1IntCntl) | ninpia::regs::kGcCpIntEopMask);
    }
    fKmd->wreg(ninpia::regs::kGcSdma0RlcCgcgCtrl,
               fKmd->rreg(ninpia::regs::kGcSdma0RlcCgcgCtrl) | (1u << 1));
    rlcExitSafeMode();
    fTel.cgState = 1;
    fTel.cgApplies++;
    IOLog("NinpiaKMD: GC 11.0.1 CG + 3D CGCG/CGLS armed (OV=0x%x CGCG=0x%x CGCG3D=0x%x CP_R0=0x%x SDMA_CG=0x%x)\n",
          fKmd->rreg(ninpia::regs::kGcRlcCgttMgcgOverride),
          fKmd->rreg(ninpia::regs::kGcRlcCgcgCglsCtrl),
          fKmd->rreg(ninpia::regs::kGcRlcCgcgCglsCtrl3d),
          fKmd->rreg(ninpia::regs::kGcCpIntCntlRing0),
          fKmd->rreg(ninpia::regs::kGcSdma0RlcCgcgCtrl));
    fKmd->rings()->unlockGcQueues();
}

void SmuPmEngine::gfxAcquire() {
    if (!fGfxLock) return;
    IOLockLock(fGfxLock);
    fGfxRef++;
    fGfxoffRetries = 0;
    if (fGfxOffAllowed) {
        uint32_t resp = 0;
        for (int i = 0; i < 5; i++) {
            if (sendSmuMsg(ninpia::regs::kSmuMsgDisallowGfxOff, 0u, &resp, nullptr) == kIOReturnSuccess)
                break;
            IODelay(200);
        }
        if (resp == ninpia::regs::kSmuResultOk) {
            __atomic_store_n(&fGfxOffAllowed, false, __ATOMIC_RELEASE);
            fTel.gfxWakes++;
            fTel.gfxoffState = 2;
            uint64_t nowNs = 0, allowNs = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
            if (fGfxLastAllowAbs != 0ull)
                absolutetime_to_nanoseconds(fGfxLastAllowAbs, &allowNs);
            fGfxoffEffDelayMs = evalAdaptiveGfxoffDelayMs(pmGfxoffDelayMs, nowNs, allowNs, fGfxoffEffDelayMs);
            fTel.gfxoffEffMs = static_cast<int>(fGfxoffEffDelayMs);
        }
    }
    IOLockUnlock(fGfxLock);
}

void SmuPmEngine::onGfxoffSysctlChanged(int newVal) {
    if (!fGfxLock || fStop) return;
    if (newVal == 0) {
        bool gfxAwakeOk = true;
        IOLockLock(fGfxLock);
        if (fGfxOffAllowed) {
            uint32_t resp = 0;
            for (int i = 0; i < 5; i++) {
                if (sendSmuMsg(ninpia::regs::kSmuMsgDisallowGfxOff, 0u, &resp, nullptr) == kIOReturnSuccess)
                    break;
                IODelay(200);
            }
            if (resp == ninpia::regs::kSmuResultOk) {
                __atomic_store_n(&fGfxOffAllowed, false, __ATOMIC_RELEASE);
                fTel.gfxWakes++;
                fTel.gfxoffState = 2;
            } else {
                gfxAwakeOk = false;
            }
        }
        IOLockUnlock(fGfxLock);
        if (gfxAwakeOk && fGfxPgOn && fKmd && fKmd->hasMmio() && !fKmd->isSleeping()) {
            rlcEnterSafeMode();
            fKmd->wreg(ninpia::regs::kGcRlcPgCntl, fKmd->rreg(ninpia::regs::kGcRlcPgCntl) & ~1u);
            rlcExitSafeMode();
            fGfxPgOn = false;
        }
    } else if (newVal == 1 && fGfxPgOn && fGfxoffCall &&
               !__atomic_exchange_n(&fGfxoffArmed, 1u, __ATOMIC_ACQ_REL)) {
        const uint32_t delayMs = clampGfxoffDelayMs(pmGfxoffDelayMs);
        uint64_t deadline = 0;
        clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
        thread_call_enter_delayed(fGfxoffCall, deadline);
    }
}

void SmuPmEngine::gfxRelease() {
    if (!fGfxLock) return;
    bool armFast = false;
    uint32_t effDelayMs = clampGfxoffDelayMs(pmGfxoffDelayMs);
    IOLockLock(fGfxLock);
    if (fGfxRef > 0) fGfxRef--;
    __atomic_store_n(&fGfxLastUseAbs, mach_absolute_time(), __ATOMIC_RELEASE);
    const uint32_t base = clampGfxoffDelayMs(pmGfxoffDelayMs);
    if (fGfxoffEffDelayMs < base) fGfxoffEffDelayMs = base;
    effDelayMs = fGfxoffEffDelayMs;
    if (!fStop && !isPmPaused() && !(fKmd && fKmd->isSleeping()) &&
        pmGfxoff == 1 && pmGfxoffFast != 0 && fGfxPgOn && fGfxRef == 0 && !fGfxOffAllowed && fGfxoffCall)
        armFast = true;
    IOLockUnlock(fGfxLock);

    if (armFast && !__atomic_exchange_n(&fGfxoffArmed, 1u, __ATOMIC_ACQ_REL)) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(effDelayMs, kMillisecondScale, &deadline);
        thread_call_enter_delayed(fGfxoffCall, deadline);
    }
}

void SmuPmEngine::onGfxoffTimer() {
    __atomic_store_n(&fGfxoffArmed, 0u, __ATOMIC_RELEASE);
    if (!fGfxLock || !fKmd || fStop || isPmPaused() || fKmd->isSleeping()) return;
    __atomic_fetch_add(&fGfxoffActive, 1, __ATOMIC_ACQ_REL);
    if (fStop || isPmPaused() || fKmd->isSleeping()) {
        __atomic_fetch_sub(&fGfxoffActive, 1, __ATOMIC_ACQ_REL);
        return;
    }
    if (fKmd->rings()) fKmd->rings()->lockGcQueues();
    const bool qBusy = fKmd->rings() ? fKmd->rings()->anyQueueBusyLocked() : false;
    IOLockLock(fGfxLock);
    const uint64_t nowAbs = mach_absolute_time();
    uint64_t nowNs = 0, lastNs = 0;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    absolutetime_to_nanoseconds(__atomic_load_n(&fGfxLastUseAbs, __ATOMIC_ACQUIRE), &lastNs);
    const uint32_t base = clampGfxoffDelayMs(pmGfxoffDelayMs);
    if (fGfxoffEffDelayMs < base) fGfxoffEffDelayMs = base;
    const auto dec = evalGfxoffTimer(pmGfxoff == 1, pmGfxoffFast != 0, fGfxPgOn, fGfxOffAllowed,
                                     !fStop && !isPmPaused() && !fKmd->isSleeping(), fGfxRef, qBusy,
                                     nowNs, lastNs, static_cast<int>(fGfxoffEffDelayMs), fGfxoffRetries, 4u);
    uint32_t rearmMs = 0;
    if (dec.action == kGfxoffAllowNow) {
        if (sendSmuMsg(ninpia::regs::kSmuMsgAllowGfxOff, 0u, nullptr, nullptr) == kIOReturnSuccess) {
            __atomic_store_n(&fGfxOffAllowed, true, __ATOMIC_RELEASE);
            fGfxLastAllowAbs = nowAbs;
            fGfxoffRetries = 0;
            fTel.gfxAllows++;
            fTel.gfxoffFastAllows++;
            fTel.gfxoffState = 1;
            fTel.gfxoffEffMs = static_cast<int>(fGfxoffEffDelayMs);
        }
    } else if (dec.action == kGfxoffRearm) {
        fGfxoffRetries++;
        rearmMs = dec.rearmMs;
    }
    IOLockUnlock(fGfxLock);
    if (fKmd->rings()) fKmd->rings()->unlockGcQueues();
    if (rearmMs > 0 && !fStop && !isPmPaused() && !fKmd->isSleeping() &&
        !__atomic_exchange_n(&fGfxoffArmed, 1u, __ATOMIC_ACQ_REL)) {
        uint64_t d = 0;
        clock_interval_to_deadline(rearmMs, kMillisecondScale, &d);
        thread_call_enter_delayed(fGfxoffCall, d);
    }
    __atomic_fetch_sub(&fGfxoffActive, 1, __ATOMIC_ACQ_REL);
}

void SmuPmEngine::stepTick() {
    if (fResync) {
        fResync = false;
        fReady = false;
        fModeApplied = 0;
        fCapMhz = 0;
        fDpmRetries = 0;
        fDpmLastTryTick = 0;
        fTel.hardMin = fTel.softMax = 0;
    }
    if (fDead || (!fReady && !setupDriverTable()))
        return;
    NinpiaSmu1304Metrics m{};
    if (transferTable(ninpia::regs::kSmuTableMetrics, &m, sizeof(m)) != kIOReturnSuccess) {
        if (++fFails >= 10u) {
            fReady = false;
            if (++fResets >= 5u) { fTel.state = -4; fDead = true; }
        }
        return;
    }
    fFails = 0;
    fTicks++;
    fTel.updates++;
    fTel.gfxclk      = m.GfxclkFrequency;
    fTel.gfxclkAvg   = m.AverageGfxclkFrequency;
    fTel.busy        = m.GfxActivity / 100;
    fTel.busyAvg     = m.AverageGfxActivity / 100;
    fTel.vclk        = m.VclkFrequency;
    fTel.dclk        = m.DclkFrequency;
    fTel.vcnBusy     = m.UvdActivity / 100;
    fTel.fclkAvg     = m.AverageFclkFrequency;
    fTel.socclk      = m.SocclkFrequency;
    fTel.memclk      = m.MemclkFrequency;
    fTel.socketMw    = m.CurrentSocketPower;
    fTel.socketMwAvg = m.AverageSocketPower;
    fTel.coreMwAvg   = m.AverageCorePower;
    fTel.apuMw       = static_cast<int>(m.ApuPower);
    fTel.vddMw       = m.Power[0];
    fTel.socMw       = m.Power[1];
    fTel.gfxTemp     = m.GfxTemperature;
    fTel.socTemp     = m.SocTemperature;
    fTel.curTemp     = m.CurTemp;
    fTel.throttler   = m.ThrottlerStatus;
    uint32_t c0sum = 0;
    for (uint16_t r : m.AverageCoreC0Residency) c0sum += r;
    fTel.c0 = static_cast<int>(c0sum / 8u);

    /* Arm GC 11.0.1 CG + GUI-idle BEFORE PG + AllowGfxOff (matching MIT gfx_v11_0 order) */
    runClockGating();
    if (pmGfxoff == 1 && !fGfxPgOn && fKmd->rings() && fKmd->rings()->gcReady())
        enableGfxPg();

    /* Periodic GFXOFF fallback: enforce pmGfxoffDelayMs & canonical lock order (fQueueLock -> fGfxLock -> fSmuLock)
     * so stepTick() never prematurely thrashes GFXOFF while frames are arriving within the idle window. */
    if (pmGfxoff == 1 && fGfxPgOn && !isGfxOffAllowed() && !fKmd->isSleeping() &&
        fGfxLock && !(fKmd->rings() && fKmd->rings()->anyQueueBusy())) {
        uint64_t nowNs = 0, lastNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        absolutetime_to_nanoseconds(__atomic_load_n(&fGfxLastUseAbs, __ATOMIC_ACQUIRE), &lastNs);
        const auto preDec = evalGfxoffTimer(true, true, fGfxPgOn, false, true, 0, false,
                                            nowNs, lastNs, pmGfxoffDelayMs, 0u, 4u);
        if (preDec.action == kGfxoffAllowNow) {
            if (fKmd->rings()) fKmd->rings()->lockGcQueues();
            const bool qBusy = fKmd->rings() ? fKmd->rings()->anyQueueBusyLocked() : false;
            IOLockLock(fGfxLock);
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
            absolutetime_to_nanoseconds(__atomic_load_n(&fGfxLastUseAbs, __ATOMIC_ACQUIRE), &lastNs);
            const auto dec = evalGfxoffTimer(pmGfxoff == 1, true, fGfxPgOn, fGfxOffAllowed,
                                             !fStop && !isPmPaused() && !fKmd->isSleeping(),
                                             fGfxRef, qBusy, nowNs, lastNs, pmGfxoffDelayMs, 0u, 4u);
            if (dec.action == kGfxoffAllowNow) {
                if (sendSmuMsg(ninpia::regs::kSmuMsgAllowGfxOff, 0u, nullptr, nullptr) == kIOReturnSuccess) {
                    __atomic_store_n(&fGfxOffAllowed, true, __ATOMIC_RELEASE);
                    fGfxLastAllowAbs = mach_absolute_time();
                    fGfxoffRetries = 0;
                    fTel.gfxAllows++;
                    fTel.gfxoffState = 1;
                }
            }
            IOLockUnlock(fGfxLock);
            if (fKmd->rings()) fKmd->rings()->unlockGcQueues();
        }
    }

    /* Opt-in VCN 4.0.2 active VCLK/DCLK floor boost with retry & idle VCLK > 1000 MHz watchdog */
    const uint64_t vcnSubNow = (fKmd->rings()) ? fKmd->rings()->vcnSubmits() : 0ull;
    const bool vcnActive = (vcnSubNow != fLastVcnSubmits) || (fTel.vcnBusy > 5);
    fLastVcnSubmits = vcnSubNow;
    if (fVcnWdCooldown > 0u) fVcnWdCooldown--;
    const VcnBoostDecision vbd = evalVcnBoostStep(
        pmVcnBoost, vcnActive, fVcnBoosted, fVcnAppliedArg,
        static_cast<uint32_t>(fTel.vclk > 0 ? fTel.vclk : 0),
        fVcnIdleHighTicks, fVcnReleaseRetries, fVcnWdCooldown);
    fVcnIdleHighTicks = vbd.nextIdleHighTicks;
    if (vbd.action == kVcnBoostApply) {
        if (sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMinVcn, vbd.arg, nullptr, nullptr) == kIOReturnSuccess) {
            fVcnBoosted = true;
            fVcnAppliedArg = vbd.arg;
            fVcnReleaseRetries = 0u;
        }
    } else if (vbd.action == kVcnBoostRelease) {
        if (sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMinVcn, 0u, nullptr, nullptr) == kIOReturnSuccess) {
            fVcnBoosted = false;
            fVcnAppliedArg = 0u;
            fVcnReleaseRetries = 0u;
            fVcnIdleHighTicks = 0u;
        } else if (!vbd.isWatchdog) {
            fVcnReleaseRetries++;
        }
        if (vbd.isWatchdog) {
            fVcnWdCooldown = kVcnWatchdogCooldownTks;
        }
    }

    runPolicy(m);
}

namespace {

/* GFXHUB 3.0.3 (0x2800..0x29FF) & GC 11.0.1 CP state registers wiped across VDD=0 True S0i3
 * (MIT gfxhub_v3_0_3.c / gfx_v11_0.c). Saved before S0i3 and restored cleanly on wake. */
static constexpr uint32_t kGcHubSnapRegs[26] = {
    0x2973u, 0x2974u, /* 0..1: GCVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32/HI32 */
    0x2993u, 0x2994u, /* 2..3: GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32/HI32 */
    0x2953u, 0x2954u, /* 4..5: GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32/HI32 */
    0x28DCu, 0x28DBu, 0x28DAu, /* 6..8: GCMC_VM_AGP_BASE/BOT/TOP */
    0x28DDu, 0x28DEu, /* 9..10: GCMC_VM_SYSTEM_APERTURE_LOW/HIGH_ADDR */
    0x2808u, 0x2809u, /* 11..12: GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB/MSB */
    0x282Bu, 0x282Cu, /* 13..14: GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32/HI32 */
    0x2825u,          /* 15: GCVM_L2_PROTECTION_FAULT_CNTL2 */
    0x2824u,          /* 16: GCVM_L2_PROTECTION_FAULT_CNTL */
    0x282Eu, 0x282Fu, 0x2830u, /* 17..19: GCVM_L2_IDENTITY_APERTURE */
    0x28DFu,          /* 20: GCMC_VM_MX_L1_TLB_CNTL */
    0x281Cu, 0x281Eu, 0x2834u, 0x283Au, /* 21..24: GCVM_L2_CNTL, CNTL3, CNTL4, CNTL5 */
    0x28E8u,          /* 25: GCVM_CONTEXT0_CNTL */
};

static constexpr uint32_t kGcCpSnapRegs[7] = {
    ninpia::regs::kGcCpMecDbRangeUpper,
    ninpia::regs::kGcCpMecDbRangeLower,
    ninpia::regs::kGcCpMaxContext,
    ninpia::regs::kGcCpDeviceId,
    ninpia::regs::kGcCpDebug,
    ninpia::regs::kGcCpRbDbRangeUpper,
    ninpia::regs::kGcCpRbDbRangeLower,
};

} /* namespace */

void SmuPmEngine::pauseForSleep() {
    __atomic_store_n(&fPmPaused, true, __ATOMIC_RELEASE);
    if (fGfxoffCall)
        thread_call_cancel(fGfxoffCall);
    __atomic_store_n(&fGfxoffArmed, 0u, __ATOMIC_RELEASE);
    /* Wait up to 500 ms for any in-flight pmTimerThunk / onGfxoffTimer SMU/RLC access to exit */
    for (int i = 0; i < 500; i++) {
        if (__atomic_load_n(&fPmActive, __ATOMIC_ACQUIRE) == 0 &&
            __atomic_load_n(&fGfxoffActive, __ATOMIC_ACQUIRE) == 0) {
            break;
        }
        IOSleep(1);
    }
}

void SmuPmEngine::unpauseAfterWake() {
    __atomic_store_n(&fPmPaused, false, __ATOMIC_RELEASE);
}

void SmuPmEngine::gcS0i3Save() {
    fGcSnapValid = false;
    if (!fKmd || !fKmd->hasMmio() || !fKmd->rings() || !fKmd->rings()->gcReady())
        return;
    ScopedGfxAwake awake(this);
    const uint32_t l2 = fKmd->rreg(ninpia::regs::kGcVmL2Cntl);
    if (l2 == 0xFFFFFFFFu || (l2 & 1u) == 0u)
        return;
    for (uint32_t i = 0; i < 26u; i++)
        fGcSavedHub[i] = fKmd->rreg(kGcHubSnapRegs[i]);
    for (uint32_t i = 0; i < 7u; i++)
        fGcSavedCp[i] = fKmd->rreg(kGcCpSnapRegs[i]);
    fGcSnapValid = true;
}

bool SmuPmEngine::gcS0i3RestoreIfReset() {
    if (!fKmd || !fKmd->hasMmio() || !fGcSnapValid)
        return false;
    ScopedGfxAwake awake(this);
    const uint32_t l2Now = fKmd->rreg(ninpia::regs::kGcVmL2Cntl);
    const uint32_t ctx0Now = fKmd->rreg(ninpia::regs::kGcVmCtx0Cntl);
    if (l2Now == 0xFFFFFFFFu)
        return false;
    const bool l2Lost = ((l2Now & 1u) == 0u) || ((ctx0Now & 1u) == 0u);
    const bool l2CfgLost =
        (fGcSavedHub[22] != 0u && fKmd->rreg(ninpia::regs::kGcVmL2Cntl3) != fGcSavedHub[22]) ||
        (fGcSavedHub[23] != 0u && fKmd->rreg(ninpia::regs::kGcVmL2Cntl4) != fGcSavedHub[23]) ||
        (fGcSavedHub[24] != 0u && fKmd->rreg(ninpia::regs::kGcVmL2Cntl5) != fGcSavedHub[24]);
    const bool l1Lost = (fGcSavedHub[20] != 0u) && (fKmd->rreg(0x28DFu) != fGcSavedHub[20]);
    const bool faultLost =
        ((fKmd->rreg(ninpia::regs::kGcVmL2ProtFaultCntl) & ninpia::regs::kGcVmFaultEnableDefault) !=
         ninpia::regs::kGcVmFaultEnableDefault) ||
        (fGcSavedHub[13] != 0u && fKmd->rreg(ninpia::regs::kGcVmL2ProtFaultDefLo) != fGcSavedHub[13]);
    const bool invLost = (fKmd->rreg(ninpia::regs::kGcVmInvEng0StartLo) != 0xFFFFFFFFu) ||
                         (fKmd->rreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * 1u) != 0xFFFFFFFFu) ||
                         (fKmd->rreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * 17u) != 0xFFFFFFFFu);
    const bool cpLost = ((fGcSavedCp[0] != 0u) && (fKmd->rreg(ninpia::regs::kGcCpMecDbRangeUpper) == 0u)) ||
                        ((fGcSavedCp[5] != 0u) && (fKmd->rreg(ninpia::regs::kGcCpRbDbRangeUpper) == 0u));
    /* Unconditional CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE check: never gate on pre-sleep snapshot! */
    const bool cpDebugLost = needsCpDebugHaltDisable(fKmd->rreg(ninpia::regs::kGcCpDebug));
    /* Probe VMID 8 SH_MEM_CONFIG to detect deep S0i3 GFX11 shader flat/scratch aperture reset */
    fKmd->wreg(ninpia::regs::kGcGrbmGfxCntl, 8u << 4);
    const uint32_t shMem8 = fKmd->rreg(ninpia::regs::kGcShMemConfig);
    fKmd->wreg(ninpia::regs::kGcGrbmGfxCntl, 0u);
    const bool shMemLost = (shMem8 != 0x0000C00Cu);

    if (!l2Lost && !l2CfgLost && !l1Lost && !faultLost && !invLost && !cpLost && !cpDebugLost && !shMemLost)
        return false;

    if (l2Lost) {
        for (uint32_t i = 0; i <= 20u; i++)
            fKmd->wreg(kGcHubSnapRegs[i], fGcSavedHub[i]);
        fKmd->wreg(ninpia::regs::kGcVmL2Cntl, fGcSavedHub[21]);
        fKmd->wreg(ninpia::regs::kGcVmL2Cntl2, 0x00000003u);
        fKmd->wreg(ninpia::regs::kGcVmL2Cntl3, fGcSavedHub[22]);
        fKmd->wreg(ninpia::regs::kGcVmL2Cntl4, fGcSavedHub[23]);
        fKmd->wreg(ninpia::regs::kGcVmL2Cntl5, fGcSavedHub[24]);
        fKmd->wreg(ninpia::regs::kGcVmCtx0Cntl, fGcSavedHub[25]);
    } else {
        if (l1Lost)
            fKmd->wreg(0x28DFu, fGcSavedHub[20]);
        if (l2CfgLost) {
            fKmd->wreg(ninpia::regs::kGcVmL2Cntl3, fGcSavedHub[22]);
            fKmd->wreg(ninpia::regs::kGcVmL2Cntl4, fGcSavedHub[23]);
            fKmd->wreg(ninpia::regs::kGcVmL2Cntl5, fGcSavedHub[24]);
            fKmd->wreg(ninpia::regs::kGcVmL2Cntl2, 0x00000003u);
        }
    }
    for (uint32_t e = 0; e < 18u; e++) {
        fKmd->wreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * e, 0xFFFFFFFFu);
        fKmd->wreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * e + 1u, 0x0000001Fu);
    }
    for (uint32_t c = 1u; c < 16u; c++) {
        fKmd->wreg(ninpia::regs::kGcVmCtx0Cntl + c, 0x01FFFE07u);
        fKmd->wreg(ninpia::regs::kGcVmCtx0StartLo + 2u * c, 0u);
        fKmd->wreg(ninpia::regs::kGcVmCtx0StartLo + 2u * c + 1u, 0u);
        fKmd->wreg(ninpia::regs::kGcVmCtx0EndLo + 2u * c, 0xFFFFFFFFu);
        fKmd->wreg(ninpia::regs::kGcVmCtx0EndLo + 2u * c + 1u, 0x0000000Fu);
    }
    if (l2Lost || shMemLost) {
        for (uint32_t vmid = 0u; vmid < 16u; vmid++) {
            fKmd->wreg(ninpia::regs::kGcGrbmGfxCntl, vmid << 4);
            fKmd->wreg(ninpia::regs::kGcShMemConfig, 0x0000C00Cu);
            if (vmid != 0u)
                fKmd->wreg(ninpia::regs::kGcShMemBases, (0x2000u << 16) | 0x1000u);
        }
        fKmd->wreg(ninpia::regs::kGcGrbmGfxCntl, 0u);
    }
    if (cpLost) {
        for (uint32_t i = 0; i < 7u; i++)
            fKmd->wreg(kGcCpSnapRegs[i], fGcSavedCp[i]);
    }
    if (cpLost || cpDebugLost) {
        fKmd->wreg(ninpia::regs::kGcCpDebug,
                   fKmd->rreg(ninpia::regs::kGcCpDebug) | ninpia::regs::kGcCpDebugUtcl1HaltDis);
    }
    if (fKmd->vm())
        fKmd->vm()->enableFaultDefaultPage(/*allowDuringWake=*/true);
    fGfxPgOn = false;
    fTel.cgState = 0;
    fTel.gcS0i3Restores++;
    IOLog("NinpiaKMD: S0i3 GFXHUB restore #%d (l2=%d l2cfg=%d l1=%d fault=%d inv=%d cp=%d cpdbg=%d shmem=%d -> L2=0x%x CPDBG=0x%x)\n",
          fTel.gcS0i3Restores, l2Lost ? 1 : 0, l2CfgLost ? 1 : 0, l1Lost ? 1 : 0,
          faultLost ? 1 : 0, invLost ? 1 : 0, cpLost ? 1 : 0, cpDebugLost ? 1 : 0,
          shMemLost ? 1 : 0, fKmd->rreg(ninpia::regs::kGcVmL2Cntl),
          fKmd->rreg(ninpia::regs::kGcCpDebug));
    return true;
}

void SmuPmEngine::dcnS0i3Sleep() {
    if (!fKmd || !fKmd->hasMmio()) return;
    /* Graduated MIT dcn314_clk_mgr.c / dcn31_hwseq.c S0i3 bitmask (127 = 0x7F required for DISPLAY idle bit 5):
     *   0x01: HUBP0 blank; 0x20: DP0_VID_STREAM + OTG0 + ext pipes off; 0x80: DOMAIN0/1 PG;
     *   0x40: DMCUB GPINT 8 (STREAM_MASK=0); 0x08: AllowZstatesEntry(0x700);
     *   0x10: DTB/DCF/DS_DCF/DISP=0, DPP=100 MHz; 0x02/+0x04: SetDisplayIdleOptimizations(0x5/0x7). */
    const uint32_t mask = static_cast<uint32_t>(pmDcnS0i3);
    fDcnS0i3Applied = 0u;
    fSavedDispClkZeroed = false;
    if (mask == 0u) return;

    /* Defensively mask & W1C-clear all 4 OTG VUPDATE_NO_LOCK IRQs before shutting down DCN
     * so no pending OTG interrupt can block SMU DISPLAY idlemask bit 5 during S0i3. */
    for (uint32_t h = 0u; h < 4u; h++) {
        const uint32_t reg = ninpia::regs::kDcnOtg0GlobalSyncStatus + h * ninpia::regs::kDcnOtgStride;
        const uint32_t cur = fKmd->rreg(reg);
        if (cur != 0xFFFFFFFFu &&
            (cur & (ninpia::regs::kDcnOtgVupdateNoLockIntEn |
                    ninpia::regs::kDcnOtgVupdateNoLockOccurred |
                    ninpia::regs::kDcnOtgVupdateNoLockIntSts)) != 0u) {
            fKmd->wreg(reg, encodeOtgVblIrqDisable(cur));
        }
    }

    uint32_t rcPacked = 0u, resp = 0u, out = 0u;
    if (mask & 0x01u) {
        fSavedHubp0Cntl = fKmd->rreg(ninpia::regs::kDcnHubp0Cntl);
        fKmd->wreg(ninpia::regs::kDcnHubp0Cntl, fSavedHubp0Cntl | 1u);
        IOSleep(20);
        fDcnS0i3Applied |= 0x01u;
    }
    if (mask & 0x20u) {
        fSavedDp0VidCntl = fKmd->rreg(ninpia::regs::kDcnDp0VidStreamCntl);
        fKmd->wreg(ninpia::regs::kDcnDp0VidStreamCntl, fSavedDp0VidCntl & ~1u);
        IOSleep(16);
        fSavedOtg0Cntl = fKmd->rreg(ninpia::regs::kDcnOtg0Control);
        fKmd->wreg(ninpia::regs::kDcnOtg0Control, fSavedOtg0Cntl & ~1u);
        IOSleep(16);
        /* Defensively blank and disable active external pipes 1..3 */
        static constexpr uint32_t kExtHubp[3] = { 0x3B8Fu, 0x3C6Bu, 0x3D47u };
        static constexpr uint32_t kExtOtg[3]  = { 0x5081u, 0x5101u, 0x5181u };
        for (uint32_t p = 0; p < 3u; p++) {
            const uint32_t otg = fKmd->rreg(kExtOtg[p]);
            if (otg != 0xFFFFFFFFu && (otg & 1u) != 0u) {
                const uint32_t hubp = fKmd->rreg(kExtHubp[p]);
                if (hubp != 0xFFFFFFFFu) fKmd->wreg(kExtHubp[p], hubp | 1u);
                IOSleep(16);
                fKmd->wreg(kExtOtg[p], otg & ~1u);
                IOSleep(16);
            }
        }
        fDcnS0i3Applied |= 0x20u;
    }
    if ((mask & 0x80u) && (fDcnS0i3Applied & 0x21u) == 0x21u) {
        const uint32_t orgIpReq = fKmd->rreg(ninpia::regs::kDcnDcIpReqCntl);
        if ((orgIpReq & 1u) == 0u)
            fKmd->wreg(ninpia::regs::kDcnDcIpReqCntl, orgIpReq | 1u);
        fSavedDom0Pg = fKmd->rreg(ninpia::regs::kDcnDom0PgCfg);
        fSavedDom1Pg = fKmd->rreg(ninpia::regs::kDcnDom1PgCfg);
        fKmd->wreg(ninpia::regs::kDcnDom0PgCfg, (fSavedDom0Pg & ~1u) | 0x100u);
        fKmd->wreg(ninpia::regs::kDcnDom1PgCfg, (fSavedDom1Pg & ~1u) | 0x100u);
        for (int i = 0; i < 1000; i++) {
            if (((fKmd->rreg(ninpia::regs::kDcnDom0PgSts) >> 30) & 3u) == 2u &&
                ((fKmd->rreg(ninpia::regs::kDcnDom1PgSts) >> 30) & 3u) == 2u)
                break;
            IODelay(10);
        }
        if ((orgIpReq & 1u) == 0u)
            fKmd->wreg(ninpia::regs::kDcnDcIpReqCntl, orgIpReq);
        fDcnS0i3Applied |= 0x80u;
    }
    if ((mask & 0x40u) && (fKmd->rreg(ninpia::regs::kDcnDmcubScratch0) & 1u)) {
        fKmd->wreg(ninpia::regs::kDcnDmcubGpint1, 0x10080000u);
        IOSleep(2);
        fDcnS0i3Applied |= 0x40u;
    }
    if (mask & 0x08u) {
        (void)sendVbiosSmuMsg(0x15u, 0x700u, &resp, &out);
        rcPacked |= (resp & 0xFFu) << 8;
        fDcnS0i3Applied |= 0x08u;
    }
    if (mask & 0x10u) {
        (void)sendVbiosSmuMsg(0x17u, 0u, &resp, &out);
    }
    if (mask & 0x02u) {
        const uint32_t param = (mask & 0x04u) ? 0x7u : 0x5u;
        (void)sendVbiosSmuMsg(0x12u, param, &resp, &out);
        rcPacked |= (resp & 0xFFu);
        fDcnS0i3Applied |= 0x02u;
    }
    if (mask & 0x10u) {
        (void)sendVbiosSmuMsg(0x07u, 0u, &resp, &out);
        rcPacked |= (resp & 0xFFu) << 24;
        (void)sendVbiosSmuMsg(0x08u, 0u, &resp, &out);
        if (fDcnS0i3Applied & 0x20u) {
            (void)sendVbiosSmuMsg(0x04u, 0u, &resp, &out);
            fSavedDispClkZeroed = true;
        }
        (void)sendVbiosSmuMsg(0x06u, 100u, &resp, &out);
        rcPacked |= (resp & 0xFFu) << 16;
        fDcnS0i3Applied |= 0x10u;
    }
    fTel.dcnS0i3Rc = static_cast<int>(rcPacked);
    IOLog("NinpiaKMD: dcnS0i3Sleep(mask=0x%x) applied=0x%x rc=0x%08x\n", mask, fDcnS0i3Applied, rcPacked);
}

void SmuPmEngine::dcnS0i3Wake() {
    const uint32_t app = fDcnS0i3Applied;
    fDcnS0i3Applied = 0u;
    const bool dispWasZero = fSavedDispClkZeroed;
    fSavedDispClkZeroed = false;
    if (!app || !fKmd || !fKmd->hasMmio()) return;

    uint32_t resp = 0u, out = 0u;
    if (app & 0x08u)
        (void)sendVbiosSmuMsg(0x15u, 0u, &resp, &out);
    if (app & 0x10u)
        (void)sendVbiosSmuMsg(0x17u, 1u, &resp, &out);
    if (app & 0x02u)
        (void)sendVbiosSmuMsg(0x12u, 0u, &resp, &out);
    if (app & 0x10u) {
        (void)sendVbiosSmuMsg(0x07u, 400u, &resp, &out);
        (void)sendVbiosSmuMsg(0x08u, 100u, &resp, &out);
        if (dispWasZero)
            (void)sendVbiosSmuMsg(0x04u, 600u, &resp, &out);
        (void)sendVbiosSmuMsg(0x06u, 600u, &resp, &out);
    }
    if (app & 0x80u) {
        const uint32_t orgIpReq = fKmd->rreg(ninpia::regs::kDcnDcIpReqCntl);
        if ((orgIpReq & 1u) == 0u)
            fKmd->wreg(ninpia::regs::kDcnDcIpReqCntl, orgIpReq | 1u);
        fKmd->wreg(ninpia::regs::kDcnDom0PgCfg, (fSavedDom0Pg & ~0x100u) | 1u);
        fKmd->wreg(ninpia::regs::kDcnDom1PgCfg, (fSavedDom1Pg & ~0x100u) | 1u);
        for (int i = 0; i < 1000; i++) {
            if (((fKmd->rreg(ninpia::regs::kDcnDom0PgSts) >> 30) & 3u) == 0u &&
                ((fKmd->rreg(ninpia::regs::kDcnDom1PgSts) >> 30) & 3u) == 0u)
                break;
            IODelay(10);
        }
        if ((orgIpReq & 1u) == 0u)
            fKmd->wreg(ninpia::regs::kDcnDcIpReqCntl, orgIpReq);
    }
    const bool dcnCold = (fKmd->rreg(ninpia::regs::kDcnDchubbubSdpifFbBase) == 0u);
    if (!dcnCold) {
        if (app & 0x20u) {
            fKmd->wreg(ninpia::regs::kDcnOtg0Control, fSavedOtg0Cntl);
            IOSleep(16);
            fKmd->wreg(ninpia::regs::kDcnDp0VidStreamCntl, fSavedDp0VidCntl);
            IOSleep(16);
        }
        if (app & 0x01u)
            fKmd->wreg(ninpia::regs::kDcnHubp0Cntl, fSavedHubp0Cntl);
        if (app & 0x40u)
            fKmd->wreg(ninpia::regs::kDcnDmcubGpint1, 0x10080001u);
    }
    IOLog("NinpiaKMD: dcnS0i3Wake(applied=0x%x cold=%d) done\n", app, dcnCold ? 1 : 0);
}

void SmuPmEngine::allowGfxOffForSleep() {
    if (!fGfxLock || pmGfxoff != 1 || !fGfxPgOn) return;
    IOLockLock(fGfxLock);
    if (!fGfxOffAllowed && fGfxRef == 0) {
        uint32_t resp = 0u, after = 0u;
        if (sendSmuMsg(ninpia::regs::kSmuMsgAllowGfxOff, 0u, &resp, &after) == kIOReturnSuccess) {
            __atomic_store_n(&fGfxOffAllowed, true, __ATOMIC_RELEASE);
            fTel.gfxAllows++;
            fTel.gfxoffState = 1;
            IODelay(2000);
        }
    }
    IOLockUnlock(fGfxLock);
}

bool SmuPmEngine::disallowGfxOffForWake() {
    if (!fGfxLock) return false;
    bool ok = false;
    IOLockLock(fGfxLock);
    for (int r = 0; r < 5; r++) {
        uint32_t resp = 0u, after = 0u;
        if (sendSmuMsg(ninpia::regs::kSmuMsgDisallowGfxOff, 0u, &resp, &after) == kIOReturnSuccess) {
            ok = true;
            break;
        }
        IOSleep(1);
    }
    if (ok) {
        __atomic_store_n(&fGfxOffAllowed, false, __ATOMIC_RELEASE);
        fGfxLastUseAbs = mach_absolute_time();
        fTel.gfxWakes++;
        fTel.gfxoffState = 2;
    }
    IOLockUnlock(fGfxLock);
    return ok;
}

void SmuPmEngine::resumeAfterWake() {
    __atomic_store_n(&fSmuUsed, false, __ATOMIC_RELEASE);
    fDead = false;
    fResets = 0;
    fFails = 0;
    fResync = true;
    fGfxPgOn = false;
    fVcnBoosted = false;
    fVcnAppliedArg = 0u;
    fVcnReleaseRetries = 0u;
    fVcnIdleHighTicks = 0u;
    fVcnWdCooldown = 0u;
    fLastPollIntervalMs = 250u;
    fTel.cgState = 0;
}

void SmuPmEngine::onSystemSleep() {
    pauseForSleep();
    gcS0i3Save();
    if (pmVcnS0i3)
        (void)sendSmuMsg(ninpia::regs::kSmuMsgPowerDownVcn, 0u, nullptr, nullptr);
    dcnS0i3Sleep();
    allowGfxOffForSleep();
}

void SmuPmEngine::onSystemWake() {
    resumeAfterWake();
    dcnS0i3Wake();
    if (pmVcnS0i3)
        (void)sendSmuMsg(ninpia::regs::kSmuMsgPowerUpVcn, 0u, nullptr, nullptr);
    (void)disallowGfxOffForWake();
}

void SmuPmEngine::pmTimerThunk(thread_call_param_t p0, thread_call_param_t) {
    SmuPmEngine *me = static_cast<SmuPmEngine *>(p0);
    if (!me || me->fStop) return;
    if (me->pmPeriodMs > 0 && !me->isPmPaused() && !me->fKmd->isSleeping()) {
        __atomic_fetch_add(&me->fPmActive, 1, __ATOMIC_ACQ_REL);
        if (!me->fStop && !me->isPmPaused() && !me->fKmd->isSleeping())
            me->stepTick();
        __atomic_fetch_sub(&me->fPmActive, 1, __ATOMIC_ACQ_REL);
    }
    if (!me->fStop) {
        const uint32_t baseMs = (me->pmPeriodMs >= 50) ? static_cast<uint32_t>(me->pmPeriodMs) : 250u;
        const bool pausedOrSlp = me->isPmPaused() || me->fKmd->isSleeping();
        const bool raceBurst = (!pausedOrSlp && me->pmMode == 3 && me->fModeApplied == 3 &&
                                me->fCapMhz > me->pmRaceIdleCap);
        const bool gfxIdleOk = (me->pmGfxoff == 1 && me->fGfxPgOn && me->isGfxOffAllowed());
        const uint32_t curStreak = __atomic_load_n(&me->fIdlePollStreak, __ATOMIC_ACQUIRE);
        const SmuPollDecision pd = evalSmuPollPeriodMs(
            baseMs, pausedOrSlp, raceBurst,
            (me->pmRaceFastMs >= 50) ? static_cast<uint32_t>(me->pmRaceFastMs) : 50u,
            me->pmIdleBackoff != 0, gfxIdleOk, me->fVcnBoosted,
            me->fTel.busy, me->fTel.gfxclk, me->fTel.dpmMin, curStreak);
        __atomic_store_n(&me->fIdlePollStreak, pd.nextIdleStreak, __ATOMIC_RELEASE);
        me->fLastPollIntervalMs = pd.nextMs;
        me->fTel.pollCurMs = static_cast<int>(pd.nextMs);
        uint64_t d = 0;
        clock_interval_to_deadline(pd.nextMs, kMillisecondScale, &d);
        thread_call_enter_delayed(me->fPmCall, d);
    }
}

void SmuPmEngine::gfxoffTimerThunk(thread_call_param_t p0, thread_call_param_t) {
    SmuPmEngine *me = static_cast<SmuPmEngine *>(p0);
    if (me) me->onGfxoffTimer();
}

} /* namespace ninpia::kmd */
