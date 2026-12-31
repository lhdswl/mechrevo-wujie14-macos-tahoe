/*
 * NinpiaCppcEngine.hpp — Clean-room AMD CPPC MSR controller embedded in NinpiaS0ix.kext.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 *
 * Replaces standalone CPPC kext completely: exposes debug.ninpia_cppc_* sysctls
 * for autonomous CPPC enable, per-core EPP/min/max updates, CPB boost control,
 * and APERF/MPERF effective clock snapshots.
 */
#ifndef NINPIA_CPPC_ENGINE_HPP
#define NINPIA_CPPC_ENGINE_HPP

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include "NinpiaCppcPolicy.h"

extern "C" {
void mp_rendezvous_no_intrs(void (*action)(void *), void *arg);
int cpu_number(void);
}

namespace ninpia::cppc {

static constexpr int kMaxCpus = 64;

struct CpuSample {
    uint64_t cap1, en, req, hwcr, pstat, aperf, mperf, tsc;
    int valid;
};

struct WriteTask {
    int op;          /* 1=enable, 2=apply_req, 3=boost */
    int reqMax;
    int reqMin;
    int reqEpp;
    int boostEn;
};

static uint32_t gMsrMperf = NINPIA_MSR_MPERF_RW;
static uint32_t gMsrAperf = NINPIA_MSR_APERF_RW;
static int gSupported = 0;
static int gEnabled = 0;
static int gEpp = -1;
static int gMin = -1;
static int gMax = -1;
static int gApplied = 0;
static IOLock *gLock = nullptr;
static CpuSample gSnapA[kMaxCpus];
static CpuSample gSnapB[kMaxCpus];
static char gStatCache[256] = {};
static uint64_t gStatCacheAbs = 0ull;
static bool gRegistered = false;
using IsSleepingFn = bool (*)();
using PostApplyFn  = void (*)();
static IsSleepingFn gIsSleepingFn = nullptr;
static PostApplyFn  gPostApplyFn  = nullptr;

static inline uint64_t rdmsr64(uint32_t msr) {
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static inline void wrmsr64(uint32_t msr, uint64_t val) {
    __asm__ __volatile__("wrmsr" :: "c"(msr),
                         "a"(static_cast<uint32_t>(val)),
                         "d"(static_cast<uint32_t>(val >> 32)));
}

static inline uint64_t rdtsc64() {
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static inline void cpuidLeaf(uint32_t leaf, uint32_t regs[4]) {
    __asm__ __volatile__("cpuid"
                         : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3])
                         : "a"(leaf), "c"(0));
}

static void onSnapCpu(void *ctx) {
    CpuSample *arr = static_cast<CpuSample *>(ctx);
    const int c = cpu_number();
    if (c < 0 || c >= kMaxCpus)
        return;
    CpuSample &s = arr[c];
    s.tsc   = rdtsc64();
    s.aperf = rdmsr64(gMsrAperf);
    s.mperf = rdmsr64(gMsrMperf);
    s.cap1  = rdmsr64(NINPIA_MSR_CPPC_CAP1);
    s.en    = rdmsr64(NINPIA_MSR_CPPC_ENABLE);
    s.req   = rdmsr64(NINPIA_MSR_CPPC_REQ);
    s.hwcr  = rdmsr64(NINPIA_MSR_HWCR);
    s.pstat = rdmsr64(NINPIA_MSR_PSTATE_STAT);
    s.valid = 1;
}

static void onWriteCpu(void *ctx) {
    const WriteTask *t = static_cast<const WriteTask *>(ctx);
    if (t->op == 1) {
        if ((rdmsr64(NINPIA_MSR_CPPC_ENABLE) & 1ull) == 0ull)
            wrmsr64(NINPIA_MSR_CPPC_ENABLE, 1ull);
        const uint64_t cur = rdmsr64(NINPIA_MSR_CPPC_REQ);
        const uint64_t cap1 = rdmsr64(NINPIA_MSR_CPPC_CAP1);
        const uint64_t next = ninpia_cppc_build_initial_req(cur, cap1);
        if (next != cur)
            wrmsr64(NINPIA_MSR_CPPC_REQ, next);
    } else if (t->op == 2) {
        const uint64_t cur = rdmsr64(NINPIA_MSR_CPPC_REQ);
        const uint64_t cap1 = rdmsr64(NINPIA_MSR_CPPC_CAP1);
        const uint64_t next = ninpia_cppc_apply_req(cur, cap1, t->reqMax, t->reqMin, t->reqEpp);
        wrmsr64(NINPIA_MSR_CPPC_REQ, next);
    } else if (t->op == 3) {
        const uint64_t hwcr = rdmsr64(NINPIA_MSR_HWCR);
        wrmsr64(NINPIA_MSR_HWCR, ninpia_cppc_toggle_boost(hwcr, t->boostEn));
    }
}

static int enableSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    /* Read live hardware MSR so CLPC-enabled CPPC is reflected immediately without stale boot cache */
    const int curVal = gSupported ? (((rdmsr64(NINPIA_MSR_CPPC_ENABLE) & 1ull) != 0ull) ? 1 : 0) : 0;
    int val = curVal;
    gEnabled = val;
    const int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (!gSupported)
        return ENOTSUP;
    if (val != 1)
        return EINVAL;
    if (curVal == 1 && gEnabled == 1)
        return 0;
    if (gIsSleepingFn && gIsSleepingFn())
        return EBUSY;
    if (gLock) IOLockLock(gLock);
    WriteTask t = {1, -1, -1, -1, 1};
    mp_rendezvous_no_intrs(onWriteCpu, &t);
    gEnabled = 1;
    if (gLock) IOLockUnlock(gLock);
    if (gPostApplyFn) gPostApplyFn();
    return 0;
}

