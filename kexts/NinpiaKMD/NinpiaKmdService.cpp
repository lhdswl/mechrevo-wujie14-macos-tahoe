/*
 * NinpiaKmdService.cpp — Clean-room NinpiaKMD IOService, PCIe BAR init & sysctls.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaKmdService.hpp"
#include "NinpiaGpuVm.hpp"
#include "NinpiaSmuPm.hpp"
#include "NinpiaRings.hpp"
#include "NinpiaFwBoot.hpp"
#include "ninpia/NinpiaBoardProfile.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>

#define super IOService
OSDefineMetaClassAndStructors(NinpiaKMD, IOService);

namespace {

static NinpiaKMD *gKmd = nullptr;

static IOPMPowerState kPowerStates[2] = {
    {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

/* Sysctl wrappers bridging directly to NinpiaKMD subsystems */
static int pmIntSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp;
    NinpiaKMD *k = NinpiaKMD::instance();
    if (!k || !k->pm()) return ENODEV;
    auto *pm = k->pm();
    int *ptr = nullptr;
    switch (arg2) {
        case 1:  ptr = &pm->pmPeriodMs; break;
        case 2:  ptr = &pm->pmMode; break;
        case 3:  ptr = &pm->pmGfxMax; break;
        case 4:  ptr = &pm->pmUpBusy; break;
        case 5:  ptr = &pm->pmStepDown; break;
        case 6:  ptr = &pm->pmRaceIdleCap; break;
        case 7:  ptr = &pm->pmRaceBurstSubs; break;
        case 8:  ptr = &pm->pmRaceBurstBusy; break;
        case 9:  ptr = &pm->pmRaceFastMs; break;
        case 10: ptr = &pm->pmGfxoff; break;
        case 11: ptr = &pm->pmGfxoffDelayMs; break;
        case 12: ptr = &pm->pmGfxoffFast; break;
        case 13: ptr = &pm->pmCg; break;
        case 14: ptr = &pm->pmDcnS0i3; break;
        case 15: ptr = &pm->pmVcnS0i3; break;
        case 16: ptr = &pm->deepIdleResume; break;
        case 17: ptr = &pm->pmIdleBackoff; break;
        case 18: ptr = &pm->pmVcnBoost; break;
        default: return EINVAL;
    }
    int v = *ptr;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        *ptr = v;
        if (arg2 == 10)
            pm->onGfxoffSysctlChanged(v);
        else if (arg2 == 13)
            pm->onCgSysctlChanged(v);
    }
    return err;
}

static int pmRoSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp;
    NinpiaKMD *k = NinpiaKMD::instance();
    if (!k || !k->pm()) return ENODEV;
    const auto &t = k->pm()->telemetry();
    int v = 0;
    switch (arg2) {
        case 1:  v = t.state; break;
        case 2:  v = t.dpmMin; break;
        case 3:  v = t.dpmMax; break;
        case 4:  v = t.dpmRetries; break;
        case 5:  v = t.gfxclk; break;
        case 6:  v = t.busy; break;
        case 7:  v = t.busyAvg; break;
        case 8:  v = t.socketMw; break;
        case 9:  v = t.apuMw; break;
        case 10: v = t.vddMw; break;
        case 11: v = t.socMw; break;
        case 12: v = t.gfxTemp; break;
        case 13: v = t.socTemp; break;
        case 14: v = t.throttler; break;
        case 15: v = t.hardMin; break;
        case 16: v = t.softMax; break;
        case 17: v = t.updates; break;
        case 18: v = t.errors; break;
        case 19: v = t.gfxoffState; break;
        case 20: v = t.gfxWakes; break;
        case 21: v = t.gfxAllows; break;
        case 22: v = t.gfxoffFastAllows; break;
        case 23: v = t.deepIdleWakes; break;
        case 24: v = t.socketMwAvg; break;
        case 25: v = t.coreMwAvg; break;
        case 26: v = t.curTemp; break;
        case 27: v = t.fclkAvg; break;
        case 28: v = t.socclk; break;
        case 29: v = t.memclk; break;
        case 30: v = t.c0; break;
        case 31: v = t.lastSleepType; break;
        case 32: v = t.dcnS0i3Rc; break;
        case 33: v = t.gcS0i3Restores; break;
        case 34: v = t.wakeFlags; break;
        case 35: v = t.wakeStage; break;
        case 36: v = t.wakeFenceOk; break;
        case 37: v = t.wakeGrbm; break;
        case 38: v = t.wakeL2; break;
        case 39: v = t.wakeGbAddr; break;
        case 40: v = t.wakeDb; break;
        case 41: v = t.cgState; break;
        case 42: v = t.cgApplies; break;
        case 43: v = t.pollCurMs; break;
        case 44: v = t.gfxoffEffMs; break;
        case 45: v = t.vclk; break;
        case 46: v = t.dclk; break;
        case 47: v = t.vcnBusy; break;
        default: return EINVAL;
    }
    return sysctl_handle_int(oidp, &v, 0, req);
}

static int vmIntSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp;
    NinpiaKMD *k = NinpiaKMD::instance();
    if (!k || !k->vm()) return ENODEV;
    int *ptr = nullptr;
    if (arg2 == 1) ptr = &k->vm()->tlbDeferEnabled;
    else if (arg2 == 2) ptr = &k->vm()->vmFragEnabled;
    else if (arg2 == 3) ptr = &k->vm()->boContigEnabled;
    else if (arg2 == 4) ptr = &k->vm()->boContigMaxKb;
    else if (arg2 == 5) ptr = &k->vm()->umaBudgetMb;
    else return EINVAL;
    int v = __atomic_load_n(ptr, __ATOMIC_RELAXED);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) __atomic_store_n(ptr, v, __ATOMIC_RELAXED);
    return err;
}

static int vcnCtlSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    if (!k || !k->rings()) return ENODEV;
    int v = k->rings()->vcnReady() ? 1 : 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) {
        if (k->rings()->adoptVcnRing(v != 0) != kIOReturnSuccess)
            return EIO;
    }
    return err;
}

static int mmvmCtlSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    if (!k || !k->vm()) return ENODEV;
    int v = k->vm()->mmhubEnabled() ? 1 : 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr)
        k->vm()->configureMmhubVm(v != 0);
    return err;
}

static int irqCtlSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    if (!k || !k->rings()) return ENODEV;
    int v = k->rings()->irqFenceActive() ? 1 : 0;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr)
        (void)k->rings()->setIrqFenceEnabled(v != 0);
    return err;
}

static int irqStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    char buf[224];
    int n = snprintf(buf, sizeof(buf), "active=%d irqs=%llu ovf=%llu fallback_us=%d comp_irq=%d dcn_vbl=%llu",
                     (k && k->rings() && k->rings()->irqFenceActive()) ? 1 : 0,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->irqCount()) : 0ull,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->irqOverflows()) : 0ull,
                     (k && k->rings()) ? k->rings()->irqFallbackUs : 0,
                     (k && k->rings() && k->rings()->compIrqProven()) ? 1 : 0,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->dcnVblIrqs()) : 0ull);
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n > 0 ? n : 0) + 1);
}

static int compStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    char buf[192];
    int n = snprintf(buf, sizeof(buf), "ready=%d submits=%llu irq_proven=%d wptr=%llu done=%llu",
                     (k && k->rings() && k->rings()->compReady()) ? 1 : 0,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->compSubmits()) : 0ull,
                     (k && k->rings() && k->rings()->compIrqProven()) ? 1 : 0,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->compWptr()) : 0ull,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->compFenceDone()) : 0ull);
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n > 0 ? n : 0) + 1);
}

