//
//  PhxBringup.cpp — Phoenix (Radeon 780M, 1002:1900) bring-up kext, step E1.
//
//  Publishes the service the RADV Darwin backend opens (class PhxBringup, user client type 'N48N')
//  and answers ABI v1 selectors 0..8 with the same rules as Mesa's in-process mock kext
//  (src/amd/common/darwin/ac_darwin_mock.c): buffers are kernel/user shared system memory,
//  GPU VA mappings are bookkeeping only, and Submit retires at once without touching the GPU.
//  E1 proves the IOKit transport end to end; E3/E4 put the GPU behind the same calls.
//
//  Boot-arg -phxbringupoff disables it. ReadRegs (MMIO read) is root-only; nothing else touches hardware.
//

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <kern/thread_call.h>
#include <kern/clock.h>

#include "PhxNativeABI.h"
#include "../amd/phx_smu_pm.h"

#define PHX_KEXT_BUILD 70u

// debug.phxbos_flush: how a client's BOs are made coherent around each submission and each completed wait.
// 2 = clflush every line (the bring-up way), 1 = clflushopt (the same lines, pipelined), 0 = none (the GPU maps system
// memory snooped, kPteSysFlags). With clflush, WindowServer spent ~73% of its CPU here and composited ~13 fps; with
// none, 41 fps and no artifacts (2026-10-20), hence the default.
static int gBosFlush = 0;
static volatile SInt64 gBosFlushBytes;
SYSCTL_INT(_debug, OID_AUTO, phxbos_flush, CTLFLAG_RW | CTLFLAG_LOCKED, &gBosFlush, 0,
           "BO cache maintenance per submit/wait: 0 none, 1 clflushopt, 2 clflush");
SYSCTL_QUAD(_debug, OID_AUTO, phxbos_flush_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gBosFlushBytes,
            "bytes of BOs flushed from the CPU caches");
// debug.phx_hang_ms: a queue holding work whose fence has not moved for this long gets the waves of its oldest
// submission's VMID killed (Linux's gfx_v11_0_ring_soft_recovery), and every wave if it still stands half as long
// again; 0 turns it off. One hung app (Geekbench's OpenCL Feature Matching, 2026-10-26) otherwise froze WindowServer
// until its watchdog took the session down; a spinning wave killed this way by hand freed the queue in place.
static int gHangMs = 3000;
static int gHangBurstMs = 50;
static volatile SInt32 gHangKills;
static volatile SInt32 gHangRecovered;
static volatile SInt64 gHangPulses;
static int gHangLastQ = -1;
static int gHangLastOk = 0;
static uint32_t gHangLastVmid = 0;
static uint32_t gHangLastPulses = 0;
static uint64_t gHangLastSeq = 0;
static int phxHangStatSysctl SYSCTL_HANDLER_ARGS;
SYSCTL_INT(_debug, OID_AUTO, phx_hang_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gHangMs, 0,
           "ms without progress before a hung submission's waves are killed (0 off)");
SYSCTL_INT(_debug, OID_AUTO, phx_hang_burst_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gHangBurstMs, 0,
           "max ms per SQ_CMD soft-recovery burst to drain multi-workgroup dispatches (clamped 1..200)");
SYSCTL_INT(_debug, OID_AUTO, phx_hang_kills, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gHangKills, 0,
           "hung submissions whose waves were killed");
SYSCTL_PROC(_debug, OID_AUTO, phx_hang_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, phxHangStatSysctl, "A",
            "GPU hang soft-recovery diagnostics (never wakes GFXOFF)");
// VCN 4.0.2 (video decode). debug.phxvcn=1 adopts the VCN0 unified ring a user-space bring-up left running (ring and
// fence in VRAM: the fence page follows the 4 KiB ring), 2 runs a ring test from the kext, 0 forgets the ring.
// debug.phxmmvm=1 turns MMHUB VM translation on with the values Linux programs on this chip (the firmware leaves MMHUB
// physical-only, MX_L1_TLB_CNTL 0x501), so that VCN can reach a client's virtual addresses: contexts 8..15 get the same
// page-table roots as the GC hub when vmBind lends a VMID. 0 puts the firmware values back. Ported from Vermilion's
// phx_vcn_mmhub.cpp (MIT); MMHUB 3.0.1 has the register offsets of MMHUB 3.0.0, VCN 4.0.2 those of VCN 4.0.0.
class PhxBringup;
static PhxBringup *gPhx;
static constexpr uint32_t kVcnPowerStatus = 0x7e02, kVcnStatus = 0x7f43, kVcnRbBaseLo = 0x7eea, kVcnRbBaseHi = 0x7eeb,
                          kVcnRbSize = 0x7eec, kVcnRbEnable = 0x7e85, kVcnRbRptr = 0x7eac, kVcnRbWptr = 0x7ead;
static constexpr uint32_t kVcnRingDw = 0x400;
static constexpr uint32_t kMmL2Cntl = 0x1A700, kMmL2Cntl2 = 0x1A701, kMmL2Cntl3 = 0x1A702, kMmL2Status = 0x1A703,
                          kMmFaultCntl2 = 0x1A709, kMmFaultStatus = 0x1A70C, kMmFaultAddrLo = 0x1A70D, kMmFaultAddrHi = 0x1A70E,
                          kMmFaultDefLo = 0x1A70F, kMmFaultDefHi = 0x1A710, kMmIdApLowLo = 0x1A712, kMmL2Cntl4 = 0x1A718,
                          kMmBankSel = 0x1A71B, kMmL2Cntl5 = 0x1A71E, kMmCtx0Cntl = 0x1A740, kMmEng0Sem = 0x1A751,
                          kMmEng17Sem = 0x1A762, kMmEng17Req = 0x1A774, kMmEng17Ack = 0x1A786, kMmEng0RangeLo = 0x1A787,
                          kMmCtx0BaseLo = 0x1A7AB, kMmCtx0StartLo = 0x1A7CB, kMmCtx0EndLo = 0x1A7EB, kMmSysapDefLsb = 0x1A8D8,
                          kMmSysapDefMsb = 0x1A8D9, kMmMxL1TlbCntl = 0x1A8F3;
static int gVcnOn = 0, gMmvmOn = 0;
static uint32_t gVcnWptr, gVcnTestsOk, gVcnTestsFail, gVcnLastUs, gVcnLastErr;
static IOLock *gVcnLock;
static uint32_t gMmvmSaved[10], gMmvmBad, gMmvmFlushTimeouts, gMmvmFlushMaxUs, gMmvmFlushes;
static uint32_t gMmvmFlushSkipped;
// debug.phx_mmflush_all=1: MMHUB is invalidated with every GC invalidation again (builds 38 to 45)
static int gMmFlushAll = 0;
SYSCTL_INT(_debug, OID_AUTO, phx_mmflush_all, CTLFLAG_RW | CTLFLAG_LOCKED, &gMmFlushAll, 0,
           "1: invalidate MMHUB for every context, not only those VCN has run in");
static IOBufferMemoryDescriptor *gMmDummy;
static volatile SInt64 gVcnSubmits;
static uint64_t gVcnSubAbs[64];                     // when each VCN ring entry was queued
static volatile SInt32 gVcnStuck, gVcnStuckCount;   // a VCN job older than 2 s: it stops holding the GFX waits back
// A VCN submission whose fence never appeared although the ring went idle (RPTR == WPTR): seen twice on 2026-11-25
// about a minute into an AV1 stream. The queue is then taken as finished up to gVcnForced, so the client's wait ends
// and decoding goes on, instead of the queue being marked stuck for good.
static uint64_t gVcnForced, gVcnLostSeq;
static uint32_t gVcnLostFence, gVcnLostFences, gVcnLostAgeMs;
static uint32_t gVcnMaxPendMs;   // the longest a VCN submission was seen unfinished
// debug.phx_faultdef (default 1): when the gfx queue is adopted, the GFX hub gets what Linux gives it
// (gfxhub_v3_0_3_init_system_aperture_regs + set_fault_enable_default): a wired, zeroed 4 KiB system page as
// GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR and the eleven *_ENABLE_DEFAULT bits. The bring-up leaves FAULT_CNTL at 0x2:
// an access that faults in a user VMID is then redirected nowhere and never completes, which stops the whole GFX
// engine (2026-11-25: one client's unmapped IB froze WindowServer behind it; Vermilion b126 saw the same on Navi 31).
// debug.phx_gcfault_stat shows the registers and the last fault.
static constexpr uint32_t kRegFaultCntl = 0x2824, kRegFaultStatus = 0x2828, kRegFaultAddrLo = 0x2829, kRegFaultAddrHi = 0x282A,
                          kRegFaultDefLo = 0x282B, kRegFaultDefHi = 0x282C;
static constexpr uint32_t kFaultEnableDefault = 0x00001FFCu;
static int gFaultDef = 1;
// debug.phx_wait_us: how long a WAITSEQ sleeps between two looks at the fences (0 = spin, the old first millisecond)
static int gWaitUs = 250;
static IOLock *gWaitLock;
static char gWaitEvent;
SYSCTL_INT(_debug, OID_AUTO, phx_wait_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gWaitUs, 0,
           "microseconds a fence wait sleeps between polls (0: spin 50 us at a time)");
// AMD OSSSYS IH v6.0 + GC 11.0.1 CP EOP hardware MSI fence interrupt (opt-in: 0 = polling, 1 = MSI wakeup)
static int gIrqFence = 0;
static int gIrqFallbackUs = 4000;
static volatile uint64_t gIrqEpoch = 0;
static volatile SInt64 gIrqCount = 0, gIrqIvs = 0, gIrqWakes = 0, gIrqFallbacks = 0, gIrqOverflows = 0, gIrqRecovers = 0;
static volatile uint32_t gIrqLastIv0 = 0;
static int phxIrqFenceSysctl SYSCTL_HANDLER_ARGS;
static int phxIrqStatSysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phx_irq_fence, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, phxIrqFenceSysctl, "I",
            "1 = OSSSYS IH v6.0 + GC CP EOP MSI fence wakeup (zero polling spin), 0 = polling");
SYSCTL_INT(_debug, OID_AUTO, phx_irq_fallback_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gIrqFallbackUs, 0,
           "bounded IRQ wait fallback sleep in microseconds (clamped 250..50000)");
SYSCTL_PROC(_debug, OID_AUTO, phx_irq_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, phxIrqStatSysctl, "A",
            "OSSSYS IH v6.0 MSI fence interrupt diagnostics (never wakes GFXOFF)");
// GC TLB invalidation (engine 17): how often the ack bit was already set when the request was written, how often it
// did not come within the bound, and the longest wait
static volatile SInt32 gInvCount, gInvStaleAck, gInvTimeouts, gRingFlushes, gGfxRingFlushes;
static volatile SInt32 gRingWaits, gRingTimeouts, gVmidWaits, gVmidTimeouts;
// debug.phx_ringflush (default 1): compute submissions flush their VMID in the ring when its tables changed
static int gRingFlush = 1;
SYSCTL_INT(_debug, OID_AUTO, phx_ringflush, CTLFLAG_RW | CTLFLAG_LOCKED, &gRingFlush, 0,
           "1: in-ring VM flush on the compute queue (gfx_v11_0_ring_emit_vm_flush)");
// debug.phx_gfx_ringflush (default 7): GFX ring in-ring VM flush bitmask (matches Linux amdgpu_vm_flush + emit_mem_sync):
//   bit 0 (1): WRITE_DATA(PFP|WR_CONFIRM) CTX_BASE + WAIT_REG_MEM(PFP, ENG0) + PACKET3_PFP_SYNC_ME
//   bit 1 (2): preceding pipeline_sync (WAIT_REG_MEM on GFX fence) when prior submission still in-flight
//   bit 2 (4): trailing ACQUIRE_MEM (GCR 0xc3b1) cache flush/invalidate on GFX VM flush
static int gGfxRingFlush = 7;
SYSCTL_INT(_debug, OID_AUTO, phx_gfx_ringflush, CTLFLAG_RW | CTLFLAG_LOCKED, &gGfxRingFlush, 0,
           "GFX in-ring VM flush mask: 1=ENG0+PFP_SYNC_ME 2=pipeline_sync 4=ACQUIRE_MEM");
// debug.phx_compute_acquire (default 1, upstream PR #32): emit 8-dword GFX11 MEC ACQUIRE_MEM before compute IBs
static int gComputeAcquire = 1;
SYSCTL_INT(_debug, OID_AUTO, phx_compute_acquire, CTLFLAG_RW | CTLFLAG_LOCKED, &gComputeAcquire, 0,
           "1: emit GFX11 ACQUIRE_MEM (GCR 0xc3b1) before compute INDIRECT_BUFFER packets");
static uint32_t gInvMaxUs;
static IOBufferMemoryDescriptor *gFaultPage;
static uint32_t gFaultDefApplied;
SYSCTL_INT(_debug, OID_AUTO, phx_faultdef, CTLFLAG_RW | CTLFLAG_LOCKED, &gFaultDef, 0,
           "1: give the GFX hub a protection-fault default page when the gfx queue is adopted");
// debug.phx_vmwalk: the kext's own page-table walk for (debug.phx_vmwalk_vmid, debug.phx_vmwalk_va), next to what the
// hub has for that VMID: tells a missing mapping (software) from a translation the hardware does not see
static int gWalkVmid = 0;
static SInt64 gWalkVa = 0;
SYSCTL_INT(_debug, OID_AUTO, phx_vmwalk_vmid, CTLFLAG_RW | CTLFLAG_LOCKED, &gWalkVmid, 0, "hardware VMID for debug.phx_vmwalk");
SYSCTL_QUAD(_debug, OID_AUTO, phx_vmwalk_va, CTLFLAG_RW | CTLFLAG_LOCKED, &gWalkVa, "GPU VA for debug.phx_vmwalk");
static int phxVmWalkSysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phx_vmwalk, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, phxVmWalkSysctl, "A",
            "page-table walk of debug.phx_vmwalk_va in the context bound to debug.phx_vmwalk_vmid");
static int phxGcFaultStatSysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phx_gcfault_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, phxGcFaultStatSysctl, "A",
            "GFX hub protection fault registers");
static int phxVcnSysctl SYSCTL_HANDLER_ARGS;
static int phxVcnStatSysctl SYSCTL_HANDLER_ARGS;
static int phxMmvmSysctl SYSCTL_HANDLER_ARGS;
static int phxMmvmStatSysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phxvcn, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, phxVcnSysctl, "I",
            "1 adopts the VCN0 ring a user-space bring-up left running, 2 runs a ring test, 0 forgets it");
SYSCTL_PROC(_debug, OID_AUTO, phxvcn_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, phxVcnStatSysctl, "A",
            "VCN0 ring state");
SYSCTL_PROC(_debug, OID_AUTO, phxmmvm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, phxMmvmSysctl, "I",
            "1 turns MMHUB VM translation on for VCN, 0 restores the firmware's physical-only mode");
SYSCTL_PROC(_debug, OID_AUTO, phxmmvm_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, phxMmvmStatSysctl, "A",
            "MMHUB VM state (never reads the semaphore registers)");
// debug.phx_pm_*: SMU 13.0.4 power management. Every phx_pm_ms the SMU copies its metrics table (SmuMetrics_t) into
// one VRAM page (Linux smu_cmn_update_table) and the values below are refreshed. phx_pm_mode picks the GFX clock policy:
// 0 = leave the PMFW defaults (telemetry only), 1 = auto (Linux AMD_DPM_FORCED_LEVEL_AUTO: HardMin = min, SoftMax = max,
// the PMFW scales inside), 2 = governor (the kext moves SoftMax with the GFX load, for PMFWs that do not scale on their
// own). phx_pm_gfx_max lowers the ceiling (MHz, 0 = the PMFW's DPM table). The floor is always the PMFW's own minimum:
// a HardMin above it keeps the PMFW from pulling GFXCLK down when the package reaches its PPT/TDC limits, and on battery
// the EC then cut the power (ACEMAGIC RX16, 2026-11-12: twice, HardMin 2600 under GPU load, ThrottlerStatus
// FPPT|SPPT|TDC_VDD, package peaks ~60 W; the same load with the PMFW's own choice ran through).
static int gPmMs = 250;
static int gPmMode = 0;
static int gPmGfxMax = 0;
static int gPmUp = 70;          // governor: GFX busy % that goes straight to the top of the range
static int gPmTarget = 50;      // governor: busy % a lower cap is sized for (cap = cap * busy / target)
static int gPmStepDown = 300;   // governor: MHz the cap may fall per tick
// debug.phx_pm_gfxoff: GFXOFF as Linux does it on GC 11.0.1 (gfx_v11_0_set_powergating_state): RLC_PG_CNTL
// GFX_POWER_GATING_ENABLE + RLC_PG_DELAY_3 inside RLC safe mode, then SMU AllowGfxOff; the PMFW powers GFX down when it
// idles and back up on a doorbell. Every GC register access of this kext (VM context binding, TLB invalidation, wave
// kill, register reads) runs between DisallowGfxOff and a delayed AllowGfxOff (Linux amdgpu_gfx_off_ctrl).
static int gPmGfxoff = 0;
static int gPmGfxoffDelayMs = 100;
static int gPmCg = 0;
static int gDeepIdleResume = 1;
static int gPmDcnS0i3 = 0;
static int gPmVcnS0i3 = 0;
static int gWakeCmos = 0;
static inline uint64_t phxIrqSaveDisable() {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void phxIrqRestore(uint64_t flags) {
    if (flags & 0x200ull)
        __asm__ volatile("sti" ::: "memory");
}
static inline void phxCmosWrite(uint8_t idx, uint8_t val) {
    const uint64_t irq = phxIrqSaveDisable();
    if (idx & 0x80u) {
        __asm__ volatile("outb %0, %1" :: "a"(idx), "Nd"(static_cast<uint16_t>(0x72u)));
        __asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(static_cast<uint16_t>(0x73u)));
    } else {
        __asm__ volatile("outb %0, %1" :: "a"(idx), "Nd"(static_cast<uint16_t>(0x70u)));
        __asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(static_cast<uint16_t>(0x71u)));
    }
    phxIrqRestore(irq);
}
static inline void phxWakeTrace(uint8_t code) {
    if (gWakeCmos >= 0x38 && gWakeCmos <= 0xFF)
        phxCmosWrite(static_cast<uint8_t>(gWakeCmos), code);
}
static inline uint8_t phxCmosRead(uint8_t idx) {
    uint8_t val = 0;
    const uint64_t irq = phxIrqSaveDisable();
    if (idx & 0x80u) {
        __asm__ volatile("outb %0, %1" :: "a"(idx), "Nd"(static_cast<uint16_t>(0x72u)));
        __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(static_cast<uint16_t>(0x73u)));
    } else {
        __asm__ volatile("outb %0, %1" :: "a"(idx), "Nd"(static_cast<uint16_t>(0x70u)));
        __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(static_cast<uint16_t>(0x71u)));
    }
    phxIrqRestore(irq);
    return val;
}
static inline void phxWakeAux(uint8_t val) {
    if (gWakeCmos >= 0x39 && gWakeCmos <= 0xFF)
        phxCmosWrite(static_cast<uint8_t>(gWakeCmos - 1), val);
}
static inline void phxWakeOff(uint8_t back, uint8_t val) {
    if (gWakeCmos >= static_cast<int>(0x38u + back) && gWakeCmos <= 0xFF)
        phxCmosWrite(static_cast<uint8_t>(gWakeCmos - back), val);
}
static char gPrevWakeDiag[128] = "init";
static struct {
    int state;                  // 0 not started, 1 running, -1 not SMU 13.0.4, -2 no VRAM window, -3 driver table refused, -4 gave up
    int dpmMin, dpmMax;         // the PMFW's GFX range (DpmClocks_t MinGfxClk / MaxGfxClk)
    int gfxclk, gfxclkAvg, busy, busyAvg, fclkAvg, socclk, memclk;
    int socketMw, socketMwAvg, coreMwAvg, apuMw, vddMw, socMw;
    int gfxTemp, socTemp, throttler, c0;
    int hardMin, softMax;       // what the kext last sent (0 = nothing)
    int updates, errors, vramWasZero;
    int gfxoffState;            // 0 off, 1 GFX may power down (AllowGfxOff sent), 2 held on by a register access
    int gfxWakes, gfxAllows;    // DisallowGfxOff / AllowGfxOff messages sent
    int cgState, cgApplies;     // MGCG / CGCG / CGLS clock gating state
    int deepIdleWakes;          // S0 Deep Idle fast wakes (GPU stayed alive)
    int lastSleepType;          // last IOPMSystemSleepType observed in setPowerState(0)
    int vbiosSmuVer;            // DCN/VBIOS SMU mailbox (C2PMSG_67/83/91) GetSmuVersion
    int dcnS0i3Rc;              // last DCN S0i3 VBIOS SMU response status
    int wakeFlags;              // packed S0i3 GPU wake liveness flags (same layout as CMOS 0x7E)
    int gcS0i3Restores;         // True S0i3 (VDD=0) GFXHUB/CP hardware state restores before queue resume
    int vmidDrops;              // Hardware VMID 8..15 bindings invalidated across sleep/wake
    int wakeGrbm;               // GRBM_STATUS (0x2004) observed in setPowerState(1)
    int wakeL2;                 // GCVM_L2_CNTL (0x281C) observed in setPowerState(1)
    int wakeGbAddr;             // GB_ADDR_CONFIG (0x263E) observed in setPowerState(1)
    int wakeDb;                 // BIF_DOORBELL_APER_EN (0xDE0) (before<<16)|after in setPowerState(1)
    int wakeStage;              // S0i3 GC wake stage: 0=immediate, 1=db-same-wptr, 2=db-release-mem, -1=still-zero
    int wakeFenceOk;            // 1 if Stage-2 RELEASE_MEM fence retired on gq[1] inside setPowerState(1)
} gPm;
SYSCTL_INT(_debug, OID_AUTO, phx_pm_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmMs, 0, "SMU metrics period, ms (0 off)");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_mode, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmMode, 0,
           "GFX clock policy: 0 PMFW defaults, 1 auto range, 2 kext governor");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_gfx_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmGfxMax, 0, "GFX ceiling, MHz (0 DPM table)");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_up, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmUp, 0, "governor: busy % that jumps to max");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_target, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmTarget, 0, "governor: busy % to size the cap for");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_gfxoff, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmGfxoff, 0,
           "GFXOFF: 1 lets the PMFW power GFX down when idle (RLC power gating + AllowGfxOff)");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_gfxoff_delay_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmGfxoffDelayMs, 0,
           "GFXOFF: ms after the last GC register access before AllowGfxOff again");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_cg, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmCg, 0,
           "GFX clock gating (MGCG/CGCG/CGLS): 1 on, 0 off");
SYSCTL_INT(_debug, OID_AUTO, phx_deep_idle_resume, CTLFLAG_RW | CTLFLAG_LOCKED, &gDeepIdleResume, 0,
           "Deep Idle (S0ix): 1 resume live GPU queues directly on wake, 0 treat like S4");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_dcn_s0i3, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmDcnS0i3, 0,
           "DCN 3.1.4 S0i3 bitmask: 0x1=HUBP0 blank 0x2=IdleOpt(0x5) 0x4=+PhyRefOff(0x7) 0x8=Zstates 0x10=Clks0 0x20=OTG0 off");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_vcn_s0i3, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmVcnS0i3, 0,
           "Deep Idle S0i3: 1 sends SMU PowerDownVcn(0x06) on sleep and PowerUpVcn(0x07) on wake");
SYSCTL_INT(_debug, OID_AUTO, phx_wake_cmos, CTLFLAG_RW | CTLFLAG_LOCKED, &gWakeCmos, 0,
           "CMOS byte index (0x38..0xFF, 0=off) for PhxBringup wake breadcrumbs 0xB1..0xB4");
SYSCTL_INT(_debug, OID_AUTO, phx_pm_step_down, CTLFLAG_RW | CTLFLAG_LOCKED, &gPmStepDown, 0, "governor: MHz down per tick");
#define PHX_PM_RO(name, field, desc) \
    SYSCTL_INT(_debug, OID_AUTO, name, CTLFLAG_RD | CTLFLAG_LOCKED, &gPm.field, 0, desc)