static int applySysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gApplied;
    const int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (!gSupported)
        return ENOTSUP;
    if (val != 1)
        return EINVAL;
    if (gIsSleepingFn && gIsSleepingFn())
        return EBUSY;
    if (gLock) IOLockLock(gLock);
    WriteTask t = {2, gMax, gMin, gEpp, 1};
    mp_rendezvous_no_intrs(onWriteCpu, &t);
    gApplied++;
    if (gLock) IOLockUnlock(gLock);
    if (gPostApplyFn) gPostApplyFn();
    return 0;
}

static int boostSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const int orig = ((rdmsr64(NINPIA_MSR_HWCR) & NINPIA_HWCR_CPB_DIS_BIT) == 0ull) ? 1 : 0;
    int cur = orig;
    const int err = sysctl_handle_int(oidp, &cur, 0, req);
    if (err || !req->newptr)
        return err;
    if (cur != 0 && cur != 1)
        return EINVAL;
    if (cur == orig)
        return 0;
    if (gIsSleepingFn && gIsSleepingFn())
        return EBUSY;
    if (gLock) IOLockLock(gLock);
    WriteTask t = {3, -1, -1, -1, cur};
    mp_rendezvous_no_intrs(onWriteCpu, &t);
    if (gLock) IOLockUnlock(gLock);
    return 0;
}

static int statSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    /* Size-probe calls (oldptr == NULL) MUST NOT trigger all-core cli IPIs or 100ms sleep! */
    if (!req->oldptr) {
        static const char kProbeStub[256] = {};
        return SYSCTL_OUT(req, kProbeStub, sizeof(kProbeStub));
    }
    char buf[256];
    if (!gSupported) {
        snprintf(buf, sizeof(buf), "supported=0");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }
    if (gIsSleepingFn && gIsSleepingFn()) {
        snprintf(buf, sizeof(buf), "sleeping=1");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }

    uint64_t ttlAbs = 0ull;
    nanoseconds_to_absolutetime(2000000000ull, &ttlAbs); /* 2s snapshot cache TTL */
    const uint64_t nowAbs = mach_absolute_time();

    if (gLock) IOLockLock(gLock);
    if (gStatCache[0] != '\0' && gStatCacheAbs != 0ull && (nowAbs - gStatCacheAbs) < ttlAbs) {
        memcpy(buf, gStatCache, sizeof(buf));
        if (gLock) IOLockUnlock(gLock);
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }
    bzero(gSnapA, sizeof(gSnapA));
    bzero(gSnapB, sizeof(gSnapB));
    mp_rendezvous_no_intrs(onSnapCpu, gSnapA);
    IOSleep(100);
    mp_rendezvous_no_intrs(onSnapCpu, gSnapB);

    int pos = 0;
    int ncpu = 0;
    uint32_t maxEff = 0;
    uint64_t c0Req = 0, c0Cap = 0, c0En = 0, c0Hwcr = 0;
    for (int i = 0; i < kMaxCpus; i++) {
        if (!gSnapA[i].valid || !gSnapB[i].valid)
            continue;
        if (ncpu == 0) {
            c0Req = gSnapB[i].req;
            c0Cap = gSnapB[i].cap1;
            c0En  = gSnapB[i].en;
            c0Hwcr = gSnapB[i].hwcr;
        }
        ncpu++;
        const uint64_t dtsc = gSnapB[i].tsc - gSnapA[i].tsc;
        const uint32_t tscMhz = static_cast<uint32_t>(dtsc / 100000ull);
        const uint32_t eff = ninpia_cppc_eff_mhz(gSnapB[i].aperf - gSnapA[i].aperf,
                                                 gSnapB[i].mperf - gSnapA[i].mperf,
                                                 tscMhz);
        if (eff > maxEff) maxEff = eff;
    }

    const NinpiaCppcCapFields cf = ninpia_cppc_decode_cap1(c0Cap);
    const int boostOn = ((c0Hwcr & NINPIA_HWCR_CPB_DIS_BIT) == 0ull) ? 1 : 0;
    pos = snprintf(buf, sizeof(buf),
                   "sup=%d en=%u cpus=%d boost=%d cap=%u/%u/%u/%u req=max:%u,min:%u,epp:%u peak_mhz=%u",
                   gSupported, static_cast<unsigned>(c0En & 1ull), ncpu, boostOn,
                   cf.highest, cf.nominal, cf.lowest_nonlinear, cf.lowest,
                   static_cast<unsigned>(c0Req & 0xFFu),
                   static_cast<unsigned>((c0Req >> 8) & 0xFFu),
                   static_cast<unsigned>((c0Req >> 24) & 0xFFu),
                   maxEff);
    if (pos < 0) pos = 0;
    if (pos >= static_cast<int>(sizeof(buf))) pos = static_cast<int>(sizeof(buf)) - 1;
    memcpy(gStatCache, buf, static_cast<size_t>(pos) + 1);
    gStatCacheAbs = mach_absolute_time();
    if (gLock) IOLockUnlock(gLock);
    return SYSCTL_OUT(req, buf, static_cast<size_t>(pos) + 1);
}