static int hangStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    char buf[192];
    int n = snprintf(buf, sizeof(buf), "kills=%d recovered=%d lost fences %llu longest pending %u ms",
                     (k && k->rings()) ? k->rings()->hangKills() : 0,
                     (k && k->rings()) ? k->rings()->hangRecovered() : 0,
                     (k && k->rings()) ? static_cast<unsigned long long>(k->rings()->lostFences()) : 0ull,
                     (k && k->rings()) ? k->rings()->longestPendingMs() : 0u);
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n > 0 ? n : 0) + 1);
}

static int vmDiagSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    char buf[448];
    if (!k || !k->vm()) {
        snprintf(buf, sizeof(buf), "vm=none");
    } else {
        auto *v = k->vm();
        const auto pools = v->umaPools();
        snprintf(buf, sizeof(buf),
                 "pt_used=%llu pt_cap=%llu pt_reclaimed=%llu pt_swept=%llu pt_hits=%llu wired_mb=%llu host_mb=%llu uma_mb=%llu maxbo_mb=%llu wired_cap_hit=%llu frag_en=%d frag_pages=%llu contig_en=%d contig_ok=%llu contig_fb=%llu flushes=%u defer=%u coal=%u vm_batch=%llu/%llu bo_nomem=%llu bo_nores=%llu",
                 static_cast<unsigned long long>(v->ptUsedCount()),
                 static_cast<unsigned long long>(v->ptCapCount()),
                 static_cast<unsigned long long>(v->ptReclaimed()),
                 static_cast<unsigned long long>(v->ptSweptCount()),
                 static_cast<unsigned long long>(v->ptCacheHits()),
                 static_cast<unsigned long long>(v->gttUsedBytes() >> 20),
                 static_cast<unsigned long long>(v->hostImportBytes() >> 20),
                 static_cast<unsigned long long>(pools.gttCap >> 20),
                 static_cast<unsigned long long>(pools.gttMaxBo >> 20),
                 static_cast<unsigned long long>(v->wiredCapHits()),
                 __atomic_load_n(&v->vmFragEnabled, __ATOMIC_RELAXED),
                 static_cast<unsigned long long>(v->fragPagesStamped()),
                 __atomic_load_n(&v->boContigEnabled, __ATOMIC_RELAXED),
                 static_cast<unsigned long long>(v->contigOk()),
                 static_cast<unsigned long long>(v->contigFallback()),
                 v->tlbFlushes(), v->tlbDeferred(), v->tlbCoalesced(),
                 static_cast<unsigned long long>(v->vmBatchCalls()),
                 static_cast<unsigned long long>(v->vmBatchOps()),
                 static_cast<unsigned long long>(v->boNoMem()),
                 static_cast<unsigned long long>(v->boNoRes()));
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int vcnStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    char buf[220];
    if (!k || !k->rings()) {
        snprintf(buf, sizeof(buf), "vcn=none");
    } else if (k->isSleeping() || k->isSuspended()) {
        snprintf(buf, sizeof(buf),
                 "ready=%d submits=%llu stuck=%d rptr=0 wptr=%u ps=0x0 st=0x0 mm_en=%d mm_fault=0x00000000",
                 k->rings()->vcnReady() ? 1 : 0,
                 static_cast<unsigned long long>(k->rings()->vcnSubmits()),
                 k->rings()->vcnStuck(),
                 k->rings()->vcnWptr(),
                 (k->vm() && k->vm()->mmhubEnabled()) ? 1 : 0);
    } else {
        const bool ready = k->rings()->vcnReady();
        const uint32_t ps = k->hasMmio() ? k->rreg(ninpia::regs::kVcnPowerStatus) : 0u;
        const uint32_t wp = k->rings()->vcnWptr();
        /* On VCN 4.0.2 DPG, ps=0x105 means DPG idle (VCPU power-gated -> UVD_STATUS reads 0xdeadbeef).
         * Only read UVD_STATUS/RB_RPTR when VCN is awake (bit 1 active or non-DPG active). */
        const bool dpgAsleep = ((ps & 0x100u) != 0u) && ((ps & 0x002u) == 0u);
        const bool vcnLive = k->hasMmio() && ps != 0xFFFFFFFFu && ps != 0xdeadbeefu && !dpgAsleep;
        const uint32_t st = vcnLive ? k->rreg(ninpia::regs::kVcnStatus) : 0u;
        const uint32_t rp = (vcnLive && ready) ? k->rreg(ninpia::regs::kVcnRbRptr) : wp;
        const uint32_t mf = k->hasMmio() ? k->rreg(ninpia::regs::kMmVmFaultStatus) : 0u;
        snprintf(buf, sizeof(buf),
                 "ready=%d submits=%llu stuck=%d rptr=%u wptr=%u ps=0x%x st=0x%x mm_en=%d mm_fault=0x%08x",
                 ready ? 1 : 0,
                 static_cast<unsigned long long>(k->rings()->vcnSubmits()),
                 k->rings()->vcnStuck(),
                 rp, wp, ps, st,
                 (k->vm() && k->vm()->mmhubEnabled()) ? 1 : 0,
                 mf);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int gcFaultSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    NinpiaKMD *k = NinpiaKMD::instance();
    char buf[224];
    /* Never touch GC MMIO while sleeping or GFXOFF is active */
    const bool safeMmio = (k && k->hasMmio() && !k->isSleeping() && !k->isSuspended() &&
                           !(k->pm() && k->pm()->isGfxOffAllowed()));
    const uint32_t st = safeMmio ? k->rreg(ninpia::regs::kGcVmL2ProtFaultStatus) : 0u;
    const uint32_t lo = (st != 0u && safeMmio) ? k->rreg(ninpia::regs::kGcVmL2ProtFaultAddrLo) : 0u;
    const uint32_t hi = (st != 0u && safeMmio) ? k->rreg(ninpia::regs::kGcVmL2ProtFaultAddrHi) : 0u;
    const uint32_t fl = (k && k->vm()) ? k->vm()->tlbFlushes() : 0u;
    const uint32_t df = (k && k->vm()) ? k->vm()->tlbDeferred() : 0u;
    const uint32_t co = (k && k->vm()) ? k->vm()->tlbCoalesced() : 0u;
    if (st != 0u) {
        const auto dec = ninpia::kmd::decodeGfx11FaultStatus(st);
        snprintf(buf, sizeof(buf),
                 "STATUS 0x%08x ADDR 0x%x_%08x flushes %u defer %u coal %u (vmid=%u cid=%u rw=%u perm=0x%x)",
                 st, hi, lo, fl, df, co, dec.vmid, dec.cid, dec.rw, dec.permFaults);
    } else {
        snprintf(buf, sizeof(buf), "STATUS 0x%08x ADDR 0x%x_%08x flushes %u defer %u coal %u", st, hi, lo, fl, df, co);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static void saveGpuMsiCap(IOPCIDevice *pci, uint8_t msiCap, uint32_t saved[6]) {
    if (!pci || !msiCap) return;
    saved[0] = pci->configRead32(msiCap);
    const uint32_t nDw = ninpia::kmd::msiCapWritableDwords(static_cast<uint16_t>(saved[0] >> 16));
    for (uint32_t k = 1u; k < nDw; k++)
        saved[k] = pci->configRead32(static_cast<UInt8>(msiCap + k * 4u));
}

static bool restoreGpuMsiCap(IOPCIDevice *pci, uint8_t msiCap, const uint32_t saved[6], bool force) {
    if (!pci || !msiCap) return false;
    const uint16_t savedCtl = static_cast<uint16_t>(saved[0] >> 16);
    if (!force && (savedCtl & 1u) == 0u) return false;
    const uint32_t nDw = ninpia::kmd::msiCapWritableDwords(savedCtl);
    bool diff = force;
    if (!diff) {
        if (pci->configRead16(static_cast<UInt8>(msiCap + 2u)) != savedCtl)
            diff = true;
        for (uint32_t k = 1u; !diff && k < nDw; k++) {
            if (pci->configRead32(static_cast<UInt8>(msiCap + k * 4u)) != saved[k])
                diff = true;
        }
    }
    if (!diff) return false;
    pci->configWrite16(static_cast<UInt8>(msiCap + 2u), static_cast<UInt16>(savedCtl & ~1u));
    for (uint32_t k = 1u; k < nDw; k++)
        pci->configWrite32(static_cast<UInt8>(msiCap + k * 4u), saved[k]);
    pci->configWrite16(static_cast<UInt8>(msiCap + 2u), savedCtl);
    return true;
}

SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 1, pmIntSysctl, "I", "SMU poll ms");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 2, pmIntSysctl, "I", "GPU DPM mode");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfx_max, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 3, pmIntSysctl, "I", "GPU ceiling MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_up, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 4, pmIntSysctl, "I", "Boost busy pct");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_step_down, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 5, pmIntSysctl, "I", "Step down MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_race_idle_cap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 6, pmIntSysctl, "I", "Race idle cap MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_race_burst_subs, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 7, pmIntSysctl, "I", "Race burst submits");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_race_burst_busy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 8, pmIntSysctl, "I", "Race burst busy pct");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_race_fast_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 9, pmIntSysctl, "I", "Race decay ms");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxoff, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 10, pmIntSysctl, "I", "GFXOFF enable");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxoff_delay_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 11, pmIntSysctl, "I", "GFXOFF delay ms");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxoff_fast, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 12, pmIntSysctl, "I", "GFXOFF fast timer");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_cg, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 13, pmIntSysctl, "I", "GC clock gating");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_dcn_s0i3, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 14, pmIntSysctl, "I", "DCN S0i3 mask");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_vcn_s0i3, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 15, pmIntSysctl, "I", "VCN S0i3 enable");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_deep_idle_resume, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 16, pmIntSysctl, "I", "S0i3 resume enable");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_idle_backoff, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 17, pmIntSysctl, "I", "1 = adaptive SMU idle polling backoff (250->2000ms in GFXOFF)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_vcn_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 18, pmIntSysctl, "I", "Opt-in VCN active VCLK/DCLK floor boost (0=auto, 1=1200/900, 2=1600/1200)");

SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_state, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 1, pmRoSysctl, "I", "SMU state");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_dpm_min, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 2, pmRoSysctl, "I", "DPM min MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_dpm_max, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 3, pmRoSysctl, "I", "DPM max MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_dpm_retries, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 4, pmRoSysctl, "I", "DPM retries");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxclk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 5, pmRoSysctl, "I", "GFX clock MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_busy, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 6, pmRoSysctl, "I", "GFX busy pct");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_busy_avg, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 7, pmRoSysctl, "I", "GFX busy avg pct");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_socket_mw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 8, pmRoSysctl, "I", "Socket power mW");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_apu_mw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 9, pmRoSysctl, "I", "APU power mW");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_vdd_mw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 10, pmRoSysctl, "I", "VDD power mW");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_soc_mw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 11, pmRoSysctl, "I", "SoC power mW");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfx_temp, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 12, pmRoSysctl, "I", "GFX temp cC");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_soc_temp, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 13, pmRoSysctl, "I", "SoC temp cC");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_throttler, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 14, pmRoSysctl, "I", "Throttler mask");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_hardmin, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 15, pmRoSysctl, "I", "HardMin MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_softmax, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 16, pmRoSysctl, "I", "SoftMax MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_updates, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 17, pmRoSysctl, "I", "SMU updates");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_errors, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 18, pmRoSysctl, "I", "SMU errors");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxoff_state, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 19, pmRoSysctl, "I", "GFXOFF state");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfx_wakes, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 20, pmRoSysctl, "I", "GFXOFF wakes");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfx_allows, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 21, pmRoSysctl, "I", "GFXOFF allows");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxoff_fast_allows, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 22, pmRoSysctl, "I", "GFXOFF fast allows");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_deep_idle_wakes, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 23, pmRoSysctl, "I", "Deep idle wakes");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_sock_avg_mw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 24, pmRoSysctl, "I", "Avg socket power mW");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_core_mw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 25, pmRoSysctl, "I", "Avg core power mW");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_cur_temp, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 26, pmRoSysctl, "I", "Current APU temp cC");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_fclk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 27, pmRoSysctl, "I", "Avg FCLK MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_socclk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 28, pmRoSysctl, "I", "SOCCLK MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_memclk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 29, pmRoSysctl, "I", "MEMCLK MHz");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_c0, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 30, pmRoSysctl, "I", "Avg core C0 pct");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_last_sleep_type, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 31, pmRoSysctl, "I", "Last IOPMSystemSleepType");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_dcn_s0i3_rc, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 32, pmRoSysctl, "I", "Last DCN S0i3 VBIOS SMU rc");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gc_s0i3_restores, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 33, pmRoSysctl, "I", "True S0i3 GFXHUB/CP restores");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_flags, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 34, pmRoSysctl, "I", "Last S0i3 wake diagnostic flags");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_stage, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 35, pmRoSysctl, "I", "Last S0i3 wake stage (0..2)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_fence_ok, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 36, pmRoSysctl, "I", "Last S0i3 wake RELEASE_MEM fence mask");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_grbm, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 37, pmRoSysctl, "I", "GRBM_STATUS observed on wake");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_l2, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 38, pmRoSysctl, "I", "GCVM_L2_CNTL observed on wake");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_gbaddr, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 39, pmRoSysctl, "I", "GB_ADDR_CONFIG observed on wake");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_wake_db, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 40, pmRoSysctl, "I", "BIF_DOORBELL_APER_EN before/after wake");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_cg_state, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 41, pmRoSysctl, "I", "GC 11.0.1 clock gating armed state");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_cg_applies, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 42, pmRoSysctl, "I", "GC 11.0.1 clock gating apply count");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_poll_cur_ms, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 43, pmRoSysctl, "I", "Current effective SMU poll interval (ms)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_gfxoff_eff_ms, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 44, pmRoSysctl, "I", "Current adaptive GFXOFF release delay (ms)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_vclk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 45, pmRoSysctl, "I", "Live VCN VCLK frequency (MHz)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_dclk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 46, pmRoSysctl, "I", "Live VCN DCLK frequency (MHz)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_pm_vcn_busy, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 47, pmRoSysctl, "I", "Live VCN UVD/VCN activity pct");

SYSCTL_PROC(_debug, OID_AUTO, ninpia_tlb_defer, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 1, vmIntSysctl, "I", "Deferred GFXHUB TLB");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_vm_frag, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 2, vmIntSysctl, "I", "GFX11 PTE_FRAG");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_bo_contig, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 3, vmIntSysctl, "I", "Contig BO alloc");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_bo_contig_max_kb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 4, vmIntSysctl, "I", "Contig max KiB");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_uma_budget_mb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 5, vmIntSysctl, "I", "Unified Memory GPU budget MiB (0 = auto 75% RAM)");

SYSCTL_PROC(_debug, OID_AUTO, ninpia_vcn, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, vcnCtlSysctl, "I", "VCN 4.0.2 ring adopt");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_vcn_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, vcnStatSysctl, "A", "VCN 4.0.2 telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_mmvm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, mmvmCtlSysctl, "I", "MMHUB 3.0.1 VM enable");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_irq_fence, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, irqCtlSysctl, "I", "IH v6.0 MSI fence");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_irq_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, irqStatSysctl, "A", "IH v6.0 MSI fence telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_comp_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, compStatSysctl, "A", "Async Compute Comp0 telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_hang_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, hangStatSysctl, "A", "Hang recovery stats");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_vm_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, vmDiagSysctl, "A", "GPUVM telemetry");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_gcfault_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, gcFaultSysctl, "A", "GFXHUB fault status");