PHX_PM_RO(phx_pm_state, state, "1 running, 0 not started, <0 off (see PhxBringup log)");
PHX_PM_RO(phx_pm_dpm_min, dpmMin, "PMFW GFX minimum, MHz");
PHX_PM_RO(phx_pm_dpm_max, dpmMax, "PMFW GFX maximum, MHz");
PHX_PM_RO(phx_pm_gfxclk, gfxclk, "GFX clock, MHz");
PHX_PM_RO(phx_pm_gfxclk_avg, gfxclkAvg, "GFX clock, filtered, MHz");
PHX_PM_RO(phx_pm_busy, busy, "GFX activity, %");
PHX_PM_RO(phx_pm_busy_avg, busyAvg, "GFX activity, filtered, %");
PHX_PM_RO(phx_pm_fclk_avg, fclkAvg, "fabric clock, filtered, MHz");
PHX_PM_RO(phx_pm_socclk, socclk, "SoC clock, MHz");
PHX_PM_RO(phx_pm_memclk, memclk, "memory clock, MHz");
PHX_PM_RO(phx_pm_socket_mw, socketMw, "package power, mW");
PHX_PM_RO(phx_pm_socket_mw_avg, socketMwAvg, "package power, filtered, mW");
PHX_PM_RO(phx_pm_core_mw_avg, coreMwAvg, "CPU cores power, filtered, mW");
PHX_PM_RO(phx_pm_apu_mw, apuMw, "APU power, mW");
PHX_PM_RO(phx_pm_vdd_mw, vddMw, "VDDCR_VDD rail power, mW");
PHX_PM_RO(phx_pm_soc_mw, socMw, "VDDCR_SOC rail power, mW");
PHX_PM_RO(phx_pm_gfx_temp, gfxTemp, "GFX temperature, centi-C");
PHX_PM_RO(phx_pm_soc_temp, socTemp, "SoC temperature, centi-C");
PHX_PM_RO(phx_pm_throttler, throttler, "ThrottlerStatus bits");
PHX_PM_RO(phx_pm_c0, c0, "mean AverageCoreC0Residency of the 8 cores (PMFW units)");
PHX_PM_RO(phx_pm_hardmin, hardMin, "GFX HardMin last sent, MHz");
PHX_PM_RO(phx_pm_softmax, softMax, "GFX SoftMax last sent, MHz");
PHX_PM_RO(phx_pm_updates, updates, "metrics tables read");
PHX_PM_RO(phx_pm_errors, errors, "SMU messages that failed");
PHX_PM_RO(phx_pm_vram_was_zero, vramWasZero, "the table page was clear before first use");
PHX_PM_RO(phx_pm_gfxoff_state, gfxoffState, "0 off, 1 GFX may power down, 2 held on for a register access");
PHX_PM_RO(phx_pm_gfx_wakes, gfxWakes, "DisallowGfxOff sent (GC register access while GFXOFF was allowed)");
PHX_PM_RO(phx_pm_gfx_allows, gfxAllows, "AllowGfxOff sent");
PHX_PM_RO(phx_pm_cg_state, cgState, "GFX clock gating active");
PHX_PM_RO(phx_pm_cg_applies, cgApplies, "GFX clock gating applies");
PHX_PM_RO(phx_deep_idle_wakes, deepIdleWakes, "S0 Deep Idle fast wakes (GPU stayed alive)");
PHX_PM_RO(phx_last_sleep_type, lastSleepType, "last IOPMSystemSleepType seen in setPowerState(0)");
PHX_PM_RO(phx_pm_vbios_smu_ver, vbiosSmuVer, "DCN/VBIOS SMU mailbox GetSmuVersion");
PHX_PM_RO(phx_pm_dcn_s0i3_rc, dcnS0i3Rc, "last DCN S0i3 VBIOS SMU response status");
PHX_PM_RO(phx_wake_flags, wakeFlags, "last Deep Idle GPU wake liveness flags");
PHX_PM_RO(phx_pm_gc_s0i3_restores, gcS0i3Restores, "True S0i3 GFXHUB/CP restores performed on wake");
PHX_PM_RO(phx_pm_vmid_drops, vmidDrops, "Hardware VMID bindings invalidated across sleep/wake");
PHX_PM_RO(phx_wake_grbm, wakeGrbm, "GRBM_STATUS (0x2004) observed in setPowerState(1)");
PHX_PM_RO(phx_wake_l2, wakeL2, "GCVM_L2_CNTL (0x281C) observed in setPowerState(1)");
PHX_PM_RO(phx_wake_gbaddr, wakeGbAddr, "GB_ADDR_CONFIG (0x263E) observed in setPowerState(1)");
PHX_PM_RO(phx_wake_db, wakeDb, "BIF_DOORBELL_APER_EN (0xDE0) before/after in setPowerState(1)");
PHX_PM_RO(phx_wake_stage, wakeStage, "S0i3 GC wake stage (0=imm, 1=db-wptr, 2=db-fence, -1=dead)");
PHX_PM_RO(phx_wake_fence_ok, wakeFenceOk, "S0i3 wake RELEASE_MEM liveness mask during wake (bit0=gfx, bit1=compute)");
static int phxPrevWakeDiagSysctl SYSCTL_HANDLER_ARGS {
    size_t n = 0;
    while (n < sizeof(gPrevWakeDiag) - 1 && gPrevWakeDiag[n] != '\0')
        n++;
    return SYSCTL_OUT(req, gPrevWakeDiag, n + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, phx_prev_wake_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, phxPrevWakeDiagSysctl, "A",
            "Previous boot CMOS 0x76..0x7B PhxBringup wake diagnostics");
static volatile uint32_t gVmPtMax;
static volatile SInt32 gVmPtReclaimed, gVmPtExhaust, gVmPtFail;
static volatile SInt32 gVmBoNoMem, gVmBoNoRes, gVmVaNoMem, gVmHostRo;
static int phxVmDiagSysctl SYSCTL_HANDLER_ARGS {
    char buf[192];
    snprintf(buf, sizeof(buf),
             "pt_max=%u pt_reclaimed=%d pt_exhaust=%d pt_fail=%d bo_nomem=%d bo_nores=%d va_nomem=%d host_ro=%d",
             gVmPtMax, (int)gVmPtReclaimed, (int)gVmPtExhaust, (int)gVmPtFail,
             (int)gVmBoNoMem, (int)gVmBoNoRes, (int)gVmVaNoMem, (int)gVmHostRo);
    size_t n = 0;
    while (n < sizeof(buf) - 1 && buf[n] != '\0')
        n++;
    return SYSCTL_OUT(req, buf, n + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, phx_vm_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, phxVmDiagSysctl, "A",
            "PhxBringup GPUVM page-table & BO allocation diagnostics");
static struct sysctl_oid *const kPmOids[] = {
    &sysctl__debug_phx_pm_ms, &sysctl__debug_phx_pm_mode, &sysctl__debug_phx_pm_gfx_max,
    &sysctl__debug_phx_pm_up, &sysctl__debug_phx_pm_target, &sysctl__debug_phx_pm_step_down,
    &sysctl__debug_phx_pm_state, &sysctl__debug_phx_pm_dpm_min, &sysctl__debug_phx_pm_dpm_max,
    &sysctl__debug_phx_pm_gfxclk, &sysctl__debug_phx_pm_gfxclk_avg, &sysctl__debug_phx_pm_busy,
    &sysctl__debug_phx_pm_busy_avg, &sysctl__debug_phx_pm_fclk_avg, &sysctl__debug_phx_pm_socclk,
    &sysctl__debug_phx_pm_memclk, &sysctl__debug_phx_pm_socket_mw, &sysctl__debug_phx_pm_socket_mw_avg,
    &sysctl__debug_phx_pm_core_mw_avg, &sysctl__debug_phx_pm_apu_mw, &sysctl__debug_phx_pm_vdd_mw,
    &sysctl__debug_phx_pm_soc_mw, &sysctl__debug_phx_pm_gfx_temp, &sysctl__debug_phx_pm_soc_temp,
    &sysctl__debug_phx_pm_throttler, &sysctl__debug_phx_pm_c0, &sysctl__debug_phx_pm_hardmin,
    &sysctl__debug_phx_pm_softmax, &sysctl__debug_phx_pm_updates, &sysctl__debug_phx_pm_errors,
    &sysctl__debug_phx_pm_vram_was_zero, &sysctl__debug_phx_pm_gfxoff, &sysctl__debug_phx_pm_gfxoff_delay_ms,
    &sysctl__debug_phx_pm_gfxoff_state, &sysctl__debug_phx_pm_gfx_wakes, &sysctl__debug_phx_pm_gfx_allows,
    &sysctl__debug_phx_pm_cg, &sysctl__debug_phx_pm_cg_state, &sysctl__debug_phx_pm_cg_applies,
    &sysctl__debug_phx_deep_idle_resume, &sysctl__debug_phx_deep_idle_wakes, &sysctl__debug_phx_last_sleep_type,
    &sysctl__debug_phx_pm_dcn_s0i3, &sysctl__debug_phx_pm_vbios_smu_ver, &sysctl__debug_phx_pm_dcn_s0i3_rc,
    &sysctl__debug_phx_pm_vcn_s0i3, &sysctl__debug_phx_wake_cmos, &sysctl__debug_phx_wake_flags,
    &sysctl__debug_phx_pm_gc_s0i3_restores, &sysctl__debug_phx_pm_vmid_drops,
    &sysctl__debug_phx_wake_grbm, &sysctl__debug_phx_wake_l2,
    &sysctl__debug_phx_wake_gbaddr, &sysctl__debug_phx_wake_db,
    &sysctl__debug_phx_wake_stage, &sysctl__debug_phx_wake_fence_ok,
    &sysctl__debug_phx_prev_wake_diag,
    &sysctl__debug_phx_vm_diag,
    &sysctl__debug_phx_irq_fence,
    &sysctl__debug_phx_irq_fallback_us,
    &sysctl__debug_phx_irq_stat,
};
// GC 11.0.1 registers (segment 0 base 0x1260, segment 1 base 0xa000)
static constexpr uint32_t kRegSqCmd = 0x1260 + 0x111b, kRegRlcSafeMode = 0xa000 + 0x0980;
static constexpr uint32_t kRegRlcPgCntl = 0xa000 + 0x4c43, kRegRlcPgDelay3 = 0xa000 + 0x4c78;
static constexpr uint32_t kRlcPgGfxPowerGating = 1u << 0, kRlcPgSmuHandshakeDisable = 1u << 23;
static constexpr uint32_t kRlcPgDelay3Gc1101 = 0x1388;     // RLC_PG_DELAY_3_DEFAULT_GC_11_0_1 (CGPG hysteresis)
static constexpr uint32_t kGcRegFirst = 0x1260, kGcRegEnd = 0x12000;   // GC segments 0 and 1 (dwords)
static constexpr uint32_t kFirstUserVmid = 8, kNumUserVmids = 8;       // VMIDs 8..15, lent to client contexts (vmBind)
static constexpr uint64_t kPteSysFlags = 0x77ull | (4ull << 48);       // VALID SYSTEM SNOOPED EXEC READ WRITE, MTYPE 4
static constexpr uint64_t kPteSysRoFlags = kPteSysFlags & ~0x40ull;    // VALID SYSTEM SNOOPED EXEC READ (RO), MTYPE 4
static constexpr uint64_t kPtAddrMask = 0x0000FFFFFFFFF000ull;
static constexpr uint32_t kRegCtx0Cntl = 0x28E8, kRegCtx0BaseLo = 0x2953, kRegCtx0StartLo = 0x2973, kRegCtx0EndLo = 0x2993;
static constexpr uint32_t kRegInvEng17Req = 0x291C, kRegInvEng17Ack = 0x292E;
static constexpr uint32_t kRegInvEng0Req = 0x290B, kRegInvEng0Ack = 0x291D;
static constexpr uint32_t kRegInvEng1Req = 0x290C, kRegInvEng1Ack = 0x291E;
static volatile UInt32 gSysctlUp;

// psp_gfx_rb_frame (64 B) — the ring entry the PSP reads. Only 5 fields are set; the rest stay zero
// (Linux amdgpu_psp.c:3485: a non-zero cmd_buf_size makes the PSP silently drop the frame).
struct PhxGfxRbFrame {
    uint32_t cmd_buf_addr_lo, cmd_buf_addr_hi, cmd_buf_size;
    uint32_t fence_addr_lo, fence_addr_hi, fence_value;
    uint32_t sid_lo, sid_hi;
    uint8_t vmid, frame_type, reserved1[2];
    uint32_t reserved2[7];
} __attribute__((packed));
static_assert(sizeof(PhxGfxRbFrame) == 64, "PhxGfxRbFrame must be 64 B");

// Canned "phoenix" table (Mesa amdgpu_devices.c): GB_ADDR_CONFIG and GC 11.0.1.
static constexpr uint32_t kGbAddrConfig = 0x00000242;
static constexpr uint32_t kGcVersion = (11u << 16) | (0u << 8) | 1u;

// Pools reported to RADV. E1 backs every BO with system memory, so these are budgets, not hardware:
// BAR0 is 256 MiB on this machine, the UMA carve-out 6 GiB.
static constexpr uint64_t kVisTotal = 2048ull << 20;
static constexpr uint64_t kHiTotal = 2048ull << 20;
static constexpr uint64_t kGttCap = 4096ull << 20;
static constexpr uint64_t kGttMaxBo = 1024ull << 20;
static constexpr uint64_t kHostCap = 4096ull << 20, kHostMaxBo = 1024ull << 20;   // host imports, per client
static constexpr uint64_t kVaMask = (1ull << 48) - 1;
static constexpr int kMaxMaps = 8192;

static bool vaCanonical(uint64_t va) {
    uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFF;
}

class PhxBringup : public IOService {
    OSDeclareDefaultStructors(PhxBringup)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;

    bool claimSession();
    void releaseSession();
    IOReturn readRegs(uint32_t first, uint32_t count, uint32_t *out);
    IOReturn vramRead(uint32_t byteOff, uint32_t count, uint32_t *out);
    IOReturn writeReg(uint32_t reg, uint32_t value, uint32_t *readback, bool noReadback = false);
    IOReturn vramWrite(uint32_t byteOff, uint32_t value);
    IOReturn doorbellWrite(uint64_t byteOff, uint64_t value);
    IOReturn sysMem(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1);
    IOReturn smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter);
    IOReturn dbgSmuGfxOff(bool allow, uint32_t *resp, uint32_t *argAfter);
    IOReturn pspRing(uint32_t op, uint64_t carveOffset, uint64_t out[4]);
    IOReturn pspSubmit(uint32_t cmdId, uint64_t out[4]);
    IOReturn fwStage(uint32_t dstOffset, const void *bytes, uint32_t len);
    IOReturn loadIpFw(uint32_t fwType, uint32_t fwBufOffset, uint32_t size, uint64_t out[4]);
    IOReturn pspCtl(uint32_t op, uint32_t arg, uint64_t out[4]);
    IOReturn pspRaw(uint32_t cmdId, const uint32_t words[6], uint64_t out[4]);
    bool debugEnabled() const { return debug; }
    // E8: GPU execution. The userspace bring-up maps MES queues (compute = 0, gfx = 1) and hands them over (adoptQueue);
    // user BOs are then mapped into the VMID 8 page table and SUBMIT writes INDIRECT_BUFFERs into the queue's ring.
    IOReturn adoptQueue(const uint64_t in[6]);
    IOReturn claimAccel();
    bool gpuReady() const { return gq[0].ready || gq[1].ready; }
    // one GPUVM context (VMID 8..15) per client process: RADV instances allocate VAs independently
    uint32_t vmidAlloc();
    void vmidFree(uint32_t vmid, uint64_t lastSeq, uint32_t qmask = 7u);
    IOReturn vmMap(uint32_t vmid, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size, bool readOnly = false);
    IOReturn vmUnmap(uint32_t vmid, uint64_t va, uint64_t size);
    IOReturn gpuSubmit(uint32_t vmid, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seq);
    uint64_t gpuRetired() const { return gpuRetiredMask(7); }
    // the same over a subset of the queues (bit 0 compute, 1 gfx, 2 VCN): a client waits only on queues it used, so
    // a slow video job no longer holds WindowServer's waits back
    uint64_t gpuRetiredMask(uint32_t qmask) const;
    void faultDefaultOn();
    int gcFaultStat(char *b, size_t n);
    int vmWalk(char *b, size_t n);
    int vcnCtl(int v);
    int vcnStat(char *b, size_t n);
    int mmvmCtl(int v);
    int mmvmStat(char *b, size_t n);
    IOReturn gpuSubmitVcn(uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seq);
    bool vcnSubmitReady() const;
    bool vcnPowered() const { return mmio && rreg(kVcnPowerStatus) != 0xFFFFFFFFu; }
    const phx_topology *capturedTopology() const { return topology; }
    IOReturn setPowerState(unsigned long ordinal, IOService *whichDevice) override;
    bool irqFenceActive() const { return gIrqFence != 0 && __atomic_load_n(&ihActive, __ATOMIC_ACQUIRE); }
    int setIrqFence(bool enable);
    int irqStat(char *b, size_t n);

private:
    static constexpr uint32_t kRegIhRbCntl       = 0x1120u;
    static constexpr uint32_t kRegIhRbBase       = 0x1121u;
    static constexpr uint32_t kRegIhRbBaseHi     = 0x1122u;
    static constexpr uint32_t kRegIhRbRptr       = 0x1123u;
    static constexpr uint32_t kRegIhRbWptr       = 0x1124u;
    static constexpr uint32_t kRegIhRbWptrAddrHi = 0x1125u;
    static constexpr uint32_t kRegIhRbWptrAddrLo = 0x1126u;
    static constexpr uint32_t kRegIhDoorbellRptr = 0x1127u;
    static constexpr uint32_t kRegIhVersion      = 0x1145u;
    static constexpr uint32_t kRegIhCntl         = 0x1160u;
    static constexpr uint32_t kRegIhStatus       = 0x1162u;
    static constexpr uint32_t kRegIhFloodCntl    = 0x1175u;
    static constexpr uint32_t kRegIhStormClient  = 0x117Au;
    static constexpr uint32_t kRegIhMsiStorm     = 0x1191u;
    static constexpr uint32_t kRegIhChicken      = 0x122Du;
    static constexpr uint32_t kRegBifIntCntl     = 0x0E11u;
    static constexpr uint32_t kRegBifIntCntl2    = 0x0E12u;
    static constexpr uint32_t kRegCpIntCntlRing0   = 0x306Au;
    static constexpr uint32_t kRegCpMe1Pipe0IntCntl = 0x3085u;
    static constexpr uint32_t kRegCpMe1Pipe1IntCntl = 0x3086u;
    static constexpr uint32_t kCpIntEopMask        = (1u << 26) | (1u << 31);
    static constexpr uint32_t kIhRingBytes         = 4096u;
    static constexpr uint32_t kIhPtrMask           = kIhRingBytes - 1u;
    static constexpr uint32_t kIhRbSizeField       = 10u; // order_base_2(4096 / 4)
    static constexpr uint32_t kIhAllocBytes        = 8192u;

    static void ihIrqThunk(OSObject *owner, IOInterruptEventSource *src, int count);
    void onIrq(IOInterruptEventSource *src, int count);
    bool ihSetupSwLocked();
    bool ihEnableHwLocked();
    void ihDisableHwLocked();
    void ihCheckOverflow();

    IOLock *ihLock{nullptr};
    IOWorkLoop *irqWorkLoop{nullptr};
    IOInterruptEventSource *irqSrc{nullptr};
    IOBufferMemoryDescriptor *ihBuf{nullptr};
    uint8_t *ihRingCpu{nullptr};
    volatile uint32_t *ihWptrCpu{nullptr};
    uint64_t ihRingPhys{0}, ihWptrPhys{0};
    uint32_t ihRptr{0}, ihSavedCpR0{0}, ihSavedCpMe1{0};
    int irqMsiIdx{-1};
    volatile bool ihActive{false};
    uint32_t rreg(uint32_t reg) const;
    void wreg(uint32_t reg, uint32_t value) const;
    uint32_t smuPoll() const;
    bool pspWaitTos(uint32_t timeoutMs) const;
    IOReturn pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]);
    void hdpFlush() const;
    void mmhubFlush(uint32_t vmid) const;
    void vcnForget();
    void readFbLayout();
    void clearRing();

    const phx_topology *topology{nullptr};
    bool isSleeping{false};
    // From system sleep until the queues are adopted again after the wake: submissions wait, the retired sequence is
    // frozen at what the GPU had finished before the power went.
    volatile bool suspended{false};
    volatile bool draining{false};
    uint64_t retiredAtSleep{0};
    char resumeEvent{0};   // what gpuSubmit() sleeps on
    IOPCIDevice *pci{nullptr};
    IOMemoryMap *mmio{nullptr};
    IOLock *smuLock{nullptr};
    // UMA carve-out ("VRAM"): GPU MC address range and the system physical address behind it.
    uint64_t fbMcBase{0}, fbSize{0}, fbPhys{0};
    // BAR0 framebuffer aperture: the CPU window into the first fbAperLen bytes of VRAM. It is an MMIO
    // region above system RAM (phys 0x8_2040_0000 here, 256 MiB), so CPU writes through it reach the
    // GPU's local memory and never the macOS heap. This is how the PSP ring is initialised.
    IOMemoryMap *fbAper{nullptr};
    IOMemoryMap *doorbellMap{nullptr}; // BAR2: doorbell aperture (2 MiB)
    IOBufferMemoryDescriptor *sysBuf{nullptr}; // debug: physically contiguous system memory for GPU VM experiments
    uint64_t fbAperPhys{0}, fbAperLen{0};
    // MMIO dword to write 0 to for an HDP flush (0 if the NBIO remap register was implausible).
    uint32_t hdpFlushDword{0};
    // PSP KM ring (debug selector 101): MC address once created, else 0. The GPCOM command + fence buffers
    // (selector 103) live just above the ring in VRAM; offsets are VRAM byte offsets, Mc the matching MC address.
    uint64_t ringMc{0}, ringOff{0};
    uint64_t cmdOff{0}, cmdMc{0}, fenceOff{0}, fenceMc{0};
    uint32_t fenceCounter{0};
    // Firmware bring-up regions (set when the ring is created): TMR the PSP copies firmware into, and fw_buf
    // where the CPU stages ucode for LOAD_IP_FW. Offsets are VRAM byte offsets, Mc the matching MC addresses.
    uint64_t tmrOff{0}, tmrMc{0}, tmrSize{0};
    uint64_t fwBufOff{0}, fwBufMc{0}, fwBufSize{0};
    bool tmrSetUp{false};
    // E8 state: the adopted queues (ring/wb/fence are VRAM byte offsets reached through BAR0) and the VMID 8
    // page-table pool (physically contiguous system memory; page 0 is the root). Sequence numbers are global across
    // the queues; each queue's fence holds the last sequence it finished, and fseq/fend keep its outstanding
    // submissions in order (sequence, ring position after it).
    struct GpuQueue {
        bool ready, gfx, vcn;
        uint32_t ringOff, ringDw, wbOff, fenceOff;
        uint64_t dbByte, wptr, doneEnd;
        uint64_t fseq[64], fend[64];
        uint32_t fvmid[64];                     // the hardware VMID each outstanding submission runs under
        uint32_t fgen[64];                      // hwv[vmid-8].bindGen at submission time (guards stale VMID kill)
        volatile uint32_t head, tail;
        uint64_t lastDone, lastProgress;        // the hang watchdog's view: fence seen last, and when it last moved
        uint64_t killedSeq, lastKillAbs;
        uint32_t killPasses;
        bool killedAll;
        // compute queue: the context and table generation each hardware VMID last ran with on this queue; a
        // submission that finds them changed flushes the VMID in the ring first (gpuSubmit)
        uint32_t seenCtx[8], seenGen[8];
    };
    GpuQueue gq[3]{};   // compute, gfx, VCN0 (unified ring)
    uint64_t gSeq{0};
    // The newest sequence whose queue entry is in place. gpuRetiredMask reads without the lock and used to start from
    // gSeq, which a submitter raises before it writes the entry and moves the tail: a wait that polled in between
    // saw empty queues and reported the new sequence as retired. The client then took the job for finished while it
    // had not started (video: FFmpeg reused the bitstream and command buffers of a queued decode; build 47).
    volatile uint64_t gSeqPub{0};
    uint64_t queueFence(const GpuQueue &q) const;
    IOLock *gpuLock{nullptr};
    // One GPUVM context (page tables) per client, and the eight hardware VMIDs lent to contexts at submission time,
    // as amdgpu does: a fixed VMID per client capped Metal at eight processes, and with every app allowed Metal the
    // ninth got no device (2026-10-20). A context's handle is its index + 1.
    // A context's page tables, in wired non-contiguous 64 KiB chunks (4 KiB GPU PT pages indexed via ptPhys/ptHash)
    // with empty intermediate/leaf table reclamation on unmap. Table 0 is the root.
    static constexpr uint32_t kPtChunkBytes = 64u << 10, kPtChunkPages = kPtChunkBytes / 4096, kPtChunks = 256;
    static constexpr uint32_t kPtMaxPages = kPtChunks * kPtChunkPages; // 4096 tables = 8 GiB live VA
    static constexpr uint32_t kPtHashSize = kPtMaxPages * 2;           // 8192 slots, load <= 0.5
    struct VmCtx {
        IOBufferMemoryDescriptor *chunk[kPtChunks];
        uint64_t *ptPhys;                 // [kPtMaxPages], lazily allocated in vmidAlloc, freed in stop
        uint16_t *ptHash;                 // [kPtHashSize], open-addressed phys -> idx + 1 (0 = empty)
        uint16_t *ptRefs;                 // [kPtMaxPages], valid (bit 0) entry count per table (0..512)
        uint16_t *ptFree;                 // [kPtMaxPages], stack of reclaimed table indices (1..kPtMaxPages-1)
        uint64_t phys;                    // the root table (idx 0)
        uint32_t pages, used, freeCount, active;
        bool busy;
        uint32_t hw;                      // the hardware VMID pointed at these tables, 0 = none
        uint32_t gen;                     // bumped whenever the tables or the VMID binding change (in-ring flush)
        bool usedVcn;                     // has submitted to VCN since it was bound: only then MMHUB needs its flushes
    };
    static constexpr uint32_t kMaxCtx = 96;
    VmCtx vm[kMaxCtx]{};
    struct HwVmid {
        uint32_t ctx;                     // handle of the context it points at, 0 = free
        uint64_t lastSeq[3];              // newest submission per queue: [0]=compute, [1]=gfx, [2]=vcn
        uint64_t lastUse;                 // when it was last bound or used
        volatile uint32_t bindGen;        // bumped whenever this VMID is reassigned or dropped
    };
    HwVmid hwv[8]{};
    uint64_t hwTick{0};
    uint32_t vmBindTryLocked(uint32_t handle);
    VmCtx *vmCtx(uint32_t handle) { return handle && handle <= kMaxCtx && vm[handle - 1].busy ? &vm[handle - 1] : nullptr; }
    uint32_t ptIndex(const VmCtx &c, uint64_t phys) const;
    uint64_t *ptTableByIdx(const VmCtx &c, uint32_t idx) const;
    uint64_t *ptTable(const VmCtx &c, uint64_t phys) const;
    uint64_t ptTablePhys(VmCtx &c, uint32_t i);
    uint64_t ptAllocPage(VmCtx &c, uint32_t &outIdx);
    uint64_t *vmPte(VmCtx &c, uint64_t va, bool alloc, uint32_t *outLeafIdx = nullptr);
    void vmUnmapLocked(VmCtx &c, uint64_t va, uint64_t size);
    void vmFlushTlb(uint32_t vmid) const;
    void ringPut(GpuQueue &q, uint32_t idx, uint32_t value);
    thread_call_t hangCall{nullptr};
    volatile bool hangStop{false};
    volatile SInt32 hangActive{0};
    static void hangTick(thread_call_param_t self, thread_call_param_t);
    void hangCheck();
    uint32_t killWavesBurst(const GpuQueue &q, uint64_t targetSeq, uint32_t vmid, bool all, uint32_t expectedGen, bool *recoveredOut, int budgetMsOverride = 0);
    // SMU 13.0.4 power management (debug.phx_pm_*): metrics telemetry and the GFX clock policy, on their own timer
    thread_call_t pmCall{nullptr};
    volatile bool pmStop{false}, pmResync{false}, pmPaused{false};
    volatile SInt32 pmActive{0};
    bool pmReady{false}, pmDead{false};
    uint16_t pciDeviceId{0};
    uint32_t pmFails{0}, pmResets{0}, pmTicks{0};
    int pmModeApplied{0}, pmCap{0};
    static void pmTick(thread_call_param_t self, thread_call_param_t);
    void pmStep();
    bool pmSetup();
    IOReturn pmTransfer(uint32_t tableId, void *out, uint32_t len);
    bool pmSend(uint32_t msg, uint32_t arg);
    bool pmSetRange(int lo, int hi);
    void pmPolicy(const phx_smu13_0_4_metrics &m);
    // GFX clock gating (debug.phx_pm_cg)
    bool cgOn{false}, cgSaved{false};
    uint32_t cgOld[6]{}, cgChecks{0};
    void cgPolicy();
    // GFXOFF (debug.phx_pm_gfxoff): gfxAwake/gfxRelease bracket every GC register access; GfxGuard does it per scope
    mutable IOLock *gfxLock{nullptr};
    mutable IOLock *rlcLock{nullptr};
    mutable int gfxRef{0};
    mutable bool gfxOffAllowed{false};
    mutable uint64_t gfxLastUse{0};
    bool gfxPgOn{false};
    bool sleepRef{false};
    bool deepIdleSleep{false};
    bool vcnPoweredDown{false};
    bool pciSnapValid{false};
    uint8_t savedGpuPmCap{0}, savedParentPmCap{0};
    uint16_t savedPciCmd{0}, savedParentCmd{0};
    uint32_t savedGpuHdr[16]{};
    uint32_t savedParentHdr[16]{};
    uint32_t dcnS0i3Applied{0};
    uint32_t savedHubp0Cntl{0};
    uint32_t savedOtg0Cntl{0};
    uint32_t savedDp0VidCntl{0};
    uint32_t savedDom0Pg{0};
    uint32_t savedDom1Pg{0};
    bool     savedDispClkZeroed{false};
    bool     gcSnapValid{false};
    uint32_t gcSavedHub[26]{};
    uint32_t gcSavedCp[5]{};
    uint32_t dropAllVmidsLocked();
    void     gcS0i3Save();
    bool     gcS0i3RestoreIfReset();
    uint32_t vbiosSmuPoll() const;
    IOReturn vbiosSmuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter);
    void dcnS0i3Sleep();
    void dcnS0i3Wake();
    void gfxAwake() const;
    void gfxRelease() const;
    void gfxoffPolicy();
    void rlcSafeMode(bool enter) const;
    struct GfxGuard {
        const PhxBringup *p;
        explicit GfxGuard(const PhxBringup *q) : p(q) { p->gfxAwake(); }
        ~GfxGuard() { p->gfxRelease(); }
    };
    bool debug{false};
    bool smuUsed{false};
    volatile SInt32 sessionOpen{0};
};

OSDefineMetaClassAndStructors(PhxBringup, IOService)

class IOAccelPhxNativeClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelPhxNativeClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

private:
    struct Bo {
        IOMemoryDescriptor *md;   // an IOBufferMemoryDescriptor, or the caller's own pages (host, prepared)
        uint64_t size;
        uint32_t domain;
        uint32_t bits;
        uint8_t *kva;             // the kernel's view of the BO; NULL for host imports, which the kernel never reads
        bool host;
        bool readOnly;            // host import wired with kIODirectionOut (r-- caller pages; GPU PTE omits WRITE)
    };
    struct Map {
        bool used;
        uint32_t handle;
        uint64_t va, size, off;
        uint32_t flags;
    };

    IOReturn doHello(IOExternalMethodArguments *a);
    IOReturn doQueryInfo(IOExternalMethodArguments *a);
    IOReturn doTopology(IOExternalMethodArguments *a);
    IOReturn doReadRegs(IOExternalMethodArguments *a);
    IOReturn doBoCreate(IOExternalMethodArguments *a);
    IOReturn doBoFree(IOExternalMethodArguments *a);
    IOReturn doBoImportHost(IOExternalMethodArguments *a);
    void boRelease(Bo &b);
    IOReturn doGemVa(IOExternalMethodArguments *a);
    IOReturn doCtx(IOExternalMethodArguments *a);
    IOReturn doSubmit(IOExternalMethodArguments *a);
    IOReturn doWaitSeq(IOExternalMethodArguments *a);
    IOReturn doSurfGpuMark(IOExternalMethodArguments *a);
    IOReturn doDbgSmu(IOExternalMethodArguments *a);
    IOReturn doDbgPspRing(IOExternalMethodArguments *a);
    IOReturn doDbgVramRead(IOExternalMethodArguments *a);
    IOReturn doDbgPspSubmit(IOExternalMethodArguments *a);
    IOReturn doDbgFwStage(IOExternalMethodArguments *a);
    IOReturn doDbgLoadIpFw(IOExternalMethodArguments *a);
    IOReturn doDbgPspCtl(IOExternalMethodArguments *a);
    IOReturn doDbgPspRaw(IOExternalMethodArguments *a);
    IOReturn doDbgWriteReg(IOExternalMethodArguments *a);
    IOReturn doDbgVramWrite(IOExternalMethodArguments *a);
    IOReturn doDbgDoorbell(IOExternalMethodArguments *a);
    IOReturn doDbgSysMem(IOExternalMethodArguments *a);
    IOReturn doDbgAdoptQueue(IOExternalMethodArguments *a);
    IOReturn doDbgClaim(IOExternalMethodArguments *a);
    void flushBos();
    Bo *findBo(uint32_t h);
    bool ibCovered(uint64_t vaCanon, uint64_t bytes);
    void freeAll();

    PhxBringup *owner{nullptr};
    IOLock *lock{nullptr};
    bool privileged{false};
    bool hello{false};
    bool closed{false};
    bool sessionClaimed{false};
    uint32_t vmid{0};        // this client's GPUVM context, taken on its first GPU mapping or submission
    uint64_t lastSeq{0};     // its newest submission: the context is released only once the GPU is past it
    uint32_t qUsed{0};       // queues it has submitted to (gpuRetiredMask bits): its waits look at these only
    bool ensureVmid() { return vmid || (vmid = owner->vmidAlloc()) != 0; }
    Bo *bos{nullptr};      // PHXN_MAX_BOS entries, index = handle
    Map *maps{nullptr};    // kMaxMaps entries
    bool ctx[PHXN_MAX_CTX + 1]{};
    uint64_t visUsed{0}, hiUsed{0}, gttUsed{0}, hostUsed{0};
    task_t task{nullptr};
    uint64_t emitted{0};
    uint32_t pendFenceHandle{0}, pendFenceOffset{0};
    uint64_t pendFenceSeq{0};
};

OSDefineMetaClassAndStructors(IOAccelPhxNativeClient, IOUserClient)

// ---- service ---------------------------------------------------------------------------------------------

bool PhxBringup::start(IOService *provider) {
    int dummy = 0;
    if (PE_parse_boot_argn("-phxbringupoff", &dummy, sizeof(dummy)))
        return false;
    if (!IOService::start(provider))
        return false;
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci)
        return false;
    pci->retain();
    snprintf(gPrevWakeDiag, sizeof(gPrevWakeDiag),
             "b=0x%02x flags=0x%02x br_cmd=0x%02x gpu_cmd=0x%02x pm_dcn=0x%02x r0=0x%02x",
             phxCmosRead(0x7Bu), phxCmosRead(0x7Au), phxCmosRead(0x79u),
             phxCmosRead(0x78u), phxCmosRead(0x77u), phxCmosRead(0x76u));
    setProperty("phx-prev-wake-diag", gPrevWakeDiag);
    {
        uint16_t v = pci->configRead16(0);
        uint16_t d = pci->configRead16(2);
        pciDeviceId = d;
        uint8_t rev = pci->configRead8(8);
        uint16_t sv = pci->configRead16(0x2c);
        uint16_t sd = pci->configRead16(0x2e);
        topology = phx_find_topology(v, d, rev, sv, sd);
        if (topology) {
            setProperty("phx-topology-cu", topology->cu_active_number, 32);
            setProperty("phx-topology-rb", topology->num_rb_pipes, 32);
            IOLog("PhxBringup: topology matched: %u active CUs, %u RBs for device 0x%04x:0x%04x\n",
                  topology->cu_active_number, topology->num_rb_pipes, v, d);
        }
    }
    PMinit();
    provider->joinPMtree(this);
    static IOPMPowerState pmStates[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, IOPMDeviceUsable, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
    };
    registerPowerDriver(this, pmStates, 2);
    pci->setProperty("phx-gpu-sleeping", kOSBooleanFalse);
    {   // the GPU must be a bus master before it can DMA to/from system memory (page tables, user BOs)
        uint16_t cmd = pci->configRead16(kIOPCIConfigCommand);
        setProperty("phx-pci-cmd-before", cmd, 16);
        pci->setBusMasterEnable(true);
        pci->setMemoryEnable(true);
        setProperty("phx-pci-cmd-after", pci->configRead16(kIOPCIConfigCommand), 16);
    }
    mmio = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    fbAper = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (fbAper) {
        fbAperLen = fbAper->getLength();
        fbAperPhys = fbAper->getPhysicalAddress();
    }
    doorbellMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    smuLock = IOLockAlloc();
    gpuLock = IOLockAlloc();
    gfxLock = IOLockAlloc();
    rlcLock = IOLockAlloc();
    ihLock = IOLockAlloc();
    if (!gWaitLock)
        gWaitLock = IOLockAlloc();
    if (!gVcnLock)
        gVcnLock = IOLockAlloc();
    if (!smuLock || !gpuLock || !gfxLock || !rlcLock || !ihLock || !gWaitLock || !gVcnLock) {
        IOLog("PhxBringup: IOLockAlloc failed in start()\n");
        if (doorbellMap) { doorbellMap->release(); doorbellMap = nullptr; }
        if (fbAper) { fbAper->release(); fbAper = nullptr; }
        if (mmio) { mmio->release(); mmio = nullptr; }
        if (smuLock) { IOLockFree(smuLock); smuLock = nullptr; }
        if (gpuLock) { IOLockFree(gpuLock); gpuLock = nullptr; }
        if (gfxLock) { IOLockFree(gfxLock); gfxLock = nullptr; }
        if (rlcLock) { IOLockFree(rlcLock); rlcLock = nullptr; }
        if (ihLock) { IOLockFree(ihLock); ihLock = nullptr; }
        PMstop();
        pci->release();
        pci = nullptr;
        return false;
    }
    uint32_t dbg = 0;
    debug = PE_parse_boot_argn("phxdebug", &dbg, sizeof(dbg)) && dbg == 1;
    if (mmio) {
        readFbLayout();
        // HDP flush window: the NBIO remap register holds the BAR5 byte offset where writing 0 flushes the
        // host data path. Accept it only if it is a plausible dword offset inside our MMIO aperture.
        uint32_t remap = rreg(PHX_NBIO_REMAP_HDP_MEM_FLUSH_CNTL);
        if (remap && remap != 0xFFFFFFFFu && (remap & 3) == 0 && remap + 4 <= mmio->getLength())
            hdpFlushDword = remap >> 2;
        setProperty("phx-hdp-flush-dword", hdpFlushDword, 32);
    }
    setProperty("phx-build", PHX_KEXT_BUILD, 32);
    setProperty("phx-stage", "E3");
    setProperty("phx-debug", debug);
    setProperty("phx-fb-aper-phys", fbAperPhys, 64);
    setProperty("phx-fb-aper-len", fbAperLen, 64);
    IOLog("PhxBringup: service up (mmio %s, bar0 %s %llu MiB, debug %d)\n", mmio ? "mapped" : "unmapped",
          fbAper ? "mapped" : "unmapped", (unsigned long long)(fbAperLen >> 20), debug);
    hangCall = thread_call_allocate(hangTick, this);
    if (hangCall) {
        uint64_t d;
        clock_interval_to_deadline(500, kMillisecondScale, &d);
        thread_call_enter_delayed(hangCall, d);
    }
    // power management starts 15 s in: telemetry only unless debug.phx_pm_mode asks for more
    pmCall = thread_call_allocate(pmTick, this);
    if (pmCall) {
        uint64_t d;
        clock_interval_to_deadline(15000, kMillisecondScale, &d);
        thread_call_enter_delayed(pmCall, d);
    }
    registerService();
    return true;
}

void PhxBringup::stop(IOService *provider) {
    if (hangCall) {
        hangStop = true;   // a tick running now does not arm the next one
        thread_call_cancel_wait(hangCall);
        thread_call_free(hangCall);
        hangCall = nullptr;
    }
    if (pmCall) {
        pmStop = true;
        thread_call_cancel_wait(pmCall);
        thread_call_free(pmCall);
        pmCall = nullptr;
        if (pmReady && pmModeApplied && gPm.dpmMax)
            pmSetRange(gPm.dpmMin, gPm.dpmMax);   // hand the PMFW its own range back
        if (gfxPgOn) {
            gPmGfxoff = 0;
            gfxoffPolicy();                       // GFX on and RLC power gating off before the kext goes
        }
    }
    if (gSysctlUp) {
        gPhx = nullptr;
        sysctl_unregister_oid(&sysctl__debug_phxbos_flush);
        sysctl_unregister_oid(&sysctl__debug_phxbos_flush_bytes);
        sysctl_unregister_oid(&sysctl__debug_phx_hang_ms);
        sysctl_unregister_oid(&sysctl__debug_phx_hang_burst_ms);
        sysctl_unregister_oid(&sysctl__debug_phx_hang_kills);
        sysctl_unregister_oid(&sysctl__debug_phx_hang_stat);
        sysctl_unregister_oid(&sysctl__debug_phx_mmflush_all);
        sysctl_unregister_oid(&sysctl__debug_phx_wait_us);
        sysctl_unregister_oid(&sysctl__debug_phx_ringflush);
        sysctl_unregister_oid(&sysctl__debug_phx_gfx_ringflush);
        sysctl_unregister_oid(&sysctl__debug_phx_compute_acquire);
        sysctl_unregister_oid(&sysctl__debug_phx_vmwalk_vmid);
        sysctl_unregister_oid(&sysctl__debug_phx_vmwalk_va);
        sysctl_unregister_oid(&sysctl__debug_phx_vmwalk);
        sysctl_unregister_oid(&sysctl__debug_phx_faultdef);
        sysctl_unregister_oid(&sysctl__debug_phx_gcfault_stat);
        sysctl_unregister_oid(&sysctl__debug_phxvcn);
        sysctl_unregister_oid(&sysctl__debug_phxvcn_stat);
        sysctl_unregister_oid(&sysctl__debug_phxmmvm);
        sysctl_unregister_oid(&sysctl__debug_phxmmvm_stat);
        for (struct sysctl_oid *o : kPmOids)
            sysctl_unregister_oid(o);
        gSysctlUp = 0;
    }
    if (ihLock) {
        IOLockLock(ihLock);
        ihDisableHwLocked();
        if (irqSrc) {
            if (irqWorkLoop)
                irqWorkLoop->removeEventSource(irqSrc);
            irqSrc->release();
            irqSrc = nullptr;
        }
        if (irqWorkLoop) {
            irqWorkLoop->release();
            irqWorkLoop = nullptr;
        }
        if (ihBuf) {
            ihBuf->complete(kIODirectionInOut);
            ihBuf->release();
            ihBuf = nullptr;
        }
        ihRingCpu = nullptr;
        ihWptrCpu = nullptr;
        ihRingPhys = ihWptrPhys = 0;
        irqMsiIdx = -1;
        IOLockUnlock(ihLock);
        IOLockFree(ihLock);
        ihLock = nullptr;
    }
    clearRing();
    if (fbAper) {
        fbAper->release();
        fbAper = nullptr;
    }
    if (sysBuf) {
        sysBuf->release();
        sysBuf = nullptr;
    }
    gq[0].ready = gq[1].ready = gq[2].ready = false;
    for (VmCtx &c : vm) {
        for (IOBufferMemoryDescriptor *b : c.chunk)
            if (b)
                b->release();
        if (c.ptPhys)
            IOFree(c.ptPhys, sizeof(uint64_t) * kPtMaxPages);
        if (c.ptHash)
            IOFree(c.ptHash, sizeof(uint16_t) * kPtHashSize);
        if (c.ptRefs)
            IOFree(c.ptRefs, sizeof(uint16_t) * kPtMaxPages);
        if (c.ptFree)
            IOFree(c.ptFree, sizeof(uint16_t) * kPtMaxPages);
        c = VmCtx{};
    }
    for (HwVmid &h : hwv)
        h = HwVmid{};
    if (gpuLock) {
        IOLockFree(gpuLock);
        gpuLock = nullptr;
    }
    if (doorbellMap) {
        doorbellMap->release();
        doorbellMap = nullptr;
    }
    if (mmio) {
        mmio->release();
        mmio = nullptr;
    }
    if (pci) {
        pci->release();
        pci = nullptr;
    }
    if (gFaultPage) {
        gFaultPage->complete();
        OSSafeReleaseNULL(gFaultPage);
    }
    if (gMmDummy) {
        gMmDummy->complete();
        OSSafeReleaseNULL(gMmDummy);
    }
    if (rlcLock) {
        IOLockFree(rlcLock);
        rlcLock = nullptr;
    }
    if (smuLock) {
        IOLockFree(smuLock);
        smuLock = nullptr;
    }
    if (gfxLock) {
        IOLockFree(gfxLock);
        gfxLock = nullptr;
    }
    if (gVcnLock) {
        IOLockFree(gVcnLock);
        gVcnLock = nullptr;
    }
    if (gWaitLock) {
        IOLockFree(gWaitLock);
        gWaitLock = nullptr;
    }
    PMstop();
    IOService::stop(provider);
}

