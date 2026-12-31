/*
 * NinpiaSmuPm.hpp — Clean-room AMD SMU 13.0.4 Power Management, DPM, Fast GFXOFF & S0i3 engine.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_SMU_PM_HPP
#define NINPIA_SMU_PM_HPP

#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include <stdint.h>
#include "ninpia/NinpiaKmdAbi.h"
#include "NinpiaKmdPolicies.hpp"

class NinpiaKMD;

namespace ninpia::kmd {

struct PmTelemetry {
    int state{0};
    int dpmMin{0}, dpmMax{0}, dpmRetries{0};
    int gfxclk{0}, gfxclkAvg{0}, busy{0}, busyAvg{0};
    int vclk{0}, dclk{0}, vcnBusy{0};
    int fclkAvg{0}, socclk{0}, memclk{0};
    int socketMw{0}, socketMwAvg{0}, coreMwAvg{0}, apuMw{0}, vddMw{0}, socMw{0};
    int gfxTemp{0}, socTemp{0}, curTemp{0}, throttler{0}, c0{0};
    int hardMin{0}, softMax{0};
    int updates{0}, errors{0};
    int gfxoffState{0}, gfxWakes{0}, gfxAllows{0}, gfxoffFastAllows{0};
    int raceBoosts{0}, raceDrops{0};
    int cgState{0}, cgApplies{0};
    int deepIdleWakes{0}, gcS0i3Restores{0};
    int lastSleepType{0}, dcnS0i3Rc{0};
    int wakeFlags{0}, wakeStage{-1}, wakeFenceOk{0};
    int wakeGrbm{0}, wakeL2{0}, wakeGbAddr{0}, wakeDb{0}, vmidDrops{0};
    int pollCurMs{250};
    int gfxoffEffMs{10};
};

class SmuPmEngine {
public:
    explicit SmuPmEngine(NinpiaKMD *kmd);
    ~SmuPmEngine();

    bool init();
    void stop();

    IOReturn sendSmuMsg(uint32_t msg, uint32_t arg, uint32_t *respOut, uint32_t *argOut);
    IOReturn sendVbiosSmuMsg(uint32_t msg, uint32_t arg, uint32_t *respOut, uint32_t *argOut);
    IOReturn transferTable(uint32_t tableId, void *outBuf, uint32_t lenBytes);

    /* Ref-counted GFXOFF guard & RLC safe mode for every GC register access */
    void gfxAcquire();
    void gfxRelease();
    void rlcEnterSafeMode();
    void rlcExitSafeMode();
    bool isGfxOffAllowed() const { return __atomic_load_n(&fGfxOffAllowed, __ATOMIC_ACQUIRE); }
    void onGfxoffSysctlChanged(int newVal);
    void onCgSysctlChanged(int newVal);
    void recordSubmit();

    /* System sleep / resume hooks (graduated DCN 3.1.4 S0i3 + GFXHUB 3.0.3 save/restore) */
    void pauseForSleep();
    void unpauseAfterWake();
    bool isPmPaused() const { return __atomic_load_n(&fPmPaused, __ATOMIC_ACQUIRE); }
    void gcS0i3Save();
    bool gcS0i3RestoreIfReset();
    void dcnS0i3Sleep();
    void dcnS0i3Wake();
    void allowGfxOffForSleep();
    bool disallowGfxOffForWake();
    void resumeAfterWake();
    void onSystemSleep();
    void onSystemWake();

    PmTelemetry &telemetry() { return fTel; }
    const PmTelemetry &telemetry() const { return fTel; }

    /* Tunables (bound to debug.ninpia_pm_*) */
    int pmPeriodMs{250};
    int pmMode{3};
    int pmGfxMax{0};
    int pmUpBusy{55};
    int pmStepDown{300};
    int pmRaceIdleCap{1200};
    int pmRaceBurstSubs{40};
    int pmRaceBurstBusy{40};
    int pmRaceFastMs{50};
    int pmGfxoff{0};
    int pmGfxoffDelayMs{10};
    int pmGfxoffFast{1};
    int pmCg{0};
    int pmDcnS0i3{0};
    int pmVcnS0i3{0};
    int pmVcnBoost{0}; /* Opt-in VCN active VCLK/DCLK floor boost (0 = SMU auto DPM) */
    int deepIdleResume{1};
    int pmIdleBackoff{1};

private:
    bool setupDriverTable();
    bool loadDpmRange(const NinpiaSmu1304Metrics *fallbackMetrics, bool allowInfraFallback);
    bool setGfxClkRange(int lo, int hi);
    void enableGfxPg();
    void runPolicy(const NinpiaSmu1304Metrics &m);
    void runClockGating();
    void stepTick();
    void onGfxoffTimer();

    static void pmTimerThunk(thread_call_param_t p0, thread_call_param_t p1);
    static void gfxoffTimerThunk(thread_call_param_t p0, thread_call_param_t p1);

    NinpiaKMD    *fKmd{nullptr};
    IOLock       *fSmuLock{nullptr};
    IOLock       *fTblLock{nullptr};
    IOLock       *fGfxLock{nullptr};
    IOLock       *fRlcLock{nullptr};
    thread_call_t fPmCall{nullptr};
    thread_call_t fGfxoffCall{nullptr};

    volatile bool fStop{false};
    volatile bool fResync{false};
    volatile bool fPmPaused{false};
    volatile int32_t fPmActive{0};
    volatile int32_t fGfxoffActive{0};
    volatile bool fSmuUsed{false};
    volatile uint32_t fGfxoffArmed{0};
    volatile uint32_t fSubmitCounter{0};
    volatile uint32_t fIdlePollStreak{0};

    bool     fReady{false};
    bool     fDead{false};
    bool     fGfxPgOn{false};
    bool     fGfxOffAllowed{false};
    int      fGfxRef{0};
    uint64_t fGfxLastUseAbs{0};
    uint64_t fGfxLastAllowAbs{0};
    uint32_t fGfxoffEffDelayMs{10};
    uint32_t fGfxoffRetries{0};

    uint32_t fFails{0}, fResets{0}, fTicks{0}, fLastSubmits{0};
    uint32_t fDpmRetries{0}, fDpmLastTryTick{0};
    int      fModeApplied{0}, fCapMhz{0};
    uint32_t fLastPollIntervalMs{250};
    bool     fVcnBoosted{false};
    uint32_t fVcnAppliedArg{0};
    uint32_t fVcnReleaseRetries{0};
    uint32_t fVcnIdleHighTicks{0};
    uint32_t fVcnWdCooldown{0};
    uint64_t fLastVcnSubmits{0};

    /* True S0i3 DCN 3.1.4 & GFXHUB 3.0.3 / CP save-restore state */
    uint32_t fDcnS0i3Applied{0};
    bool     fSavedDispClkZeroed{false};
    uint32_t fSavedHubp0Cntl{0}, fSavedDp0VidCntl{0}, fSavedOtg0Cntl{0};
    uint32_t fSavedDom0Pg{0}, fSavedDom1Pg{0};
    bool     fGcSnapValid{false};
    uint32_t fGcSavedHub[26]{};
    uint32_t fGcSavedCp[7]{};

    PmTelemetry fTel{};
};

class ScopedGfxAwake {
public:
    explicit ScopedGfxAwake(SmuPmEngine *pm) : fPm(pm) { if (fPm) fPm->gfxAcquire(); }
    ~ScopedGfxAwake() { if (fPm) fPm->gfxRelease(); }
private:
    SmuPmEngine *fPm;
};

} /* namespace ninpia::kmd */

#endif /* NINPIA_SMU_PM_HPP */