static struct sysctl_oid *const kKmdOids[] = {
    &sysctl__debug_ninpia_pm_ms, &sysctl__debug_ninpia_pm_mode, &sysctl__debug_ninpia_pm_gfx_max,
    &sysctl__debug_ninpia_pm_up, &sysctl__debug_ninpia_pm_step_down, &sysctl__debug_ninpia_pm_race_idle_cap,
    &sysctl__debug_ninpia_pm_race_burst_subs, &sysctl__debug_ninpia_pm_race_burst_busy, &sysctl__debug_ninpia_pm_race_fast_ms,
    &sysctl__debug_ninpia_pm_gfxoff, &sysctl__debug_ninpia_pm_gfxoff_delay_ms, &sysctl__debug_ninpia_pm_gfxoff_fast,
    &sysctl__debug_ninpia_pm_cg, &sysctl__debug_ninpia_pm_dcn_s0i3, &sysctl__debug_ninpia_pm_vcn_s0i3,
    &sysctl__debug_ninpia_deep_idle_resume, &sysctl__debug_ninpia_pm_idle_backoff, &sysctl__debug_ninpia_pm_vcn_boost,
    &sysctl__debug_ninpia_pm_state, &sysctl__debug_ninpia_pm_dpm_min, &sysctl__debug_ninpia_pm_dpm_max,
    &sysctl__debug_ninpia_pm_dpm_retries, &sysctl__debug_ninpia_pm_gfxclk, &sysctl__debug_ninpia_pm_busy,
    &sysctl__debug_ninpia_pm_busy_avg, &sysctl__debug_ninpia_pm_socket_mw, &sysctl__debug_ninpia_pm_apu_mw,
    &sysctl__debug_ninpia_pm_vdd_mw, &sysctl__debug_ninpia_pm_soc_mw, &sysctl__debug_ninpia_pm_gfx_temp,
    &sysctl__debug_ninpia_pm_soc_temp, &sysctl__debug_ninpia_pm_throttler, &sysctl__debug_ninpia_pm_hardmin,
    &sysctl__debug_ninpia_pm_softmax, &sysctl__debug_ninpia_pm_updates, &sysctl__debug_ninpia_pm_errors,
    &sysctl__debug_ninpia_pm_gfxoff_state, &sysctl__debug_ninpia_pm_gfx_wakes, &sysctl__debug_ninpia_pm_gfx_allows,
    &sysctl__debug_ninpia_pm_gfxoff_fast_allows, &sysctl__debug_ninpia_deep_idle_wakes,
    &sysctl__debug_ninpia_pm_sock_avg_mw, &sysctl__debug_ninpia_pm_core_mw, &sysctl__debug_ninpia_pm_cur_temp,
    &sysctl__debug_ninpia_pm_fclk, &sysctl__debug_ninpia_pm_socclk, &sysctl__debug_ninpia_pm_memclk,
    &sysctl__debug_ninpia_pm_c0,
    &sysctl__debug_ninpia_last_sleep_type, &sysctl__debug_ninpia_pm_dcn_s0i3_rc, &sysctl__debug_ninpia_pm_gc_s0i3_restores,
    &sysctl__debug_ninpia_wake_flags, &sysctl__debug_ninpia_wake_stage, &sysctl__debug_ninpia_wake_fence_ok,
    &sysctl__debug_ninpia_wake_grbm, &sysctl__debug_ninpia_wake_l2, &sysctl__debug_ninpia_wake_gbaddr, &sysctl__debug_ninpia_wake_db,
    &sysctl__debug_ninpia_pm_cg_state, &sysctl__debug_ninpia_pm_cg_applies, &sysctl__debug_ninpia_pm_poll_cur_ms, &sysctl__debug_ninpia_pm_gfxoff_eff_ms,
    &sysctl__debug_ninpia_pm_vclk, &sysctl__debug_ninpia_pm_dclk, &sysctl__debug_ninpia_pm_vcn_busy,
    &sysctl__debug_ninpia_tlb_defer, &sysctl__debug_ninpia_vm_frag, &sysctl__debug_ninpia_bo_contig,
    &sysctl__debug_ninpia_bo_contig_max_kb, &sysctl__debug_ninpia_uma_budget_mb,
    &sysctl__debug_ninpia_vcn, &sysctl__debug_ninpia_vcn_stat, &sysctl__debug_ninpia_mmvm, &sysctl__debug_ninpia_irq_fence,
    &sysctl__debug_ninpia_irq_stat, &sysctl__debug_ninpia_comp_stat, &sysctl__debug_ninpia_hang_stat, &sysctl__debug_ninpia_vm_diag, &sysctl__debug_ninpia_gcfault_stat,
};

} /* namespace */

NinpiaKMD *NinpiaKMD::instance() { return gKmd; }

uint32_t NinpiaKMD::rreg(uint32_t dwordReg) const {
    if (!fMmio) return 0u;
    const uint64_t off = static_cast<uint64_t>(dwordReg) * 4ull;
    if (off + 4ull > fMmio->getLength()) return 0u;
    return *reinterpret_cast<volatile const uint32_t *>(fMmio->getVirtualAddress() + off);
}

void NinpiaKMD::wreg(uint32_t dwordReg, uint32_t val) const {
    if (!fMmio) return;
    const uint64_t off = static_cast<uint64_t>(dwordReg) * 4ull;
    if (off + 4ull > fMmio->getLength()) return;
    *reinterpret_cast<volatile uint32_t *>(fMmio->getVirtualAddress() + off) = val;
}

void NinpiaKMD::hdpFlush() const {
    if (fHdpFlushDword)
        wreg(fHdpFlushDword, 0u);
}

void NinpiaKMD::hdpInvalidate() const {
    wreg(ninpia::regs::kNbioHdpMemCoherencyInval, 0u);
    if (fHdpFlushDword)
        wreg(fHdpFlushDword, 0u);
}

void NinpiaKMD::readFbLayout() {
    if (!fMmio) return;
    const uint32_t base = rreg(ninpia::regs::kMmMcVmFbLocBase) & 0xFFFFFFu;
    const uint32_t top  = rreg(ninpia::regs::kMmMcVmFbLocTop)  & 0xFFFFFFu;
    const uint32_t off  = rreg(ninpia::regs::kMmMcVmFbOffset)  & 0xFFFFFFu;
    fFbMcBase = static_cast<uint64_t>(base) << 24;
    fFbPhys   = static_cast<uint64_t>(off) << 24;
    fFbSize   = (top >= base) ? (static_cast<uint64_t>(top - base + 1u) << 24) : 0ull;
    const uint32_t remap = rreg(ninpia::regs::kNbioRemapHdpMemFlush);
    if (remap && remap != 0xFFFFFFFFu && (remap & 3u) == 0u && remap + 4u <= fMmio->getLength())
        fHdpFlushDword = remap >> 2;
    else
        fHdpFlushDword = ninpia::regs::kNbioHdpMemCoherencyFlush;
}

inline void *operator new(size_t, void *p) noexcept { return p; }

namespace {

template <typename T, typename... Args>
T *kmdAlloc(Args &&...args) {
    void *mem = IOMallocZero(sizeof(T));
    if (!mem)
        return nullptr;
    return ::new (mem) T(args...);
}

template <typename T>
void kmdDestroy(T *&ptr) {
    if (!ptr)
        return;
    ptr->~T();
    IOFree(ptr, sizeof(T));
    ptr = nullptr;
}

} // namespace