IOReturn PhxBringup::setPowerState(unsigned long ordinal, IOService *whichDevice) {
    if (ordinal == 0) {
        // Clear previous wake breadcrumbs on sleep entry so CMOS 0x7B..0x76 is never stale across boots:
        // 0xB0 after a hang proves PhxBringup::setPowerState(1) was never entered.
        phxWakeTrace(0xB0u);
        phxWakeOff(1u, 0x00u);
        phxWakeOff(2u, 0x00u);
        phxWakeOff(3u, 0x00u);
        phxWakeOff(4u, 0x00u);
        phxWakeOff(5u, 0x00u);
        // Distinguish S0 Deep Idle (IOPMSystemSleepType == 7) from S4 hibernation:
        // In S4 the GPU loses power and must wait for userspace bring-up; in Deep Idle (S0ix)
        // GFXOFF may power-gate the GC block while MES/PSP/VRAM stay alive, so we drain submits,
        // allow GFXOFF (do NOT hold sleepRef), preserve VCN state, and verify liveness on wake.
        uint32_t sleepType = 0;
        if (IOPMrootDomain *rd = getPMRootDomain()) {
            if (OSNumber *n = OSDynamicCast(OSNumber, rd->getProperty("IOPMSystemSleepType")))
                sleepType = n->unsigned32BitValue();
        }
        gPm.lastSleepType = static_cast<int>(sleepType);
        const bool isDeepIdle = (gDeepIdleResume != 0) && (sleepType == 7u);
        pmPaused = true;
        isSleeping = true;
        for (int w = 0; w < 500 && (__atomic_load_n(&pmActive, __ATOMIC_ACQUIRE) > 0 ||
                                    __atomic_load_n(&hangActive, __ATOMIC_ACQUIRE) > 0);
             w++)
            IOSleep(1);
        if (!isDeepIdle) {
            if (!sleepRef) { gfxAwake(); sleepRef = true; }
        }
        if (gpuLock && gpuReady()) {
            IOLockLock(gpuLock);
            draining = true;
            const uint64_t targetSeq = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
            IOLockUnlock(gpuLock);
            for (int i = 0; i < 2000 && gpuRetired() < targetSeq; i++)
                IOSleep(1);
            IOLockLock(gpuLock);
            retiredAtSleep = gpuRetired();
            if (!isDeepIdle) {
                vcnForget();   // VCN loses power with the rest; the bring-up has to start it again after the wake
                deepIdleSleep = false;
            } else {
                deepIdleSleep = true;
            }
            suspended = true;
            draining = false;
            IOLockUnlock(gpuLock);
            IOLog("PhxBringup: sleep (type=%u%s): submissions held at seq %llu (emitted %llu)\n",
                  sleepType, isDeepIdle ? " deep-idle" : "",
                  static_cast<unsigned long long>(retiredAtSleep), static_cast<unsigned long long>(targetSeq));
        }
        if (ihLock) {
            IOLockLock(ihLock);
            ihDisableHwLocked();
            IOLockUnlock(ihLock);
        }
        pciSnapValid = false;
        savedParentPmCap = 0;
        savedParentCmd = 0;
        if (pci) {
            pci->setProperty("phx-gpu-sleeping", kOSBooleanTrue);
            UInt8 pmc = 0;
            savedGpuPmCap = pci->findPCICapability(kIOPCIPowerManagementCapability, &pmc) ? pmc : 0;
            savedPciCmd = pci->configRead16(kIOPCIConfigCommand);
            for (uint32_t k = 0; k < 16; k++)
                savedGpuHdr[k] = pci->configRead32(static_cast<UInt8>(k * 4));
            IOService *p1 = pci->getProvider();
            IOPCIDevice *br = OSDynamicCast(IOPCIDevice, p1);
            if (!br && p1)
                br = OSDynamicCast(IOPCIDevice, p1->getProvider());
            if (br) {
                UInt8 bpm = 0;
                savedParentPmCap = br->findPCICapability(kIOPCIPowerManagementCapability, &bpm) ? bpm : 0;
                savedParentCmd = br->configRead16(kIOPCIConfigCommand);
                for (uint32_t k = 0; k < 16; k++)
                    savedParentHdr[k] = br->configRead32(static_cast<UInt8>(k * 4));
            }
            pciSnapValid = (savedPciCmd != 0xFFFFu) && ((savedGpuHdr[9] & ~0xFu) != 0);
        }
        if (isDeepIdle)
            gcS0i3Save();
        vcnPoweredDown = false;
        if (isDeepIdle && gPmVcnS0i3 != 0 && mmio && vcnPowered()) {
            if (gpuLock) {
                IOLockLock(gpuLock);
                vcnForget();   // clear gMmvmOn & gq[2] BEFORE powering down VCN so no map/unmap touches MMHUB
                IOLockUnlock(gpuLock);
            }
            uint32_t resp = 0, after = 0;
            if (smuMessage(PHX_PPSMC_PowerDownVcn, 0, &resp, &after) == kIOReturnSuccess &&
                resp == PHX_PPSMC_Result_OK) {
                vcnPoweredDown = true;
            }
        }
        if (isDeepIdle && gPmDcnS0i3 != 0 && mmio)
            dcnS0i3Sleep();
        if (isDeepIdle && gPmGfxoff == 1 && gfxPgOn && gfxLock) {
            IOLockLock(gfxLock);
            if (!gfxOffAllowed && gfxRef == 0) {
                uint32_t resp = 0, after = 0;
                if (smuMessage(PHX_PPSMC_AllowGfxOff, 0, &resp, &after) == kIOReturnSuccess && resp == PHX_PPSMC_Result_OK) {
                    gfxOffAllowed = true;
                    gPm.gfxAllows++;
                    gPm.gfxoffState = 1;
                    IODelay(2000);
                }
            }
            IOLockUnlock(gfxLock);
        }
    } else {
        phxWakeTrace(0xB1u);
        isSleeping = false;       // clear FIRST so gfxRelease() NEVER re-sends AllowGfxOff during wake!
        pmPaused = true;          // keep pmTick() paused until setPowerState(1) completes all SMU/DCN/GC wake steps
        pmResync = true;          // the SMU may have lost the driver table address and our limits
        smuUsed = false;          // after true S0i3 (VDD off), SMU_RESP_REG resets to 0; skip stale pre-poll!
        uint8_t wf = 0x80u;
        bool mmioOk = false;
        if (pci) {
            bool touchedPci = false;
            uint8_t diagFlags = 0;
            IOPCIDevice *diagBr = nullptr;
            // 1. Ensure parent GP17 bridge (0:8.1) is in D0 with memory window & MEM_EN open (eliminates IOPCIFamily race)
            if (pciSnapValid) {
                IOService *p1 = pci->getProvider();
                IOPCIDevice *br = OSDynamicCast(IOPCIDevice, p1);
                if (!br && p1)
                    br = OSDynamicCast(IOPCIDevice, p1->getProvider());
                if (br) {
                    diagBr = br;
                    diagFlags |= 0x01u;
                }
                if (br && (savedParentPmCap || (savedParentCmd & 0x0006u) != 0)) {
                    if (savedParentPmCap) {
                        uint16_t bpm = br->configRead16(savedParentPmCap + 4);
                        if (bpm != 0xFFFFu && (bpm & 3u) != 0) {
                            br->configWrite16(savedParentPmCap + 4, static_cast<uint16_t>(bpm & ~0x8003u));
                            IOSleep(10);
                            touchedPci = true;
                            diagFlags |= 0x02u;
                        }
                    }
                    uint16_t bcmd = br->configRead16(kIOPCIConfigCommand);
                    if (bcmd != 0xFFFFu &&
                        ((bcmd & 0x0006u) != (savedParentCmd & 0x0006u) || br->configRead32(0x20) != savedParentHdr[8])) {
                        for (uint32_t k = 6; k <= 15; k++)
                            br->configWrite32(static_cast<UInt8>(k * 4), savedParentHdr[k]);
                        br->configWrite16(kIOPCIConfigCommand, savedParentCmd);
                        touchedPci = true;
                        diagFlags |= 0x04u;
                    }
                }
            }
            phxWakeTrace(0xC1u);
            // 2. Wait up to 100 ms if 3:0.0 config space is still coming out of link reset
            for (int w = 0; w < 100 && pci->configRead16(0) == 0xFFFFu; w++)
                IOSleep(1);
            phxWakeTrace(0xC2u);
            // 3. Ensure 3:0.0 is in D0 with BAR0..BAR5 & MEM_EN+BM intact before ANY MMIO access!
            if (pciSnapValid) {
                if (savedGpuPmCap) {
                    uint16_t pm = pci->configRead16(savedGpuPmCap + 4);
                    if (pm != 0xFFFFu && (pm & 3u) != 0) {
                        pci->configWrite16(savedGpuPmCap + 4, static_cast<uint16_t>(pm & ~0x8003u));
                        IOSleep(10);
                        touchedPci = true;
                        diagFlags |= 0x08u;
                    }
                }
            }
            phxWakeTrace(0xC3u);
            if (pciSnapValid) {
                bool barLost = false;
                for (uint32_t k = 4; k <= 9; k++) {
                    if (pci->configRead32(static_cast<UInt8>(k * 4)) != savedGpuHdr[k]) {
                        barLost = true;
                        break;
                    }
                }
                uint16_t cmd = pci->configRead16(kIOPCIConfigCommand);
                if (barLost || (cmd != 0xFFFFu && (cmd & 0x0006u) != 0x0006u)) {
                    if (barLost) {
                        diagFlags |= 0x10u;
                        if (cmd != 0xFFFFu && (cmd & 0x0006u) != 0)
                            pci->configWrite16(kIOPCIConfigCommand, static_cast<uint16_t>(cmd & ~0x0006u));
                        pci->configWrite32(0x0C, savedGpuHdr[3]);
                        for (uint32_t k = 4; k <= 9; k++) {
                            if (pci->configRead32(static_cast<UInt8>(k * 4)) != savedGpuHdr[k])
                                pci->configWrite32(static_cast<UInt8>(k * 4), savedGpuHdr[k]);
                        }
                        pci->configWrite32(0x30, savedGpuHdr[12]);
                        pci->configWrite32(0x3C, savedGpuHdr[15]);
                    }
                    pci->configWrite16(kIOPCIConfigCommand, savedPciCmd);
                    touchedPci = true;
                }
            }
            if (touchedPci) {
                IOSleep(5);
                wf |= 0x40u;
            }
            phxWakeTrace(0xC4u);
            const uint16_t cmdNow = pci->configRead16(kIOPCIConfigCommand);
            const uint32_t bar5Now = pci->configRead32(0x24);
            if (cmdNow != 0xFFFFu && (cmdNow & 0x0002u)) {
                wf |= 0x01u;
                diagFlags |= 0x20u;
            }
            if (cmdNow != 0xFFFFu && (cmdNow & 0x0004u)) wf |= 0x02u;
            if (pciSnapValid && bar5Now == savedGpuHdr[9])
                diagFlags |= 0x40u;
            mmioOk = (mmio != nullptr) && (cmdNow != 0xFFFFu) && ((cmdNow & 0x0002u) != 0) &&
                     (bar5Now != 0xFFFFFFFFu) && ((bar5Now & ~0xFu) != 0);
            if (mmioOk)
                diagFlags |= 0x80u;
            const uint8_t diagBrCmd = diagBr ? static_cast<uint8_t>(diagBr->configRead16(kIOPCIConfigCommand) & 0xFFu) : 0xFFu;
            const uint8_t diagGpuCmd = static_cast<uint8_t>(cmdNow & 0xFFu);
            const uint8_t brPm = (diagBr && savedParentPmCap) ? static_cast<uint8_t>(diagBr->configRead16(savedParentPmCap + 4) & 3u) : 3u;
            const uint8_t gpuPm = savedGpuPmCap ? static_cast<uint8_t>(pci->configRead16(savedGpuPmCap + 4) & 3u) : 3u;
            const uint8_t diagPmDcn = static_cast<uint8_t>((brPm & 3u) | ((gpuPm & 3u) << 2) | ((dcnS0i3Applied & 0x0Fu) << 4));
            phxWakeOff(1u, diagFlags);
            phxWakeOff(2u, diagBrCmd);
            phxWakeOff(3u, diagGpuCmd);
            phxWakeOff(4u, diagPmDcn);
            phxWakeOff(5u, 0x00u);
        }
        phxWakeTrace(0xB2u);
        if (mmioOk) {
            phxWakeTrace(0xD1u);
            const uint32_t probeGrbm = rreg(0x0DE3u);
            const uint8_t grbmNib = (probeGrbm == 0xFFFFFFFFu) ? 0xF0u : (probeGrbm == 0u ? 0x00u : 0x50u);
            phxWakeOff(5u, grbmNib);
            phxWakeTrace(0xD2u);
            const uint32_t probeResp = rreg(PHX_SMU_RESP_REG);
            phxWakeOff(5u, static_cast<uint8_t>(grbmNib | (probeResp & 0x0Fu)));
            phxWakeTrace(0xD3u);
            if (smuLock) {
                IOLockLock(smuLock);
                smuUsed = true;
                wreg(PHX_SMU_RESP_REG, 0);
                wreg(PHX_SMU_ARG_REG, 0x1234u);
                wreg(PHX_SMU_MSG_REG, PHX_PPSMC_TestMessage);
                phxWakeTrace(0xD4u);
                const uint32_t tresp = smuPoll();
                const uint32_t tout = rreg(PHX_SMU_ARG_REG);
                IOLockUnlock(smuLock);
                if (tresp == PHX_PPSMC_Result_OK && tout == 0x1235u) {
                    wf |= 0x20u;      // SMU alive and responsive after S0i3!
                }
            }
        }
        phxWakeTrace(0xB5u);
        const bool hadVcnOff = vcnPoweredDown;
        if (vcnPoweredDown) {
            vcnPoweredDown = false;
            if (mmioOk) {
                uint32_t vresp = 0, vout = 0;
                (void)smuMessage(PHX_PPSMC_PowerUpVcn, 0, &vresp, &vout);
            }
        }
        phxWakeTrace(0xB6u);
        if (dcnS0i3Applied && mmioOk)
            dcnS0i3Wake();
        phxWakeTrace(0xBAu);
        bool ihRearmOnWake = false;
        if (suspended && deepIdleSleep && gDeepIdleResume && gpuLock && mmioOk) {
            // Linux soc21_common_hw_init: re-enable NBIO doorbell aperture (0xDE0) if wiped across True S0i3
            const uint32_t dbBefore = rreg(0x0DE0u);
            if ((dbBefore & 1u) == 0u)
                wreg(0x0DE0u, 1u);
            const uint32_t dbAfter = rreg(0x0DE0u);
            gPm.wakeDb = static_cast<int>(((dbBefore & 0xFFFFu) << 16) | (dbAfter & 0xFFFFu));

            if (gfxLock) {
                IOLockLock(gfxLock);
                uint32_t gresp = 0, gafter = 0;
                bool disallowOk = false;
                for (int r = 0; r < 5; r++) {
                    if (smuMessage(PHX_PPSMC_DisallowGfxOff, 0, &gresp, &gafter) == kIOReturnSuccess &&
                        gresp == PHX_PPSMC_Result_OK) {
                        disallowOk = true;
                        break;
                    }
                    IOSleep(1);
                }
                if (disallowOk) {
                    gfxOffAllowed = false;
                    gfxLastUse = mach_absolute_time();
                    gPm.gfxWakes++;
                    gPm.gfxoffState = 2;
                }
                IOLockUnlock(gfxLock);
            }
            {
                GfxGuard awake(this);
                auto gcAliveNow = [&](uint32_t &g, uint32_t &l) -> bool {
                    g = rreg(0x2004u);   // GC 11.0.1 GRBM_STATUS (0 in GFXOFF, 0x00003028/302c when powered & idle)
                    l = rreg(0x281Cu);   // GCVM_L2_CNTL (0x00080e01 once RLC restore from TMR finishes)
                    return (g != 0 && g != 0xFFFFFFFFu && l != 0xFFFFFFFFu && (l & 1u) != 0);
                };
                auto probeQueueWake = [&](GpuQueue &q, int maxWaitMs) -> bool {
                    if (!q.ready || !fbAper || !doorbellMap)
                        return false;
                    uint64_t wakeSeq = 0;
                    uint64_t wakeWptr = 0;
                    IOLockLock(gpuLock);
                    const uint64_t preDone = queueFence(q);
                    while (q.head != q.tail && q.fseq[q.head & 63] <= preDone) {
                        q.doneEnd = q.fend[q.head & 63];
                        q.head++;
                    }
                    if (q.ready && (q.tail - q.head) < 63u && (q.wptr + 16u - q.doneEnd) <= (q.ringDw - 16u)) {
                        wakeSeq = __atomic_add_fetch(&gSeq, 1ull, __ATOMIC_ACQ_REL);
                        const uint64_t qFenceMc = fbMcBase + q.fenceOff;
                        uint32_t k = 0;
                        ringPut(q, k++, 0xC0064900u);                      // RELEASE_MEM
                        ringPut(q, k++, 0x06603514u);                      // CACHE_FLUSH_AND_INV_TS
                        ringPut(q, k++, 0x40000000u);                      // DATA_SEL 2 (64-bit), no IRQ while IH paused
                        ringPut(q, k++, static_cast<uint32_t>(qFenceMc));
                        ringPut(q, k++, static_cast<uint32_t>(qFenceMc >> 32));
                        ringPut(q, k++, static_cast<uint32_t>(wakeSeq));
                        ringPut(q, k++, static_cast<uint32_t>(wakeSeq >> 32));
                        ringPut(q, k++, 0u);
                        q.wptr += k;
                        wakeWptr = q.wptr;
                        q.fseq[q.tail & 63] = wakeSeq;
                        q.fend[q.tail & 63] = q.wptr;
                        q.fvmid[q.tail & 63] = 0u;
                        q.fgen[q.tail & 63] = 0u;
                        __asm__ __volatile__("" ::: "memory");
                        q.tail = q.tail + 1u;
                        __asm__ __volatile__("" ::: "memory");
                        gSeqPub = wakeSeq;
                        __asm__ __volatile__("sfence" ::: "memory");
                        (void)*reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.ringOff);
                        hdpFlush();
                        volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.wbOff + 16);
                        wb[0] = static_cast<uint32_t>(q.wptr);
                        wb[1] = static_cast<uint32_t>(q.wptr >> 32);
                        __asm__ __volatile__("sfence" ::: "memory");
                        (void)wb[0];
                        hdpFlush();
                        __asm__ __volatile__("mfence" ::: "memory");
                        *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + q.dbByte) = q.wptr;
                    }
                    IOLockUnlock(gpuLock);
                    if (!wakeSeq)
                        return false;
                    bool retired = false;
                    const int polls = maxWaitMs * 10;
                    for (int w = 0; w < polls; w++) {
                        if (queueFence(q) >= wakeSeq) {
                            retired = true;
                            break;
                        }
                        if (w == 500) {
                            // Mid-wait nudge: re-verify NBIO doorbell aperture and re-ring BAR2 doorbell
                            if ((rreg(0x0DE0u) & 1u) == 0u)
                                wreg(0x0DE0u, 1u);
                            __asm__ __volatile__("mfence" ::: "memory");
                            *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + q.dbByte) = wakeWptr;
                        }
                        IODelay(100);
                    }
                    if (retired) {
                        IOLockLock(gpuLock);
                        const uint64_t postDone = queueFence(q);
                        while (q.head != q.tail && q.fseq[q.head & 63] <= postDone) {
                            q.doneEnd = q.fend[q.head & 63];
                            q.head++;
                        }
                        IOLockUnlock(gpuLock);
                    }
                    return retired;
                };

                uint32_t grbm = 0, l2Now = 0;
                int stage = -1;
                int fenceMask = 0;
                bool gcRestored = false;
                gPm.wakeFenceOk = 0;
                // Stage 0: fast poll (20 ms) after DisallowGfxOff (shallow deep idle)
                for (int w = 0; w < 200; w++) {
                    if (gcAliveNow(grbm, l2Now)) { stage = 0; break; }
                    IODelay(100);
                }
                // Stage 1: True S0i3 cold-standby GFXOFF -> ensure clock floor + DisallowGfxOff, then ring BAR2 doorbells with current wptr
                if (stage < 0) {
                    uint32_t r2 = 0, a2 = 0;
                    (void)smuMessage(PHX_PPSMC_SetHardMinGfxClk, 800u, &r2, &a2);
                    (void)smuMessage(PHX_PPSMC_SetSoftMaxGfxClk, 2700u, &r2, &a2);
                    (void)smuMessage(PHX_PPSMC_DisallowGfxOff, 0u, &r2, &a2);
                    if (doorbellMap) {
                        IOLockLock(gpuLock);
                        if (gq[1].ready)
                            *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + gq[1].dbByte) = gq[1].wptr;
                        if (gq[0].ready)
                            *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + gq[0].dbByte) = gq[0].wptr;
                        __asm__ __volatile__("mfence" ::: "memory");
                        IOLockUnlock(gpuLock);
                    }
                    for (int w = 0; w < 1500; w++) {
                        if (gcAliveNow(grbm, l2Now)) { stage = 1; break; }
                        IODelay(100);
                    }
                }
                // Restore any GFXHUB/CP state wiped across VDD=0 BEFORE queue liveness probes & VMID TLB flushes.
                // Covers both cold L2 reset (GRBM live, L2=0) and partial reset (L1_TLB/inv-eng/fault/CP_DEBUG lost on stage 0/1).
                if (grbm != 0 && grbm != 0xFFFFFFFFu) {
                    IOLockLock(gpuLock);
                    if (hadVcnOff)
                        vcnForget();
                    gcRestored = gcS0i3RestoreIfReset();
                    IOLockUnlock(gpuLock);
                    if (stage < 0 && gcAliveNow(grbm, l2Now))
                        stage = 1;
                }
                // Always verify live PM4 execution via 8-DW RELEASE_MEM on gq[1] (and gq[0] when ready),
                // even when Stage 0/1 saw GRBM+L2 alive, so WindowServer never submits onto a wedged/unwoken HQD!
                if (gq[1].ready && fbAper && doorbellMap) {
                    if (probeQueueWake(gq[1], (stage < 0) ? 250 : 150))
                        fenceMask |= 1;
                    if (stage < 0 && gcAliveNow(grbm, l2Now))
                        stage = 2;
                    if ((fenceMask & 1) == 0 && grbm != 0 && grbm != 0xFFFFFFFFu) {
                        IOLockLock(gpuLock);
                        if (gcS0i3RestoreIfReset())
                            gcRestored = true;
                        IOLockUnlock(gpuLock);
                        if (probeQueueWake(gq[1], 150))
                            fenceMask |= 1;
                        if (stage < 0 && gcAliveNow(grbm, l2Now))
                            stage = 2;
                    }
                }
                if (gq[0].ready && fbAper && doorbellMap && stage >= 0) {
                    if (probeQueueWake(gq[0], 100))
                        fenceMask |= 2;
                }
                (void)gcAliveNow(grbm, l2Now);
                gPm.wakeFenceOk = fenceMask;
                gPm.wakeStage = stage;
                gPm.wakeGrbm = static_cast<int>(grbm);
                gPm.wakeL2 = static_cast<int>(l2Now);
                gPm.wakeGbAddr = static_cast<int>(rreg(0x263Eu));
                const uint32_t fbBase = rreg(PHX_MMMC_VM_FB_LOCATION_BASE) & 0x00FFFFFFu;
                if (grbm != 0 && grbm != 0xFFFFFFFFu && l2Now != 0xFFFFFFFFu && (l2Now & 1u) != 0)
                    wf |= 0x04u;
                if (fbBase == static_cast<uint32_t>(fbMcBase >> 24))
                    wf |= 0x08u;
                const bool alive = ((wf & 0x0Cu) == 0x0Cu) && gq[1].ready;
                if (alive)
                    wf |= 0x10u;
                gPm.wakeFlags = static_cast<int>(wf);
                phxWakeAux(wf);
                phxWakeTrace(0xB3u);
                if (alive) {
                    uint32_t surgical = gcRestored ? 4u : 0u, rebound = 0;
                    IOLockLock(gpuLock);
                    if (hadVcnOff)
                        vcnForget(); // ensure gMmvmOn == 0 BEFORE vmFlushTlb() so uninitialized MMHUB is never touched
                    if (rreg(0x292Fu) != 0xFFFFFFFFu || rreg(0x292Fu + 2u * 17u) != 0xFFFFFFFFu) {
                        for (uint32_t e = 0; e < 18u; e++) {
                            wreg(0x292Fu + 2u * e, 0xFFFFFFFFu);
                            wreg(0x2930u + 2u * e, 0x0000001Fu);
                        }
                        surgical |= 1u;
                    }
                    if (gFaultDef && ((rreg(kRegFaultCntl) & kFaultEnableDefault) != kFaultEnableDefault)) {
                        faultDefaultOn();
                        surgical |= 2u;
                    }
                    for (uint32_t i = 0; i < kNumUserVmids; i++) {
                        if (!hwv[i].ctx)
                            continue;
                        const uint32_t vmid = kFirstUserVmid + i;
                        VmCtx &c = vm[hwv[i].ctx - 1];
                        if (hadVcnOff)
                            c.usedVcn = false;
                        const uint32_t wantLo = static_cast<uint32_t>(c.phys | 3u);
                        const uint32_t wantHi = static_cast<uint32_t>(c.phys >> 32);
                        const uint32_t curLo = rreg(kRegCtx0BaseLo + 2u * vmid);
                        const uint32_t curHi = rreg(kRegCtx0BaseLo + 2u * vmid + 1);
                        const uint32_t curCntl = rreg(kRegCtx0Cntl + vmid);
                        if (gcRestored || curLo != wantLo || curHi != wantHi || (curCntl & 1u) == 0) {
                            wreg(kRegCtx0BaseLo + 2u * vmid, wantLo);
                            wreg(kRegCtx0BaseLo + 2u * vmid + 1, wantHi);
                            wreg(kRegCtx0StartLo + 2u * vmid, 0u);
                            wreg(kRegCtx0StartLo + 2u * vmid + 1, 0u);
                            wreg(kRegCtx0EndLo + 2u * vmid, 0xFFFFFFFFu);
                            wreg(kRegCtx0EndLo + 2u * vmid + 1, 0xFu);
                            wreg(kRegCtx0Cntl + vmid, 0x01FFFE07u);
                            c.gen++;
                            rebound++;
                            gPm.vmidDrops++;
                        }
                        gq[0].seenCtx[i] = 0;
                        gq[0].seenGen[i] = 0;
                        gq[1].seenCtx[i] = 0;
                        gq[1].seenGen[i] = 0;
                        vmFlushTlb(vmid);
                    }
                    if (surgical & 3u)
                        gPm.gcS0i3Restores++;
                    suspended = false;
                    draining = false;
                    deepIdleSleep = false;
                    IOLockWakeup(gpuLock, &resumeEvent, false);
                    IOLockUnlock(gpuLock);
                    gPm.deepIdleWakes++;
                    if (gIrqFence != 0)
                        ihRearmOnWake = true;
                    IOLog("PhxBringup: deep-idle wake: GPU alive (stage=%d fence=0x%x grbm=0x%08x l2=0x%08x fb=0x%x wf=0x%02x surg=0x%x reb=%u), queues resumed\n",
                          stage, fenceMask, grbm, l2Now, fbBase, wf, surgical, rebound);
                } else {
                    IOLockLock(gpuLock);
                    vcnForget();
                    deepIdleSleep = false;
                    IOLockUnlock(gpuLock);
                    IOLog("PhxBringup: deep-idle wake: GPU reset detected (stage=%d fence=0x%x grbm=0x%08x l2=0x%08x fb=0x%x wf=0x%02x), waiting for bring-up\n",
                          stage, fenceMask, grbm, l2Now, fbBase, wf);
                }
            }
        } else {
            gPm.wakeFlags = static_cast<int>(wf);
            phxWakeAux(wf);
            phxWakeTrace(0xB3u);
            IOLog("PhxBringup: wake: %s\n", suspended ? "waiting for the bring-up to adopt the queues again" : "nothing held");
        }
        if (ihRearmOnWake && ihLock) {
            phxWakeTrace(0xB7u);
            IOLockLock(ihLock);
            (void)ihEnableHwLocked();
            IOLockUnlock(ihLock);
            phxWakeTrace(0xB8u);
        }
        if (pci)
            pci->setProperty("phx-gpu-sleeping", kOSBooleanFalse);
        pmPaused = false;
        phxWakeTrace(0xB4u);
    }
    return IOPMAckImplied;
}

uint32_t PhxBringup::rreg(uint32_t reg) const {
    return reinterpret_cast<volatile uint32_t *>(mmio->getVirtualAddress())[reg];
}

void PhxBringup::wreg(uint32_t reg, uint32_t value) const {
    reinterpret_cast<volatile uint32_t *>(mmio->getVirtualAddress())[reg] = value;
}

// FB location (MC, 16 MiB units, FB_BASE bits 23:0) and the system physical address of the carve-out (FB_OFFSET << 24).
void PhxBringup::readFbLayout() {
    uint32_t base = rreg(PHX_MMMC_VM_FB_LOCATION_BASE) & 0x00FFFFFF;
    uint32_t top = rreg(PHX_MMMC_VM_FB_LOCATION_TOP) & 0x00FFFFFF;
    fbMcBase = static_cast<uint64_t>(base) << 24;
    fbSize = top >= base ? (static_cast<uint64_t>(top - base) + 1) << 24 : 0;
    fbPhys = static_cast<uint64_t>(rreg(PHX_MMMC_VM_FB_OFFSET)) << 24;
    setProperty("phx-fb-mc-base", fbMcBase, 64);
    setProperty("phx-fb-size", fbSize, 64);
    setProperty("phx-fb-phys", fbPhys, 64);
    // About This Mac / System Information name the GPU from the PCI device's "model" and size its memory from
    // "VRAM,totalMB"; without them the 780M read "Display, 15 MB" (the boot framebuffer)
    static const char kModel780[] = "AMD Radeon 780M";
    static const char kModel760[] = "AMD Radeon 760M";
    static const char kModel740[] = "AMD Radeon 740M";
    const char *model = kModel780;
    unsigned modelSize = sizeof(kModel780);
    if (topology) {
        if (topology->cu_active_number <= 4) {
            model = kModel740; modelSize = sizeof(kModel740);
        } else if (topology->cu_active_number <= 8) {
            model = kModel760; modelSize = sizeof(kModel760);
        }
    }
    if (OSData *m = OSData::withBytes(model, modelSize)) {
        pci->setProperty("model", m);
        m->release();
    }
    if (fbSize) {
        const uint32_t reportedMb = (fbSize >> 20) < 2048 ? 2048u : static_cast<uint32_t>(fbSize >> 20);
        pci->setProperty("VRAM,totalMB", reportedMb, 32);
    }
}

void PhxBringup::clearRing() {
    ringMc = ringOff = 0;
    cmdOff = cmdMc = fenceOff = fenceMc = 0;
    fenceCounter = 0;
    tmrOff = tmrMc = tmrSize = 0;
    fwBufOff = fwBufMc = fwBufSize = 0;
    tmrSetUp = false;
}

// Drain the host data path so the PSP sees our VRAM writes before we ring the doorbell (C2PMSG_67).
void PhxBringup::hdpFlush() const {
    if (hdpFlushDword)
        wreg(hdpFlushDword, 0);
    (void)rreg(0x0DE3);   // read-back barrier (GRBM_STATUS), as in the reference
}

// Read-only: count dwords from VRAM at byteOff, through the BAR0 aperture. Used by debug selector 102 to
// find the live console framebuffer and a free (all-zero) VRAM region for the PSP structures.
IOReturn PhxBringup::vramRead(uint32_t byteOff, uint32_t count, uint32_t *out) {
    if (!fbAper)
        return kIOReturnNotReady;
    if ((byteOff & 3) || (static_cast<uint64_t>(byteOff) + static_cast<uint64_t>(count) * 4) > fbAperLen)
        return kIOReturnBadArgument;
    volatile uint32_t *v = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + byteOff);
    for (uint32_t i = 0; i < count; i++)
        out[i] = v[i];
    return kIOReturnSuccess;
}

// Write one MMIO dword (bring-up experimentation; root + phxdebug only). Returns the readback.
IOReturn PhxBringup::writeReg(uint32_t reg, uint32_t value, uint32_t *readback, bool noReadback) {
    if (!mmio)
        return kIOReturnNotReady;
    if ((static_cast<uint64_t>(reg) + 1) * 4 > mmio->getLength())
        return kIOReturnBadArgument;
    GfxGuard awake(this);
    wreg(reg, value);
    __asm__ __volatile__("mfence" ::: "memory");
    // The read-back is wrong for registers whose index moves on every access (DCN's VPG_GENERIC_PACKET_DATA, LUT and
    // coefficient RAM data, DC_I2C_DATA): it shifted the following writes, and an AVI InfoFrame replayed that way came
    // out scrambled (a monitor that checks it blanked). A third input of 1 skips it.
    *readback = noReadback ? 0 : rreg(reg);
    return kIOReturnSuccess;
}

// Write one dword into VRAM at byteOff through the BAR0 aperture.
// op 1: allocate a physically contiguous buffer of a bytes (replaces any previous), out0 = physical address
// op 2: read dword at byte offset a -> out1;  op 3: write dword b at byte offset a;  op 4: free
IOReturn PhxBringup::sysMem(uint64_t op, uint64_t a, uint64_t b, uint64_t *out0, uint64_t *out1) {
    *out0 = *out1 = 0;
    if (!smuLock)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    IOReturn r = kIOReturnBadArgument;
    if (op == 1) {
        if (sysBuf) {
            sysBuf->release();
            sysBuf = nullptr;
        }
        if (a == 0 || a > (64ull << 20)) {
            r = kIOReturnBadArgument;
        } else {
            sysBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, a, 0x00007FFFFFFFF000ull);
            if (!sysBuf) {
                r = kIOReturnNoMemory;
            } else {
                bzero(sysBuf->getBytesNoCopy(), a);
                *out0 = sysBuf->getPhysicalAddress();
                *out1 = sysBuf->getLength();
                r = kIOReturnSuccess;
            }
        }
    } else if (!sysBuf) {
        r = kIOReturnNotReady;
    } else if (op == 4) {
        sysBuf->release();
        sysBuf = nullptr;
        r = kIOReturnSuccess;
    } else if ((a & 3) || sysBuf->getLength() < 4 || a > sysBuf->getLength() - 4) {
        r = kIOReturnBadArgument;
    } else {
        volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(sysBuf->getBytesNoCopy()) + a);
        if (op == 2) {
            __asm__ __volatile__("clflush (%0)\n\tmfence" ::"r"(p) : "memory");
            *out1 = *p;
            *out0 = sysBuf->getPhysicalAddress();
            r = kIOReturnSuccess;
        } else if (op == 3) {
            *p = static_cast<uint32_t>(b);
            __asm__ __volatile__("clflush (%0)\n\tmfence" ::"r"(p) : "memory"); // GPU walker may not snoop CPU caches
            r = kIOReturnSuccess;
        }
    }
    IOLockUnlock(smuLock);
    return r;
}

// ---- E8: GPU execution ------------------------------------------------------------------------------------
// Everything here reproduces what tools/phxctl/mesboot.c proved on the 780M: VMID 8 with a 4-level table in
// system memory (PDE = next|VALID|SYSTEM|SNOOPED, no BFS/TF since gmc_v11 has translate_further off), system-page
// PTEs with MTYPE 4, invalidation on engine 17, and an ACQUIRE/RELEASE_MEM GL2 writeback after each IB.
static inline void flushLine(const volatile void *p) {
    __asm__ __volatile__("clflush (%0)" ::"r"(p) : "memory");
}

uint32_t PhxBringup::ptIndex(const VmCtx &c, uint64_t phys) const {
    if (!c.ptHash || !c.ptPhys || !phys)
        return kPtMaxPages;
    uint32_t h = static_cast<uint32_t>(((phys >> 12) * 0x9E3779B97F4A7C15ull) >> 51) & (kPtHashSize - 1);
    for (uint32_t probe = 0; probe < kPtHashSize; probe++) {
        const uint16_t slot = c.ptHash[(h + probe) & (kPtHashSize - 1)];
        if (slot == 0)
            return kPtMaxPages;
        const uint32_t idx = static_cast<uint32_t>(slot - 1);
        if (idx < kPtMaxPages && c.ptPhys[idx] == phys)
            return idx;
    }
    return kPtMaxPages;
}

uint64_t *PhxBringup::ptTableByIdx(const VmCtx &c, uint32_t idx) const {
    if (idx >= kPtMaxPages)
        return nullptr;
    IOBufferMemoryDescriptor *b = c.chunk[idx / kPtChunkPages];
    if (!b)
        return nullptr;
    return reinterpret_cast<uint64_t *>(static_cast<uint8_t *>(b->getBytesNoCopy()) +
                                        static_cast<size_t>(idx % kPtChunkPages) * 4096);
}

uint64_t *PhxBringup::ptTable(const VmCtx &c, uint64_t phys) const {
    return ptTableByIdx(c, ptIndex(c, phys));
}

// The physical address of table i, allocating (zeroed, flushed) the wired non-contiguous chunk it lives in; 0 on failure.
uint64_t PhxBringup::ptTablePhys(VmCtx &c, uint32_t i) {
    const uint32_t k = i / kPtChunkPages;
    if (k >= kPtChunks || !c.ptPhys || !c.ptHash)
        return 0;
    if (!c.chunk[k]) {
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, kPtChunkBytes, PAGE_SIZE);
        if (!b) {
            OSIncrementAtomic(&gVmPtFail);
            return 0;
        }
        uint64_t segPhys[kPtChunkPages];
        for (uint32_t j = 0; j < kPtChunkPages; j++) {
            IOByteCount segLen = 0;
            const addr64_t pa = b->getPhysicalSegment(static_cast<IOByteCount>(j) * 4096, &segLen, kIOMemoryMapperNone);
            if (!pa || (pa & ~kPtAddrMask) != 0) {
                b->release();
                OSIncrementAtomic(&gVmPtFail);
                return 0;
            }
            segPhys[j] = pa;
        }
        uint8_t *p = static_cast<uint8_t *>(b->getBytesNoCopy());
        bzero(p, kPtChunkBytes);
        for (uint32_t o = 0; o < kPtChunkBytes; o += 64)
            flushLine(p + o);
        c.chunk[k] = b;
        const uint32_t base = k * kPtChunkPages;
        for (uint32_t j = 0; j < kPtChunkPages; j++) {
            const uint32_t idx = base + j;
            const uint64_t pa = segPhys[j];
            c.ptPhys[idx] = pa;
            uint32_t h = static_cast<uint32_t>(((pa >> 12) * 0x9E3779B97F4A7C15ull) >> 51) & (kPtHashSize - 1);
            for (uint32_t probe = 0; probe < kPtHashSize; probe++) {
                uint16_t &slot = c.ptHash[(h + probe) & (kPtHashSize - 1)];
                if (slot == 0) {
                    slot = static_cast<uint16_t>(idx + 1);
                    break;
                }
            }
        }
    }
    return c.ptPhys[i];
}

uint64_t PhxBringup::ptAllocPage(VmCtx &c, uint32_t &outIdx) {
    uint32_t idx = 0;
    uint64_t pa = 0;
    if (c.freeCount > 0) {
        idx = c.ptFree[--c.freeCount];
        pa = c.ptPhys[idx];
    } else if (c.used >= c.pages) {
        OSIncrementAtomic(&gVmPtExhaust);
        return 0;
    } else {
        pa = ptTablePhys(c, c.used);
        if (!pa)
            return 0;
        idx = c.used++;
    }
    c.ptRefs[idx] = 0;
    c.active++;
    if (c.active > gVmPtMax)
        gVmPtMax = c.active;
    outIdx = idx;
    return pa;
}

uint64_t *PhxBringup::vmPte(VmCtx &c, uint64_t va, bool alloc, uint32_t *outLeafIdx) {
    uint32_t pathIdx[4]{};
    uint64_t *pathEnt[3]{};
    bool created[3]{};
    pathIdx[0] = 0;
    for (int lvl = 0; lvl < 3; lvl++) {
        const int shift = 39 - lvl * 9;
        uint64_t *t = ptTableByIdx(c, pathIdx[lvl]);
        if (!t)
            return nullptr;
        uint64_t *e = t + ((va >> shift) & 511);
        pathEnt[lvl] = e;
        if (!(*e & 1)) {
            if (!alloc)
                return nullptr;
            uint32_t childIdx = 0;
            const uint64_t child = ptAllocPage(c, childIdx);
            if (!child) {
                for (int u = lvl - 1; u >= 0 && created[u]; u--) {
                    *pathEnt[u] = 0;
                    flushLine(pathEnt[u]);
                    if (c.ptRefs[pathIdx[u]] > 0)
                        c.ptRefs[pathIdx[u]]--;
                    if (c.freeCount < kPtMaxPages)
                        c.ptFree[c.freeCount++] = static_cast<uint16_t>(pathIdx[u + 1]);
                    if (c.active > 1)
                        c.active--;
                }
                return nullptr;
            }
            *e = child | 7;
            flushLine(e);
            c.ptRefs[pathIdx[lvl]]++;
            pathIdx[lvl + 1] = childIdx;
            created[lvl] = true;
        } else {
            const uint32_t childIdx = ptIndex(c, *e & kPtAddrMask);
            if (childIdx >= kPtMaxPages)
                return nullptr;
            pathIdx[lvl + 1] = childIdx;
        }
    }
    uint64_t *leaf = ptTableByIdx(c, pathIdx[3]);
    if (!leaf)
        return nullptr;
    if (outLeafIdx)
        *outLeafIdx = pathIdx[3];
    return leaf + ((va >> 12) & 511);
}

void PhxBringup::vmFlushTlb(uint32_t vmid) const {
    GfxGuard awake(this);
    __asm__ __volatile__("mfence" ::: "memory");
    if (rreg(kRegInvEng17Ack) & (1u << vmid))
        OSIncrementAtomic(&gInvStaleAck);
    // Match Linux gfxhub_v3_0_get_invalidate_req(vmid, 0): invalidate only `vmid` (never hammer VMID 0's ring/MES GART TLBs).
    wreg(kRegInvEng17Req, 0x00F80000u | (1u << vmid));
    // up to 100 ms (was 1 ms, and a missing ack went unnoticed): a submission must not run on stale translations
    uint32_t us = 0;
    while (!(rreg(kRegInvEng17Ack) & (1u << vmid))) {
        if (us >= 100000) { OSIncrementAtomic(&gInvTimeouts); break; }
        IODelay(us < 1000 ? 1 : 10);
        us += us < 1000 ? 1 : 10;
    }
    OSIncrementAtomic(&gInvCount);
    if (us > gInvMaxUs)
        gInvMaxUs = us;
    // MMHUB holds translations only for contexts VCN has run in. Every map and unmap of every process used to
    // invalidate it too (several thousand times a minute, most of them WindowServer's), next to a running decode.
    if (gMmvmOn && vmid >= kFirstUserVmid && vmid < kFirstUserVmid + kNumUserVmids) {
        const uint32_t h = hwv[vmid - kFirstUserVmid].ctx;
        if (gMmFlushAll || (h && vm[h - 1].usedVcn))
            mmhubFlush(vmid);
        else
            gMmvmFlushSkipped++;
    }
}