SYSCTL_INT(_debug, OID_AUTO, ninpia_cppc_supported, CTLFLAG_RD | CTLFLAG_LOCKED, &gSupported, 0,
           "1 if AMD hardware CPPC MSRs are supported");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_cppc_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, enableSysctl, "I", "Write 1 to enable AMD CPPC across all CPUs");
SYSCTL_INT(_debug, OID_AUTO, ninpia_cppc_epp, CTLFLAG_RW | CTLFLAG_LOCKED, &gEpp, 0,
           "CPPC EPP value (0..255, -1 keep)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_cppc_min, CTLFLAG_RW | CTLFLAG_LOCKED, &gMin, 0,
           "CPPC min perf (0=core lowest_nonlinear, 1..255, -1 keep)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_cppc_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gMax, 0,
           "CPPC max perf (0=core highest, 1..255, -1 keep)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_cppc_apply, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, applySysctl, "I", "Write 1 to apply ninpia_cppc_{epp,min,max} to all CPUs");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_cppc_boost, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, boostSysctl, "I", "Core Performance Boost (1=on, 0=off)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_cppc_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, statSysctl, "A", "AMD CPPC telemetry summary");

static struct sysctl_oid *const kCppcOids[] = {
    &sysctl__debug_ninpia_cppc_supported,
    &sysctl__debug_ninpia_cppc_enable,
    &sysctl__debug_ninpia_cppc_epp,
    &sysctl__debug_ninpia_cppc_min,
    &sysctl__debug_ninpia_cppc_max,
    &sysctl__debug_ninpia_cppc_apply,
    &sysctl__debug_ninpia_cppc_boost,
    &sysctl__debug_ninpia_cppc_stat,
};

static inline void startEngine(IsSleepingFn isSleepingFn = nullptr,
                               PostApplyFn postApplyFn = nullptr) {
    gIsSleepingFn = isSleepingFn;
    gPostApplyFn  = postApplyFn;
    if (!gLock)
        gLock = IOLockAlloc();
    uint32_t r[4] = {};
    cpuidLeaf(0x80000000u, r);
    const uint32_t maxExt = r[0];
    if (maxExt >= 0x80000008u) {
        cpuidLeaf(0x80000008u, r);
        gSupported = ((r[1] & (1u << 27)) != 0u) ? 1 : 0;
    }
    if (maxExt >= 0x80000007u) {
        cpuidLeaf(0x80000007u, r);
        if ((r[3] & (1u << 10)) != 0u) {
            gMsrMperf = NINPIA_MSR_MPERF_RO;
            gMsrAperf = NINPIA_MSR_APERF_RO;
        }
    }
    if (gSupported)
        gEnabled = ((rdmsr64(NINPIA_MSR_CPPC_ENABLE) & 1ull) != 0ull) ? 1 : 0;
    if (!gRegistered) {
        for (struct sysctl_oid *o : kCppcOids)
            sysctl_register_oid(o);
        gRegistered = true;
    }
    IOLog("NinpiaS0ix: embedded CPPC engine ready (supported=%d enabled=%d effFreqRO=%d)\n",
          gSupported, gEnabled, (gMsrAperf == NINPIA_MSR_APERF_RO) ? 1 : 0);
}

static inline void stopEngine() {
    gIsSleepingFn = nullptr;
    gPostApplyFn  = nullptr;
    if (gRegistered) {
        for (struct sysctl_oid *o : kCppcOids)
            sysctl_unregister_oid(o);
        gRegistered = false;
    }
    if (gLock) {
        IOLockFree(gLock);
        gLock = nullptr;
    }
}

} /* namespace ninpia::cppc */

#endif /* NINPIA_CPPC_ENGINE_HPP */