bool NinpiaKMD::start(IOService *provider) {
    uint32_t offArg = 0;
    if (PE_parse_boot_argn("-ninpiakmdoff", &offArg, sizeof(offArg)))
        return false;
    if (!super::start(provider))
        return false;

    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fPci->retain();
    fPci->setMemoryEnable(true);
    fPci->setBusMasterEnable(true);
    fPciDevId = fPci->configRead16(kIOPCIConfigDeviceID);
    fPciRevId = fPci->configRead8(kIOPCIConfigRevisionID);

    fMmio = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    /* Map BAR0 with Write-Combining (PAT=WC): all KMD BAR0 writes already end with
     * sfence+hdpFlush() and all reads begin with hdpInvalidate()+lfence, while keeping
     * IOPCIDevice's shared BAR0 named entry in WC so NinpiaDisplay BAR0 blits run at ~25 GB/s! */
    fFbAper = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapWriteCombineCache);
    if (!fFbAper)
        fFbAper = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    fDoorbell = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    if (fFbAper) {
        fFbAperPhys = fFbAper->getPhysicalAddress();
        fFbAperLen  = fFbAper->getLength();
    }
    readFbLayout();
    fGpuTopo = ninpia::kmd::defaultPhoenixCuTopology(fPciDevId, fPciRevId);

    fVm    = kmdAlloc<ninpia::kmd::GpuVmManager>(this);
    fPm    = kmdAlloc<ninpia::kmd::SmuPmEngine>(this);
    fRings = kmdAlloc<ninpia::kmd::RingScheduler>(this);
    fFw    = kmdAlloc<ninpia::kmd::FwBootEngine>(this);
    if (!fVm || !fPm || !fRings || !fFw ||
        !fVm->init() || !fPm->init() || !fRings->init() || !fFw->init()) {
        stop(provider);
        return false;
    }

    gKmd = this;
    probeGpuTopology();
    registerSysctls();

    setProperty(NINPIA_PROP_KMD_BUILD, kNinpiaKmdBuild, 32);
    if (fGpuTopo.fromHw && fGpuTopo.activeCu > 0u) {
        setProperty(NINPIA_PROP_CU_ACTIVE, fGpuTopo.activeCu, 32);
        fPci->setProperty(NINPIA_PROP_CU_ACTIVE, fGpuTopo.activeCu, 32);
    }
    setProperty(NINPIA_PROP_FB_MC_BASE, fFbMcBase, 64);
    setProperty(NINPIA_PROP_FB_PHYS, fFbPhys, 64);
    setProperty(NINPIA_PROP_FB_SIZE, fFbSize, 64);
    setProperty(NINPIA_PROP_FB_APER_PHYS, fFbAperPhys, 64);
    setProperty(NINPIA_PROP_FB_APER_LEN, fFbAperLen, 64);
    {
        int vramOverrideMb = 0;
        (void)PE_parse_boot_argn("ninpia_vram_mb", &vramOverrideMb, sizeof(vramOverrideMb));
        const uint32_t reportedMb = ninpia::kmd::computeReportedVramMb(fFbSize, vramOverrideMb);
        const uint64_t reportedBytes = static_cast<uint64_t>(reportedMb) << 20;
        fPci->setProperty("VRAM,totalMB", reportedMb, 32);
        if (reportedMb < 4096u) {
            const uint32_t b32 = static_cast<uint32_t>(reportedBytes);
            fPci->setProperty("VRAM,totalsize", const_cast<uint32_t *>(&b32), sizeof(b32));
        } else {
            fPci->setProperty("VRAM,totalsize", const_cast<uint64_t *>(&reportedBytes), sizeof(reportedBytes));
        }
    }
    setProperty(NINPIA_PROP_PROXY_OPEN_CB,
                reinterpret_cast<uint64_t>(&NinpiaKMD::openProxyUserClient), 64);
    setProperty(NINPIA_PROP_VBL_REG_CB,
                reinterpret_cast<uint64_t>(&NinpiaKMD::registerHwVblCallback), 64);
    setProperty(NINPIA_PROP_VBL_CTL_CB,
                reinterpret_cast<uint64_t>(&NinpiaKMD::controlHwVblIrq), 64);
    if (fDoorbell)
        setProperty("ninpia-db-phys", static_cast<uint64_t>(fDoorbell->getPhysicalAddress()), 64);

    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, kPowerStates, 2);

    registerService();
    IOLog("NinpiaKMD: started (PCI 1002:%04x rev 0x%02x, CU=%u[%s], FB=0x%llx %llu MiB, BAR0=%llu MiB)\n",
          fPciDevId, fPciRevId, fGpuTopo.activeCu, fGpuTopo.fromHw ? "hw" : "fallback",
          static_cast<unsigned long long>(fFbMcBase),
          static_cast<unsigned long long>(fFbSize >> 20),
          static_cast<unsigned long long>(fFbAperLen >> 20));
    return true;
}