// gmc_v11_0_flush_gpu_tlb on MMHUB (engine 17, with its semaphore: a read that returns 1 takes it)
void PhxBringup::mmhubFlush(uint32_t vmid) const {
    uint32_t us = 0;
    while (!(rreg(kMmEng17Sem) & 1)) {
        if (++us > 100000) { gMmvmFlushTimeouts++; return; }
        IODelay(1);
    }
    wreg(kMmEng17Req, 0x00F80000u | (1u << vmid));
    uint32_t t = 0;
    while (!(rreg(kMmEng17Ack) & (1u << vmid))) {
        if (++t > 100000) { gMmvmFlushTimeouts++; break; }
        IODelay(1);
    }
    wreg(kMmEng17Sem, 0);
    wreg(kMmBankSel, rreg(kMmBankSel) | 1u << 25);
    (void)rreg(kMmBankSel);
    gMmvmFlushes++;
    if (t > gMmvmFlushMaxUs)
        gMmvmFlushMaxUs = t;
}

// Takes a free context: empty tables (root only), no hardware VMID until its first submission. Returns its handle,
// 0 when all kMaxCtx are in use.
uint32_t PhxBringup::vmidAlloc() {
    if (!gpuReady())
        return 0;
    IOLockLock(gpuLock);
    for (uint32_t i = 0; i < kMaxCtx; i++) {
        VmCtx &c = vm[i];
        if (c.busy)
            continue;
        if (!c.ptPhys) {
            c.ptPhys = static_cast<uint64_t *>(IOMallocZero(sizeof(uint64_t) * kPtMaxPages));
            c.ptHash = static_cast<uint16_t *>(IOMallocZero(sizeof(uint16_t) * kPtHashSize));
            c.ptRefs = static_cast<uint16_t *>(IOMallocZero(sizeof(uint16_t) * kPtMaxPages));
            c.ptFree = static_cast<uint16_t *>(IOMallocZero(sizeof(uint16_t) * kPtMaxPages));
            if (!c.ptPhys || !c.ptHash || !c.ptRefs || !c.ptFree) {
                if (c.ptPhys) { IOFree(c.ptPhys, sizeof(uint64_t) * kPtMaxPages); c.ptPhys = nullptr; }
                if (c.ptHash) { IOFree(c.ptHash, sizeof(uint16_t) * kPtHashSize); c.ptHash = nullptr; }
                if (c.ptRefs) { IOFree(c.ptRefs, sizeof(uint16_t) * kPtMaxPages); c.ptRefs = nullptr; }
                if (c.ptFree) { IOFree(c.ptFree, sizeof(uint16_t) * kPtMaxPages); c.ptFree = nullptr; }
                OSIncrementAtomic(&gVmPtFail);
                break;
            }
        }
        if (!c.chunk[0]) {
            c.phys = ptTablePhys(c, 0);
            if (!c.phys)
                break;
        }
        c.pages = kPtMaxPages;
        c.used = 1;
        c.freeCount = 0;
        c.active = 1;
        c.ptRefs[0] = 0;
        if (c.active > gVmPtMax)
            gVmPtMax = c.active;
        c.busy = true;
        c.hw = 0;
        IOLockUnlock(gpuLock);
        return i + 1;
    }
    IOLockUnlock(gpuLock);
    return 0;
}

// Non-blocking VMID bind/evict (gpuLock held): returns the VMID `handle` already owns, a free VMID, or the LRU VMID
// whose per-queue submissions ([0]=compute, [1]=gfx, [2]=vcn) have ALL retired on their respective queues.
// Returns 0 immediately if all 8 hardware VMIDs are genuinely busy so callers release gpuLock before waiting.
uint32_t PhxBringup::vmBindTryLocked(uint32_t handle) {
    VmCtx &c = vm[handle - 1];
    const uint64_t now = ++hwTick;
    if (c.hw) {
        hwv[c.hw - kFirstUserVmid].lastUse = now;
        return c.hw;
    }
    if (gq[2].ready)
        (void)gpuRetiredMask(4u); // refresh VCN lost-fence / stuck detection without coupling GFX to VCN
    const uint64_t qDone[3] = {
        gq[0].ready ? queueFence(gq[0]) : ~0ull,
        gq[1].ready ? queueFence(gq[1]) : ~0ull,
        (!gq[2].ready || gVcnStuck) ? ~0ull : queueFence(gq[2]),
    };
    int pick = -1;
    uint64_t oldest = ~0ull;
    for (uint32_t i = 0; i < kNumUserVmids; i++) {
        if (!hwv[i].ctx) {
            pick = static_cast<int>(i);
            break;
        }
        if (hwv[i].lastSeq[0] <= qDone[0] &&
            hwv[i].lastSeq[1] <= qDone[1] &&
            hwv[i].lastSeq[2] <= qDone[2] &&
            hwv[i].lastUse < oldest) {
            oldest = hwv[i].lastUse;
            pick = static_cast<int>(i);
        }
    }
    if (pick < 0)
        return 0;
    HwVmid &h = hwv[pick];
    if (h.ctx)
        vm[h.ctx - 1].hw = 0;
    h.ctx = handle;
    h.lastSeq[0] = h.lastSeq[1] = h.lastSeq[2] = 0;
    h.lastUse = now;
    __atomic_fetch_add(&h.bindGen, 1u, __ATOMIC_RELEASE);
    const uint32_t vmid = kFirstUserVmid + static_cast<uint32_t>(pick);
    c.hw = vmid;
    c.gen++;
    c.usedVcn = false;
    // Force an in-ring VM flush on both compute and gfx queues the first time this reassigned VMID submits.
    gq[0].seenCtx[pick] = 0;
    gq[0].seenGen[pick] = 0;
    gq[1].seenCtx[pick] = 0;
    gq[1].seenGen[pick] = 0;
    GfxGuard awake(this);
    wreg(kRegCtx0BaseLo + 2 * vmid, static_cast<uint32_t>(c.phys | 3));
    wreg(kRegCtx0BaseLo + 2 * vmid + 1, static_cast<uint32_t>(c.phys >> 32));
    wreg(kRegCtx0Cntl + vmid, 0x01fffe07);
    wreg(kRegCtx0StartLo + 2 * vmid, 0);
    wreg(kRegCtx0StartLo + 2 * vmid + 1, 0);
    wreg(kRegCtx0EndLo + 2 * vmid, 0xffffffff);
    wreg(kRegCtx0EndLo + 2 * vmid + 1, 0xf);
    if (gMmvmOn) {   // the same tables for VCN on MMHUB
        wreg(kMmCtx0BaseLo + 2 * vmid, static_cast<uint32_t>(c.phys | 1));
        wreg(kMmCtx0BaseLo + 2 * vmid + 1, static_cast<uint32_t>(c.phys >> 32));
        wreg(kMmCtx0StartLo + 2 * vmid, 0);
        wreg(kMmCtx0StartLo + 2 * vmid + 1, 0);
        wreg(kMmCtx0EndLo + 2 * vmid, 0xffffffff);
        wreg(kMmCtx0EndLo + 2 * vmid + 1, 0xf);
        wreg(kMmCtx0Cntl + vmid, 0x01fffe07);
        mmhubFlush(vmid);   // whatever the VMID's last owner left there
    }
    vmFlushTlb(vmid);
    return vmid;
}

// Returns a context once the GPU queues this client used are past its last submission (bounded wait): the tables
// used so far are cleared, so nothing the client mapped stays reachable, and its hardware VMID (if any) is freed.
void PhxBringup::vmidFree(uint32_t handle, uint64_t lastSeq, uint32_t qmask) {
    if (!gpuLock || !handle || handle > kMaxCtx)
        return;
    const uint32_t qm = qmask ? qmask : 7u;
    int waitMs = gHangMs > 0 ? (gHangMs + 500) : 2000;
    if (waitMs < 2000) waitMs = 2000;
    if (waitMs > 6000) waitMs = 6000;
    for (int i = 0; i < waitMs && lastSeq && gpuRetiredMask(qm) < lastSeq; i++)
        IOSleep(1);
    if (lastSeq && (qm & 3u) && gpuRetiredMask(qm) < lastSeq && !suspended && !isSleeping && mmio) {
        uint32_t killVmid = 0, killGen = 0;
        IOLockLock(gpuLock);
        if (vmCtx(handle) && vm[handle - 1].hw) {
            killVmid = vm[handle - 1].hw;
            killGen = __atomic_load_n(&hwv[killVmid - kFirstUserVmid].bindGen, __ATOMIC_ACQUIRE);
        }
        IOLockUnlock(gpuLock);
        if (killVmid) {
            for (uint32_t qi = 0; qi < 2; qi++) {
                if ((qm & (1u << qi)) && gq[qi].ready && queueFence(gq[qi]) < lastSeq)
                    killWavesBurst(gq[qi], lastSeq, killVmid, false, killGen, nullptr, 30);
            }
        }
    }
    IOLockLock(gpuLock);
    if (!vmCtx(handle)) {
        IOLockUnlock(gpuLock);
        return;
    }
    VmCtx &c = vm[handle - 1];
    if (c.chunk[0]) {
        const uint32_t n = c.used < kPtChunkPages ? c.used : kPtChunkPages;
        uint8_t *p = static_cast<uint8_t *>(c.chunk[0]->getBytesNoCopy());
        bzero(p, static_cast<size_t>(n) * 4096);
        for (uint32_t o = 0; o < n * 4096u; o += 64)
            flushLine(p + o);
    }
    for (uint32_t k = 1; k < kPtChunks; k++) {
        if (c.chunk[k]) {
            c.chunk[k]->release();
            c.chunk[k] = nullptr;
        }
    }
    if (c.ptPhys && c.ptHash) {
        bzero(c.ptPhys + kPtChunkPages, sizeof(uint64_t) * (kPtMaxPages - kPtChunkPages));
        bzero(c.ptHash, sizeof(uint16_t) * kPtHashSize);
        if (c.chunk[0]) {
            for (uint32_t j = 0; j < kPtChunkPages; j++) {
                const uint64_t pa = c.ptPhys[j];
                if (!pa)
                    continue;
                uint32_t h = static_cast<uint32_t>(((pa >> 12) * 0x9E3779B97F4A7C15ull) >> 51) & (kPtHashSize - 1);
                for (uint32_t probe = 0; probe < kPtHashSize; probe++) {
                    uint16_t &slot = c.ptHash[(h + probe) & (kPtHashSize - 1)];
                    if (slot == 0) {
                        slot = static_cast<uint16_t>(j + 1);
                        break;
                    }
                }
            }
        }
    }
    if (c.hw) {
        if (!suspended && !isSleeping)
            vmFlushTlb(c.hw);
        const uint32_t vi = c.hw - kFirstUserVmid;
        hwv[vi].ctx = 0;
        hwv[vi].lastSeq[0] = hwv[vi].lastSeq[1] = hwv[vi].lastSeq[2] = 0;
        gq[0].seenCtx[vi] = 0;
        gq[0].seenGen[vi] = 0;
        gq[1].seenCtx[vi] = 0;
        gq[1].seenGen[vi] = 0;
        __atomic_fetch_add(&hwv[vi].bindGen, 1u, __ATOMIC_RELEASE);
        c.hw = 0;
    }
    if (c.ptRefs && c.used)
        bzero(c.ptRefs, static_cast<size_t>(c.used) * sizeof(uint16_t));
    c.used = 1;
    c.freeCount = 0;
    c.active = 0;
    c.usedVcn = false;
    c.busy = false;
    IOLockUnlock(gpuLock);
}

IOReturn PhxBringup::adoptQueue(const uint64_t in[6]) {
    if (!fbAper || !doorbellMap || !mmio || !fbMcBase || !gpuLock)
        return kIOReturnNotReady;
    // in[5] = fence offset | queue index (0 compute, 1 gfx): the fence is 8-byte aligned, so bit 0 is free
    const uint64_t ringOff = in[0], ringDw = in[1], wbOff = in[2], dbByte = in[3], wptr = in[4], fenceOff = in[5] & ~1ull;
    const uint32_t qi = static_cast<uint32_t>(in[5] & 1);
    const uint64_t dbLen = doorbellMap->getLength();
    if (ringDw < 256 || ringDw > 65536 || (ringDw & (ringDw - 1)) || (ringOff & 0xFF) ||
        fbAperLen < 32 || ringDw * 4 > fbAperLen || ringOff > fbAperLen - ringDw * 4 ||
        (wbOff & 7) || wbOff > fbAperLen - 32 || (fenceOff & 7) || fenceOff > fbAperLen - 8 ||
        (dbByte & 7) || dbLen < 8 || dbByte > dbLen - 8)
        return kIOReturnBadArgument;
    IOLockLock(gpuLock);
    GpuQueue &q = gq[qi];
    bzero(&q, sizeof(q));
    // A queue is adopted at boot and again after a wake from hibernation, when the GPU has been through a power cycle
    // and the bring-up ran a second time. The page tables of every client context are system memory and came back with
    // the hibernation image, but the page-table base registers of the hardware VMIDs did not: forget the bindings, so
    // the next submission of each context programs its VMID again (vmBind) instead of running on an unmapped one.
    if (qi == 0) {
        gfxPgOn = false; gfxOffAllowed = false;   // a fresh bring-up: RLC power gating and the PMFW's allow are gone
        cgOn = false; gPm.cgState = 0;
        deepIdleSleep = false;
        vcnForget();                              // and so are VCN and the MMHUB translation setup
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxCtx; i++)
            if (vm[i].hw) { vm[i].hw = 0; n++; }
        for (uint32_t i = 0; i < kNumUserVmids; i++) {
            hwv[i].ctx = 0;
            hwv[i].lastSeq[0] = hwv[i].lastSeq[1] = hwv[i].lastSeq[2] = 0;
            __atomic_fetch_add(&hwv[i].bindGen, 1u, __ATOMIC_RELEASE);
        }
        if (n)
            IOLog("PhxBringup: re-adoption: %u VMID binding(s) dropped\n", n);
    }
    q.gfx = qi == 1;
    q.ringOff = static_cast<uint32_t>(ringOff);
    q.ringDw = static_cast<uint32_t>(ringDw);
    q.wbOff = static_cast<uint32_t>(wbOff);
    q.fenceOff = static_cast<uint32_t>(fenceOff);
    q.dbByte = dbByte;
    q.wptr = q.doneEnd = wptr;
    volatile uint32_t *fence = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + fenceOff);
    fence[0] = static_cast<uint32_t>(gSeq);
    fence[1] = static_cast<uint32_t>(gSeq >> 32);
    hdpFlush();
    q.ready = true;
    if (qi == 1 && (suspended || draining)) {   // the gfx queue is adopted last: the GPU is whole again
        suspended = false;
        draining = false;
        IOLockWakeup(gpuLock, &resumeEvent, false);
        IOLog("PhxBringup: resume: submissions released\n");
    }
    if (qi == 1 && gFaultDef)
        faultDefaultOn();
    if (qi == 1 && sleepRef) { sleepRef = false; gfxRelease(); }
    IOLockUnlock(gpuLock);
    IOLog("PhxBringup: adopted %s queue ring=+0x%llx (%llu dw) wptr=%llu doorbell=+0x%llx\n",
          qi ? "gfx" : "compute", ringOff, ringDw, wptr, dbByte);
    return kIOReturnSuccess;
}

// PhxAccel (the NullMoth accelerator in its AMD configuration) starts only on a GPU marked as driven; matching is
// re-run so the accelerator personality, refused at boot, is offered the device again.
IOReturn PhxBringup::claimAccel() {
    if (!pci || !gpuReady())
        return kIOReturnNotReady;
    pci->setProperty("nmxgpu-claimed", kOSBooleanTrue);
    pci->registerService();
    IOLog("PhxBringup: GPU claimed for PhxAccel, matching re-run\n");
    return kIOReturnSuccess;
}

IOReturn PhxBringup::vmMap(uint32_t handle, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size, bool readOnly) {
    if (!vmCtx(handle))
        return kIOReturnNotReady;
    VmCtx &c = vm[handle - 1];
    const uint64_t pteFlags = readOnly ? kPteSysRoFlags : kPteSysFlags;
    IOReturn r = kIOReturnSuccess;
    uint64_t mapped = 0;
    IOLockLock(gpuLock);
    for (uint64_t p = 0; p < size; p += 4096) {
        IOByteCount segLen = 0;
        const addr64_t pa = md->getPhysicalSegment(off + p, &segLen, kIOMemoryMapperNone);
        uint32_t leafIdx = 0;
        uint64_t *pte = pa ? vmPte(c, va + p, true, &leafIdx) : nullptr;
        if (!pte) {
            r = pa ? kIOReturnNoMemory : kIOReturnVMError;
            break;
        }
        if (!(*pte & 1))
            c.ptRefs[leafIdx]++;
        *pte = (pa & kPtAddrMask) | pteFlags;
        flushLine(pte);
        mapped = p + 4096;
    }
    if (r != kIOReturnSuccess && mapped > 0)
        vmUnmapLocked(c, va, mapped);
    c.gen++;
    if (c.hw && !suspended)   // an unbound or suspended context is flushed when next bound
        vmFlushTlb(c.hw);
    IOLockUnlock(gpuLock);
    return r;
}

void PhxBringup::vmUnmapLocked(VmCtx &c, uint64_t va, uint64_t size) {
    for (uint64_t p = 0; p < size; p += 4096) {
        const uint64_t curVa = va + p;
        uint32_t pathIdx[4]{};
        uint64_t *pathEnt[3]{};
        pathIdx[0] = 0;
        bool present = true;
        for (int lvl = 0; lvl < 3; lvl++) {
            const int shift = 39 - lvl * 9;
            uint64_t *t = ptTableByIdx(c, pathIdx[lvl]);
            if (!t) { present = false; break; }
            uint64_t *e = t + ((curVa >> shift) & 511);
            if (!(*e & 1)) { present = false; break; }
            const uint32_t childIdx = ptIndex(c, *e & kPtAddrMask);
            if (childIdx >= kPtMaxPages) { present = false; break; }
            pathEnt[lvl] = e;
            pathIdx[lvl + 1] = childIdx;
        }
        if (!present)
            continue;
        uint64_t *leaf = ptTableByIdx(c, pathIdx[3]);
        if (!leaf)
            continue;
        uint64_t *pte = leaf + ((curVa >> 12) & 511);
        if (!(*pte & 1))
            continue;
        *pte = 0;
        flushLine(pte);
        if (c.ptRefs[pathIdx[3]] > 0)
            c.ptRefs[pathIdx[3]]--;
        for (int lvl = 2; lvl >= 0 && c.ptRefs[pathIdx[lvl + 1]] == 0; lvl--) {
            *pathEnt[lvl] = 0;
            flushLine(pathEnt[lvl]);
            if (c.ptRefs[pathIdx[lvl]] > 0)
                c.ptRefs[pathIdx[lvl]]--;
            if (c.freeCount < kPtMaxPages)
                c.ptFree[c.freeCount++] = static_cast<uint16_t>(pathIdx[lvl + 1]);
            if (c.active > 1)
                c.active--;
            OSIncrementAtomic(&gVmPtReclaimed);
        }
    }
}

IOReturn PhxBringup::vmUnmap(uint32_t handle, uint64_t va, uint64_t size) {
    if (!vmCtx(handle))
        return kIOReturnNotReady;
    VmCtx &c = vm[handle - 1];
    IOLockLock(gpuLock);
    vmUnmapLocked(c, va, size);
    c.gen++;
    if (c.hw && !suspended)
        vmFlushTlb(c.hw);
    IOLockUnlock(gpuLock);
    return kIOReturnSuccess;
}

void PhxBringup::ringPut(GpuQueue &q, uint32_t idx, uint32_t value) {
    const uint64_t slot = (q.wptr + idx) & (q.ringDw - 1);
    *reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.ringOff + slot * 4) = value;
}

uint64_t PhxBringup::queueFence(const GpuQueue &q) const {
    const volatile uint32_t *f = reinterpret_cast<const volatile uint32_t *>(fbAper->getVirtualAddress() + q.fenceOff);
    if (q.vcn) {   // VCN_ENC_CMD_FENCE writes the low 32 bits of the sequence only
        const uint32_t hwLo = f[0];
        __asm__ __volatile__("" ::: "memory");
        if (hwLo == 0xFFFFFFFFu)
            return gVcnForced;
        const uint64_t cur = __atomic_load_n(&gSeq, __ATOMIC_ACQUIRE);
        uint64_t v = (cur & ~0xFFFFFFFFull) | hwLo;
        if (v > cur)
            v = (v >= (1ull << 32)) ? (v - (1ull << 32)) : 0ull;
        return v > gVcnForced ? v : gVcnForced;
    }
    return static_cast<uint64_t>(f[0]) | (static_cast<uint64_t>(f[1]) << 32);
}

// Everything up to the returned sequence has finished: the oldest submission still running on any queue, minus one.
// Lock-free reader: an entry is written before `tail` moves past it.
uint64_t PhxBringup::gpuRetiredMask(uint32_t qmask) const {
    if (suspended)
        return retiredAtSleep;   // the fences are in VRAM, which is gone until the queues are adopted again
    uint64_t r = gSeqPub;   // read before the queues: every entry up to it is visible below
    for (uint32_t qi = 0; qi < 3; qi++) {
        const GpuQueue &q = gq[qi];
        if (!q.ready || !(qmask & (1u << qi)))
            continue;
        const uint64_t done = queueFence(q);
        const uint32_t head = q.head;
        const uint32_t tail = q.tail;
        uint32_t count = tail - head;
        if (count > 64u)
            count = 64u;
        for (uint32_t off = 0; off < count; off++) {
            const uint32_t i = head + off;
            if (q.fseq[i & 63] > done && q.vcn) {
                const uint64_t nowAbs = mach_absolute_time();
                const uint64_t subAbs = gVcnSubAbs[i & 63];
                uint64_t ns = 0;
                if (nowAbs > subAbs)
                    absolutetime_to_nanoseconds(nowAbs - subAbs, &ns);
                // the ring has been consumed but the fence did not move: the fence write was lost, not the job
                if (ns > 500000000ull && rreg(kVcnRbRptr) == static_cast<uint32_t>(q.wptr & (q.ringDw - 1)) &&
                    rreg(kVcnRbWptr) == static_cast<uint32_t>(q.wptr & (q.ringDw - 1))) {
                    const uint64_t last = q.fseq[(tail - 1) & 63];
                    if (last > gVcnForced) {
                        gVcnLostSeq = q.fseq[i & 63];
                        gVcnLostFence = static_cast<uint32_t>(done);
                        gVcnLostAgeMs = static_cast<uint32_t>(ns / 1000000);
                        gVcnLostFences++;
                        gVcnForced = last;
                    }
                    gVcnStuck = 0;
                    break;   // everything on this queue counts as finished
                }
                // a hung VCN must not stall the GFX waits: past 2 s the entry stops counting
                if (gVcnStuck)
                    break;
                if (ns / 1000000 > gVcnMaxPendMs)
                    gVcnMaxPendMs = static_cast<uint32_t>(ns / 1000000);
                if (ns > 10000000000ull) {   // 10 s (waits are per client now, so this holds back the video client only)
                    if (OSCompareAndSwap(0, 1, reinterpret_cast<volatile UInt32 *>(&gVcnStuck)))
                        OSIncrementAtomic(&gVcnStuckCount);
                    break;
                }
            }
            if (q.fseq[i & 63] > done) {
                if (q.fseq[i & 63] - 1 < r)
                    r = q.fseq[i & 63] - 1;
                break;
            }
        }
    }
    return r;
}

IOReturn PhxBringup::gpuSubmit(uint32_t handle, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut) {
    if (!gpuLock)
        return kIOReturnNotReady;
    uint64_t tStart = mach_absolute_time();
    uint64_t maxWaitAbs = 0;
    nanoseconds_to_absolutetime(2000000000ull, &maxWaitAbs);   // 2.0 s bounded wall-clock wait
    uint32_t waitIters = 0;
    GpuQueue *qp = nullptr;
    uint32_t vmid = 0;
    IOLockLock(gpuLock);
    for (;;) {
        if (suspended || draining) {
            while (suspended || draining)
                IOLockSleep(gpuLock, &resumeEvent, THREAD_UNINT);
            tStart = mach_absolute_time();
            waitIters = 0;
        }
        // graphics IBs go to the gfx queue and compute IBs to the compute queue; with one of them missing, the other runs both
        qp = gfx ? (gq[1].ready ? &gq[1] : &gq[0]) : (gq[0].ready ? &gq[0] : &gq[1]);
        if (!qp->ready || !vmCtx(handle)) {
            IOLockUnlock(gpuLock);
            return kIOReturnNotReady;
        }
        GpuQueue &q = *qp;
        // +34 on gfx: pipeline_sync (7) + WRITE_DATA x2 (10) + WAIT_REG_MEM ENG0 (7) + PFP_SYNC_ME (2) + ACQUIRE_MEM (8)
        // +25 on compute: WRITE_DATA x2 (10) + WAIT_REG_MEM ENG1 (7) + ACQUIRE_MEM (8)
        const uint32_t need = n * 4u + 8u + (q.gfx ? 34u : 25u);
        if (need + 16u > q.ringDw) {
            IOLockUnlock(gpuLock);
            return kIOReturnBadArgument;
        }
        const uint64_t done = queueFence(q);
        while (q.head != q.tail && q.fseq[q.head & 63] <= done) {
            q.doneEnd = q.fend[q.head & 63];
            q.head++;
        }
        const bool ringOk = (q.tail - q.head < 63u) && (q.wptr + need - q.doneEnd <= q.ringDw - 16u);
        if (ringOk) {
            vmid = vmBindTryLocked(handle);
            if (vmid)
                break;
        }
        if (waitIters == 0)
            OSIncrementAtomic(ringOk ? &gVmidWaits : &gRingWaits);
        if (mach_absolute_time() - tStart >= maxWaitAbs) {
            OSIncrementAtomic(ringOk ? &gVmidTimeouts : &gRingTimeouts);
            IOLockUnlock(gpuLock);
            return kIOReturnBusy;
        }
        waitIters++;
        // Never hold global gpuLock across waits: prevents WindowServer/multi-client turnstile convoys.
        IOLockUnlock(gpuLock);
        if (waitIters <= 4u) {
            IODelay(50);
        } else if (gWaitLock) {
            uint64_t dl;
            clock_interval_to_deadline(500, kMicrosecondScale, &dl);
            IOLockLock(gWaitLock);
            IOLockSleepDeadline(gWaitLock, &gWaitEvent, *reinterpret_cast<AbsoluteTime *>(&dl), THREAD_UNINT);
            IOLockUnlock(gWaitLock);
        } else {
            IOSleep(1);
        }
        IOLockLock(gpuLock);
    }
    GpuQueue &q = *qp;
    const uint64_t fenceMc = fbMcBase + q.fenceOff;
    uint32_t k = 0;
    if (q.gfx && (gGfxRingFlush & 1)) {
        // Linux amdgpu_vm_flush + gfx_v11_0_ring_emit_vm_flush + gfx_v11_0_emit_mem_sync on the GFX queue (ENG0, PFP):
        // without in-ring CTX_BASE + ENG0 TLB invalidation + PFP_SYNC_ME, heavy VMID thrashing / vmMap bursts cause
        // GFX CP PFP to fetch IBs through stale UTCL1/L2 translations and permanently wedge the GFX ring.
        VmCtx &c = vm[handle - 1];
        const uint32_t vi = vmid - kFirstUserVmid;
        if (q.seenCtx[vi] != handle || q.seenGen[vi] != c.gen) {
            if ((gGfxRingFlush & 2) && q.tail != q.head) {
                const uint64_t prevSeq = q.fseq[(q.tail - 1u) & 63u];
                ringPut(q, k++, 0xC0053C00u);                      // WAIT_REG_MEM: pipeline_sync on prior GFX fence
                ringPut(q, k++, 0x00000113u);                      // ENGINE(1)[PFP] | OP(0) | MEM_SPACE(1) | FUNC(3)[==]
                ringPut(q, k++, static_cast<uint32_t>(fenceMc));
                ringPut(q, k++, static_cast<uint32_t>(fenceMc >> 32));
                ringPut(q, k++, static_cast<uint32_t>(prevSeq));
                ringPut(q, k++, 0xFFFFFFFFu);
                ringPut(q, k++, 0x00000004u);
            }
            const uint64_t base = c.phys | 3ull;
            ringPut(q, k++, 0xC0033700u);                          // WRITE_DATA, dst register, engine PFP | WR_CONFIRM
            ringPut(q, k++, 0x40100000u);
            ringPut(q, k++, kRegCtx0BaseLo + 2u * vmid);
            ringPut(q, k++, 0u);
            ringPut(q, k++, static_cast<uint32_t>(base));
            ringPut(q, k++, 0xC0033700u);
            ringPut(q, k++, 0x40100000u);
            ringPut(q, k++, kRegCtx0BaseLo + 2u * vmid + 1u);
            ringPut(q, k++, 0u);
            ringPut(q, k++, static_cast<uint32_t>(base >> 32));
            ringPut(q, k++, 0xC0053C00u);                          // WAIT_REG_MEM: write ENG0_REQ, wait ENG0_ACK
            ringPut(q, k++, 0x00000143u);                          // ENGINE(1)[PFP] | OP(1)[wr_wait_wr_reg] | FUNC(3)[==]
            ringPut(q, k++, kRegInvEng0Req);
            ringPut(q, k++, kRegInvEng0Ack);
            ringPut(q, k++, 0x00F80000u | (1u << vmid));
            ringPut(q, k++, 1u << vmid);
            ringPut(q, k++, 0x20u);
            ringPut(q, k++, 0xC0004200u);                          // PACKET3_PFP_SYNC_ME (mandatory on GFX11 GFX ring)
            ringPut(q, k++, 0x00000000u);
            if (gGfxRingFlush & 4) {
                ringPut(q, k++, 0xC0065800u);                      // gfx_v11_0_emit_mem_sync (ACQUIRE_MEM, GCR 0xc3b1)
                ringPut(q, k++, 0x00000000u);
                ringPut(q, k++, 0xFFFFFFFFu);
                ringPut(q, k++, 0x00FFFFFFu);
                ringPut(q, k++, 0x00000000u);
                ringPut(q, k++, 0x00000000u);
                ringPut(q, k++, 0x0000000Au);
                ringPut(q, k++, 0x0000C3B1u);
            }
            q.seenCtx[vi] = handle;
            q.seenGen[vi] = c.gen;
            OSIncrementAtomic(&gGfxRingFlushes);
        }
    }
    if (!q.gfx && gRingFlush) {
        // gfx_v11_0_ring_emit_vm_flush on the compute queue: the page-table base and a TLB invalidation of this VMID,
        // executed by the compute pipe itself (invalidation engine 1) right before the IBs. The MMIO invalidation
        // (engine 17, vmFlushTlb) did not reach that pipe reliably: the second process to use a VMID faulted on an IB
        // that was mapped (2026-11-25: kext walk valid, hub fault at the same VA), and the queue then stopped.
        VmCtx &c = vm[handle - 1];
        const uint32_t vi = vmid - kFirstUserVmid;
        if (q.seenCtx[vi] != handle || q.seenGen[vi] != c.gen) {
            const uint64_t base = c.phys | 3;
            ringPut(q, k++, 0xC0033700);                           // WRITE_DATA, dst register, engine ME
            ringPut(q, k++, 0);
            ringPut(q, k++, kRegCtx0BaseLo + 2 * vmid);
            ringPut(q, k++, 0);
            ringPut(q, k++, static_cast<uint32_t>(base));
            ringPut(q, k++, 0xC0033700);
            ringPut(q, k++, 0);
            ringPut(q, k++, kRegCtx0BaseLo + 2 * vmid + 1);
            ringPut(q, k++, 0);
            ringPut(q, k++, static_cast<uint32_t>(base >> 32));
            ringPut(q, k++, 0xC0053C00);                           // WAIT_REG_MEM: write reg0, wait (reg1 & mask) == ref
            ringPut(q, k++, 0x00000043);                           // register space, operation 1, function 3 (equal)
            ringPut(q, k++, kRegInvEng1Req);
            ringPut(q, k++, kRegInvEng1Ack);
            ringPut(q, k++, 0x00F80000u | (1u << vmid));
            ringPut(q, k++, 1u << vmid);
            ringPut(q, k++, 0x20);                                 // poll interval
            q.seenCtx[vi] = handle;
            q.seenGen[vi] = c.gen;
            OSIncrementAtomic(&gRingFlushes);
        }
    }
    if (!q.gfx && gComputeAcquire) {
        // Upstream PR #32: GFX11 MEC ACQUIRE_MEM (GCR_CNTL=0xc3b1: GLI/GLK/GLV/GL1/GL2 inv+wb) before reused compute IBs.
        ringPut(q, k++, 0xc0065800u);
        ringPut(q, k++, 0x00000000u);
        ringPut(q, k++, 0xffffffffu);
        ringPut(q, k++, 0x00ffffffu);
        ringPut(q, k++, 0x00000000u);
        ringPut(q, k++, 0x00000000u);
        ringPut(q, k++, 0x0000000au);
        ringPut(q, k++, 0x0000c3b1u);
    }
    for (uint32_t i = 0; i < n; i++) {
        ringPut(q, k++, 0xC0023F00);                               // INDIRECT_BUFFER
        // the CP wants the canonical (sign-extended) address: an upper-half IB (bit 47, where RADV puts them) with a
        // bare 16-bit high word silently wedges the queue
        const uint64_t cva = (ibVa[i] & (1ull << 47)) ? (ibVa[i] | 0xFFFF000000000000ull) : ibVa[i];
        ringPut(q, k++, static_cast<uint32_t>(cva) & ~3u);
        ringPut(q, k++, static_cast<uint32_t>(cva >> 32));
        // size | VMID, plus VALID on compute (gfx_v11_0_ring_emit_ib_compute; the gfx variant has no VALID bit)
        ringPut(q, k++, ibDw[i] | (q.gfx ? 0u : (1u << 23)) | (vmid << 24));
    }
    const uint64_t seq = __atomic_add_fetch(&gSeq, 1ull, __ATOMIC_ACQ_REL);
    hwv[vmid - kFirstUserVmid].lastSeq[q.gfx ? 1u : 0u] = seq;
    ringPut(q, k++, 0xC0064900);                                   // RELEASE_MEM, as gfx_v11_0_ring_emit_fence
    ringPut(q, k++, 0x06603514);                                   // GCR SEQ|GL2_WB|GLM_INV|GLM_WB, CP 3, CACHE_FLUSH_AND_INV_TS, idx 5
    const uint32_t relSel = irqFenceActive() ? 0x42000000u : 0x40000000u; // DATA_SEL 2 (64-bit) | INT_SEL 2 (EOP MSI when IRQ active)
    ringPut(q, k++, relSel);
    ringPut(q, k++, static_cast<uint32_t>(fenceMc));
    ringPut(q, k++, static_cast<uint32_t>(fenceMc >> 32));
    ringPut(q, k++, static_cast<uint32_t>(seq));
    ringPut(q, k++, static_cast<uint32_t>(seq >> 32));
    ringPut(q, k++, 0);
    q.wptr += k;
    q.fseq[q.tail & 63] = seq;
    q.fend[q.tail & 63] = q.wptr;
    q.fvmid[q.tail & 63] = vmid;
    q.fgen[q.tail & 63] = __atomic_load_n(&hwv[vmid - kFirstUserVmid].bindGen, __ATOMIC_ACQUIRE);
    __asm__ __volatile__("" ::: "memory");
    q.tail = q.tail + 1;
    __asm__ __volatile__("" ::: "memory");
    gSeqPub = seq;
    // BAR0 is write-combined: drain the WC buffers so the packets are in VRAM before the CP is told about them
    __asm__ __volatile__("sfence" ::: "memory");
    (void)*reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.ringOff);
    hdpFlush();
    volatile uint32_t *wb = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.wbOff + 16);
    wb[0] = static_cast<uint32_t>(q.wptr);
    wb[1] = static_cast<uint32_t>(q.wptr >> 32);
    __asm__ __volatile__("sfence" ::: "memory");
    (void)wb[0];
    hdpFlush();
    __asm__ __volatile__("mfence" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + q.dbByte) = q.wptr;
    IOLockUnlock(gpuLock);
    *seqOut = seq;
    return kIOReturnSuccess;
}

// --- VCN 4.0.2 unified ring and MMHUB VM translation (ported from Vermilion's phx_vcn_mmhub.cpp, MIT) ---------------

static uint64_t phxNowNs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

// gpuLock held, GPU up: the GFX hub's protection-fault default page (see debug.phx_faultdef)
void PhxBringup::faultDefaultOn() {
    if (!gFaultPage) {
        gFaultPage = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                                      4096, 0x00007FFFFFFFF000ull);
        if (!gFaultPage || gFaultPage->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(gFaultPage);
            IOLog("PhxBringup: no page for the GFX fault default\n");
            return;
        }
        bzero(gFaultPage->getBytesNoCopy(), 4096);
    }
    const uint64_t pa = gFaultPage->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    GfxGuard awake(this);
    wreg(kRegFaultDefLo, static_cast<uint32_t>(pa >> 12));
    wreg(kRegFaultDefHi, static_cast<uint32_t>(pa >> 44));
    wreg(kRegFaultCntl, rreg(kRegFaultCntl) | 0x2u | kFaultEnableDefault);
    wreg(kRegInvEng17Req, 0x00F80001u);   // VMID 0, every flush type
    for (int i = 0; i < 1000 && !(rreg(kRegInvEng17Ack) & 1u); i++)
        IODelay(1);
    gFaultDefApplied++;
    IOLog("PhxBringup: GFX fault default page 0x%llx, FAULT_CNTL 0x%x\n", pa, rreg(kRegFaultCntl));
}

int PhxBringup::vmWalk(char *b, size_t n) {
    if (!b || n == 0)
        return 0;
    const uint32_t vmid = static_cast<uint32_t>(gWalkVmid);
    const uint64_t va = static_cast<uint64_t>(gWalkVa) & 0x0000FFFFFFFFFFFFull;
    if (!mmio || !gpuLock || vmid < kFirstUserVmid || vmid >= kFirstUserVmid + kNumUserVmids)
        return snprintf(b, n, "set debug.phx_vmwalk_vmid (8..15) and debug.phx_vmwalk_va");
    auto clampAdd = [n](int cur, int r) -> int {
        if (r <= 0) return cur;
        size_t tot = static_cast<size_t>(cur) + static_cast<size_t>(r);
        return tot < n ? static_cast<int>(tot) : static_cast<int>(n - 1);
    };
    IOLockLock(gpuLock);
    const uint32_t handle = hwv[vmid - kFirstUserVmid].ctx;
    int o = clampAdd(0, snprintf(b, n, "vmid %u ctx %u va 0x%llx;", vmid, handle, va));
    if (handle && static_cast<size_t>(o) + 1 < n) {
        const VmCtx &c = vm[handle - 1];
        uint32_t regLo, regHi;
        { GfxGuard awake(this); regLo = rreg(kRegCtx0BaseLo + 2 * vmid); regHi = rreg(kRegCtx0BaseLo + 2 * vmid + 1); }
        o = clampAdd(o, snprintf(b + o, n - static_cast<size_t>(o),
                                 " root 0x%llx (hub base 0x%x_%08x, mm 0x%08x) used %u/%u (bump %u free %u);",
                                 c.phys, regHi, regLo, rreg(kMmCtx0BaseLo + 2 * vmid), c.active, c.pages, c.used, c.freeCount));
        uint64_t tbl = c.phys;
        for (int shift = 39; shift >= 12 && static_cast<size_t>(o) + 1 < n; shift -= 9) {
            const uint64_t *t = ptTable(c, tbl);
            if (!t) {
                o = clampAdd(o, snprintf(b + o, n - static_cast<size_t>(o), " L%d table 0x%llx not ours", shift, tbl));
                break;
            }
            const uint64_t e = t[(va >> shift) & 511];
            o = clampAdd(o, snprintf(b + o, n - static_cast<size_t>(o), " L%d[%llu]=0x%llx", shift, (va >> shift) & 511, e));
            if (!(e & 1))
                break;
            tbl = e & kPtAddrMask;
        }
    }
    IOLockUnlock(gpuLock);
    return o;
}

int PhxBringup::gcFaultStat(char *b, size_t n) {
    if (!mmio || !gpuReady())
        return snprintf(b, n, "gpu not ready");
    GfxGuard awake(this);
    const uint32_t st = rreg(kRegFaultStatus);
    return snprintf(b, n, "applied %u; FAULT_CNTL 0x%08x DEFAULT 0x%x_%08x; STATUS 0x%08x (vmid %u cid %u rw %u) ADDR 0x%x_%08x (page); tlb flushes %d stale-ack %d timeouts %d max %u us; ring flushes %d gfx %d; waits ring %d/%d vmid %d/%d",
                    gFaultDefApplied, rreg(kRegFaultCntl), rreg(kRegFaultDefHi), rreg(kRegFaultDefLo), st, (st >> 20) & 15,
                    (st >> 9) & 0x1ff, (st >> 18) & 1, rreg(kRegFaultAddrHi), rreg(kRegFaultAddrLo), (int)gInvCount, (int)gInvStaleAck,
                    (int)gInvTimeouts, gInvMaxUs, (int)gRingFlushes, (int)gGfxRingFlushes,
                    (int)gRingWaits, (int)gRingTimeouts, (int)gVmidWaits, (int)gVmidTimeouts);
}

// gpuLock held (or no submitter left): the hardware state behind the VCN queue and the MMHUB setup is gone
void PhxBringup::vcnForget() {
    gq[2].ready = false;
    gVcnOn = 0;
    gMmvmOn = 0;
    gVcnStuck = 0;
}

int PhxBringup::vcnCtl(int v) {
    if (!mmio || !fbAper || !fbMcBase)
        return ENXIO;
    if (!gVcnLock && !(gVcnLock = IOLockAlloc()))
        return ENOMEM;
    IOLockLock(gVcnLock);
    int r = 0;
    if (v == 0) {
        if (gpuLock && gq[2].ready) {
            IOLockLock(gpuLock);
            const bool idle = gVcnStuck || queueFence(gq[2]) >= (gq[2].head != gq[2].tail ? gq[2].fseq[(gq[2].tail - 1) & 63] : 0);
            if (idle && !gMmvmOn)
                gq[2].ready = false;
            else
                r = EBUSY;   // pending VCN work or MMHUB VM still on
            IOLockUnlock(gpuLock);
        }
        if (!r)
            gVcnOn = 0;
    } else if (v == 1) {
        const uint32_t ps = rreg(kVcnPowerStatus);
        if (ps == 0xFFFFFFFFu || (ps & 3) != 1) {
            gVcnLastErr = 1; r = ENODEV;   // VCN0 not powered up (no bring-up in this boot)
        } else {
            const uint64_t mc = static_cast<uint64_t>(rreg(kVcnRbBaseLo)) | (static_cast<uint64_t>(rreg(kVcnRbBaseHi)) << 32);
            const uint32_t rp = rreg(kVcnRbRptr), wp = rreg(kVcnRbWptr);
            const uint64_t off = mc - fbMcBase;
            // the ring must be 4 KiB of VRAM the CPU reaches through BAR0, with the fence page right behind it
            if (mc < fbMcBase || (off & 0xFFF) || off + 0x2000 > fbAperLen || rreg(kVcnRbSize) != kVcnRingDw ||
                (rreg(kVcnRbEnable) & 1) == 0) {
                gVcnLastErr = 2; r = EINVAL;
            } else if (rp != wp || (wp & 63) || wp >= kVcnRingDw) {
                gVcnLastErr = 3; r = EBUSY;    // not idle
            } else if (!gpuLock) {
                r = ENXIO;
            } else {
                IOLockLock(gpuLock);   // the ring is the third queue on the global sequence
                GpuQueue &q = gq[2];
                bzero(&q, sizeof(q));
                q.vcn = true;
                q.ringOff = static_cast<uint32_t>(off);
                q.ringDw = kVcnRingDw;
                q.fenceOff = static_cast<uint32_t>(off + 0x1000);
                q.wptr = q.doneEnd = wp;
                gVcnStuck = 0;
                gVcnForced = 0;
                *reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.fenceOff) = static_cast<uint32_t>(gSeq);
                __asm__ __volatile__("sfence" ::: "memory");
                hdpFlush();
                q.ready = true;
                IOLockUnlock(gpuLock);
                gVcnWptr = wp;
                gVcnOn = 1;
                gVcnLastErr = 0;
                IOLog("PhxBringup: adopted VCN0 ring=+0x%llx wptr=0x%x\n", off, wp);
            }
        }
    } else if (v == 2) {
        if (!gpuLock) {
            r = ENXIO;
        } else {
            IOLockLock(gpuLock);
            if (!gVcnOn || !gq[2].ready || suspended || draining ||
                queueFence(gq[2]) < (gq[2].head != gq[2].tail ? gq[2].fseq[(gq[2].tail - 1) & 63] : 0)) {
                r = gVcnOn ? EBUSY : EINVAL;
                IOLockUnlock(gpuLock);
            } else {
                GpuQueue &q = gq[2];
                for (uint32_t i = 0; i < 64; i++)
                    ringPut(q, i, i ? 0u : 0x00000001u);   // VCN_ENC_CMD_END + 63 VCN_ENC_CMD_NO_OP
                q.wptr += 64;
                q.doneEnd = q.wptr;   // nothing to retire: a ring test carries no fence
                const uint32_t nw = static_cast<uint32_t>(q.wptr & (kVcnRingDw - 1));
                __asm__ __volatile__("sfence" ::: "memory");
                hdpFlush();
                const uint64_t t0 = phxNowNs();
                wreg(kVcnRbWptr, nw);
                uint32_t rp = 0;
                for (int i = 0; i < 2000 && (rp = rreg(kVcnRbRptr)) != nw; i++)
                    IODelay(10);
                if (rp != nw) {
                    q.ready = false;
                    gVcnOn = 0;   // stuck: stop using it while gpuLock held
                }
                IOLockUnlock(gpuLock);
                gVcnLastUs = static_cast<uint32_t>((phxNowNs() - t0) / 1000);
                gVcnWptr = nw;
                if (rp == nw) {
                    gVcnTestsOk++;
                } else {
                    gVcnTestsFail++;
                    gVcnLastErr = 4;
                    r = ETIMEDOUT;
                }
            }
        }
    } else {
        r = EINVAL;
    }
    IOLockUnlock(gVcnLock);
    return r;
}

int PhxBringup::vcnStat(char *b, size_t n) {
    const bool up = vcnPowered();   // registers of an unpowered VCN read 0xffffffff; do not touch them then
    const volatile uint32_t *fence = fbAper && gq[2].ready ? reinterpret_cast<const volatile uint32_t *>(fbAper->getVirtualAddress() + gq[2].fenceOff) : nullptr;
    return snprintf(b, n, "vcn %d stuck %d (times %d) queue %d; wptr 0x%x; tests ok %u fail %u last %u us; last err %u; submits %lld; lost fences %u (last: seq 0x%llx fence 0x%x after %u ms); longest pending %u ms; UVD_POWER_STATUS 0x%08x UVD_STATUS 0x%08x RB_ENABLE 0x%08x RB_BASE 0x%x_%08x RB_SIZE 0x%x RPTR 0x%x WPTR 0x%x; fence 0x%x seq 0x%llx",
                    gVcnOn, (int)gVcnStuck, (int)gVcnStuckCount, gq[2].ready ? 1 : 0, gVcnWptr, gVcnTestsOk, gVcnTestsFail, gVcnLastUs, gVcnLastErr,
                    (long long)gVcnSubmits, gVcnLostFences, (unsigned long long)gVcnLostSeq, gVcnLostFence, gVcnLostAgeMs,
                    gVcnMaxPendMs, mmio ? rreg(kVcnPowerStatus) : 0, up ? rreg(kVcnStatus) : 0, up ? rreg(kVcnRbEnable) : 0,
                    up ? rreg(kVcnRbBaseHi) : 0, up ? rreg(kVcnRbBaseLo) : 0, up ? rreg(kVcnRbSize) : 0,
                    up ? rreg(kVcnRbRptr) : 0, up ? rreg(kVcnRbWptr) : 0, fence ? fence[0] : 0, (unsigned long long)gSeq);
}

int PhxBringup::mmvmCtl(int v) {
    if (!mmio || !gpuLock)
        return ENXIO;
    if (v != 0 && v != 1)
        return EINVAL;
    IOLockLock(gpuLock);
    int r = 0;
    if (v == 1 && !gMmvmOn) {
        if (gq[2].ready && rreg(kVcnRbRptr) != rreg(kVcnRbWptr)) {
            IOLockUnlock(gpuLock);
            return EBUSY;   // VCN must be idle while its hub changes mode
        }
        if (!gMmDummy) {
            gMmDummy = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                                        4096, 0x00007FFFFFFFF000ull);
            if (!gMmDummy || gMmDummy->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(gMmDummy);
                IOLockUnlock(gpuLock);
                return ENOMEM;
            }
            bzero(gMmDummy->getBytesNoCopy(), 4096);
        }
        const uint64_t dpa = gMmDummy->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        gMmvmSaved[0] = rreg(kMmL2Cntl); gMmvmSaved[1] = rreg(kMmL2Cntl3); gMmvmSaved[2] = rreg(kMmL2Cntl4);
        gMmvmSaved[3] = rreg(kMmL2Cntl5); gMmvmSaved[4] = rreg(kMmMxL1TlbCntl); gMmvmSaved[5] = rreg(kMmFaultCntl2);
        gMmvmSaved[6] = rreg(kMmSysapDefLsb); gMmvmSaved[7] = rreg(kMmFaultDefLo);
        gMmvmSaved[8] = rreg(kMmSysapDefMsb); gMmvmSaved[9] = rreg(kMmFaultDefHi);
        gMmvmBad = 0;
        // mmhub_v3_0_1_gart_enable, without context 0 (VMID 0 = display, the VCN ring and fence, IH: all inside the
        // system aperture, which stays as the firmware set it)
        for (uint32_t n = 0; n < 18; n++)
            wreg(kMmEng0Sem + n, 0);
        for (uint32_t n = 0; n < 18; n++) {
            wreg(kMmEng0RangeLo + 2 * n, 0xFFFFFFFFu);
            wreg(kMmEng0RangeLo + 2 * n + 1, 0x1F);
        }
        wreg(kMmSysapDefLsb, static_cast<uint32_t>(dpa >> 12));
        wreg(kMmSysapDefMsb, static_cast<uint32_t>(dpa >> 44));
        wreg(kMmFaultDefLo, static_cast<uint32_t>(dpa >> 12));
        wreg(kMmFaultDefHi, static_cast<uint32_t>(dpa >> 44));
        wreg(kMmIdApLowLo, 0xFFFFFFFFu);
        wreg(kMmIdApLowLo + 1, 0xF);
        for (uint32_t i = 2; i < 6; i++)
            wreg(kMmIdApLowLo + i, 0);
        wreg(kMmFaultCntl2, 0x000E0000);
        for (uint32_t vmid = kFirstUserVmid; vmid < kFirstUserVmid + kNumUserVmids; vmid++) {
            wreg(kMmCtx0StartLo + 2 * vmid, 0);
            wreg(kMmCtx0StartLo + 2 * vmid + 1, 0);
            wreg(kMmCtx0EndLo + 2 * vmid, 0xffffffff);
            wreg(kMmCtx0EndLo + 2 * vmid + 1, 0xf);
        }
        wreg(kMmL2Cntl3, 0x80130009);
        wreg(kMmL2Cntl4, 0x00000001);
        wreg(kMmL2Cntl5, 0x00003FE0);
        wreg(kMmL2Cntl, 0x00080E01);
        wreg(kMmL2Cntl2, 0x00000003);
        wreg(kMmMxL1TlbCntl, 0x00001859);
        if (rreg(kMmMxL1TlbCntl) != 0x1859) gMmvmBad |= 1;
        if (rreg(kMmL2Cntl) != 0x00080E01) gMmvmBad |= 2;
        if (rreg(kMmL2Cntl3) != 0x80130009) gMmvmBad |= 4;
        gMmvmOn = 1;
        for (uint32_t i = 0; i < kNumUserVmids; i++) {   // contexts already holding a VMID: mirror their roots now
            if (!hwv[i].ctx)
                continue;
            const uint32_t vmid = kFirstUserVmid + i;
            const VmCtx &c = vm[hwv[i].ctx - 1];
            wreg(kMmCtx0BaseLo + 2 * vmid, static_cast<uint32_t>(c.phys | 1));
            wreg(kMmCtx0BaseLo + 2 * vmid + 1, static_cast<uint32_t>(c.phys >> 32));
            wreg(kMmCtx0Cntl + vmid, 0x01fffe07);
        }
        mmhubFlush(0);
        for (uint32_t i = 0; i < kNumUserVmids; i++)
            if (hwv[i].ctx)
                mmhubFlush(kFirstUserVmid + i);
        IOLog("PhxBringup: MMHUB VM on (bad 0x%x)\n", gMmvmBad);
    } else if (v == 0 && gMmvmOn) {
        if (gq[2].ready && !gVcnStuck && rreg(kVcnRbRptr) != rreg(kVcnRbWptr)) {
            IOLockUnlock(gpuLock);
            return EBUSY;
        }
        for (uint32_t vmid = kFirstUserVmid; vmid < kFirstUserVmid + kNumUserVmids; vmid++)
            wreg(kMmCtx0Cntl + vmid, 0x01fffe00);
        wreg(kMmMxL1TlbCntl, gMmvmSaved[4]);
        wreg(kMmL2Cntl, gMmvmSaved[0]);
        wreg(kMmL2Cntl3, gMmvmSaved[1]);
        wreg(kMmL2Cntl4, gMmvmSaved[2]);
        wreg(kMmL2Cntl5, gMmvmSaved[3]);
        wreg(kMmFaultCntl2, gMmvmSaved[5]);
        wreg(kMmSysapDefLsb, gMmvmSaved[6]);
        wreg(kMmSysapDefMsb, gMmvmSaved[8]);
        wreg(kMmFaultDefLo, gMmvmSaved[7]);
        wreg(kMmFaultDefHi, gMmvmSaved[9]);
        wreg(kMmL2Cntl2, 0x00000003);
        gMmvmOn = 0;
        IOLog("PhxBringup: MMHUB VM off\n");
    }
    IOLockUnlock(gpuLock);
    return r;
}

int PhxBringup::mmvmStat(char *b, size_t n) {
    if (!b || n == 0)
        return 0;
    if (!mmio)
        return snprintf(b, n, "no mmio");
    int o = snprintf(b, n, "mmvm %d bad 0x%x; MX_L1_TLB_CNTL 0x%08x L2_CNTL 0x%08x L2_CNTL3 0x%08x L2_STATUS 0x%08x; fault status 0x%08x addr 0x%x_%08x; flushes %u (skipped %u) timeouts %u max %u us; vcn submits %lld; ctx:",
                     gMmvmOn, gMmvmBad, rreg(kMmMxL1TlbCntl), rreg(kMmL2Cntl), rreg(kMmL2Cntl3), rreg(kMmL2Status),
                     rreg(kMmFaultStatus), rreg(kMmFaultAddrHi), rreg(kMmFaultAddrLo), gMmvmFlushes, gMmvmFlushSkipped, gMmvmFlushTimeouts,
                     gMmvmFlushMaxUs, (long long)gVcnSubmits);
    if (o < 0) return 0;
    if (static_cast<size_t>(o) >= n) return static_cast<int>(n - 1);
    for (uint32_t vmid = kFirstUserVmid; vmid < kFirstUserVmid + kNumUserVmids && static_cast<size_t>(o) + 1 < n; vmid++) {
        int r = snprintf(b + o, n - static_cast<size_t>(o), " %u:%08x/%08x", vmid, rreg(kMmCtx0Cntl + vmid),
                         rreg(kMmCtx0BaseLo + 2 * vmid));
        if (r <= 0) break;
        size_t tot = static_cast<size_t>(o) + static_cast<size_t>(r);
        o = tot < n ? static_cast<int>(tot) : static_cast<int>(n - 1);
    }
    return o;
}

bool PhxBringup::vcnSubmitReady() const {
    if (gVcnStuck && gq[2].ready) {   // the slow job did finish: the queue is usable again
        const GpuQueue &q = gq[2];
        if (q.head == q.tail || queueFence(q) >= q.fseq[(q.tail - 1) & 63])
            gVcnStuck = 0;
    }
    return gq[2].ready && !gVcnStuck && gMmvmOn && !gMmvmBad && !suspended;
}

// A VCN unified-ring frame as Linux writes it (vcn_v2_0_enc_ring_emit_ib, emit_fence, insert_end, NOP pad to 64 dw):
// IB {2, vmid, va_lo, va_hi, len} per IB, FENCE {3, addr_lo, addr_hi, seq, TRAP} into VRAM (VMID 0), END {1}
IOReturn PhxBringup::gpuSubmitVcn(uint32_t handle, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut) {
    if (!gpuLock)
        return kIOReturnNotReady;
    const uint32_t need = (n * 5 + 6 + 63) & ~63u;
    const uint64_t tStart = mach_absolute_time();
    uint64_t maxWaitAbs = 0;
    nanoseconds_to_absolutetime(2000000000ull, &maxWaitAbs);
    uint32_t waitIters = 0;
    uint32_t vmid = 0;
    IOLockLock(gpuLock);
    for (;;) {
        if (suspended || draining || !vcnSubmitReady() || !vmCtx(handle)) {
            IOLockUnlock(gpuLock);
            return kIOReturnNotReady;
        }
        GpuQueue &q = gq[2];
        if (need + 64u > q.ringDw) {
            IOLockUnlock(gpuLock);
            return kIOReturnBadArgument;
        }
        const uint64_t done = queueFence(q);
        while (q.head != q.tail && q.fseq[q.head & 63] <= done) {
            q.doneEnd = q.fend[q.head & 63];
            q.head++;
        }
        const bool ringOk = (q.tail - q.head < 63u) && (q.wptr + need - q.doneEnd <= q.ringDw - 64u);
        if (ringOk) {
            vmid = vmBindTryLocked(handle);
            if (vmid)
                break;
        }
        if (waitIters == 0)
            OSIncrementAtomic(ringOk ? &gVmidWaits : &gRingWaits);
        if (mach_absolute_time() - tStart >= maxWaitAbs) {
            OSIncrementAtomic(ringOk ? &gVmidTimeouts : &gRingTimeouts);
            IOLockUnlock(gpuLock);
            return kIOReturnBusy;
        }
        waitIters++;
        // Never hold global gpuLock across VCN waits: keeps GFX/WindowServer completely isolated.
        IOLockUnlock(gpuLock);
        if (waitIters <= 4u) {
            IODelay(50);
        } else if (gWaitLock) {
            uint64_t dl;
            clock_interval_to_deadline(500, kMicrosecondScale, &dl);
            IOLockLock(gWaitLock);
            IOLockSleepDeadline(gWaitLock, &gWaitEvent, *reinterpret_cast<AbsoluteTime *>(&dl), THREAD_UNINT);
            IOLockUnlock(gWaitLock);
        } else {
            IOSleep(1);
        }
        IOLockLock(gpuLock);
    }
    GpuQueue &q = gq[2];
    if (!vm[handle - 1].usedVcn) {   // from here on this context's maps and unmaps invalidate MMHUB too
        vm[handle - 1].usedVcn = true;
        mmhubFlush(vmid);
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        ringPut(q, k++, 0x00000002);   // VCN_ENC_CMD_IB
        ringPut(q, k++, vmid);
        ringPut(q, k++, static_cast<uint32_t>(ibVa[i]) & ~3u);
        ringPut(q, k++, static_cast<uint32_t>(ibVa[i] >> 32) & 0xFFFF);
        ringPut(q, k++, ibDw[i]);
    }
    const uint64_t seq = __atomic_add_fetch(&gSeq, 1ull, __ATOMIC_ACQ_REL);
    hwv[vmid - kFirstUserVmid].lastSeq[2] = seq;
    const uint64_t fenceMc = fbMcBase + q.fenceOff;
    ringPut(q, k++, 0x00000003);       // VCN_ENC_CMD_FENCE
    ringPut(q, k++, static_cast<uint32_t>(fenceMc));
    ringPut(q, k++, static_cast<uint32_t>(fenceMc >> 32));
    ringPut(q, k++, static_cast<uint32_t>(seq));
    ringPut(q, k++, 0x00000004);       // VCN_ENC_CMD_TRAP
    ringPut(q, k++, 0x00000001);       // VCN_ENC_CMD_END
    while (k < need)
        ringPut(q, k++, 0);            // VCN_ENC_CMD_NO_OP
    q.wptr += k;
    q.fseq[q.tail & 63] = seq;
    q.fend[q.tail & 63] = q.wptr;
    q.fvmid[q.tail & 63] = vmid;
    gVcnSubAbs[q.tail & 63] = mach_absolute_time();
    __asm__ __volatile__("" ::: "memory");
    q.tail = q.tail + 1;
    __asm__ __volatile__("" ::: "memory");
    gSeqPub = seq;
    __asm__ __volatile__("sfence" ::: "memory");
    (void)*reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + q.ringOff);
    hdpFlush();
    wreg(kVcnRbWptr, static_cast<uint32_t>(q.wptr & (q.ringDw - 1)));
    gVcnWptr = static_cast<uint32_t>(q.wptr & (q.ringDw - 1));
    OSIncrementAtomic64(&gVcnSubmits);
    IOLockUnlock(gpuLock);
    *seqOut = seq;
    return kIOReturnSuccess;
}

static int phxVmWalkSysctl SYSCTL_HANDLER_ARGS {
    char b[512];
    const int len = gPhx ? gPhx->vmWalk(b, sizeof b) : snprintf(b, sizeof b, "no PhxBringup");
    const size_t outLen = (len > 0 && static_cast<size_t>(len) < sizeof b) ? static_cast<size_t>(len) : (sizeof b - 1);
    return SYSCTL_OUT(req, b, outLen + 1);
}
static int phxGcFaultStatSysctl SYSCTL_HANDLER_ARGS {
    char b[512];
    const int len = gPhx ? gPhx->gcFaultStat(b, sizeof b) : snprintf(b, sizeof b, "no PhxBringup");
    const size_t outLen = (len > 0 && static_cast<size_t>(len) < sizeof b) ? static_cast<size_t>(len) : (sizeof b - 1);
    return SYSCTL_OUT(req, b, outLen + 1);
}
static int phxVcnSysctl SYSCTL_HANDLER_ARGS {
    int v = gVcnOn;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    return gPhx ? gPhx->vcnCtl(v) : ENXIO;
}
static int phxVcnStatSysctl SYSCTL_HANDLER_ARGS {
    char b[640];
    const int len = gPhx ? gPhx->vcnStat(b, sizeof b) : snprintf(b, sizeof b, "no PhxBringup");
    const size_t outLen = (len > 0 && static_cast<size_t>(len) < sizeof b) ? static_cast<size_t>(len) : (sizeof b - 1);
    return SYSCTL_OUT(req, b, outLen + 1);
}
static int phxMmvmSysctl SYSCTL_HANDLER_ARGS {
    int v = gMmvmOn;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    return gPhx ? gPhx->mmvmCtl(v) : ENXIO;
}
static int phxMmvmStatSysctl SYSCTL_HANDLER_ARGS {
    char b[768];
    const int len = gPhx ? gPhx->mmvmStat(b, sizeof b) : snprintf(b, sizeof b, "no PhxBringup");
    const size_t outLen = (len > 0 && static_cast<size_t>(len) < sizeof b) ? static_cast<size_t>(len) : (sizeof b - 1);
    return SYSCTL_OUT(req, b, outLen + 1);
}

void PhxBringup::ihIrqThunk(OSObject *owner, IOInterruptEventSource *src, int count) {
    if (PhxBringup *self = static_cast<PhxBringup *>(owner))
        self->onIrq(src, count);
}

void PhxBringup::onIrq(IOInterruptEventSource *, int) {
    if (!__atomic_load_n(&ihActive, __ATOMIC_ACQUIRE) || !ihWptrCpu || !mmio || suspended)
        return;
    OSIncrementAtomic64(&gIrqCount);
    uint32_t wptr = *ihWptrCpu;
    if (wptr & 1u) {
        wptr = rreg(kRegIhRbWptr);
        if (wptr & 1u) {
            wptr &= ~1u;
            ihRptr = (wptr + 32u) & kIhPtrMask;
            const uint32_t cntl0 = rreg(kRegIhRbCntl) & ~(1u << 31);
            wreg(kRegIhRbCntl, cntl0);
            wreg(kRegIhRbCntl, cntl0 | (1u << 31));
            wreg(kRegIhRbCntl, cntl0);
            *ihWptrCpu = wptr & kIhPtrMask;
            OSIncrementAtomic64(&gIrqOverflows);
        }
    }
    wptr &= kIhPtrMask;
    if (ihRptr != wptr) {
        const uint32_t lastIdx = (wptr - 32u) & kIhPtrMask;
        if (ihRingCpu)
            gIrqLastIv0 = *reinterpret_cast<const volatile uint32_t *>(ihRingCpu + lastIdx);
        const uint32_t cnt = ((wptr - ihRptr) & kIhPtrMask) >> 5;
        if (cnt)
            OSAddAtomic64(static_cast<SInt64>(cnt), &gIrqIvs);
        ihRptr = wptr;
        wreg(kRegIhRbRptr, ihRptr);
    }
    if (gWaitLock) {
        IOLockLock(gWaitLock);
        __atomic_fetch_add(&gIrqEpoch, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(gWaitLock, &gWaitEvent, false);
        IOLockUnlock(gWaitLock);
    }
}

bool PhxBringup::ihSetupSwLocked() {
    if (!gWaitLock)
        gWaitLock = IOLockAlloc();
    if (!pci || !mmio || !gWaitLock)
        return false;
    if (irqSrc)
        return true;
    int msi = -1;
    for (int i = 0; i < 8; i++) {
        int itype = 0;
        if (pci->getInterruptType(i, &itype) == kIOReturnSuccess && (itype & kIOInterruptTypePCIMessaged)) {
            msi = i;
            break;
        }
    }
    if (msi < 0)
        return false;
    irqMsiIdx = msi;

    if (!ihBuf) {
        ihBuf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                      kIhAllocBytes, PAGE_SIZE);
        if (!ihBuf)
            return false;
        if (ihBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            ihBuf->release();
            ihBuf = nullptr;
            return false;
        }
        void *kva = ihBuf->getBytesNoCopy();
        if (!kva) {
            ihBuf->complete(kIODirectionInOut);
            ihBuf->release();
            ihBuf = nullptr;
            return false;
        }
        bzero(kva, kIhAllocBytes);
        IOByteCount segLen = 0;
        const addr64_t pa = ihBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 0xFFFull) || segLen < kIhAllocBytes) {
            ihBuf->complete(kIODirectionInOut);
            ihBuf->release();
            ihBuf = nullptr;
            return false;
        }
        ihRingCpu = static_cast<uint8_t *>(kva);
        ihWptrCpu = reinterpret_cast<volatile uint32_t *>(ihRingCpu + kIhRingBytes);
        ihRingPhys = pa;
        ihWptrPhys = pa + kIhRingBytes;
    }

    if (!irqWorkLoop) {
        irqWorkLoop = IOWorkLoop::workLoop();
        if (!irqWorkLoop)
            return false;
    }
    irqSrc = IOInterruptEventSource::interruptEventSource(this, ihIrqThunk, pci, irqMsiIdx);
    if (!irqSrc)
        return false;
    irqSrc->disable();
    if (irqWorkLoop->addEventSource(irqSrc) != kIOReturnSuccess) {
        irqSrc->release();
        irqSrc = nullptr;
        return false;
    }
    return true;
}

bool PhxBringup::ihEnableHwLocked() {
    if (!pci || !mmio || !ihRingCpu || !ihWptrCpu || !irqSrc)
        return false;
    pci->setBusMasterEnable(true);

    // Ensure IH ring 0 is quiescent before reprogramming bases and writeback pointers.
    uint32_t cntl = rreg(kRegIhRbCntl);
    cntl &= ~(1u | (1u << 17));
    wreg(kRegIhRbCntl, cntl);
    wreg(kRegIhRbRptr, 0);
    wreg(kRegIhRbWptr, 0);

    // NBIF 7.7.0 interrupt control + BIF dummy page (same page as wptr writeback, +0x1000).
    wreg(kRegBifIntCntl2, static_cast<uint32_t>(ihWptrPhys >> 8));
    uint32_t bif = rreg(kRegBifIntCntl);
    bif &= ~((1u << 0) | (1u << 3)); // IH_DUMMY_RD_OVERRIDE=0, IH_REQ_NONSNOOP_EN=0
    wreg(kRegBifIntCntl, bif);

    // Enable GPA physical bus addressing when MC_SPACE=2 (Linux ih_v6_0_irq_init).
    wreg(kRegIhChicken, rreg(kRegIhChicken) | (1u << 4));

    *ihWptrCpu = 0;
    ihRptr = 0;

    wreg(kRegIhRbBase, static_cast<uint32_t>(ihRingPhys >> 8));
    wreg(kRegIhRbBaseHi, static_cast<uint32_t>((ihRingPhys >> 40) & 0xFFu));

    cntl = rreg(kRegIhRbCntl);
    const uint32_t clearMask =
        (1u << 0) | (0x1Fu << 1) | (1u << 8) | (1u << 16) | (1u << 17) |
        (1u << 20) | (1u << 21) | (1u << 22) | (0xFu << 24) | (0x7u << 28) | (1u << 31);
    cntl &= ~clearMask;
    cntl |= (2u << 28)               // MC_SPACE = 2 (GPA system bus address)
          | (1u << 31)               // WPTR_OVERFLOW_CLEAR
          | (1u << 16)               // WPTR_OVERFLOW_ENABLE
          | (kIhRbSizeField << 1)    // RB_SIZE = log2(4096 / 4) = 10
          | (1u << 8)                // WPTR_WRITEBACK_ENABLE
          | (1u << 20)               // MC_SNOOP
          | (1u << 21);              // RPTR_REARM (required for PCI MSI)
    wreg(kRegIhRbCntl, cntl);

    wreg(kRegIhRbWptrAddrLo, static_cast<uint32_t>(ihWptrPhys & 0xFFFFFFFFu));
    wreg(kRegIhRbWptrAddrHi, static_cast<uint32_t>((ihWptrPhys >> 32) & 0xFFFFu));
    wreg(kRegIhRbWptr, 0);
    wreg(kRegIhRbRptr, 0);
    wreg(kRegIhDoorbellRptr, 0);

    wreg(kRegIhStormClient, rreg(kRegIhStormClient) | (1u << 18));
    wreg(kRegIhFloodCntl, rreg(kRegIhFloodCntl) | (1u << 3));
    wreg(kRegIhMsiStorm, (rreg(kRegIhMsiStorm) & ~0xFFFu) | 3u);

    __atomic_store_n(&ihActive, true, __ATOMIC_RELEASE);
    irqSrc->enable();

    // Linux ih_v6_0_toggle_ring_interrupts(true): RB_ENABLE -> 0->1->0 WPTR_OVERFLOW_CLEAR -> ENABLE_INTR.
    uint32_t tmp = (rreg(kRegIhRbCntl) | 1u) & ~(1u << 31);
    wreg(kRegIhRbCntl, tmp);
    wreg(kRegIhRbCntl, tmp | (1u << 31));
    wreg(kRegIhRbCntl, tmp | (1u << 17));

    {
        GfxGuard awake(this);
        wreg(kRegCpIntCntlRing0, rreg(kRegCpIntCntlRing0) | kCpIntEopMask);
        ihSavedCpR0 = rreg(kRegCpIntCntlRing0);
        wreg(kRegCpMe1Pipe0IntCntl, rreg(kRegCpMe1Pipe0IntCntl) | kCpIntEopMask);
        ihSavedCpMe1 = rreg(kRegCpMe1Pipe0IntCntl);
        wreg(kRegCpMe1Pipe1IntCntl, rreg(kRegCpMe1Pipe1IntCntl) | kCpIntEopMask);
    }

    return true;
}