void NinpiaKMD::probeGpuTopology() {
    if (!hasMmio() || fGpuTopo.fromHw) return;
    /* Strict lock order matching NinpiaSmuPm.cpp: fQueueLock -> ScopedGfxAwake (fGfxLock). */
    if (fRings) fRings->lockGcQueues();
    uint32_t saDis = 0xFFFFFFFFu;
    uint32_t saCfg[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    {
        ninpia::kmd::ScopedGfxAwake awake(fPm);
        saDis = rreg(ninpia::regs::kGcCcSaUnitDisable) |
                rreg(ninpia::regs::kGcUserSaUnitDisable);
        if (saDis != 0xFFFFFFFFu) {
            for (uint32_t sa = 0u; sa < 2u; sa++) {
                wreg(ninpia::regs::kGcGrbmGfxIndex, ninpia::kmd::makeGrbmGfxIndexSeSa(0u, sa));
                (void)rreg(ninpia::regs::kGcGrbmGfxIndex);
                saCfg[sa] = rreg(ninpia::regs::kGcCcShaderArrayConfig) |
                            rreg(ninpia::regs::kGcUserShaderArrayConfig);
            }
            wreg(ninpia::regs::kGcGrbmGfxIndex, ninpia::regs::kGcGrbmGfxIndexBroadcast);
            (void)rreg(ninpia::regs::kGcGrbmGfxIndex);
        }
    }
    if (fRings) fRings->unlockGcQueues();

    const ninpia::kmd::GpuCuTopology decoded =
        ninpia::kmd::decodeGfx11PhoenixCuTopology(fPciDevId, saDis, saCfg);
    if (decoded.fromHw) {
        fGpuTopo = decoded;
        IOLog("NinpiaKMD: HW CU topology probed (PCI 1002:%04x rev 0x%02x, activeCU=%u, bitmap=[0x%x,0x%x], saDis=0x%x)\n",
              fPciDevId, fPciRevId, fGpuTopo.activeCu,
              fGpuTopo.cuBitmap[0], fGpuTopo.cuBitmap[1], saDis);
    }
}

void NinpiaKMD::stop(IOService *provider) {
    if (gKmd == this) gKmd = nullptr;
    __atomic_store_n(&fSurfMarkFn, nullptr, __ATOMIC_RELEASE);
    unregisterSysctls();
    PMstop();
    if (fRings) { fRings->stop();    kmdDestroy(fRings); }
    if (fPm)    { fPm->stop();       kmdDestroy(fPm); }
    if (fFw)    { fFw->teardown();   kmdDestroy(fFw); }
    if (fVm)    { fVm->teardown();   kmdDestroy(fVm); }
    super::stop(provider);
}

void NinpiaKMD::free() {
    OSSafeReleaseNULL(fDoorbell);
    OSSafeReleaseNULL(fFbAper);
    OSSafeReleaseNULL(fMmio);
    OSSafeReleaseNULL(fPci);
    super::free();
}

void NinpiaKMD::registerSysctls() {
    if (fSysctlsRegistered) return;
    for (struct sysctl_oid *o : kKmdOids)
        sysctl_register_oid(o);
    fSysctlsRegistered = true;
}

void NinpiaKMD::unregisterSysctls() {
    if (!fSysctlsRegistered) return;
    for (struct sysctl_oid *o : kKmdOids)
        sysctl_unregister_oid(o);
    fSysctlsRegistered = false;
}

void NinpiaKMD::publishGpuReady(bool ready) {
    if (!fPci) return;
    if (ready) {
        probeGpuTopology();
        if (fGpuTopo.fromHw && fGpuTopo.activeCu > 0u) {
            setProperty(NINPIA_PROP_CU_ACTIVE, fGpuTopo.activeCu, 32);
            fPci->setProperty(NINPIA_PROP_CU_ACTIVE, fGpuTopo.activeCu, 32);
        }
        const ninpia::AmdGpuProfile prof =
            ninpia::detectAmdGpuProfile(fPciDevId, fPciRevId, fGpuTopo.fromHw ? fGpuTopo.activeCu : 0u);
        fPci->setProperty("model", const_cast<char *>(prof.modelName),
                          static_cast<unsigned int>(strlen(prof.modelName) + 1u));
    }
    fPci->setProperty(NINPIA_PROP_GPU_READY, ready ? kOSBooleanTrue : kOSBooleanFalse);
    if (ready)
        fPci->registerService();
}

uint32_t NinpiaKMD::cachedGbAddrConfig() {
    uint32_t cached = __atomic_load_n(&fGbAddrConfigCache, __ATOMIC_ACQUIRE);
    if (cached != 0u) return cached;
    if (!hasMmio()) return 0x00000044u;
    ninpia::kmd::ScopedGfxAwake awake(fPm);
    uint32_t val = rreg(ninpia::regs::kGcGbAddrConfig);
    if (val != 0u && val != 0xFFFFFFFFu) {
        __atomic_store_n(&fGbAddrConfigCache, val, __ATOMIC_RELEASE);
        return val;
    }
    return 0x00000044u;
}

int NinpiaKMD::notifySurfaceMark(uint32_t surfaceId, uint32_t pending) {
    NinpiaSurfMarkFn fn = __atomic_load_n(&fSurfMarkFn, __ATOMIC_ACQUIRE);
    if (!fn && fPci) {
        OSIterator *it = fPci->getClientIterator();
        if (it) {
            for (int tries = 0; tries < 4 && !fn; tries++) {
                while (OSObject *obj = it->getNextObject()) {
                    if (IOService *svc = OSDynamicCast(IOService, obj)) {
                        if (OSNumber *fnNum = OSDynamicCast(OSNumber, svc->getProperty(NINPIA_PROP_SURF_MARK_CB))) {
                            fn = reinterpret_cast<NinpiaSurfMarkFn>(fnNum->unsigned64BitValue());
                            if (fn) {
                                __atomic_store_n(&fSurfMarkFn, fn, __ATOMIC_RELEASE);
                                break;
                            }
                        }
                    }
                }
                if (!fn && !it->isValid()) {
                    it->reset();
                    continue;
                }
                break;
            }
            it->release();
        }
    }
    return fn ? fn(surfaceId, pending) : -1;
}

IOReturn NinpiaKMD::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (powerStateOrdinal == 0) {
        uint32_t sleepType = 0;
        if (IOPMrootDomain *rd = getPMRootDomain()) {
            if (OSNumber *n = OSDynamicCast(OSNumber, rd->getProperty("IOPMSystemSleepType")))
                sleepType = n->unsigned32BitValue();
        }
        if (fPm) fPm->telemetry().lastSleepType = static_cast<int>(sleepType);
        const bool isDeepIdle = (fPm && fPm->deepIdleResume != 0) && (sleepType == 7u);
        fDeepIdleSleep = isDeepIdle;

        /* 1. Freeze PM/GFXOFF timers FIRST and wait for in-flight callbacks to exit */
        if (fPm) fPm->pauseForSleep();
        __atomic_store_n(&fSleeping, true, __ATOMIC_RELEASE);
        /* 2. Serialize fSuspended under fQueueLock, drain hang watchdog, pending IBs & VM MMIO, mask IH HW */
        if (fRings) fRings->drainForSleep(2000u, &fHadIrqBeforeSleep);
        else        __atomic_store_n(&fSuspended, true, __ATOMIC_RELEASE);
        if (fVm)    fVm->waitHwIdle(500u);

        /* Snapshot parent GP17 bridge + GPU PCIe config space so wake can restore D0/BARs cleanly */
        fPciSnapValid = false;
        fSavedParentPmCap = 0;
        fSavedParentCmd = 0;
        fSavedGpuMsiCap = 0;
        if (fPci) {
            fPci->setProperty("ninpia-gpu-sleeping", kOSBooleanTrue);
            UInt8 pmc = 0, msic = 0;
            fSavedGpuPmCap = fPci->findPCICapability(kIOPCIPowerManagementCapability, &pmc) ? pmc : 0;
            fSavedGpuMsiCap = fPci->findPCICapability(kIOPCIMSICapability, &msic) ? msic : 0;
            fSavedGpuCmd = fPci->configRead16(kIOPCIConfigCommand);
            for (uint32_t k = 0; k < 16u; k++)
                fSavedGpuHdr[k] = fPci->configRead32(static_cast<UInt8>(k * 4u));
            if (fSavedGpuMsiCap)
                saveGpuMsiCap(fPci, fSavedGpuMsiCap, fSavedGpuMsi);
            IOService *p1 = fPci->getProvider();
            IOPCIDevice *br = OSDynamicCast(IOPCIDevice, p1);
            if (!br && p1) br = OSDynamicCast(IOPCIDevice, p1->getProvider());
            if (br) {
                UInt8 bpm = 0;
                fSavedParentPmCap = br->findPCICapability(kIOPCIPowerManagementCapability, &bpm) ? bpm : 0;
                fSavedParentCmd = br->configRead16(kIOPCIConfigCommand);
                for (uint32_t k = 0; k < 16u; k++)
                    fSavedParentHdr[k] = br->configRead32(static_cast<UInt8>(k * 4u));
            }
            fPciSnapValid = (fSavedGpuCmd != 0xFFFFu) && ((fSavedGpuHdr[9] & ~0xFu) != 0u);
        }

        if (isDeepIdle && fPm)
            fPm->gcS0i3Save();

        fVcnPoweredDown = false;
        if (isDeepIdle && fPm && fPm->pmVcnS0i3 != 0 && fRings && fRings->vcnReady()) {
            (void)fRings->adoptVcnRing(false);
            if (fVm) fVm->configureMmhubVm(false);
            uint32_t resp = 0, after = 0;
            if (fPm->sendSmuMsg(ninpia::regs::kSmuMsgPowerDownVcn, 0u, &resp, &after) == kIOReturnSuccess)
                fVcnPoweredDown = true;
        } else if (!isDeepIdle && fRings) {
            (void)fRings->adoptVcnRing(false);
            if (fVm) fVm->configureMmhubVm(false);
        }
        if (isDeepIdle && fPm) {
            fPm->dcnS0i3Sleep();
            fPm->allowGfxOffForSleep();
        }
    } else {
        /* Keep fPmPaused=true, fSleeping=true, fSuspended=true throughout the entire wake
         * sequence so pmTimerThunk/onGfxoffTimer/onHangTimer/Metal submits NEVER race with
         * PCIe D0 restoration, DCN/SMU resume, GC/GFXHUB recovery, or IH re-arming! */
        uint32_t wf = 0x80u;
        bool mmioOk = false;
        bool touchedPci = false;

        /* 1. Ensure parent GP17 bridge (0:8.1) & GPU PCIe config space are in D0 with MEM_EN|BUS_MASTER */
        if (fPci && fPciSnapValid) {
            IOService *p1 = fPci->getProvider();
            IOPCIDevice *br = OSDynamicCast(IOPCIDevice, p1);
            if (!br && p1) br = OSDynamicCast(IOPCIDevice, p1->getProvider());
            if (br && (fSavedParentPmCap || (fSavedParentCmd & 0x0006u) != 0u)) {
                if (fSavedParentPmCap) {
                    const uint16_t bpm = br->configRead16(fSavedParentPmCap + 4u);
                    if (bpm != 0xFFFFu && (bpm & 3u) != 0u) {
                        br->configWrite16(fSavedParentPmCap + 4u, static_cast<UInt16>(bpm & ~0x8003u));
                        IOSleep(10);
                        touchedPci = true;
                    }
                }
                const uint16_t bcmd = br->configRead16(kIOPCIConfigCommand);
                if (bcmd != 0xFFFFu &&
                    ((bcmd & 0x0006u) != (fSavedParentCmd & 0x0006u) ||
                     br->configRead32(0x20u) != fSavedParentHdr[8])) {
                    for (uint32_t k = 6u; k <= 15u; k++)
                        br->configWrite32(static_cast<UInt8>(k * 4u), fSavedParentHdr[k]);
                    br->configWrite16(kIOPCIConfigCommand, static_cast<UInt16>(fSavedParentCmd | 0x0006u));
                    touchedPci = true;
                }
            }
            /* Wait up to 100 ms if GPU config space is still coming out of link reset */
            for (int w = 0; w < 100 && fPci->configRead16(0u) == 0xFFFFu; w++)
                IOSleep(1);
            if (fSavedGpuPmCap) {
                const uint16_t gpm = fPci->configRead16(fSavedGpuPmCap + 4u);
                if (gpm != 0xFFFFu && (gpm & 3u) != 0u) {
                    fPci->configWrite16(fSavedGpuPmCap + 4u, static_cast<UInt16>(gpm & ~0x8003u));
                    IOSleep(10);
                    touchedPci = true;
                }
            }
            bool barLost = false;
            for (uint32_t k = 4u; k <= 9u; k++) {
                if (fPci->configRead32(static_cast<UInt8>(k * 4u)) != fSavedGpuHdr[k]) {
                    barLost = true;
                    break;
                }
            }
            const uint16_t gcmd = fPci->configRead16(kIOPCIConfigCommand);
            if (barLost || (gcmd != 0xFFFFu && (gcmd & 0x0006u) != 0x0006u)) {
                if (barLost) {
                    if (gcmd != 0xFFFFu && (gcmd & 0x0006u) != 0u)
                        fPci->configWrite16(kIOPCIConfigCommand, static_cast<UInt16>(gcmd & ~0x0006u));
                    fPci->configWrite32(0x0Cu, fSavedGpuHdr[3]);
                    for (uint32_t k = 4u; k <= 9u; k++) {
                        if (fPci->configRead32(static_cast<UInt8>(k * 4u)) != fSavedGpuHdr[k])
                            fPci->configWrite32(static_cast<UInt8>(k * 4u), fSavedGpuHdr[k]);
                    }
                    fPci->configWrite32(0x30u, fSavedGpuHdr[12]);
                    fPci->configWrite32(0x3Cu, fSavedGpuHdr[15]);
                }
                fPci->configWrite16(kIOPCIConfigCommand, static_cast<UInt16>(fSavedGpuCmd | 0x0006u));
                touchedPci = true;
            }
            /* Restore PCIe MSI capability if BARs reset OR MSI Enable/Addr/Data drifted across deep S0i3 */
            if (fSavedGpuMsiCap && restoreGpuMsiCap(fPci, fSavedGpuMsiCap, fSavedGpuMsi, barLost)) {
                touchedPci = true;
            }
            if (touchedPci) {
                IOSleep(5);
                wf |= 0x40u;
            }
        }

        /* Verify PCIe MEM_EN & BAR5 decode are live before touching ANY BAR5 MMIO register */
        bool pciDecodeOk = !fPci;
        if (fPci) {
            const uint16_t cmdNow = fPci->configRead16(kIOPCIConfigCommand);
            const uint32_t bar5Now = fPci->configRead32(0x24u);
            pciDecodeOk = (cmdNow != 0xFFFFu) && ((cmdNow & 0x0002u) != 0u) &&
                          (bar5Now != 0xFFFFFFFFu) && ((bar5Now & ~0xFu) != 0u);
            if (cmdNow != 0xFFFFu && (cmdNow & 0x0004u) != 0u)
                wf |= 0x02u;
        }
        if (pciDecodeOk && hasMmio()) {
            const uint32_t probe = rreg(ninpia::regs::kMmMcVmFbLocBase);
            mmioOk = (probe != 0u && probe != 0xFFFFFFFFu);
            if (mmioOk) wf |= 0x01u;
        }
        if (mmioOk && fPm) {
            /* Clear fSmuUsed BEFORE first post-wake SMU message so cold RESP==0 skips 10 ms pre-poll */
            fPm->resumeAfterWake();
            uint32_t tresp = 0, tout = 0;
            if (fPm->sendSmuMsg(ninpia::regs::kSmuMsgTest, 0x1234u, &tresp, &tout) == kIOReturnSuccess &&
                tout == 0x1235u) {
                wf |= 0x20u;
            }
        }
        const bool hadVcnOff = fVcnPoweredDown;
        if (fVcnPoweredDown) {
            fVcnPoweredDown = false;
            if (mmioOk && fPm)
                (void)fPm->sendSmuMsg(ninpia::regs::kSmuMsgPowerUpVcn, 0u, nullptr, nullptr);
        }
        if (mmioOk && fPm)
            fPm->dcnS0i3Wake();

        bool rearmIrq = false;
        if (fDeepIdleSleep && fPm && fPm->deepIdleResume && mmioOk && fRings) {
            const uint32_t dbBefore = rreg(ninpia::regs::kNbioDoorbellAperEn);
            if ((dbBefore & 1u) == 0u)
                wreg(ninpia::regs::kNbioDoorbellAperEn, 1u);
            const uint32_t dbAfter = rreg(ninpia::regs::kNbioDoorbellAperEn);
            fPm->telemetry().wakeDb = static_cast<int>(((dbBefore & 0xFFFFu) << 16) | (dbAfter & 0xFFFFu));

            (void)fPm->disallowGfxOffForWake();
            ninpia::kmd::ScopedGfxAwake awake(fPm);

            auto gcAliveNow = [&](uint32_t &g, uint32_t &l) -> bool {
                g = rreg(ninpia::regs::kGcGrbmStatus);
                l = rreg(ninpia::regs::kGcVmL2Cntl);
                return (g != 0u && g != 0xFFFFFFFFu && l != 0xFFFFFFFFu && (l & 1u) != 0u);
            };
            uint32_t grbm = 0u, l2Now = 0u;
            int stage = -1, fenceMask = 0;
            bool gcRestored = false;

            /* Stage 0: fast poll (20 ms) after DisallowGfxOff */
            for (int w = 0; w < 200; w++) {
                if (gcAliveNow(grbm, l2Now)) { stage = 0; break; }
                IODelay(100);
            }
            /* Stage 1: True S0i3 cold GFXOFF -> clock floor + DisallowGfxOff + BAR2 doorbell nudge */
            if (stage < 0) {
                (void)fPm->sendSmuMsg(ninpia::regs::kSmuMsgSetHardMinGfxClk, 800u, nullptr, nullptr);
                (void)fPm->sendSmuMsg(ninpia::regs::kSmuMsgSetSoftMaxGfxClk, 2700u, nullptr, nullptr);
                (void)fPm->disallowGfxOffForWake();
                fRings->nudgeDoorbellsOnWake();
                for (int w = 0; w < 1500; w++) {
                    if (gcAliveNow(grbm, l2Now)) { stage = 1; break; }
                    IODelay(100);
                }
            }
            if (grbm != 0u && grbm != 0xFFFFFFFFu) {
                gcRestored = fPm->gcS0i3RestoreIfReset();
                if (stage < 0 && gcAliveNow(grbm, l2Now))
                    stage = 1;
            }
            if (fRings->probeQueueWake(ninpia::kmd::RingScheduler::kQueueGfx, (stage < 0) ? 250 : 150))
                fenceMask |= 1;
            if (stage < 0 && gcAliveNow(grbm, l2Now))
                stage = 2;
            /* Always run gcS0i3RestoreIfReset() on Stage 2 wakes too (once GFX probe brings GC alive) */
            if (!gcRestored && grbm != 0u && grbm != 0xFFFFFFFFu) {
                if (fPm->gcS0i3RestoreIfReset()) gcRestored = true;
            }
            if ((fenceMask & 1) == 0 && grbm != 0u && grbm != 0xFFFFFFFFu) {
                if (fRings->probeQueueWake(ninpia::kmd::RingScheduler::kQueueGfx, 150))
                    fenceMask |= 1;
                if (stage < 0 && gcAliveNow(grbm, l2Now))
                    stage = 2;
            }
            if (stage >= 0 && fRings->probeQueueWake(ninpia::kmd::RingScheduler::kQueueCompute, 100))
                fenceMask |= 2;

            if (!gcAliveNow(grbm, l2Now) && (stage >= 0 || fenceMask != 0)) {
                /* Guard against transient GFXOFF re-entry right after queue probe */
                (void)fPm->disallowGfxOffForWake();
                fRings->nudgeDoorbellsOnWake();
                for (int w = 0; w < 200; w++) {
                    if (gcAliveNow(grbm, l2Now)) break;
                    IODelay(100);
                }
            }
            const uint32_t fbBase = rreg(ninpia::regs::kMmMcVmFbLocBase) & 0x00FFFFFFu;
            if (grbm != 0u && grbm != 0xFFFFFFFFu && l2Now != 0xFFFFFFFFu && (l2Now & 1u) != 0u)
                wf |= 0x04u;
            if (fbBase == static_cast<uint32_t>(fFbMcBase >> 24))
                wf |= 0x08u;
            const bool alive = ((wf & 0x0Cu) == 0x0Cu) && fRings->gcReady();
            if (alive) wf |= 0x10u;

            auto &t = fPm->telemetry();
            t.wakeFlags = static_cast<int>(wf);
            t.wakeStage = stage;
            t.wakeFenceOk = fenceMask;
            t.wakeGrbm = static_cast<int>(grbm);
            t.wakeL2 = static_cast<int>(l2Now);
            t.wakeGbAddr = static_cast<int>(rreg(ninpia::regs::kGcGbAddrConfig));

            /* Detect wiped VCN / MMHUB hardware even if pmVcnS0i3 == 0 (never falsely tear down DPG-idle 0x105!) */
            bool vcnLost = hadVcnOff;
            if (!vcnLost && fRings->vcnReady()) {
                const uint32_t vps = rreg(ninpia::regs::kVcnPowerStatus);
                const uint32_t vrb = rreg(ninpia::regs::kVcnRbBaseLo);
                if (ninpia::kmd::isVcnLostOnWake(vps, vrb)) {
                    (void)fRings->adoptVcnRing(false);
                    vcnLost = true;
                }
            }
            if (!vcnLost && fVm && fVm->mmhubEnabled() &&
                (rreg(ninpia::regs::kMmVmL2Cntl) & 1u) == 0u) {
                vcnLost = true;
            }

            uint32_t rebound = 0u;
            if (alive && fVm) {
                if (rreg(ninpia::regs::kGcVmInvEng0StartLo) != 0xFFFFFFFFu ||
                    rreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * 1u) != 0xFFFFFFFFu ||
                    rreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * 17u) != 0xFFFFFFFFu) {
                    for (uint32_t e = 0; e < 18u; e++) {
                        wreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * e, 0xFFFFFFFFu);
                        wreg(ninpia::regs::kGcVmInvEng0StartLo + 2u * e + 1u, 0x0000001Fu);
                    }
                }
                fVm->enableFaultDefaultPage(/*allowDuringWake=*/true);
                /* Unconditionally ensure CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE (0x8000) is armed
                 * on every wake so a UTCL1 fault can never permanently halt the GFX Command Processor. */
                const uint32_t cpDbgNow = rreg(ninpia::regs::kGcCpDebug);
                if (ninpia::kmd::needsCpDebugHaltDisable(cpDbgNow))
                    wreg(ninpia::regs::kGcCpDebug, cpDbgNow | ninpia::regs::kGcCpDebugUtcl1HaltDis);
                /* Unconditionally reprogram every active GFX VMID 8..15 (BASE/START/END/CNTL=0x01FFFE07)
                 * and reset Compute MEC seenClient/seenGen so first post-wake submit runs in-ring ENG1 flush. */
                rebound = fVm->rebindActiveGfxVmidsAfterWake(vcnLost, /*forceRebind=*/true);
                fRings->resetVmSeenOnWake();
                t.deepIdleWakes++;
                rearmIrq = fHadIrqBeforeSleep;
                IOLog("NinpiaKMD: S0i3 wake alive (stage=%d fence=0x%x grbm=0x%08x l2=0x%08x cpdbg=0x%08x flt=0x%08x wf=0x%02x rest=%d reb=%u)\n",
                      stage, fenceMask, grbm, l2Now, rreg(ninpia::regs::kGcCpDebug),
                      rreg(ninpia::regs::kGcVmL2ProtFaultStatus), wf, gcRestored ? 1 : 0, rebound);
            } else if (fVm) {
                fVm->invalidateAllVmids();
                fRings->resetQueuesOnColdReset();
                IOLog("NinpiaKMD: S0i3 wake cold GPU reset (stage=%d fence=0x%x grbm=0x%08x l2=0x%08x wf=0x%02x)\n",
                      stage, fenceMask, grbm, l2Now, wf);
            }
        } else if (fPm) {
            fPm->telemetry().wakeFlags = static_cast<int>(wf);
            fPm->telemetry().deepIdleWakes++;
            if (mmioOk && fRings && fRings->gcReady())
                rearmIrq = fHadIrqBeforeSleep;
        }

        /* Re-arm IH hardware BEFORE unblocking Metal submits / PM timers */
        if (rearmIrq && fRings)
            fRings->rearmIrqOnWake();

        fDeepIdleSleep = false;
        __atomic_store_n(&fSleeping, false, __ATOMIC_RELEASE);
        __atomic_store_n(&fSuspended, false, __ATOMIC_RELEASE);
        if (fPci)
            fPci->setProperty("ninpia-gpu-sleeping", kOSBooleanFalse);
        if (fRings)
            fRings->notifyResumeWaiters();
        if (fPm)
            fPm->unpauseAfterWake();
    }
    return kIOPMAckImplied;
}

IOReturn NinpiaKMD::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler) {
    if (type != NINPIA_UC_TYPE)
        return kIOReturnBadArgument;
    NinpiaKmdUserClient *uc = OSTypeAlloc(NinpiaKmdUserClient);
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties) ||
        !uc->attach(this) || !uc->start(this)) {
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

int NinpiaKMD::openProxyUserClient(void *owningTask, void **outUserClient) {
    if (!owningTask || !outUserClient)
        return kIOReturnBadArgument;
    *outUserClient = nullptr;
    NinpiaKMD *kmd = instance();
    if (!kmd || kmd->isInactive())
        return kIOReturnNotReady;
    NinpiaKmdUserClient *uc = OSTypeAlloc(NinpiaKmdUserClient);
    if (!uc)
        return kIOReturnNoMemory;
    if (!uc->initForProxy(static_cast<task_t>(owningTask)) ||
        !uc->attach(kmd) || !uc->start(kmd)) {
        if (uc->getProvider() == kmd)
            uc->detach(kmd);
        uc->release();
        return kIOReturnError;
    }
    *outUserClient = uc;
    return kIOReturnSuccess;
}

int NinpiaKMD::registerHwVblCallback(NinpiaHwVblFn cb, int queryOnly) {
    NinpiaKMD *kmd = instance();
    if (!kmd || kmd->isInactive() || !kmd->rings())
        return -1;
    return kmd->rings()->registerHwVblCallback(cb, queryOnly != 0);
}

int NinpiaKMD::controlHwVblIrq(uint32_t head, int enable) {
    NinpiaKMD *kmd = instance();
    if (!kmd || kmd->isInactive() || !kmd->rings())
        return -1;
    return kmd->rings()->setDcnVblIrqEnabled(head, enable != 0);
}