void PhxBringup::ihDisableHwLocked() {
    __atomic_store_n(&ihActive, false, __ATOMIC_RELEASE);
    if (irqSrc)
        irqSrc->disable();
    if (gWaitLock) {
        IOLockLock(gWaitLock);
        __atomic_fetch_add(&gIrqEpoch, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(gWaitLock, &gWaitEvent, false);
        IOLockUnlock(gWaitLock);
    }
    if (mmio) {
        uint32_t cntl = rreg(kRegIhRbCntl);
        cntl &= ~(1u | (1u << 17));
        wreg(kRegIhRbCntl, cntl);
        wreg(kRegIhRbRptr, 0);
        wreg(kRegIhRbWptr, 0);
    }
    ihRptr = 0;
    IODelay(1000);
}

int PhxBringup::setIrqFence(bool enable) {
    if (!ihLock)
        return ENXIO;
    IOLockLock(ihLock);
    if (!enable) {
        gIrqFence = 0;
        ihDisableHwLocked();
        IOLockUnlock(ihLock);
        return 0;
    }
    if (!ihSetupSwLocked()) {
        gIrqFence = 0;
        IOLockUnlock(ihLock);
        return ENODEV;
    }
    if (!ihEnableHwLocked()) {
        gIrqFence = 0;
        IOLockUnlock(ihLock);
        return ENXIO;
    }
    gIrqFence = 1;
    IOLockUnlock(ihLock);
    return 0;
}

void PhxBringup::ihCheckOverflow() {
    if (!__atomic_load_n(&ihActive, __ATOMIC_ACQUIRE) || !ihWptrCpu || !ihLock || !mmio || suspended)
        return;
    const uint32_t wb = *ihWptrCpu;
    if ((wb & 1u) == 0u)
        return;
    IOLockLock(ihLock);
    if (__atomic_load_n(&ihActive, __ATOMIC_ACQUIRE) && !suspended && ihWptrCpu &&
        (((*ihWptrCpu) & 1u) || (rreg(kRegIhRbWptr) & 1u))) {
        const uint32_t wNow = *ihWptrCpu;
        ihDisableHwLocked();
        const bool ok = ihEnableHwLocked();
        OSIncrementAtomic64(&gIrqRecovers);
        IOLog("PhxBringup: IH ring overflow latched (wb=0x%x): auto-recovery %s\n", wNow, ok ? "ok" : "failed");
    }
    IOLockUnlock(ihLock);
}

int PhxBringup::irqStat(char *b, size_t n) {
    if (!b || !n)
        return 0;
    const bool act = __atomic_load_n(&ihActive, __ATOMIC_ACQUIRE);
    const uint32_t wptr = ihWptrCpu ? (*ihWptrCpu & kIhPtrMask) : 0u;
    const uint32_t ihVer = mmio ? rreg(kRegIhVersion) : 0u;
    const uint32_t ihRb = mmio ? rreg(kRegIhRbCntl) : 0u;
    const uint32_t ihSt = mmio ? rreg(kRegIhStatus) : 0u;
    const uint32_t ihChk = mmio ? rreg(kRegIhChicken) : 0u;
    const uint32_t bif = mmio ? rreg(kRegBifIntCntl) : 0u;
    int len = snprintf(
        b, n,
        "on=%d active=%d msi=%d irqs=%lld ivs=%lld wakes=%lld fallbacks=%lld ovf=%lld recovers=%lld last_iv0=0x%08x rptr=%u wptr=%u ih_ver=0x%x ih_rb=0x%x ih_st=0x%x ih_chk=0x%x bif=0x%x cp_r0=0x%x cp_me1=0x%x",
        gIrqFence, act ? 1 : 0, irqMsiIdx,
        static_cast<long long>(gIrqCount), static_cast<long long>(gIrqIvs),
        static_cast<long long>(gIrqWakes), static_cast<long long>(gIrqFallbacks),
        static_cast<long long>(gIrqOverflows), static_cast<long long>(gIrqRecovers),
        gIrqLastIv0, ihRptr, wptr,
        ihVer, ihRb, ihSt, ihChk, bif, ihSavedCpR0, ihSavedCpMe1);
    if (len < 0)
        return 0;
    if (static_cast<size_t>(len) >= n)
        len = static_cast<int>(n - 1);
    return len;
}

static int phxIrqFenceSysctl SYSCTL_HANDLER_ARGS {
    int v = gIrqFence;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    return gPhx ? gPhx->setIrqFence(v != 0) : ENXIO;
}

static int phxIrqStatSysctl SYSCTL_HANDLER_ARGS {
    char b[384];
    const int len = gPhx ? gPhx->irqStat(b, sizeof b) : snprintf(b, sizeof b, "no PhxBringup");
    const size_t outLen = (len > 0 && static_cast<size_t>(len) < sizeof b) ? static_cast<size_t>(len) : (sizeof b - 1);
    return SYSCTL_OUT(req, b, outLen + 1);
}

static int phxHangStatSysctl SYSCTL_HANDLER_ARGS {
    char b[256];
    const int len = snprintf(
        b, sizeof b,
        "kills=%d recovered=%d pulses=%lld burst_ms=%d last_q=%d last_seq=%llu last_vmid=%u last_pulses=%u last_ok=%d",
        static_cast<int>(gHangKills), static_cast<int>(gHangRecovered),
        static_cast<long long>(gHangPulses), gHangBurstMs,
        gHangLastQ, static_cast<unsigned long long>(gHangLastSeq),
        gHangLastVmid, gHangLastPulses, gHangLastOk);
    const size_t outLen = (len > 0 && static_cast<size_t>(len) < sizeof b) ? static_cast<size_t>(len) : (sizeof b - 1);
    return SYSCTL_OUT(req, b, outLen + 1);
}

// Every 500 ms: a queue with unfinished work whose fence has not moved for debug.phx_hang_ms runs a bounded
// Linux-style amdgpu_ring_soft_recovery SQ_CMD kill burst (draining multi-workgroup dispatches queued in SPI
// until the fence advances). If still stuck after limit/2, escalates to broadcast-all kill bursts and retries
// periodically (up to 16 passes) rather than abandoning the queue forever.
void PhxBringup::hangTick(thread_call_param_t self, thread_call_param_t) {
    PhxBringup *me = static_cast<PhxBringup *>(self);
    OSIncrementAtomic(&me->hangActive);
    if (!me->isSleeping && !me->suspended)
        me->hangCheck();
    OSDecrementAtomic(&me->hangActive);
    if (me->hangStop)
        return;
    uint64_t d;
    clock_interval_to_deadline(500, kMillisecondScale, &d);
    thread_call_enter_delayed(me->hangCall, d);
}

void PhxBringup::hangCheck() {
    ihCheckOverflow();
    const int limitMs = gHangMs;
    if (limitMs <= 0 || !mmio || suspended)
        return;
    uint64_t limit, halfLimit, now = mach_absolute_time();
    nanoseconds_to_absolutetime(static_cast<uint64_t>(limitMs) * 1000000ull, &limit);
    halfLimit = limit / 2;
    if (halfLimit == 0)
        halfLimit = 1;
    for (uint32_t qi = 0; qi < 2; qi++) {   // compute (0) and gfx (1); skip VCN (2)
        GpuQueue &q = gq[qi];
        if (!q.ready || q.vcn)
            continue;
        const uint64_t done = queueFence(q);
        const uint32_t head = q.head;
        const uint32_t tail = q.tail;
        uint32_t count = tail - head;
        if (count > 64u)
            count = 64u;
        uint32_t oldest = 0;
        bool found = false;
        uint32_t candVmid[8]{}, candGen[8]{};
        uint32_t nCand = 0;
        for (uint32_t off = 0; off < count; off++) {
            const uint32_t slot = (head + off) & 63u;
            if (q.fseq[slot] > done) {
                if (!found) {
                    oldest = slot;
                    found = true;
                }
                const uint32_t v = q.fvmid[slot];
                bool dup = false;
                for (uint32_t c = 0; c < nCand; c++) {
                    if (candVmid[c] == v) {
                        dup = true;
                        break;
                    }
                }
                if (!dup && nCand < 8u) {
                    candVmid[nCand] = v;
                    candGen[nCand] = q.fgen[slot];
                    nCand++;
                }
            }
        }
        if (!found || done != q.lastDone || q.lastProgress == 0) {   // idle, first tick after adopt, or moving: restart clock
            q.lastDone = done;
            q.lastProgress = now;
            q.killPasses = 0;
            q.killedAll = false;
            continue;
        }
        const uint64_t targetSeq = q.fseq[oldest];
        const uint32_t targetVmid = q.fvmid[oldest];
        if (q.killedSeq != targetSeq) {
            if (now - q.lastProgress < limit)
                continue;
            bool ok = false;
            uint32_t totalPulses = 0;
            uint32_t hitVmid = targetVmid;
            // Sweep distinct unfinished VMIDs in the ring: when another process's IB is pipelined behind
            // WindowServer's EOP RELEASE_MEM, targeting only oldest (WindowServer) misses the hung VMID.
            for (uint32_t c = 0; c < nCand && !ok; c++) {
                const int sliceMs = (nCand == 1u) ? 0 : (c == 0u ? 8 : 0);
                hitVmid = candVmid[c];
                totalPulses += killWavesBurst(q, targetSeq, candVmid[c], false, candGen[c], &ok, sliceMs);
            }
            const uint64_t after = mach_absolute_time();
            q.killedSeq = targetSeq;
            q.killedAll = false;
            q.killPasses = 1;
            q.lastKillAbs = after;
            gHangLastQ = static_cast<int>(qi);
            gHangLastSeq = targetSeq;
            gHangLastVmid = hitVmid;
            gHangLastPulses = totalPulses;
            gHangLastOk = ok ? 1 : 0;
            if (ok) {
                q.lastDone = queueFence(q);
                q.lastProgress = after;
                q.killPasses = 0;
            }
            IOLog("PhxBringup: %s queue stuck %d ms at seq %llu (VMID %u, %u cand): %u SQ_CMD pulse(s), %s\n",
                  q.gfx ? "gfx" : "compute", limitMs, static_cast<unsigned long long>(targetSeq),
                  hitVmid, nCand, totalPulses, ok ? "recovered" : "still stuck");
        } else if (q.killPasses < 16u && now - q.lastKillAbs >= halfLimit) {
            bool ok = false;
            const uint32_t pulses = killWavesBurst(q, targetSeq, 0, true, 0, &ok);
            const uint64_t after = mach_absolute_time();
            q.killedAll = true;
            q.killPasses++;
            q.lastKillAbs = after;
            gHangLastQ = static_cast<int>(qi);
            gHangLastSeq = targetSeq;
            gHangLastVmid = 0;
            gHangLastPulses = pulses;
            gHangLastOk = ok ? 1 : 0;
            if (ok) {
                q.lastDone = queueFence(q);
                q.lastProgress = after;
                q.killPasses = 0;
                q.killedAll = false;
            }
            if (ok || q.killPasses <= 3u || q.killPasses == 16u) {
                IOLog("PhxBringup: %s queue still stuck at seq %llu (pass %u, all waves): %u SQ_CMD pulse(s), %s\n",
                      q.gfx ? "gfx" : "compute", static_cast<unsigned long long>(targetSeq),
                      q.killPasses, pulses, ok ? "recovered" : "still stuck");
            }
        }
    }
}

// Linux amdgpu_ring_soft_recovery + gfx_v11_0_ring_soft_recovery: repeatedly issue SQ_CMD kill (CMD 3, MODE 1
// broadcast, filtered by VMID unless `all`) inside RLC safe mode until the submission's fence advances or the
// bounded burst window (debug.phx_hang_burst_ms, default 50 ms) expires. Multi-workgroup dispatches queued in SPI
// spawn fresh waves immediately after a single kill, so a single write was insufficient for large OpenCL kernels.
uint32_t PhxBringup::killWavesBurst(const GpuQueue &q, uint64_t targetSeq, uint32_t vmid, bool all, uint32_t expectedGen, bool *recoveredOut, int budgetMsOverride) {
    int burstRaw = budgetMsOverride > 0 ? budgetMsOverride : gHangBurstMs;
    if (burstRaw < 1)
        burstRaw = 1;
    if (burstRaw > 200)
        burstRaw = 200;
    uint64_t budgetAbs = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(burstRaw) * 1000000ull, &budgetAbs);
    const uint64_t deadline = mach_absolute_time() + budgetAbs;
    const uint32_t sqVal = 0x13u | (all ? 0u : (0x80u | ((vmid & 0xfu) << 28)));
    const bool checkGen = (!all && vmid >= kFirstUserVmid && vmid < kFirstUserVmid + kNumUserVmids);

    uint32_t pulses = 0;
    {
        GfxGuard awake(this);
        while (!hangStop && !suspended) {
            if (queueFence(q) >= targetSeq)
                break;
            if (checkGen && __atomic_load_n(&hwv[vmid - kFirstUserVmid].bindGen, __ATOMIC_ACQUIRE) != expectedGen)
                break;
            rlcSafeMode(true);
            wreg(kRegSqCmd, sqVal);
            rlcSafeMode(false);
            pulses++;
            if (queueFence(q) >= targetSeq)
                break;
            if (mach_absolute_time() >= deadline)
                break;
            if ((pulses % 40u) == 0u)
                IOSleep(1);   // yield periodically during large workgroup drains
            else
                IODelay(25);  // let SPI launch next wave batch and CP retire fence
        }
    }
    const bool ok = (queueFence(q) >= targetSeq);
    if (pulses) {
        OSIncrementAtomic(&gHangKills);
        OSAddAtomic64(static_cast<SInt64>(pulses), &gHangPulses);
        if (ok)
            OSIncrementAtomic(&gHangRecovered);
    }
    if (ok && gWaitLock) {
        IOLockLock(gWaitLock);
        __atomic_fetch_add(&gIrqEpoch, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(gWaitLock, &gWaitEvent, false);
        IOLockUnlock(gWaitLock);
    }
    // Wave-kill IV storms (e.g., UTCL2/SQ fault IVs) can overflow the 4 KiB IH ring and latch bit 0;
    // recover IH immediately in-kernel so MSI fence wakeups never wedge into 4 ms fallback storms.
    ihCheckOverflow();
    if (recoveredOut)
        *recoveredOut = ok;
    return pulses;
}

// gfx_v11_0_set_safe_mode / gfx_v11_0_unset_safe_mode (serialized by rlcLock across hangTick & pmTick)
void PhxBringup::rlcSafeMode(bool enter) const {
    if (enter) {
        if (rlcLock)
            IOLockLock(rlcLock);
        wreg(kRegRlcSafeMode, 0x3);                    // CMD | MESSAGE 1: enter
        for (int i = 0; i < 1000 && (rreg(kRegRlcSafeMode) & 1); i++)
            IODelay(1);
    } else {
        wreg(kRegRlcSafeMode, 0x1);                    // CMD, MESSAGE 0: exit
        if (rlcLock)
            IOLockUnlock(rlcLock);
    }
}

IOReturn PhxBringup::doorbellWrite(uint64_t byteOff, uint64_t value) {
    if (!doorbellMap)
        return kIOReturnNotReady;
    const uint64_t dbLen = doorbellMap->getLength();
    if ((byteOff & 7) || dbLen < 8 || byteOff > dbLen - 8)
        return kIOReturnBadArgument;
    *reinterpret_cast<volatile uint64_t *>(doorbellMap->getVirtualAddress() + byteOff) = value;
    return kIOReturnSuccess;
}

IOReturn PhxBringup::vramWrite(uint32_t byteOff, uint32_t value) {
    if (!fbAper)
        return kIOReturnNotReady;
    if ((byteOff & 3) || static_cast<uint64_t>(byteOff) + 4 > fbAperLen)
        return kIOReturnBadArgument;
    *reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + byteOff) = value;
    __asm__ __volatile__("sfence" ::: "memory");
    return kIOReturnSuccess;
}

// psp_wait_for(C2PMSG_64, MBOX_TOS_RESP_FLAG, MBOX_TOS_RESP_MASK): response flag set and status 0.
bool PhxBringup::pspWaitTos(uint32_t timeoutMs) const {
    for (uint32_t i = 0; i < timeoutMs * 10; i++) {
        if ((rreg(PHX_PSP_C2PMSG_64) & PHX_MBOX_TOS_MASK) == PHX_MBOX_TOS_READY)
            return true;
        IODelay(100);
    }
    return false;
}

// Debug selector 101: create / destroy the PSP 13.0.4 KM ring the way Linux psp_v13_0_ring_create / _stop and
// Cobalt64 psp_v14_0.cpp do. The ring lives in VRAM at carveOffset; the CPU writes it through the BAR0
// framebuffer aperture, which is MMIO above system RAM — so the PSP sees the bytes and the macOS heap is never
// touched. The MC address handed to the PSP is fbMcBase + carveOffset.
IOReturn PhxBringup::pspRing(uint32_t op, uint64_t carveOffset, uint64_t out[4]) {
    if (!mmio || !fbAper || !fbMcBase)
        return kIOReturnNotReady;
    IOReturn r = kIOReturnSuccess;
    IOLockLock(smuLock);
    if (op == 1) {
        if (ringMc) {
            r = kIOReturnExclusiveAccess;   // a ring is already live; destroy it first
        } else if ((carveOffset & 0xFFF) || carveOffset > PHX_VRAM_TMR_OFF ||
                   PHX_VRAM_TMR_OFF - carveOffset < PHX_PSP_FENCE_REL + 0x1000 ||
                   PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen ||
                   (carveOffset <= PHX_VRAM_SMU_TABLE_OFF &&
                    PHX_VRAM_SMU_TABLE_OFF < carveOffset + PHX_PSP_FENCE_REL + 0x1000)) {
            // ring+cmd+fence must sit below the TMR and clear of the SMU table page; fw_buf must fit the aperture
            r = kIOReturnBadArgument;
        } else {
            volatile uint32_t *ring = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + carveOffset);
            uint32_t nonzero = 0;
            for (uint32_t i = 0; i < PHX_PSP_RING_BUF_SIZE / 4; i++)
                nonzero |= ring[i];
            out[2] = nonzero == 0;           // report whether the VRAM region was already clear (informational)
            for (uint32_t i = 0; i < PHX_PSP_RING_BUF_SIZE / 4; i++)
                ring[i] = 0;                 // zero the ring buffer (Linux memsets ring_mem; safe via BAR0)
            if (!pspWaitTos(2000)) {
                r = kIOReturnNotReady;       // SOS not ready to accept the ring
            } else {
                ringMc = fbMcBase + carveOffset;
                wreg(PHX_PSP_C2PMSG_69, static_cast<uint32_t>(ringMc));
                wreg(PHX_PSP_C2PMSG_70, static_cast<uint32_t>(ringMc >> 32));
                wreg(PHX_PSP_C2PMSG_71, PHX_PSP_RING_SIZE);
                wreg(PHX_PSP_C2PMSG_64, PHX_PSP_RING_TYPE_KM << 16);
                IOSleep(20);
                if (!pspWaitTos(2000)) {
                    r = kIOReturnTimeout;    // raw C2PMSG_64 (with PSP status in bits 15:0) returned in out[0]
                    ringMc = 0;              // not established: allow destroy + retry
                } else {
                    // Ring is live. Lay the GPCOM command + fence buffers just above it and zero them,
                    // then reset the doorbell so wptr agrees with our slot 0 (Linux psp_v13_0_ring_create).
                    ringOff = carveOffset;
                    cmdOff = carveOffset + PHX_PSP_CMD_REL;
                    fenceOff = carveOffset + PHX_PSP_FENCE_REL;
                    cmdMc = fbMcBase + cmdOff;
                    fenceMc = fbMcBase + fenceOff;
                    fenceCounter = 0;
                    tmrOff = PHX_VRAM_TMR_OFF;
                    tmrMc = fbMcBase + tmrOff;
                    tmrSize = 0;
                    tmrSetUp = false;
                    fwBufOff = PHX_VRAM_FWBUF_OFF;
                    fwBufMc = fbMcBase + fwBufOff;
                    fwBufSize = PHX_VRAM_FWBUF_SIZE;
                    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + cmdOff);
                    volatile uint32_t *fen = reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + fenceOff);
                    for (uint32_t i = 0; i < 0x1000 / 4; i++) {
                        cmd[i] = 0;
                        fen[i] = 0;
                    }
                    wreg(PHX_PSP_C2PMSG_67, 0);
                }
            }
        }
    } else if (op == 2) {
        wreg(PHX_PSP_C2PMSG_64, PHX_GFX_CTRL_CMD_ID_DESTROY_RINGS);
        IOSleep(20);
        if (!pspWaitTos(2000))
            r = kIOReturnTimeout;
        clearRing();
    } else if (op != 3) {
        r = kIOReturnBadArgument;
    }
    out[0] = rreg(PHX_PSP_C2PMSG_64);
    out[1] = ringMc;
    out[3] = rreg(PHX_PSP_C2PMSG_67);
    IOLockUnlock(smuLock);
    return r;
}

// Core GPCOM submit (caller holds smuLock and a ring exists): write a prepared command — cmd_id plus up to
// nWords union dwords at +28 — into the VRAM command buffer, ring the doorbell, wait for the PSP's fence and
// read the response. Ports Linux psp_cmd_submit_buf / Cobalt64 psp_ring_cmd_submit.
IOReturn PhxBringup::pspRunCmd(uint32_t cmdId, const uint32_t *unionWords, uint32_t nWords, uint64_t out[4]) {
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(fbAper->getVirtualAddress());
    volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(base + cmdOff);
    volatile uint32_t *fen = reinterpret_cast<volatile uint32_t *>(base + fenceOff);

    // Command buffer: zero it, set cmd_id (buf_size/buf_version stay 0, as upstream does), then the union.
    for (uint32_t i = 0; i < PHX_PSP_CMD_BUF_SIZE / 4; i++)
        cmd[i] = 0;
    cmd[PHX_PSP_CMD_HDR_CMD_ID_OFFSET / 4] = cmdId;
    for (uint32_t i = 0; i < nWords && i < 14; i++)
        cmd[PHX_PSP_GFX_CMD_UNION_OFFSET / 4 + i] = unionWords[i];

    uint32_t fence = ++fenceCounter;
    fen[0] = 0;

    // Ring frame at the slot the current wptr points to.
    uint32_t wptr = rreg(PHX_PSP_C2PMSG_67);
    const uint32_t ringSizeDw = PHX_PSP_RING_SIZE / 4;         // 1024
    const uint32_t frameSizeDw = PHX_PSP_GFX_FRAME_SIZE / 4;   // 16
    uint32_t slot = (wptr % ringSizeDw == 0) ? 0 : wptr / frameSizeDw;
    if (slot >= PHX_PSP_RING_SIZE / PHX_PSP_GFX_FRAME_SIZE)
        return kIOReturnInternalError;
    PhxGfxRbFrame frame;
    bzero(&frame, sizeof(frame));
    frame.cmd_buf_addr_lo = static_cast<uint32_t>(cmdMc);
    frame.cmd_buf_addr_hi = static_cast<uint32_t>(cmdMc >> 32);
    frame.fence_addr_lo = static_cast<uint32_t>(fenceMc);
    frame.fence_addr_hi = static_cast<uint32_t>(fenceMc >> 32);
    frame.fence_value = fence;
    volatile uint32_t *slotp =
        reinterpret_cast<volatile uint32_t *>(base + ringOff + static_cast<uint64_t>(slot) * PHX_PSP_GFX_FRAME_SIZE);
    const uint32_t *src = reinterpret_cast<const uint32_t *>(&frame);
    for (uint32_t i = 0; i < PHX_PSP_GFX_FRAME_SIZE / 4; i++)
        slotp[i] = src[i];

    // Drain CPU write buffers, flush the host data path, then ring the doorbell.
    __asm__ __volatile__("sfence" ::: "memory");
    hdpFlush();
    wptr = (wptr + frameSizeDw) % ringSizeDw;
    wreg(PHX_PSP_C2PMSG_67, wptr);

    // Wait for the PSP to write the fence value into VRAM (BAR0 read bypasses the CPU cache).
    uint32_t observed = 0, us = 0;
    const uint32_t budgetUs = 5000000;
    while (us < budgetUs) {
        observed = fen[0];
        if (observed == fence)
            break;
        IOSleep(1);
        us += 1000;
    }
    uint32_t status = cmd[PHX_PSP_GFX_RESP_OFFSET / 4];
    // Always succeed at the transport level so IOKit delivers the outputs; the PSP result is in out[].
    // out[1] = elapsed us (≈budget on a fence timeout), so userspace distinguishes timeout from a status code.
    out[0] = (observed == fence) ? status : 0xFFFFFFFFu;  // 0xFFFFFFFF = fence never arrived
    out[1] = us;
    out[2] = cmd[(PHX_PSP_GFX_RESP_OFFSET + 8) / 4];   // resp.fw_addr_lo / session_id
    out[3] = cmd[(PHX_PSP_GFX_RESP_OFFSET + 12) / 4];  // resp.fw_addr_hi
    return kIOReturnSuccess;
}

// Selector 103: no-payload query command (FB_FW_RESERV_ADDR/EXT only) — validates the ring without touching GPU power.
IOReturn PhxBringup::pspSubmit(uint32_t cmdId, uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    if (cmdId != PHX_PSP_GFX_CMD_FB_FW_RESERV_ADDR && cmdId != PHX_PSP_GFX_CMD_FB_FW_RESERV_EXT_ADDR)
        return kIOReturnNotPermitted;
    IOLockLock(smuLock);
    IOReturn r = ringMc ? pspRunCmd(cmdId, nullptr, 0, out) : kIOReturnNotReady;
    IOLockUnlock(smuLock);
    return r;
}

// Selector 104: stage a chunk of firmware bytes into the VRAM fw_buf through BAR0 (no submit).
IOReturn PhxBringup::fwStage(uint32_t dstOffset, const void *bytes, uint32_t len) {
    if (!fbAper || !fwBufSize)
        return kIOReturnNotReady;
    if ((dstOffset & 3) || static_cast<uint64_t>(dstOffset) + len > fwBufSize)
        return kIOReturnBadArgument;
    IOLockLock(smuLock);
    volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(fbAper->getVirtualAddress() + fwBufOff + dstOffset);
    const uint8_t *s = static_cast<const uint8_t *>(bytes);
    uint32_t i = 0;
    for (; i + 4 <= len; i += 4) {
        uint32_t v;
        memcpy(&v, s + i, 4);
        *reinterpret_cast<volatile uint32_t *>(dst + i) = v;
    }
    if (i < len) {
        uint32_t v = 0;
        memcpy(&v, s + i, len - i);
        *reinterpret_cast<volatile uint32_t *>(dst + i) = v;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    IOLockUnlock(smuLock);
    return kIOReturnSuccess;
}

// Selector 105: submit GFX_CMD_ID_LOAD_IP_FW for the firmware already staged in fw_buf at fwBufOffset.
IOReturn PhxBringup::loadIpFw(uint32_t fwType, uint32_t fwBufOffset, uint32_t size, uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    if ((fwBufOffset & 3) || size == 0 || static_cast<uint64_t>(fwBufOffset) + size > fwBufSize)
        return kIOReturnBadArgument;
    IOLockLock(smuLock);
    IOReturn r;
    if (!ringMc) {
        r = kIOReturnNotReady;
    } else {
        uint64_t mc = fwBufMc + fwBufOffset;
        uint32_t u[4] = {static_cast<uint32_t>(mc), static_cast<uint32_t>(mc >> 32), size, fwType};
        r = pspRunCmd(PHX_PSP_GFX_CMD_LOAD_IP_FW, u, 4, out);
    }
    IOLockUnlock(smuLock);
    return r;
}

// Selector 106: op 1 = SETUP_TMR (driver-managed TMR, Phoenix psp_13_0_4 is not in psp_skip_tmr), op 2 = AUTOLOAD_RLC.
IOReturn PhxBringup::pspCtl(uint32_t op, uint32_t arg, uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    IOReturn r;
    if (!ringMc) {
        r = kIOReturnNotReady;
    } else if (op == 1) {
        uint32_t size = arg ? arg : 0x400000u;
        if (size > PHX_VRAM_TMR_CAP)
            size = PHX_VRAM_TMR_CAP;
        tmrSize = size;
        // psp_gfx_cmd_setup_tmr (Linux psp_prep_tmr_cmd_buf): buf_phy_addr = TMR MC address, buf_size,
        // bitfield(virt_phy_addr=1 => 0x2), system_phy_addr = the REAL system-physical address of the TMR
        // (amdgpu_gmc_vram_pa = mc - vram_start + vram_base_offset = fbPhys + tmrOff on this UMA part).
        uint64_t tmrPa = fbPhys + tmrOff;
        uint32_t u[6] = {static_cast<uint32_t>(tmrMc), static_cast<uint32_t>(tmrMc >> 32), size, 0x2u,
                         static_cast<uint32_t>(tmrPa), static_cast<uint32_t>(tmrPa >> 32)};
        r = pspRunCmd(PHX_PSP_GFX_CMD_SETUP_TMR, u, 6, out);
        if (r == kIOReturnSuccess)
            tmrSetUp = true;
    } else if (op == 2) {
        r = pspRunCmd(PHX_PSP_GFX_CMD_AUTOLOAD_RLC, nullptr, 0, out);
    } else {
        r = kIOReturnBadArgument;
    }
    IOLockUnlock(smuLock);
    return r;
}

// Selector 107: submit an arbitrary GPCOM command with six caller-supplied union dwords. For bring-up
// experiments (SETUP_TMR / LOAD_TOC parameter sweeps) without rebuilding the kext.
IOReturn PhxBringup::pspRaw(uint32_t cmdId, const uint32_t words[6], uint64_t out[4]) {
    if (!mmio || !fbAper)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    IOReturn r = ringMc ? pspRunCmd(cmdId, words, 6, out) : kIOReturnNotReady;
    IOLockUnlock(smuLock);
    return r;
}

// Polls the SMU response register for up to 2 s (Linux: usec_timeout * 20); 0 means no answer.
uint32_t PhxBringup::smuPoll() const {
    for (uint32_t i = 0; i < 200000; i++) {
        uint32_t r = rreg(PHX_SMU_RESP_REG);
        if (r)
            return r;
        IODelay(10);
    }
    return 0;
}

// One SMU 13.0.4 mailbox transaction, the sequence of Linux smu_msg_v1_send_msg().
IOReturn PhxBringup::smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter) {
    if (!mmio || !smuLock)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    // The first message of the boot skips the pre-poll (Linux SMU_FW_INIT): nothing may have been sent yet.
    if (smuUsed && smuPoll() == 0) {
        IOLockUnlock(smuLock);
        return kIOReturnBusy;
    }
    smuUsed = true;
    wreg(PHX_SMU_RESP_REG, 0);
    wreg(PHX_SMU_ARG_REG, arg);
    wreg(PHX_SMU_MSG_REG, msg);
    uint32_t r = smuPoll();
    *resp = r;
    *argAfter = rreg(PHX_SMU_ARG_REG);
    IOLockUnlock(smuLock);
    return r ? kIOReturnSuccess : kIOReturnTimeout;
}

// DCN 3.1.4 VBIOS SMU mailbox (Linux dcn314_smu.c: MP1_SMN_C2PMSG_67/83/91 -> 0x16283/0x16293/0x1629B)
static constexpr uint32_t kVbiosSmuMsgReg    = 0x16283u;
static constexpr uint32_t kVbiosSmuArgReg    = 0x16293u;
static constexpr uint32_t kVbiosSmuRespReg   = 0x1629Bu;
// DCN 3.1.4 seg2 (base 0x34c0) exact register dword offsets from Linux dcn_3_1_4_offset.h
static constexpr uint32_t kDom0PgCfgReg      = 0x3540u; // 0x34c0 + 0x0080 (HUBP0 PG)
static constexpr uint32_t kDom0PgStsReg      = 0x3541u; // 0x34c0 + 0x0081
static constexpr uint32_t kDom1PgCfgReg      = 0x3542u; // 0x34c0 + 0x0082 (DPP0 PG)
static constexpr uint32_t kDom1PgStsReg      = 0x3543u; // 0x34c0 + 0x0083
static constexpr uint32_t kDcIpReqCntlReg    = 0x3555u; // 0x34c0 + 0x0095
static constexpr uint32_t kDmcubScratch0Reg  = 0x36A3u; // DMCUB_SCRATCH0 (bit0=dal_fw)
static constexpr uint32_t kDmcubGpint1Reg    = 0x36B8u; // DMCUB_GPINT_DATAIN1 (0x34c0 + 0x01f8)
static constexpr uint32_t kHubp0CntlReg      = 0x3AB3u; // 0x34c0 + 0x05f3
static constexpr uint32_t kOtg0CtrlReg       = 0x5001u; // 0x34c0 + 0x1b41
static constexpr uint32_t kDp0VidStreamReg   = 0x55CCu; // 0x34c0 + 0x210c

uint32_t PhxBringup::vbiosSmuPoll() const {
    for (uint32_t i = 0; i < 200000; i++) {
        uint32_t r = rreg(kVbiosSmuRespReg);
        if (r)
            return r;
        IODelay(10);
    }
    return 0;
}

IOReturn PhxBringup::vbiosSmuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *argAfter) {
    if (!mmio || !smuLock)
        return kIOReturnNotReady;
    IOLockLock(smuLock);
    if (vbiosSmuPoll() == 0) {
        IOLockUnlock(smuLock);
        return kIOReturnBusy;
    }
    wreg(kVbiosSmuRespReg, 0);
    wreg(kVbiosSmuArgReg, arg);
    wreg(kVbiosSmuMsgReg, msg);
    uint32_t r = vbiosSmuPoll();
    if (resp) *resp = r;
    if (argAfter) *argAfter = rreg(kVbiosSmuArgReg);
    if (r == 0xFFu)
        wreg(kVbiosSmuRespReg, 1u); // Linux dcn314_smu.c: reset Failed -> OK
    IOLockUnlock(smuLock);
    return r ? kIOReturnSuccess : kIOReturnTimeout;
}

void PhxBringup::dcnS0i3Sleep() {
    // Graduated Linux dcn314_clk_mgr.c / dcn31_hwseq.c S0i3 bitmask (debug.phx_pm_dcn_s0i3):
    //   0x01: HUBP0 blank (0x3AB3 |= 1)
    //   0x02: SetDisplayIdleOptimizations (0x5 = df_req_dis|s0i2_rdy; +0x04 -> 0x7 = +phy_ref_clk_off)
    //   0x04: set phy_ref_clk_off bit in SetDisplayIdleOptimizations
    //   0x08: AllowZstatesEntry(0x700 = Z8|Z9|Z10)
    //   0x10: Linux-safe DCN clocks (DTB=0, DCFCLK=0, DS_DCFCLK=0, DPPCLK=100 MHz [NEVER 0!], DISPCLK=0 iff OTG0 off)
    //   0x20: DP0_VID_STREAM off (0x55CC) + OTG0 off (0x5001)
    //   0x40: DMCUB GPINT 8 (IDLE_OPT_NOTIFY_STREAM_MASK = 0) if DAL DMUB active
    //   0x80: Power-gate DOMAIN0 (HUBP0) + DOMAIN1 (DPP0) via DC_IP_REQUEST_CNTL (only if 0x01 & 0x20 set)
    const uint32_t mask = static_cast<uint32_t>(gPmDcnS0i3);
    dcnS0i3Applied = 0;
    savedDispClkZeroed = false;
    uint32_t rcPacked = 0;
    uint32_t resp = 0, out = 0;

    if (mask & 0x01u) {
        savedHubp0Cntl = rreg(kHubp0CntlReg);
        wreg(kHubp0CntlReg, savedHubp0Cntl | 1u); // HUBP_BLANK_EN = 1
        IOSleep(20);
        dcnS0i3Applied |= 0x01u;
    }
    if (mask & 0x20u) {
        savedDp0VidCntl = rreg(kDp0VidStreamReg);
        wreg(kDp0VidStreamReg, savedDp0VidCntl & ~1u); // DP_VID_STREAM_ENABLE = 0
        IOSleep(16);
        savedOtg0Cntl = rreg(kOtg0CtrlReg);
        wreg(kOtg0CtrlReg, savedOtg0Cntl & ~1u); // OTG_MASTER_EN = 0
        IOSleep(16);
        dcnS0i3Applied |= 0x20u;
    }
    if (mask & 0x20u) {
        static constexpr uint32_t kExtHubp[3] = { 0x3b8fu, 0x3c6bu, 0x3d47u };
        static constexpr uint32_t kExtOtg[3]  = { 0x5081u, 0x5101u, 0x5181u };
        for (uint32_t p = 0; p < 3; p++) {
            const uint32_t otg = rreg(kExtOtg[p]);
            if (otg != 0xFFFFFFFFu && (otg & 1u) != 0u) {
                const uint32_t hubp = rreg(kExtHubp[p]);
                if (hubp != 0xFFFFFFFFu)
                    wreg(kExtHubp[p], hubp | 1u);
                IOSleep(16);
                wreg(kExtOtg[p], otg & ~1u);
                IOSleep(16);
                IOLog("PhxBringup: dcnS0i3Sleep: defensively disabled external pipe %u (OTG=0x%x)\n", p + 1, otg);
            }
        }
    }
    if ((mask & 0x80u) && (dcnS0i3Applied & 0x21u) == 0x21u) {
        const uint32_t orgIpReq = rreg(kDcIpReqCntlReg);
        if ((orgIpReq & 1u) == 0)
            wreg(kDcIpReqCntlReg, orgIpReq | 1u);
        savedDom0Pg = rreg(kDom0PgCfgReg);
        savedDom1Pg = rreg(kDom1PgCfgReg);
        wreg(kDom0PgCfgReg, (savedDom0Pg & ~1u) | 0x100u); // FORCEON=0, POWER_GATE=1
        wreg(kDom1PgCfgReg, (savedDom1Pg & ~1u) | 0x100u);
        for (int i = 0; i < 1000; i++) {
            if (((rreg(kDom0PgStsReg) >> 30) & 3u) == 2u && ((rreg(kDom1PgStsReg) >> 30) & 3u) == 2u)
                break;
            IODelay(10);
        }
        if ((orgIpReq & 1u) == 0)
            wreg(kDcIpReqCntlReg, orgIpReq);
        dcnS0i3Applied |= 0x80u;
    }
    if ((mask & 0x40u) && (rreg(kDmcubScratch0Reg) & 1u)) {
        wreg(kDmcubGpint1Reg, 0x10080000u); // GPINT 8: IDLE_OPT_NOTIFY_STREAM_MASK = 0
        IOSleep(2);
        dcnS0i3Applied |= 0x40u;
    }
    if (mask & 0x08u) {
        // VBIOSSMC_MSG_AllowZstatesEntry (0x15): Z8 | Z9 | Z10 = 0x700
        (void)vbiosSmuMessage(0x15u, 0x700u, &resp, &out);
        rcPacked |= (resp & 0xFFu) << 8;
        dcnS0i3Applied |= 0x08u;
    }
    if (mask & 0x10u) {
        (void)vbiosSmuMessage(0x17u, 0u, &resp, &out); // SetDtbClk(0) before IdleOpt (dcn314_clk_mgr.c:237)
    }
    if (mask & 0x02u) {
        // VBIOSSMC_MSG_SetDisplayIdleOptimizations (0x12):
        //   0x5 = df_request_disabled | s0i2_rdy; 0x7 = + phy_ref_clk_off
        const uint32_t param = (mask & 0x04u) ? 0x7u : 0x5u;
        (void)vbiosSmuMessage(0x12u, param, &resp, &out);
        rcPacked |= (resp & 0xFFu);
        dcnS0i3Applied |= 0x02u;
    }
    if (mask & 0x10u) {
        (void)vbiosSmuMessage(0x07u, 0u, &resp, &out);   // SetHardMinDcfclkByFreq(0)
        rcPacked |= (resp & 0xFFu) << 24;
        (void)vbiosSmuMessage(0x08u, 0u, &resp, &out);   // SetMinDeepSleepDcfclk(0)
        if (dcnS0i3Applied & 0x20u) {
            (void)vbiosSmuMessage(0x04u, 0u, &resp, &out); // SetDispclkFreq(0) ONLY when OTG0 is off!
            savedDispClkZeroed = true;
        }
        (void)vbiosSmuMessage(0x06u, 100u, &resp, &out); // SetDppclkFreq(100 MHz): Linux dcn314_clk_mgr.c:287 min!
        rcPacked |= (resp & 0xFFu) << 16;
        dcnS0i3Applied |= 0x10u;
    }
    gPm.dcnS0i3Rc = static_cast<int>(rcPacked);
    IOLog("PhxBringup: dcnS0i3Sleep(mask=0x%x) applied=0x%x rc=0x%08x\n", mask, dcnS0i3Applied, rcPacked);
}

void PhxBringup::dcnS0i3Wake() {
    const uint32_t app = dcnS0i3Applied;
    dcnS0i3Applied = 0;
    const bool dispWasZero = savedDispClkZeroed;
    savedDispClkZeroed = false;
    uint32_t resp = 0, out = 0;

    // Exact Linux dcn314_clk_mgr.c safe_to_lower=false restore order
    if (app & 0x08u) {
        (void)vbiosSmuMessage(0x15u, 0u, &resp, &out);     // AllowZstatesEntry(0) FIRST
    }
    if (app & 0x10u) {
        (void)vbiosSmuMessage(0x17u, 1u, &resp, &out);     // SetDtbClk(1)
    }
    if (app & 0x02u) {
        (void)vbiosSmuMessage(0x12u, 0u, &resp, &out);     // SetDisplayIdleOptimizations(0) -> mission mode
    }
    if (app & 0x10u) {
        (void)vbiosSmuMessage(0x07u, 400u, &resp, &out);   // SetHardMinDcfclkByFreq(400 MHz)
        (void)vbiosSmuMessage(0x08u, 100u, &resp, &out);   // SetMinDeepSleepDcfclk(100 MHz)
        if (dispWasZero)
            (void)vbiosSmuMessage(0x04u, 600u, &resp, &out); // SetDispclkFreq(600 MHz)
        (void)vbiosSmuMessage(0x06u, 600u, &resp, &out);   // SetDppclkFreq(600 MHz)
    }
    if (app & 0x80u) {
        const uint32_t orgIpReq = rreg(kDcIpReqCntlReg);
        if ((orgIpReq & 1u) == 0)
            wreg(kDcIpReqCntlReg, orgIpReq | 1u);
        wreg(kDom0PgCfgReg, (savedDom0Pg & ~0x100u) | 1u); // POWER_GATE=0, FORCEON=1
        wreg(kDom1PgCfgReg, (savedDom1Pg & ~0x100u) | 1u);
        for (int i = 0; i < 1000; i++) {
            if (((rreg(kDom0PgStsReg) >> 30) & 3u) == 0u && ((rreg(kDom1PgStsReg) >> 30) & 3u) == 0u)
                break;
            IODelay(10);
        }
        if ((orgIpReq & 1u) == 0)
            wreg(kDcIpReqCntlReg, orgIpReq);
    }
    const bool dcnCold = (rreg(0x392Du) == 0); // DCHUBBUB_SDPIF_FB_BASE == 0 proves DCN lost VDDCR_SOC in True S0i3
    if (!dcnCold) {
        if (app & 0x20u) {
            wreg(kOtg0CtrlReg, savedOtg0Cntl);
            IOSleep(16);
            wreg(kDp0VidStreamReg, savedDp0VidCntl);
            IOSleep(16);
        }
        if (app & 0x01u) {
            wreg(kHubp0CntlReg, savedHubp0Cntl);
        }
        if (app & 0x40u) {
            wreg(kDmcubGpint1Reg, 0x10080001u); // GPINT 8: IDLE_OPT_NOTIFY_STREAM_MASK = 1 (panel)
        }
    }
    IOLog("PhxBringup: dcnS0i3Wake(applied=0x%x cold=%d) done\n", app, dcnCold ? 1 : 0);
}

// GFXHUB 3.0.3 (0x2800..0x29FF) lives on VDDCR_SOC and is wiped to 0 across True Hardware S0i3 (VDD=0), while RLC/PSP
// restores CP/MES/HQDs. Save live GFXHUB + CP state before sleep and restore it inside setPowerState(1) BEFORE releasing
// suspended=false, while dropping all cached VMID 8..15 bindings so vmBind() reprograms PT_BASE on first submit.
static constexpr uint32_t kGcHubSnapRegs[26] = {
    0x2973u, 0x2974u, // 0..1: GCVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32/HI32
    0x2993u, 0x2994u, // 2..3: GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32/HI32
    0x2953u, 0x2954u, // 4..5: GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32/HI32
    0x28DCu, 0x28DBu, 0x28DAu, // 6..8: GCMC_VM_AGP_BASE/BOT/TOP
    0x28DDu, 0x28DEu, // 9..10: GCMC_VM_SYSTEM_APERTURE_LOW/HIGH_ADDR
    0x2808u, 0x2809u, // 11..12: GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB/MSB
    0x282Bu, 0x282Cu, // 13..14: GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32/HI32
    0x2825u,          // 15: GCVM_L2_PROTECTION_FAULT_CNTL2
    0x2824u,          // 16: GCVM_L2_PROTECTION_FAULT_CNTL
    0x282Eu, 0x282Fu, 0x2830u, // 17..19: GCVM_L2_IDENTITY_APERTURE
    0x28DFu,          // 20: GCMC_VM_MX_L1_TLB_CNTL
    0x281Cu, 0x281Eu, 0x2834u, 0x283Au, // 21..24: GCVM_L2_CNTL, CNTL3, CNTL4, CNTL5
    0x28E8u,          // 25: GCVM_CONTEXT0_CNTL
};
static constexpr uint32_t kGcCpSnapRegs[5] = {
    0x305Du, 0x305Cu, 0x30AEu, 0x304Bu, 0x307Fu, // CP_MEC_DOORBELL_RANGE_UPPER/LOWER, CP_MAX_CONTEXT, CP_DEVICE_ID, CP_DEBUG
};

uint32_t PhxBringup::dropAllVmidsLocked() {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kMaxCtx; i++) {
        if (vm[i].hw) {
            vm[i].hw = 0;
            vm[i].gen++;
            n++;
        }
        vm[i].usedVcn = false;
    }
    for (uint32_t i = 0; i < kNumUserVmids; i++) {
        hwv[i].ctx = 0;
        hwv[i].lastSeq[0] = hwv[i].lastSeq[1] = hwv[i].lastSeq[2] = 0;
        __atomic_fetch_add(&hwv[i].bindGen, 1u, __ATOMIC_RELEASE);
    }
    for (uint32_t qi = 0; qi < 2; qi++) {
        bzero(gq[qi].seenCtx, sizeof(gq[qi].seenCtx));
        bzero(gq[qi].seenGen, sizeof(gq[qi].seenGen));
    }
    gPm.vmidDrops += static_cast<int>(n);
    return n;
}

void PhxBringup::gcS0i3Save() {
    gcSnapValid = false;
    if (!mmio || !gpuReady())
        return;
    GfxGuard awake(this);
    const uint32_t l2 = rreg(0x281Cu);
    if (l2 == 0xFFFFFFFFu || (l2 & 1u) == 0)
        return;
    for (uint32_t i = 0; i < 26; i++)
        gcSavedHub[i] = rreg(kGcHubSnapRegs[i]);
    for (uint32_t i = 0; i < 5; i++)
        gcSavedCp[i] = rreg(kGcCpSnapRegs[i]);
    gcSnapValid = true;
}

bool PhxBringup::gcS0i3RestoreIfReset() {
    if (!mmio || !gcSnapValid)
        return false;
    GfxGuard awake(this);
    const uint32_t l2Now = rreg(0x281Cu);
    const uint32_t ctx0Now = rreg(0x28E8u);
    if (l2Now == 0xFFFFFFFFu)
        return false;
    const bool l2Lost = ((l2Now & 1u) == 0) || ((ctx0Now & 1u) == 0);
    const bool l1Lost = (gcSavedHub[20] != 0) && (rreg(0x28DFu) != gcSavedHub[20]);
    const bool faultLost = gFaultDef && ((rreg(kRegFaultCntl) & kFaultEnableDefault) != kFaultEnableDefault);
    const bool invLost = (rreg(0x292Fu) != 0xFFFFFFFFu) || (rreg(0x292Fu + 2u * 17u) != 0xFFFFFFFFu);
    const bool cpLost = (gcSavedCp[0] != 0) && (rreg(0x305Du) == 0);
    const bool cpDebugLost = ((gcSavedCp[4] & 0x8000u) != 0) && ((rreg(0x307Fu) & 0x8000u) == 0);
    if (!l2Lost && !l1Lost && !faultLost && !invLost && !cpLost && !cpDebugLost)
        return false;

    if (l2Lost) {
        // Exact gfxhub_v3_0_3_gart_enable sequence from mesboot::gart():
        // 1. Context 0 range/base + apertures/defaults/fault + L1 TLB control (indices 0..20)
        for (uint32_t i = 0; i <= 20; i++)
            wreg(kGcHubSnapRegs[i], gcSavedHub[i]);
        // 2. GCVM_L2_CNTL -> L2_CNTL2(invalidate L1+L2) -> CNTL3 -> CNTL4 -> CNTL5 -> CONTEXT0_CNTL
        wreg(0x281Cu, gcSavedHub[21]);
        wreg(0x281Du, 0x00000003u);
        wreg(0x281Eu, gcSavedHub[22]);
        wreg(0x2834u, gcSavedHub[23]);
        wreg(0x283Au, gcSavedHub[24]);
        wreg(0x28E8u, gcSavedHub[25]);
    } else if (l1Lost) {
        wreg(0x28DFu, gcSavedHub[20]);
    }
    // 3. Invalidation engine address ranges 0..17 (ENG1 = compute ring flush, ENG17 = CPU MMIO vmFlushTlb)
    for (uint32_t e = 0; e < 18; e++) {
        wreg(0x292Fu + 2u * e, 0xFFFFFFFFu);
        wreg(0x2930u + 2u * e, 0x0000001Fu);
    }
    // 4. Contexts 1..15 range + CNTL (caller rebinds active PT_BASE_ADDR per client immediately after)
    for (uint32_t c = 1; c < 16; c++) {
        wreg(0x28E8u + c, 0x01FFFE07u);
        wreg(0x2973u + 2u * c, 0u);
        wreg(0x2974u + 2u * c, 0u);
        wreg(0x2993u + 2u * c, 0xFFFFFFFFu);
        wreg(0x2994u + 2u * c, 0x0000000Fu);
    }
    if (cpLost) {
        for (uint32_t i = 0; i < 5; i++)
            wreg(kGcCpSnapRegs[i], gcSavedCp[i]);
    } else if (cpDebugLost || (gcSavedCp[4] & 0x8000u)) {
        wreg(0x307Fu, rreg(0x307Fu) | 0x8000u); // CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE
    }
    if (gFaultDef)
        faultDefaultOn();
    else {
        wreg(kRegInvEng17Req, 0x00F80001u);
        for (int i = 0; i < 1000 && !(rreg(kRegInvEng17Ack) & 1u); i++)
            IODelay(1);
    }
    // RLC PG and clock-gating registers may also reset across VDD=0; let next pmStep() re-apply cleanly
    gfxPgOn = false;
    cgOn = false;
    gPm.cgState = 0;
    gPm.gcS0i3Restores++;
    IOLog("PhxBringup: S0i3 GFXHUB restore #%d (l2=%d l1=%d fault=%d inv=%d cp=%d cpdbg=%d -> L2_CNTL=0x%x FAULT_CNTL=0x%x)\n",
          gPm.gcS0i3Restores, l2Lost ? 1 : 0, l1Lost ? 1 : 0, faultLost ? 1 : 0,
          invLost ? 1 : 0, cpLost ? 1 : 0, cpDebugLost ? 1 : 0,
          rreg(0x281Cu), rreg(kRegFaultCntl));
    return true;
}

// ---- power management (SMU 13.0.4) ----------------------------------------------------------------------------
// The sequence of Linux smu_v13_0_4_ppt.c / smu_v13_0.c: the driver table's MC address goes to the SMU once
// (SetDriverDramAddrHigh/Low), then TransferTableSmu2Dram(table id) has the PMFW write a table there. The table page is
// VRAM (the UMA carve-out); the CPU reads it through BAR0, like the PSP fence.

bool PhxBringup::pmSend(uint32_t msg, uint32_t arg) {
    uint32_t resp = 0, after = 0;
    if (smuMessage(msg, arg, &resp, &after) == kIOReturnSuccess && resp == PHX_PPSMC_Result_OK)
        return true;
    gPm.errors++;
    if (gPm.errors <= 8)
        IOLog("PhxBringup: pm: SMU msg 0x%x arg %u -> resp 0x%x\n", msg, arg, resp);
    return false;
}

IOReturn PhxBringup::pmTransfer(uint32_t tableId, void *out, uint32_t len) {
    if (!pmSend(PHX_PPSMC_TransferTableSmu2Dram, tableId))
        return kIOReturnError;
    volatile const uint32_t *src =
        reinterpret_cast<volatile const uint32_t *>(fbAper->getVirtualAddress() + PHX_VRAM_SMU_TABLE_OFF);
    uint32_t *dst = static_cast<uint32_t *>(out);
    for (uint32_t i = 0; i < len / 4; i++)
        dst[i] = src[i];
    return kIOReturnSuccess;
}

bool PhxBringup::pmSetup() {
    // SMU 13.0.4 only: Phoenix 0x15bf / 0x15c8 and this 780M (0x1900). Raphael (0x164e) speaks SMU 13.0.5.
    if (pciDeviceId != 0x15bf && pciDeviceId != 0x15c8 && pciDeviceId != 0x1900) {
        gPm.state = -1;
        pmDead = true;
        return false;
    }
    if (!mmio || !fbAper || !fbMcBase || PHX_VRAM_SMU_TABLE_OFF + 4096 > fbAperLen) {
        gPm.state = -2;
        pmDead = true;
        return false;
    }
    uint32_t ifv = 0, after = 0;
    if (smuMessage(PHX_PPSMC_GetDriverIfVersion, 0, &ifv, &after) != kIOReturnSuccess || ifv != PHX_PPSMC_Result_OK ||
        after != PHX_SMU13_0_4_DRIVER_IF_VERSION) {
        IOLog("PhxBringup: pm: DriverIf resp 0x%x version %u, want %u: off\n", ifv, after,
              PHX_SMU13_0_4_DRIVER_IF_VERSION);
        gPm.state = -1;
        pmDead = true;
        return false;
    }
    volatile uint32_t *page =
        reinterpret_cast<volatile uint32_t *>(fbAper->getVirtualAddress() + PHX_VRAM_SMU_TABLE_OFF);
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < 1024; i++)
        nonzero |= page[i];
    gPm.vramWasZero = nonzero == 0;
    for (uint32_t i = 0; i < 1024; i++)
        page[i] = 0;
    __asm__ __volatile__("sfence" ::: "memory");
    (void)page[0];
    hdpFlush();
    const uint64_t mc = fbMcBase + PHX_VRAM_SMU_TABLE_OFF;
    if (!pmSend(PHX_PPSMC_SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32)) ||
        !pmSend(PHX_PPSMC_SetDriverDramAddrLow, static_cast<uint32_t>(mc))) {
        gPm.state = -3;
        if (++pmResets >= 5)
            pmDead = true;
        return false;
    }
    // the GFX range the PMFW allows (Linux smu_v13_0_4_set_fine_grain_gfx_freq_parameters)
    uint32_t dpm[PHX_SMU_DPMCLOCKS_SIZE / 4];
    if (pmTransfer(PHX_SMU_TABLE_DPMCLOCKS, dpm, sizeof(dpm)) == kIOReturnSuccess) {
        uint32_t lo = dpm[PHX_SMU_DPMCLOCKS_MINGFX_OFF / 4], hi = dpm[PHX_SMU_DPMCLOCKS_MINGFX_OFF / 4 + 1];
        if (lo >= 100 && hi <= 4000 && lo < hi) {
            gPm.dpmMin = static_cast<int>(lo);
            gPm.dpmMax = static_cast<int>(hi);
        }
    }
    IOLog("PhxBringup: pm: driver table at MC 0x%llx (page was %s), GFX DPM %d..%d MHz\n",
          (unsigned long long)mc, gPm.vramWasZero ? "clear" : "dirty", gPm.dpmMin, gPm.dpmMax);
    pmReady = true;
    pmFails = 0;
    gPm.state = 1;
    uint32_t vresp = 0, vver = 0;
    if (vbiosSmuMessage(0x02u, 0u, &vresp, &vver) == kIOReturnSuccess && vresp == 1u)
        gPm.vbiosSmuVer = static_cast<int>(vver);
    return true;
}

// HardMin <= SoftMax at every step: raising, the ceiling goes first; lowering, the floor.
bool PhxBringup::pmSetRange(int lo, int hi) {
    bool ok;
    if (lo > gPm.softMax && gPm.softMax)
        ok = pmSend(PHX_PPSMC_SetSoftMaxGfxClk, hi) && pmSend(PHX_PPSMC_SetHardMinGfxClk, lo);
    else
        ok = pmSend(PHX_PPSMC_SetHardMinGfxClk, lo) && pmSend(PHX_PPSMC_SetSoftMaxGfxClk, hi);
    if (ok) {
        gPm.hardMin = lo;
        gPm.softMax = hi;
    }
    return ok;
}

void PhxBringup::pmPolicy(const phx_smu13_0_4_metrics &m) {
    const int mode = gPmMode;
    // clocks only once the GFX block is powered and driven, and only inside the PMFW's own range
    if (!gpuReady() || !gPm.dpmMax)
        return;
    if (mode != 1 && mode != 2) {
        if (pmModeApplied && pmSetRange(gPm.dpmMin, gPm.dpmMax))
            pmModeApplied = 0;
        pmCap = 0;
        return;
    }
    const phxpm::Range r = phxpm::clampRange(0, gPmGfxMax, gPm.dpmMin, gPm.dpmMax);
    const int lo = r.lo, hi = r.hi;
    if (mode == 1) {
        // as Linux AUTO: set the range, re-assert it every ~10 s in case a GFX power-up reset it
        const uint32_t every = static_cast<uint32_t>(10000 / (gPmMs > 50 ? gPmMs : 50));
        if (pmModeApplied != 1 || gPm.hardMin != lo || gPm.softMax != hi || (every && pmTicks % every == 0))
            if (pmSetRange(lo, hi))
                pmModeApplied = 1;
        pmCap = 0;
        return;
    }
    // mode 2: an ondemand governor on the SoftMax (phx_smu_pm.h)
    const int want = phxpm::governorStep(pmCap, m.GfxActivity / 100, r, gPmUp, gPmTarget, gPmStepDown);
    if (pmModeApplied != 2 || gPm.hardMin != lo) {
        if (pmSetRange(lo, want)) {
            pmModeApplied = 2;
            pmCap = want;
        }
    } else if (want != gPm.softMax) {
        if (pmSend(PHX_PPSMC_SetSoftMaxGfxClk, static_cast<uint32_t>(want))) {   // floor unchanged: one message
            gPm.softMax = want;
            pmCap = want;
        }
    }
}

// ---- GFXOFF ----------------------------------------------------------------------------------------------------
// Linux amdgpu_gfx_off_ctrl: a request count; the first request sends DisallowGfxOff (the PMFW answers once GFX is up),
// the last release lets AllowGfxOff go out after a delay (gfx_off_delay_work, 100 ms) so a burst of accesses does not
// toggle the power island each time.
void PhxBringup::gfxAwake() const {
    if (!gfxLock)
        return;
    IOLockLock(gfxLock);
    gfxRef++;
    if (gfxOffAllowed) {
        uint32_t resp = 0, after = 0;
        for (int r = 0; r < 5; r++) {
            const_cast<PhxBringup *>(this)->smuMessage(PHX_PPSMC_DisallowGfxOff, 0, &resp, &after);
            if (resp == PHX_PPSMC_Result_OK)
                break;
            IODelay(200);
        }
        if (resp == PHX_PPSMC_Result_OK) {
            gfxOffAllowed = false;
            gPm.gfxWakes++;
            gPm.gfxoffState = 2;
        } else {
            gPm.errors++;
        }
    }
    IOLockUnlock(gfxLock);
}

IOReturn PhxBringup::dbgSmuGfxOff(bool allow, uint32_t *resp, uint32_t *argAfter) {
    if (!gfxLock)
        return smuMessage(allow ? PHX_PPSMC_AllowGfxOff : PHX_PPSMC_DisallowGfxOff, 0, resp, argAfter);
    IOLockLock(gfxLock);
    IOReturn r = kIOReturnSuccess;
    if (allow) {
        if (gfxRef == 0 && !gfxOffAllowed) {
            r = smuMessage(PHX_PPSMC_AllowGfxOff, 0, resp, argAfter);
            if (r == kIOReturnSuccess && *resp == PHX_PPSMC_Result_OK) {
                gfxOffAllowed = true;
                gPm.gfxAllows++;
                gPm.gfxoffState = 1;
            }
        } else {
            *resp = PHX_PPSMC_Result_OK;
            *argAfter = 0;
        }
    } else {
        r = smuMessage(PHX_PPSMC_DisallowGfxOff, 0, resp, argAfter);
        if (r == kIOReturnSuccess && *resp == PHX_PPSMC_Result_OK) {
            gfxOffAllowed = false;
            gfxLastUse = mach_absolute_time();
            gPm.gfxWakes++;
            gPm.gfxoffState = 2;
        }
    }
    IOLockUnlock(gfxLock);
    return r;
}

void PhxBringup::gfxRelease() const {
    if (!gfxLock)
        return;
    IOLockLock(gfxLock);
    if (gfxRef > 0)
        gfxRef--;
    gfxLastUse = mach_absolute_time();
    if (isSleeping && deepIdleSleep && gPmGfxoff == 1 && gfxPgOn && gfxRef == 0 && !gfxOffAllowed) {
        uint32_t resp = 0, after = 0;
        if (const_cast<PhxBringup *>(this)->smuMessage(PHX_PPSMC_AllowGfxOff, 0, &resp, &after) == kIOReturnSuccess &&
            resp == PHX_PPSMC_Result_OK) {
            gfxOffAllowed = true;
            gPm.gfxAllows++;
            gPm.gfxoffState = 1;
        }
    }
    IOLockUnlock(gfxLock);
}

// From the PM tick: turn RLC power gating on/off as debug.phx_pm_gfxoff asks, and re-allow GFXOFF once no GC access
// has happened for debug.phx_pm_gfxoff_delay_ms.
void PhxBringup::gfxoffPolicy() {
    if (!gfxLock || !mmio)
        return;
    const bool want = gPmGfxoff == 1 && gpuReady() && pmReady;
    if (want && !gfxPgOn) {
        GfxGuard awake(this);
        rlcSafeMode(true);
        uint32_t pg = rreg(kRegRlcPgCntl);
        pg = (pg | kRlcPgGfxPowerGating) & ~kRlcPgSmuHandshakeDisable;
        wreg(kRegRlcPgCntl, pg);
        wreg(kRegRlcPgDelay3, kRlcPgDelay3Gc1101);
        rlcSafeMode(false);
        gfxPgOn = true;
        IOLog("PhxBringup: gfxoff: RLC power gating on (RLC_PG_CNTL 0x%x)\n", pg);
    } else if (!want && gfxPgOn) {
        // gfx_v11_0_set_powergating_state(UNGATE): DisallowGfxOff first, then RLC power gating off
        IOLockLock(gfxLock);
        if (gfxOffAllowed) {
            uint32_t resp = 0, after = 0;
            smuMessage(PHX_PPSMC_DisallowGfxOff, 0, &resp, &after);
            gfxOffAllowed = false;
            gPm.gfxWakes++;
        }
        IOLockUnlock(gfxLock);
        rlcSafeMode(true);
        wreg(kRegRlcPgCntl, rreg(kRegRlcPgCntl) & ~kRlcPgGfxPowerGating);
        rlcSafeMode(false);
        gfxPgOn = false;
        gPm.gfxoffState = 0;
        IOLog("PhxBringup: gfxoff: off\n");
        return;
    }
    if (!gfxPgOn)
        return;
    IOLockLock(gfxLock);
    if (!gfxOffAllowed && gfxRef == 0) {
        uint64_t delay, now = mach_absolute_time();
        nanoseconds_to_absolutetime(static_cast<uint64_t>(gPmGfxoffDelayMs > 0 ? gPmGfxoffDelayMs : 0) * 1000000ull, &delay);
        if (now - gfxLastUse >= delay) {
            uint32_t resp = 0, after = 0;
            if (smuMessage(PHX_PPSMC_AllowGfxOff, 0, &resp, &after) == kIOReturnSuccess && resp == PHX_PPSMC_Result_OK) {
                gfxOffAllowed = true;
                gPm.gfxAllows++;
                gPm.gfxoffState = 1;
            } else {
                gPm.errors++;
            }
        }
    }
    IOLockUnlock(gfxLock);
}

void PhxBringup::pmStep() {
    if (pmResync) {
        pmResync = false;
        pmReady = false;
        pmModeApplied = 0;
        pmCap = 0;
        gPm.hardMin = gPm.softMax = 0;
    }
    if (pmDead || (!pmReady && !pmSetup()))
        return;
    phx_smu13_0_4_metrics m;
    if (pmTransfer(PHX_SMU_TABLE_SMU_METRICS, &m, sizeof(m)) != kIOReturnSuccess) {
        // a busy PMFW answers 0xFC now and then; ten misses in a row: send the table address again, five such
        // resets: give up rather than keep the mailbox busy
        if (++pmFails >= 10) {
            pmReady = false;
            if (++pmResets >= 5) {
                IOLog("PhxBringup: pm: metrics table keeps failing, telemetry off\n");
                gPm.state = -4;
                pmDead = true;
            }
        }
        return;
    }
    pmFails = 0;
    pmTicks++;
    gPm.updates++;
    gPm.gfxclk = m.GfxclkFrequency;
    gPm.gfxclkAvg = m.AverageGfxclkFrequency;
    gPm.busy = m.GfxActivity / 100;
    gPm.busyAvg = m.AverageGfxActivity / 100;
    gPm.fclkAvg = m.AverageFclkFrequency;
    gPm.socclk = m.SocclkFrequency;
    gPm.memclk = m.MemclkFrequency;
    gPm.socketMw = m.CurrentSocketPower;
    gPm.socketMwAvg = m.AverageSocketPower;
    gPm.coreMwAvg = m.AverageCorePower;
    gPm.apuMw = static_cast<int>(m.ApuPower);
    gPm.vddMw = m.Power[0];
    gPm.socMw = m.Power[1];
    gPm.gfxTemp = m.GfxTemperature;
    gPm.socTemp = m.SocTemperature;
    gPm.throttler = m.ThrottlerStatus;
    uint32_t c0 = 0;
    for (uint16_t r : m.AverageCoreC0Residency)
        c0 += r;
    gPm.c0 = static_cast<int>(c0 / 8);
    pmPolicy(m);
    cgPolicy();
    gfxoffPolicy();
}

// RLC_CGTT_MGCG_OVERRIDE, RLC_CGCG_CGLS_CTRL, RLC_CGCG_CGLS_CTRL_3D, CP_RB_WPTR_POLL_CNTL, CP_INT_CNTL_RING0,
// SDMA0_RLC_CGCG_CTRL (dwords, GC 11.0.1 / SDMA 6.0.1)
static constexpr uint32_t kCgRegs[6] = {0xEC48, 0xEC49, 0xECC5, 0x21C2, 0x306A, 0x12BC};
static constexpr uint32_t kCgMgcgOverrideOn = 0x000600c1;
static constexpr uint32_t kCgCgcgCglsCtrlOn = 0x0000363f;

void PhxBringup::cgPolicy() {
    if (!mmio || !gpuReady())
        return;
    const bool want = gPmCg == 1;
    if (want && cgOn && (++cgChecks & 15))
        return;
    if (want) {
        GfxGuard awake(this);
        if (cgOn && rreg(kCgRegs[0]) == kCgMgcgOverrideOn)
            return;
        if (!cgSaved) {
            for (int i = 0; i < 6; i++)
                cgOld[i] = rreg(kCgRegs[i]);
            cgSaved = true;
        }
        rlcSafeMode(true);
        wreg(kCgRegs[0], kCgMgcgOverrideOn);
        wreg(kCgRegs[1], kCgCgcgCglsCtrlOn);
        wreg(kCgRegs[2], kCgCgcgCglsCtrlOn);
        wreg(kCgRegs[3], 0x00900100);
        wreg(kCgRegs[4], rreg(kCgRegs[4]) | 0x003c0000);
        wreg(kCgRegs[5], rreg(kCgRegs[5]) | 0x2);
        rlcSafeMode(false);
        cgOn = true;
        gPm.cgState = 1;
        gPm.cgApplies++;
        IOLog("PhxBringup: clock gating on (MGCG override 0x%x -> 0x%x)\n", cgOld[0], rreg(kCgRegs[0]));
    } else if (cgOn) {
        GfxGuard awake(this);
        rlcSafeMode(true);
        for (int i = 0; i < 6; i++)
            wreg(kCgRegs[i], cgOld[i]);
        rlcSafeMode(false);
        cgOn = false;
        gPm.cgState = 0;
        IOLog("PhxBringup: clock gating off\n");
    }
}

void PhxBringup::pmTick(thread_call_param_t self, thread_call_param_t) {
    PhxBringup *me = static_cast<PhxBringup *>(self);
    OSIncrementAtomic(&me->pmActive);
    int ms = gPmMs;
    if (ms > 0 && !me->isSleeping && !me->pmPaused)
        me->pmStep();
    OSDecrementAtomic(&me->pmActive);
    if (me->pmStop || me->pmDead)
        return;
    if (ms <= 0)
        ms = 1000;          // off: look again in a second
    else if (ms < 50)
        ms = 50;
    uint64_t d;
    clock_interval_to_deadline(static_cast<uint32_t>(ms), kMillisecondScale, &d);
    thread_call_enter_delayed(me->pmCall, d);
}

bool PhxBringup::claimSession() { return OSCompareAndSwap(0, 1, &sessionOpen); }

void PhxBringup::releaseSession() { OSCompareAndSwap(1, 0, &sessionOpen); }

IOReturn PhxBringup::readRegs(uint32_t first, uint32_t count, uint32_t *out) {
    if (!mmio)
        return kIOReturnNotReady;
    uint64_t len = mmio->getLength();
    if ((static_cast<uint64_t>(first) + count) * 4 > len)
        return kIOReturnBadArgument;
    // a read inside GC while GFX is powered down returns nothing useful: wake it for the read
    const bool gc = first < kGcRegEnd && first + count > kGcRegFirst;
    if (gc)
        gfxAwake();
    volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(mmio->getVirtualAddress());
    for (uint32_t i = 0; i < count; i++)
        out[i] = r[first + i];
    if (gc)
        gfxRelease();
    return kIOReturnSuccess;
}

IOReturn PhxBringup::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
    // the sysctls go up with the first client, from user space, rather than in start(): the bootloader injects this
    // kext into the boot collection, and it starts long before the rest of BSD
    if (!gSysctlUp && OSCompareAndSwap(0, 1, &gSysctlUp)) {
        sysctl_register_oid(&sysctl__debug_phxbos_flush);
        sysctl_register_oid(&sysctl__debug_phxbos_flush_bytes);
        sysctl_register_oid(&sysctl__debug_phx_hang_ms);
        sysctl_register_oid(&sysctl__debug_phx_hang_burst_ms);
        sysctl_register_oid(&sysctl__debug_phx_hang_kills);
        sysctl_register_oid(&sysctl__debug_phx_hang_stat);
        sysctl_register_oid(&sysctl__debug_phx_mmflush_all);
        sysctl_register_oid(&sysctl__debug_phx_wait_us);
        if (!gWaitLock)
            gWaitLock = IOLockAlloc();
        sysctl_register_oid(&sysctl__debug_phx_ringflush);
        sysctl_register_oid(&sysctl__debug_phx_gfx_ringflush);
        sysctl_register_oid(&sysctl__debug_phx_compute_acquire);
        sysctl_register_oid(&sysctl__debug_phx_vmwalk_vmid);
        sysctl_register_oid(&sysctl__debug_phx_vmwalk_va);
        sysctl_register_oid(&sysctl__debug_phx_vmwalk);
        sysctl_register_oid(&sysctl__debug_phx_faultdef);
        sysctl_register_oid(&sysctl__debug_phx_gcfault_stat);
        sysctl_register_oid(&sysctl__debug_phxvcn);
        sysctl_register_oid(&sysctl__debug_phxvcn_stat);
        sysctl_register_oid(&sysctl__debug_phxmmvm);
        sysctl_register_oid(&sysctl__debug_phxmmvm_stat);
        for (struct sysctl_oid *o : kPmOids)
            sysctl_register_oid(o);
        gPhx = this;
    }
    if (type != PHXN_UC_TYPE)
        return kIOReturnBadArgument;
    IOAccelPhxNativeClient *client = OSTypeAlloc(IOAccelPhxNativeClient);
    if (!client)
        return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type) || !client->attach(this)) {
        client->release();
        return kIOReturnNoMemory;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnExclusiveAccess;
    }
    *handler = client;
    return kIOReturnSuccess;
}

// ---- user client ----------------------------------------------------------------------------------------

bool IOAccelPhxNativeClient::initWithTask(task_t owningTask, void *securityID, UInt32 type) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type))
        return false;
    privileged = clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    task = owningTask;
    lock = IOLockAlloc();
    bos = static_cast<Bo *>(IOMallocZero(sizeof(Bo) * PHXN_MAX_BOS));
    maps = static_cast<Map *>(IOMallocZero(sizeof(Map) * kMaxMaps));
    return lock && bos && maps;
}

bool IOAccelPhxNativeClient::start(IOService *provider) {
    owner = OSDynamicCast(PhxBringup, provider);
    if (!owner)
        return false;
    // E9: several processes at once, each in its own GPUVM context (vmidAlloc); the first one still marks the session
    if (owner->claimSession())
        sessionClaimed = true;
    return IOUserClient::start(provider);
}

void IOAccelPhxNativeClient::freeAll() {
    if (!bos)
        return;
    for (uint32_t h = 1; h < PHXN_MAX_BOS; h++)
        if (bos[h].md)
            boRelease(bos[h]);
}

IOReturn IOAccelPhxNativeClient::clientClose() {
    uint32_t oldVmid = 0;
    uint64_t seq = 0;
    uint32_t qm = 7u;
    bool hadSession = false;
    if (lock)
        IOLockLock(lock);
    __atomic_store_n(&closed, true, __ATOMIC_RELEASE);
    oldVmid = vmid;
    vmid = 0;
    seq = lastSeq;
    qm = qUsed ? qUsed : 7u;
    hadSession = sessionClaimed;
    sessionClaimed = false;
    if (lock)
        IOLockUnlock(lock);
    // Drain GPU submissions and clear/flush GPUVM page tables BEFORE releasing wired BO physical pages
    if (oldVmid && owner)
        owner->vmidFree(oldVmid, seq, qm);
    if (lock)
        IOLockLock(lock);
    if (maps)
        bzero(maps, sizeof(Map) * kMaxMaps);
    freeAll();
    if (lock)
        IOLockUnlock(lock);
    if (hadSession && owner)
        owner->releaseSession();
    terminate();
    return kIOReturnSuccess;
}

void IOAccelPhxNativeClient::free() {
    if (vmid && owner) {
        owner->vmidFree(vmid, lastSeq, qUsed ? qUsed : 7u);
        vmid = 0;
    }
    freeAll();
    if (sessionClaimed && owner)
        owner->releaseSession();
    if (bos)
        IOFree(bos, sizeof(Bo) * PHXN_MAX_BOS);
    if (maps)
        IOFree(maps, sizeof(Map) * kMaxMaps);
    if (lock)
        IOLockFree(lock);
    IOUserClient::free();
}

IOAccelPhxNativeClient::Bo *IOAccelPhxNativeClient::findBo(uint32_t h) {
    if (h == 0 || h >= PHXN_MAX_BOS || !bos[h].md)
        return nullptr;
    return &bos[h];
}

IOReturn IOAccelPhxNativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    IOLockLock(lock);
    if (closed) {
        IOLockUnlock(lock);
        return kIOReturnNotOpen;
    }
    Bo *b = findBo(type);
    if (!b) {
        IOLockUnlock(lock);
        return kIOReturnNotFound;
    }
    if (b->host) {
        IOLockUnlock(lock);
        return kIOReturnUnsupported;
    }
    b->md->retain();
    *memory = b->md;
    *options = b->readOnly ? kIOMapReadOnly : 0;
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

// Exact shape check, as in the contract: scalar counts and struct sizes must match.
static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}

IOReturn IOAccelPhxNativeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                IOExternalMethodDispatch *, OSObject *, void *) {
    if (__atomic_load_n(&closed, __ATOMIC_ACQUIRE))
        return kIOReturnNotOpen;
    if (selector == PHXN_SEL_WAITSEQ)
        return doWaitSeq(a);
    if (selector == PHXN_SEL_TOPOLOGY)
        return doTopology(a);
    if (selector == PHXN_SEL_SURF_GPU_MARK)   // no client state: a ready mark must not wait behind a submission
        return doSurfGpuMark(a);

    IOLockLock(lock);
    IOReturn r;
    if (closed) {
        r = kIOReturnNotOpen;
    } else if (selector != PHXN_SEL_HELLO && !hello) {
        r = kIOReturnNotReady;
    } else {
        switch (selector) {
        case PHXN_SEL_HELLO:     r = doHello(a); break;
        case PHXN_SEL_QUERYINFO: r = doQueryInfo(a); break;
        case PHXN_SEL_READREGS:  r = doReadRegs(a); break;
        case PHXN_SEL_BOCREATE:  r = doBoCreate(a); break;
        case PHXN_SEL_BOFREE:    r = doBoFree(a); break;
        case PHXN_SEL_BOIMPORTHOST: r = doBoImportHost(a); break;
        case PHXN_SEL_GEMVA:     r = doGemVa(a); break;
        case PHXN_SEL_CTX:       r = doCtx(a); break;
        case PHXN_SEL_SUBMIT:    r = doSubmit(a); break;
        case PHXN_SEL_DBG_SMU:   r = doDbgSmu(a); break;
        case PHXN_SEL_DBG_PSP_RING: r = doDbgPspRing(a); break;
        case PHXN_SEL_DBG_VRAM_READ: r = doDbgVramRead(a); break;
        case PHXN_SEL_DBG_PSP_SUBMIT: r = doDbgPspSubmit(a); break;
        case PHXN_SEL_DBG_FW_STAGE: r = doDbgFwStage(a); break;
        case PHXN_SEL_DBG_PSP_LOADIPFW: r = doDbgLoadIpFw(a); break;
        case PHXN_SEL_DBG_PSP_CTL: r = doDbgPspCtl(a); break;
        case PHXN_SEL_DBG_PSP_RAW: r = doDbgPspRaw(a); break;
        case PHXN_SEL_DBG_WRITE_REG: r = doDbgWriteReg(a); break;
        case PHXN_SEL_DBG_VRAM_WRITE: r = doDbgVramWrite(a); break;
        case PHXN_SEL_DBG_DOORBELL: r = doDbgDoorbell(a); break;
        case PHXN_SEL_DBG_SYSMEM: r = doDbgSysMem(a); break;
        case PHXN_SEL_DBG_ADOPTQ: r = doDbgAdoptQueue(a); break;
        case PHXN_SEL_DBG_CLAIM: r = doDbgClaim(a); break;
        default:                 r = kIOReturnBadArgument; break;
        }
    }
    IOLockUnlock(lock);
    return r;
}

IOReturn IOAccelPhxNativeClient::doHello(IOExternalMethodArguments *a) {
    if (!shape(a, 2, 4, 0, 0))
        return kIOReturnBadArgument;
    if (a->scalarInput[1] != 0 && a->scalarInput[1] != PHXN_HELLO_F_MINOR)
        return kIOReturnBadArgument;
    if (a->scalarInput[0] != PHXN_ABI_VERSION)
        return kIOReturnUnsupported;
    hello = true;
    a->scalarOutput[0] = PHXN_ABI_VERSION | (a->scalarInput[1] ? static_cast<uint64_t>(PHXN_ABI_MINOR) << 16 : 0);
    a->scalarOutput[1] = PHX_KEXT_BUILD;
    a->scalarOutput[2] = PHXN_MAX_IBS;
    a->scalarOutput[3] = PHXN_VMID;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doQueryInfo(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, 0, sizeof(phxn_info)))
        return kIOReturnBadArgument;
    phxn_info inf;
    bzero(&inf, sizeof(inf));
    inf.abi_version = PHXN_ABI_VERSION;
    inf.kext_build = PHX_KEXT_BUILD;
    inf.reserved[2] = PHXN_ABI_MINOR;
    inf.flags = PHXN_INFO_S1B_POSITIVE | PHXN_INFO_NATIVE_BOOT | (owner->vcnSubmitReady() ? PHXN_INFO_VCN : 0u);
    inf.vmid = PHXN_VMID;
    inf.gb_addr_config = kGbAddrConfig;
    inf.gc_version = kGcVersion;
    inf.ring_size_dw = 4096;
    inf.max_ibs = PHXN_MAX_IBS;
    inf.vram_vis_total = kVisTotal;
    inf.vram_vis_free = kVisTotal - visUsed;
    inf.vram_hi_total = kHiTotal;
    inf.vram_hi_free = kHiTotal - hiUsed;
    inf.gtt_cap = kGttCap;
    inf.gtt_used = gttUsed;
    inf.gtt_max_bo = kGttMaxBo;
    inf.seq_emitted = emitted;
    inf.seq_retired = owner->gpuReady() ? owner->gpuRetired() : emitted;
    inf.va_low_first = 0x10000;
    inf.va_low_last = 0x7FFFFFFFFFFFull;
    inf.va_high_first = 0xFFFF800000000000ull;
    inf.va_high_last = 0xFFFFFFFFFFFFFFFFull;
    inf.max_bos = PHXN_MAX_BOS;
    inf.fence_slots = PHXN_FENCE_SLOTS;
    bcopy(&inf, a->structureOutput, sizeof(inf));
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doTopology(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, 0, sizeof(phx_topology)))
        return kIOReturnBadArgument;
    const phx_topology *p = owner->capturedTopology();
    if (!p)
        return kIOReturnUnsupported;
    bcopy(p, a->structureOutput, sizeof(*p));
    return kIOReturnSuccess;
}

static constexpr uint64_t kGoldenTscUpper = 0x16a2d;
IOReturn IOAccelPhxNativeClient::doReadRegs(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 3 || a->scalarOutputCount != 0 || a->structureInputSize != 0)
        return kIOReturnBadArgument;
    uint64_t count = a->scalarInput[1];
    if (count < 1 || count > 16 || a->scalarInput[2] != 0xFFFFFFFFull || a->structureOutputSize != count * 4 ||
        a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    // SMUIO's GOLDEN_TSC (upper 0x16a2d, lower 0x16a2e on Phoenix, SMUIO 13.0.7 base 0x16a00) is the 100 MHz counter the
    // CP stamps command buffers with: every client may read it (Mesa's AMDGPU_INFO_TIMESTAMP, which calibrates GPU
    // times against the host's; without it Metal's GPUStartTime/GPUEndTime were 0 in every app).
    const uint64_t first = a->scalarInput[0];
    const bool tsc = first >= kGoldenTscUpper && first + count <= kGoldenTscUpper + 2;
    if (!privileged && !tsc)
        return kIOReturnNotPrivileged;
    return owner->readRegs(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(count),
                           static_cast<uint32_t *>(a->structureOutput));
}

IOReturn IOAccelPhxNativeClient::doBoCreate(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 4, sizeof(phxn_gem_create_in), 0))
        return kIOReturnBadArgument;
    const phxn_gem_create_in *in = static_cast<const phxn_gem_create_in *>(a->structureInput);
    uint64_t size = in->bo_size;
    if (size == 0 || size > (UINT64_MAX - 4095ull))
        return kIOReturnBadArgument;
    size = (size + 4095) & ~4095ull;
    uint64_t align = in->alignment;
    if (align && ((align & (align - 1)) || align > (2ull << 20)))
        return kIOReturnBadArgument;
    if (align < 4096)
        align = 4096;
    const uint64_t d = in->domains, f = in->domain_flags;
    if (d == 0 || (d & ~static_cast<uint64_t>(PHX_AMDGPU_GEM_DOMAIN_GTT | PHX_AMDGPU_GEM_DOMAIN_VRAM)))
        return kIOReturnUnsupported;
    if (f & (PHX_AMDGPU_GEM_CREATE_ENCRYPTED | PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9 | PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE))
        return kIOReturnUnsupported;

    uint32_t domain, bits;
    uint64_t *pool;
    if (d & PHX_AMDGPU_GEM_DOMAIN_VRAM) {
        if (visUsed <= kVisTotal && size <= kVisTotal - visUsed) {
            domain = 4;
            bits = PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED;
            pool = &visUsed;
        } else if ((f & PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS) && !(f & PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) &&
                   hiUsed <= kHiTotal && size <= kHiTotal - hiUsed) {
            domain = 4;
            bits = PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED;
            pool = &hiUsed;
        } else {
            OSIncrementAtomic(&gVmBoNoMem);
            return kIOReturnNoMemory;
        }
    } else {
        if (size > kGttMaxBo || gttUsed > kGttCap || size > kGttCap - gttUsed) {
            OSIncrementAtomic(&gVmBoNoMem);
            return kIOReturnNoMemory;
        }
        domain = 2;
        bits = PHXN_PLACED_ZEROED;
        pool = &gttUsed;
    }

    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && bos[h].md)
        h++;
    if (h >= PHXN_MAX_BOS) {
        OSIncrementAtomic(&gVmBoNoRes);
        return kIOReturnNoResources;
    }

    // Page alignment only: the GPU maps BOs page by page, and the client picks the VA (GEMVA) with its own alignment.
    // Handed to IOBufferMemoryDescriptor, RADV's 64 KiB..2 MiB alignment made every allocation PHYSICALLY CONTIGUOUS
    // (XNU allocates an alignment above the page size with kmem_alloc_contig): once memory was fragmented, every
    // buffer of 8 MiB or more failed after a 400 ms search, and each Metal app spent ~0.8 s at launch (2026-10-21).
    (void)align;
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, size, PAGE_SIZE);
    if (!md) {
        OSIncrementAtomic(&gVmBoNoMem);
        return kIOReturnNoMemory;
    }
    bzero(md->getBytesNoCopy(), size);
    *pool += size;
    bos[h] = Bo{md, size, domain, bits, static_cast<uint8_t *>(md->getBytesNoCopy()), false, false};
    a->scalarOutput[0] = h;
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = domain;
    a->scalarOutput[3] = bits;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doBoFree(IOExternalMethodArguments *a) {
    if (!shape(a, 1, 0, 0, 0))
        return kIOReturnBadArgument;
    uint32_t h = static_cast<uint32_t>(a->scalarInput[0]);
    Bo *b = findBo(h);
    if (!b)
        return kIOReturnNotFound;
    bool hadMaps = false;
    for (int i = 0; i < kMaxMaps; i++) {
        if (maps[i].used && maps[i].handle == h) {
            const uint64_t mva = maps[i].va, msz = maps[i].size;
            maps[i].used = false;
            hadMaps = true;
            if (vmid && owner)
                owner->vmUnmap(vmid, mva, msz);
        }
    }
    if (pendFenceHandle == h)
        pendFenceHandle = 0;
    if (b->host)
        hostUsed -= b->size;
    else if (b->domain == 2)
        gttUsed -= b->size;
    else if (b->bits & PHXN_PLACED_HI_POOL)
        hiUsed -= b->size;
    else
        visUsed -= b->size;
    Bo detached = *b;
    *b = Bo{};
    const uint64_t waitSeq = hadMaps ? lastSeq : 0;
    const uint32_t qm = qUsed ? qUsed : 7u;
    if (waitSeq && owner && owner->gpuReady() && owner->gpuRetiredMask(qm) < waitSeq) {
        IOLockUnlock(lock);
        for (int i = 0; i < 2000 && owner->gpuRetiredMask(qm) < waitSeq; i++)
            IOSleep(1);
        IOLockLock(lock);
    }
    boRelease(detached);
    return kIOReturnSuccess;
}

void IOAccelPhxNativeClient::boRelease(Bo &b) {
    if (b.host)
        b.md->complete();
    b.md->release();
    b = Bo{};
}

// PHXN_SEL_BOIMPORTHOST (ABI 1.9, VK_EXT_external_memory_host): a BO over the caller's own pages, wired for as long as
// it lives, GPU-mapped later through GemVa like any other. The kext reported ABI 1.12 without it, so every import
// RADV made (no-copy buffers, IOSurface textures over their surfaces' pages) failed and fell back to copies
// (2026-10-20). in: [0] host VA [1] size (both page-aligned) [2] flags 0 [3] GPU VA 0; out: [0] handle [1] size
// [2] GPU VA 0 [3] placement bits.
IOReturn IOAccelPhxNativeClient::doBoImportHost(IOExternalMethodArguments *a) {
    if (!shape(a, 4, 4, 0, 0))
        return kIOReturnBadArgument;
    const uint64_t va = a->scalarInput[0], size = a->scalarInput[1];
    if (!va || !size || (va & 4095) || (size & 4095) || a->scalarInput[2] || a->scalarInput[3] || !task)
        return kIOReturnBadArgument;
    if (size > kHostMaxBo || hostUsed > kHostCap || size > kHostCap - hostUsed) {
        OSIncrementAtomic(&gVmBoNoMem);
        return kIOReturnNoMemory;
    }
    uint32_t h = 1;
    while (h < PHXN_MAX_BOS && bos[h].md)
        h++;
    if (h >= PHXN_MAX_BOS) {
        OSIncrementAtomic(&gVmBoNoRes);
        return kIOReturnNoResources;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionInOut, task);
    if (!md) {
        OSIncrementAtomic(&gVmBoNoMem);
        return kIOReturnNoMemory;
    }
    IOReturn r = md->prepare();
    bool readOnly = false;
    if (r != kIOReturnSuccess) {
        md->release();
        // Caller pages may be mapped read-only (e.g. CoreAnimation CA::Render::Shmem r--):
        // wire for DMA read only (kIODirectionOut) and omit AMDGPU_PTE_WRITEABLE in vmMap().
        md = IOMemoryDescriptor::withAddressRange(va, size, kIODirectionOut, task);
        if (!md) {
            OSIncrementAtomic(&gVmBoNoMem);
            return kIOReturnNoMemory;
        }
        r = md->prepare();
        if (r != kIOReturnSuccess) {
            md->release();
            return r;
        }
        readOnly = true;
        OSIncrementAtomic(&gVmHostRo);
    }
    hostUsed += size;
    bos[h] = Bo{md, size, 2, 0, nullptr, true, readOnly};
    a->scalarOutput[0] = h;
    a->scalarOutput[1] = size;
    a->scalarOutput[2] = 0;
    a->scalarOutput[3] = 0;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doGemVa(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, sizeof(phxn_gem_va), 0))
        return kIOReturnBadArgument;
    const phxn_gem_va *v = static_cast<const phxn_gem_va *>(a->structureInput);
    if (v->_pad || v->vm_timeline_point || v->vm_timeline_syncobj_out || v->num_syncobj_handles ||
        v->input_fence_syncobj_handles)
        return kIOReturnBadArgument;
    if (v->handle == 0 || (v->flags & PHX_AMDGPU_VM_PAGE_PRT))
        return kIOReturnUnsupported;
    if (v->operation == PHX_AMDGPU_VA_OP_CLEAR || v->operation == PHX_AMDGPU_VA_OP_REPLACE)
        return kIOReturnUnsupported;
    if (v->operation != PHX_AMDGPU_VA_OP_MAP && v->operation != PHX_AMDGPU_VA_OP_UNMAP)
        return kIOReturnBadArgument;
    Bo *b = findBo(v->handle);
    if (!b)
        return kIOReturnNotFound;
    if (!vaCanonical(v->va_address))
        return kIOReturnBadArgument;
    const uint64_t va = v->va_address & kVaMask;
    if (((v->va_address | v->offset_in_bo | v->map_size) & 4095) || v->map_size == 0)
        return kIOReturnBadArgument;
    if (va < 0x10000 || v->map_size > (1ull << 48) || va > (1ull << 48) - v->map_size)
        return kIOReturnBadArgument;
    if (v->offset_in_bo > b->size || v->map_size > b->size - v->offset_in_bo)
        return kIOReturnBadArgument;

    if (v->operation == PHX_AMDGPU_VA_OP_MAP) {
        int freei = -1;
        for (int i = 0; i < kMaxMaps; i++) {
            if (!maps[i].used) {
                if (freei < 0)
                    freei = i;
                continue;
            }
            if (va < maps[i].va + maps[i].size && maps[i].va < va + v->map_size)
                return kIOReturnBadArgument;
        }
        if (freei < 0) {
            OSIncrementAtomic(&gVmVaNoMem);
            return kIOReturnNoMemory;
        }
        maps[freei] = Map{true, v->handle, va, v->map_size, v->offset_in_bo, v->flags};
        if (owner->gpuReady()) {
            const IOReturn r = ensureVmid() ? owner->vmMap(vmid, va, b->md, v->offset_in_bo, v->map_size, b->readOnly) : kIOReturnNoResources;
            if (r != kIOReturnSuccess) {
                maps[freei].used = false;
                OSIncrementAtomic(&gVmVaNoMem);
                return r;
            }
        }
        return kIOReturnSuccess;
    }
    for (int i = 0; i < kMaxMaps; i++) {
        if (maps[i].used && maps[i].handle == v->handle && maps[i].va == va && maps[i].size == v->map_size) {
            maps[i].used = false;
            if (vmid)
                owner->vmUnmap(vmid, va, v->map_size);
            return kIOReturnSuccess;
        }
    }
    return kIOReturnBadArgument;
}

IOReturn IOAccelPhxNativeClient::doCtx(IOExternalMethodArguments *a) {
    if (!shape(a, 0, 0, sizeof(phxn_ctx), sizeof(phxn_ctx)))
        return kIOReturnBadArgument;
    phxn_ctx in, out;
    bcopy(a->structureInput, &in, sizeof(in));
    bzero(&out, sizeof(out));
    if (in.op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) {
        uint32_t id = 1;
        while (id <= PHXN_MAX_CTX && ctx[id])
            id++;
        if (id > PHXN_MAX_CTX)
            return kIOReturnNoResources;
        ctx[id] = true;
        out.op = id;
    } else if (in.op == PHX_AMDGPU_CTX_OP_FREE_CTX) {
        if (in.ctx_id == 0 || in.ctx_id > PHXN_MAX_CTX || !ctx[in.ctx_id])
            return kIOReturnNotFound;
        ctx[in.ctx_id] = false;
    } else if (in.op != PHX_AMDGPU_CTX_OP_QUERY_STATE2) {
        return kIOReturnBadArgument;
    }
    bcopy(&out, a->structureOutput, sizeof(out));
    return kIOReturnSuccess;
}

bool IOAccelPhxNativeClient::ibCovered(uint64_t vaCanon, uint64_t bytes) {
    uint64_t cur = vaCanon & kVaMask;
    const uint64_t end = cur + bytes;
    while (cur < end) {
        bool ok = false;
        for (int i = 0; i < kMaxMaps; i++) {
            const Map &mp = maps[i];
            if (mp.used && (mp.flags & PHX_AMDGPU_VM_PAGE_EXECUTABLE) && cur >= mp.va && cur < mp.va + mp.size) {
                cur = mp.va + mp.size < end ? mp.va + mp.size : end;
                ok = true;
                break;
            }
        }
        if (!ok)
            return false;
    }
    return true;
}

IOReturn IOAccelPhxNativeClient::doSubmit(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 0 || a->scalarOutputCount != 1 || a->structureOutputSize != 0 ||
        a->structureInputDescriptor || a->structureInputSize < 64 ||
        a->structureInputSize > 32 + 32 * PHXN_MAX_IBS)
        return kIOReturnBadArgument;
    const uint8_t *in = static_cast<const uint8_t *>(a->structureInput);
    phxn_cs_in h;
    bcopy(in, &h, sizeof(h));
    if (h.abi != PHXN_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > PHXN_MAX_IBS ||
        a->structureInputSize != sizeof(h) + h.num_ibs * sizeof(phxn_cs_ib) || h.reserved != 0 ||
        (h.flags & ~PHXN_CS_HAS_FENCE))
        return kIOReturnBadArgument;
    if (h.ctx_id == 0 || h.ctx_id > PHXN_MAX_CTX || !ctx[h.ctx_id])
        return kIOReturnNotFound;

    for (uint32_t i = 0; i < h.num_ibs; i++) {
        phxn_cs_ib ib;
        bcopy(in + sizeof(h) + i * sizeof(ib), &ib, sizeof(ib));
        if (ib._pad || (ib.ip_type != PHX_AMDGPU_HW_IP_GFX && ib.ip_type != PHX_AMDGPU_HW_IP_COMPUTE &&
                        ib.ip_type != PHX_AMDGPU_HW_IP_VCN_ENC) || ib.ip_instance != 0 || ib.ring != 0)
            return kIOReturnBadArgument;
        if (ib.ip_type == PHX_AMDGPU_HW_IP_VCN_ENC && !owner->vcnSubmitReady())
            return kIOReturnNotReady;   // VCN IBs need debug.phxvcn=1 and debug.phxmmvm=1
        if (ib.ib_bytes == 0 || (ib.ib_bytes & 3) || ib.ib_bytes > 0xFFFFFu * 4)
            return kIOReturnBadArgument;
        if (!vaCanonical(ib.va_start) || (ib.va_start & 3))
            return kIOReturnBadArgument;
        if (ib.flags & (PHX_AMDGPU_IB_FLAG_CE | PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID | PHX_AMDGPU_IB_FLAGS_SECURE |
                        PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC))
            return kIOReturnUnsupported;
        if (ib.flags & ~static_cast<uint32_t>(PHX_AMDGPU_IB_FLAG_PREAMBLE | PHX_AMDGPU_IB_FLAG_PREEMPT |
                                              PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE))
            return kIOReturnBadArgument;
        if (!ibCovered(ib.va_start, ib.ib_bytes))
            return kIOReturnBadArgument;
    }

    Bo *fb = nullptr;
    if (h.flags & PHXN_CS_HAS_FENCE) {
        fb = findBo(h.fence_handle);
        if (!fb)
            return kIOReturnNotFound;
        if (!fb->kva || (h.fence_offset & 7) || static_cast<uint64_t>(h.fence_offset) + 8 > fb->size)
            return kIOReturnBadArgument;   // the kernel writes the fence: not into a host import
    } else if (h.fence_handle || h.fence_offset) {
        return kIOReturnBadArgument;
    }

    if (owner->gpuReady()) {
        // E8: real execution on the adopted compute queue, IBs run in VMID 8
        uint64_t va[PHXN_MAX_IBS];
        uint32_t dw[PHXN_MAX_IBS];
        for (uint32_t i = 0; i < h.num_ibs; i++) {
            phxn_cs_ib ib;
            bcopy(in + sizeof(h) + i * sizeof(ib), &ib, sizeof(ib));
            va[i] = ib.va_start & kVaMask;
            dw[i] = ib.ib_bytes / 4;
        }
        // log the IBs RADV sends (first 96 dwords each) for bring-up: a client's first submissions only, as every
        // WindowServer frame dumped its IBs and the log held nothing else (2026-10-20)
        if (owner->debugEnabled() && emitted < 4) {
            for (uint32_t i = 0; i < h.num_ibs; i++) {
                for (int m = 0; m < kMaxMaps; m++) {
                    if (!maps[m].used || va[i] < maps[m].va || va[i] >= maps[m].va + maps[m].size)
                        continue;
                    Bo *bo = findBo(maps[m].handle);
                    if (!bo || !bo->kva)
                        break;
                    const uint32_t *d = reinterpret_cast<const uint32_t *>(bo->kva + maps[m].off + (va[i] - maps[m].va));
                    const uint64_t mapRemDw = (maps[m].va + maps[m].size - va[i]) / 4;
                    uint32_t cnt = dw[i] < 96 ? dw[i] : 96;
                    if (cnt > mapRemDw)
                        cnt = static_cast<uint32_t>(mapRemDw);
                    for (uint32_t j = 0; j < cnt; j += 8)
                        IOLog("PhxIB %u.%u +%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned)(emitted + 1), i, j,
                              d[j], j + 1 < cnt ? d[j + 1] : 0, j + 2 < cnt ? d[j + 2] : 0, j + 3 < cnt ? d[j + 3] : 0,
                              j + 4 < cnt ? d[j + 4] : 0, j + 5 < cnt ? d[j + 5] : 0, j + 6 < cnt ? d[j + 6] : 0,
                              j + 7 < cnt ? d[j + 7] : 0);
                    break;
                }
            }
        }
        flushBos();
        uint64_t seq = 0;
        phxn_cs_ib ib0;
        bcopy(in + sizeof(h), &ib0, sizeof(ib0));
        if (!ensureVmid())
            return kIOReturnNoResources;
        for (uint32_t i = 1; i < h.num_ibs; i++) {   // one engine per submission
            phxn_cs_ib ibi;
            bcopy(in + sizeof(h) + i * sizeof(ibi), &ibi, sizeof(ibi));
            if (ibi.ip_type != ib0.ip_type)
                return kIOReturnBadArgument;
        }
        const IOReturn r = ib0.ip_type == PHX_AMDGPU_HW_IP_VCN_ENC
                               ? owner->gpuSubmitVcn(vmid, va, dw, h.num_ibs, &seq)
                               : owner->gpuSubmit(vmid, ib0.ip_type == PHX_AMDGPU_HW_IP_GFX, va, dw, h.num_ibs, &seq);
        if (r != kIOReturnSuccess)
            return r;
        qUsed |= ib0.ip_type == PHX_AMDGPU_HW_IP_VCN_ENC ? 4u : 3u;   // gfx and compute IBs may share a queue
        lastSeq = seq;
        emitted = seq;   // externalMethod already holds `lock`
        if (fb) {
            pendFenceHandle = h.fence_handle;
            pendFenceOffset = h.fence_offset;
            pendFenceSeq = seq;
        }
        a->scalarOutput[0] = seq;
        return kIOReturnSuccess;
    }
    // E1: no GPU behind the call; the submission retires at once, as in the mock.
    const uint64_t seq = ++emitted;
    if (fb)
        bcopy(&seq, fb->kva + h.fence_offset, sizeof(seq));
    a->scalarOutput[0] = seq;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doDbgSmu(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 2, 0, 0) || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    switch (a->scalarInput[0]) {
    case PHX_PPSMC_TestMessage:
    case PHX_PPSMC_GetPmfwVersion:
    case PHX_PPSMC_GetDriverIfVersion:
    case PHX_PPSMC_GetEnabledSmuFeatures:
    case PHX_PPSMC_AllowGfxOff:
    case PHX_PPSMC_DisallowGfxOff:
    case PHX_PPSMC_EnableGfxImu:
    case PHX_PPSMC_GetGfxclkFrequency:
    case PHX_PPSMC_GetFclkFrequency:
    case PHX_PPSMC_SetHardMinGfxClk:
    case PHX_PPSMC_SetSoftMaxGfxClk:
    case PHX_PPSMC_SetHardMinFclkByFreq:
    case PHX_PPSMC_SetSoftMaxFclkByFreq:
    case PHX_PPSMC_SetHardMinSocclkByFreq:
    case PHX_PPSMC_SetSoftMaxSocclkByFreq:
    case PHX_PPSMC_PowerUpVcn:
        break;
    case PHX_PPSMC_PowerDownVcn:   // only after a PowerUpVcn: a power-down of an engine that was never up hung the PMFW
        if (!owner->vcnPowered())
            return kIOReturnNotReady;
        break;
    default:
        return kIOReturnNotPermitted;
    }
    uint32_t resp = 0, after = 0;
    IOReturn r;
    if (a->scalarInput[0] == PHX_PPSMC_AllowGfxOff || a->scalarInput[0] == PHX_PPSMC_DisallowGfxOff) {
        r = owner->dbgSmuGfxOff(a->scalarInput[0] == PHX_PPSMC_AllowGfxOff, &resp, &after);
    } else {
        r = owner->smuMessage(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]),
                              &resp, &after);
    }
    a->scalarOutput[0] = resp;
    a->scalarOutput[1] = after;
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspRing(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 4, 0, 0))
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspRing(static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1], out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgVramRead(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (a->scalarInputCount != 2 || a->scalarOutputCount != 0 || a->structureInputSize != 0)
        return kIOReturnBadArgument;
    uint64_t off = a->scalarInput[0], count = a->scalarInput[1];
    if (count < 1 || count > 256 || off > 0xFFFFFFFFull || a->structureOutputSize != count * 4)
        return kIOReturnBadArgument;
    return owner->vramRead(static_cast<uint32_t>(off), static_cast<uint32_t>(count),
                           static_cast<uint32_t *>(a->structureOutput));
}

IOReturn IOAccelPhxNativeClient::doDbgPspSubmit(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 1, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspSubmit(static_cast<uint32_t>(a->scalarInput[0]), out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgFwStage(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (a->scalarInputCount != 1 || a->scalarOutputCount != 0 || a->structureOutputSize != 0)
        return kIOReturnBadArgument;
    if (a->structureInputDescriptor || !a->structureInput || a->structureInputSize == 0 ||
        a->structureInputSize > 4096 || a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    return owner->fwStage(static_cast<uint32_t>(a->scalarInput[0]), a->structureInput, a->structureInputSize);
}

IOReturn IOAccelPhxNativeClient::doDbgLoadIpFw(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 3, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull ||
        a->scalarInput[2] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->loadIpFw(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]),
                                 static_cast<uint32_t>(a->scalarInput[2]), out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspCtl(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspCtl(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspRaw(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 7, 4, 0, 0))
        return kIOReturnBadArgument;
    uint32_t w[6];
    for (int i = 0; i < 6; i++)
        w[i] = static_cast<uint32_t>(a->scalarInput[i + 1]);
    uint64_t out[4] = {0, 0, 0, 0};
    IOReturn r = owner->pspRaw(static_cast<uint32_t>(a->scalarInput[0]), w, out);
    for (int i = 0; i < 4; i++)
        a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgWriteReg(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if ((!shape(a, 2, 1, 0, 0) && !shape(a, 3, 1, 0, 0)) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint32_t rb = 0;
    const bool noRead = a->scalarInputCount == 3 && (a->scalarInput[2] & 1);
    IOReturn r = owner->writeReg(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), &rb, noRead);
    a->scalarOutput[0] = rb;
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgVramWrite(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 2, 0, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    return owner->vramWrite(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]));
}

IOReturn IOAccelPhxNativeClient::doDbgDoorbell(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 3, 0, 0, 0))
        return kIOReturnBadArgument;
    return owner->doorbellWrite(a->scalarInput[0], a->scalarInput[1] | (a->scalarInput[2] << 32));
}

IOReturn IOAccelPhxNativeClient::doDbgSysMem(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 3, 2, 0, 0))
        return kIOReturnBadArgument;
    return owner->sysMem(a->scalarInput[0], a->scalarInput[1], a->scalarInput[2], &a->scalarOutput[0], &a->scalarOutput[1]);
}

IOReturn IOAccelPhxNativeClient::doDbgAdoptQueue(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 6, 0, 0, 0))
        return kIOReturnBadArgument;
    return owner->adoptQueue(a->scalarInput);
}

IOReturn IOAccelPhxNativeClient::doDbgClaim(IOExternalMethodArguments *a) {
    if (!owner->debugEnabled())
        return kIOReturnUnsupported;
    if (!privileged)
        return kIOReturnNotPrivileged;
    if (!shape(a, 1, 0, 0, 0) || a->scalarInput[0] != 1)
        return kIOReturnBadArgument;
    return owner->claimAccel();
}

// Write back and invalidate the CPU caches over every BO: CPU-written data must be in memory before the GPU reads
// it, and the CPU must not read stale lines after the GPU wrote. Coarse: WindowServer's BOs (full-screen surfaces
// among them) made this its hottest loop, hence debug.phxbos_flush.
void IOAccelPhxNativeClient::flushBos() {
    const int mode = gBosFlush;
    if (!mode)
        return;
    uint64_t bytes = 0;
    for (uint32_t h = 1; h < PHXN_MAX_BOS; h++) {
        if (!bos[h].kva)   // host imports: the CPU's own pages, which the GPU reads and writes snooped
            continue;
        const uint8_t *p = bos[h].kva;
        if (mode == 1) {
            for (uint64_t o = 0; o < bos[h].size; o += 64)
                __asm__ __volatile__("clflushopt (%0)" ::"r"(p + o) : "memory");
        } else {
            for (uint64_t o = 0; o < bos[h].size; o += 64)
                __asm__ __volatile__("clflush (%0)" ::"r"(p + o) : "memory");
        }
        bytes += bos[h].size;
    }
    __asm__ __volatile__("mfence" ::: "memory");
    OSAddAtomic64((SInt64)bytes, &gBosFlushBytes);
}

// WindowServer's composite marks for PhxAccel: the swap of a surface marked pending waits in NMXAccel until it is marked
// ready (nvSurfWaitReady), so WindowServer need not wait for each composite itself (commitAndWaitUntilSubmitted held
// its main thread ~1.7 ms a frame, 2026-10-26). They reached NMXAccel through NVIDIA's RM escape before; here the
// accelerator's own entry (callPlatformFunction "nvSurfVram", NVRM_ESC_SURF_DIRTY with the GPU-mark plane bit) takes
// them. The accelerator checks the caller is WindowServer.
struct PhxSurfShareEsc {   // NVRMSurfShareEsc, src/phxaccel/nvrm_surfshare_abi.h (version 2)
    uint32_t version, surfaceID, plane, hClient, hSrcClient, hSrcMemory, status, pad;
    uint64_t size;
};
static_assert(sizeof(PhxSurfShareEsc) == 40, "NVRMSurfShareEsc layout");
IOReturn IOAccelPhxNativeClient::doSurfGpuMark(IOExternalMethodArguments *a) {
    if (!shape(a, 2, 1, 0, 0))
        return kIOReturnBadArgument;
    static IOService *accel;
    static const OSSymbol *fn;
    if (!accel) {
        IOService *s = IOService::copyMatchingService(IOService::serviceMatching("NMXAccel"));
        if (s && !OSCompareAndSwapPtr(nullptr, s, (void *volatile *)&accel))
            s->release();
        if (!accel)
            return kIOReturnNotFound;
    }
    if (!fn) {
        const OSSymbol *f = OSSymbol::withCStringNoCopy("nvSurfVram");
        if (f && !OSCompareAndSwapPtr(nullptr, (void *)f, (void *volatile *)&fn))
            f->release();
        if (!fn)
            return kIOReturnNoMemory;
    }
    PhxSurfShareEsc e{};
    e.version = 2;
    e.surfaceID = static_cast<uint32_t>(a->scalarInput[0]);
    e.plane = 0x80000000u | (a->scalarInput[1] ? 1u : 0u);   // NVRM_SS_PLANE_GPU_MARK | pending
    e.status = 0x80000002u;                                    // NVRM_SS_OFF unless the accelerator answers
    const IOReturn r = accel->callPlatformFunction(fn, false, &e, task, reinterpret_cast<void *>(0xE3), nullptr);   // NVRM_ESC_SURF_DIRTY
    a->scalarOutput[0] = r == kIOReturnSuccess ? e.status : 0x80000002u;
    return kIOReturnSuccess;
}

IOReturn IOAccelPhxNativeClient::doWaitSeq(IOExternalMethodArguments *a) {
    if (!hello)
        return kIOReturnNotReady;
    if (!shape(a, 3, 3, 0, 0))
        return kIOReturnBadArgument;
    IOLockLock(lock);
    uint64_t target = a->scalarInput[0];
    const uint64_t em = emitted;
    IOLockUnlock(lock);
    if (target == PHXN_SEQ_LAST)
        target = em;
    if (target > em)
        return kIOReturnBadArgument;
    if (owner->gpuReady()) {
        // E8: poll the RELEASE_MEM fence the adopted queue writes after each submission
        uint64_t timeout = a->scalarInput[1];
        if (timeout > PHXN_WAIT_CAP_NS)
            timeout = PHXN_WAIT_CAP_NS;
        const uint32_t qm = qUsed ? qUsed : 7u;
        uint64_t retired = owner->gpuRetiredMask(qm);
        // There is no fence interrupt: the wait polls. Two 50 us spins catch a job that is all but done, then the
        // thread sleeps debug.phx_wait_us (default 250) between polls. It used to spin for the whole first millisecond
        // and then sleep 1 ms a time: a fifth of a core in WindowServer alone while a video played (2026-11-25).
        const uint64_t tw0 = mach_absolute_time();
        for (uint64_t waited = 0, polls = 0; retired < target && waited < timeout; polls++) {
            if (owner->irqFenceActive() && ((qm & 3u) != 0) && gWaitLock) {
                const int fbRaw = gIrqFallbackUs;
                uint32_t fbUs = static_cast<uint32_t>(fbRaw < 250 ? 250 : (fbRaw > 50000 ? 50000 : fbRaw));
                const uint64_t remNs = timeout > waited ? timeout - waited : 0;
                const uint64_t remUs = (remNs + 999ull) / 1000ull;
                if (remUs && remUs < fbUs)
                    fbUs = static_cast<uint32_t>(remUs);
                IOLockLock(gWaitLock);
                retired = owner->gpuRetiredMask(qm);
                if (retired >= target) {
                    IOLockUnlock(gWaitLock);
                    break;
                }
                const uint64_t ep = __atomic_load_n(&gIrqEpoch, __ATOMIC_ACQUIRE);
                uint64_t dl;
                clock_interval_to_deadline(fbUs, kMicrosecondScale, &dl);
                IOLockSleepDeadline(gWaitLock, &gWaitEvent, *reinterpret_cast<AbsoluteTime *>(&dl), THREAD_UNINT);
                const bool byIrq = (__atomic_load_n(&gIrqEpoch, __ATOMIC_ACQUIRE) != ep);
                IOLockUnlock(gWaitLock);
                if (byIrq)
                    OSIncrementAtomic64(&gIrqWakes);
                else
                    OSIncrementAtomic64(&gIrqFallbacks);
            } else {
                const int us = gWaitUs;
                if (polls < 2 || us <= 0) {
                    IODelay(50);
                } else if (gWaitLock) {
                    uint64_t dl;
                    clock_interval_to_deadline(static_cast<uint32_t>(us > 2000 ? 2000 : us), kMicrosecondScale, &dl);
                    IOLockLock(gWaitLock);
                    IOLockSleepDeadline(gWaitLock, &gWaitEvent, *reinterpret_cast<AbsoluteTime *>(&dl), THREAD_UNINT);
                    IOLockUnlock(gWaitLock);
                } else {
                    IOSleep(1);
                }
            }
            absolutetime_to_nanoseconds(mach_absolute_time() - tw0, &waited);
            retired = owner->gpuRetiredMask(qm);
        }
        if (retired >= target) {
            // drop CPU cache lines so the CPU sees what the GPU wrote; under the lock, as another thread of the same
            // client (WindowServer) freed a BO mid-flush and the walk dereferenced its NULL descriptor (panic 2026-10-20)
            IOLockLock(lock);
            flushBos();
            if (pendFenceSeq && pendFenceSeq <= retired) {
                Bo *fb = findBo(pendFenceHandle);
                if (fb && fb->kva && pendFenceOffset + 8 <= fb->size)
                    bcopy(&pendFenceSeq, fb->kva + pendFenceOffset, 8);
                pendFenceSeq = 0;
            }
            IOLockUnlock(lock);
        }
        a->scalarOutput[0] = retired < target;
        a->scalarOutput[1] = retired;
        a->scalarOutput[2] = em;
        return kIOReturnSuccess;
    }
    a->scalarOutput[0] = 0;   // not busy: E1 retires every submission at once
    a->scalarOutput[1] = em;
    a->scalarOutput[2] = em;
    return kIOReturnSuccess;
}
