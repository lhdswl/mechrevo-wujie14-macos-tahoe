//
//  NinpiaS0ix.cpp — AMD Phoenix (Ryzen 7 7840HS / AMD Phoenix) S0ix / Deep Idle PM kext.
//
//  Provides:
//    1. Native XNU pmKextRegister(102) callbacks (pmCPUHalt, exitHalt, exitHaltToOff,
//       pmIPIHandler) for AMD CPUs so XNU Deep Idle (IOPMSystemSleepType == 7,
//       acpi_idle_kernel() -> pmCPUHalt(3)) and AP offline/online fast-wake work cleanly
//       without touching normal runtime idle/P-state management (NinpiaCPPC / AMDRyzenCPUPowerManagement).
//    2. Live-switchable halt C-state depth via debug.ninpia_s0ix_cstate:
//         0 = MWAIT(0, 1) C1 (Stage 1 safe baseline)
//         1 = ACPI C2 SysIO 0x414 + PM_TMR flush (AMD Phoenix SSDT3 _CST)
//         2 = ACPI C3/CC6 SysIO 0x415 + PM_TMR flush (Zen 4 hardware CC6)
//    3. Quiesce/Active PM1_EN/GPE0_EN wake arming & wake-source diagnostics (PWRBTN + EC0 GPE 0x10).
//    4. Opt-in Stage 4 AMD Phoenix PMC (AMDI0009 / 1022:14e8 SMN) OS_HINT + S0i3 residency &
//       per-IP blocker telemetry (debug.ninpia_s0ix_oshint, default 0) + HPET comparator fix
//       (debug.ninpia_s0ix_hpetfix, default 0).
//
//  Boot-arg kill-switch: -ninpias0ixoff disables registration completely.
//

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ninpia/NinpiaBoardProfile.hpp"
#include "NinpiaClpcPolicy.h"
#include "NinpiaCppcEngine.hpp"

extern "C" {
#include <i386/pmCPU.h>
void mp_rendezvous_no_intrs(void (*action)(void *), void *arg);
int cpu_number(void);
int proc_selfpid(void);
}

// Compile-time ABI guard against Tahoe 26.7.3 (25G342) XNU disassembly of
// _pmKextRegister / _pmCPUHalt / _xcpm_cpu_halt / _xcpm_exit_halt / _thread_tell_urgency / _active_rt_threads.
static_assert(PM_DISPATCH_VERSION == 102, "PM_DISPATCH_VERSION mismatch");
static_assert(offsetof(x86_lcpu_t, cpu_num) == 0x44, "x86_lcpu_t.cpu_num offset mismatch");
static_assert(offsetof(x86_lcpu_t, pnum)    == 0x4c, "x86_lcpu_t.pnum offset mismatch");
static_assert(offsetof(x86_lcpu_t, state)   == 0x58, "x86_lcpu_t.state offset mismatch");
static_assert(offsetof(x86_lcpu_t, stopped) == 0x5c, "x86_lcpu_t.stopped offset mismatch");
static_assert(offsetof(pmDispatch_t, MachineIdle)          == 0x10, "pmDispatch_t.MachineIdle offset mismatch");
static_assert(offsetof(pmDispatch_t, pmChooseCPU)          == 0xB8, "pmDispatch_t.pmChooseCPU offset mismatch");
static_assert(offsetof(pmDispatch_t, pmThreadTellUrgency)  == 0xC8, "pmDispatch_t.pmThreadTellUrgency offset mismatch");
static_assert(offsetof(pmDispatch_t, pmActiveRTThreads)    == 0xD0, "pmDispatch_t.pmActiveRTThreads offset mismatch");
static_assert(offsetof(pmDispatch_t, pmThreadGoingOffCore) == 0xE0, "pmDispatch_t.pmThreadGoingOffCore offset mismatch");

class NinpiaS0ix;

namespace {

constexpr uint32_t kMaxCpus         = 64;
constexpr uint32_t kWakeRunning     = 0xAABBCCDDu;
constexpr uint32_t kWakeWaiting     = 0xFFFFFFFFu;
constexpr uint32_t kWakeGo          = 0x31412718u;
constexpr uint32_t kActionPriority  = 100000u;

// AMD Phoenix ACPI FADT PM1/PM_TMR/GPE0 ports (initialized to verified defaults and
// dynamically refined from ACPI FACP table in probeAcpiFadtPorts() via NinpiaBoardProfile.hpp).
static uint16_t gPortPm1Sts         = ninpia::kDefaultPm1Sts;
static uint16_t gPortPm1En          = ninpia::kDefaultPm1En;
static uint16_t gPortPmTmr          = ninpia::kDefaultPmTmr;
static uint16_t gPortGpe0Sts        = ninpia::kDefaultGpe0Sts;
static uint16_t gPortGpe0En         = ninpia::kDefaultGpe0En;
static bool     gHasUsb4Nhi1        = false;
constexpr uint16_t kPm1PwrBtnBit    = (1u << 8);   // PWRBTN_STS / PWRBTN_EN
constexpr uint16_t kPm1RtcBit       = (1u << 10);  // RTC_STS / RTC_EN (0x0400)
// AMD Phoenix DSDT verified: EC0._GPE = 0x0B (bit 11 -> IOInterruptSpecifiers 0x10 = 5+11),
// LID0 GPRW = 0x0E (bit 14). Both PWRB (_Q62) and LID0 (_Q0D) arrive via EC0 GPE 0x0B!
constexpr uint32_t kDefaultGpeMask  = ninpia::kDefaultGpe0Mask; // 0x4800

// AMD Phoenix (AMD_CPU_ID_PS 1022:14e8) PMC SMN & MMIO registers (Linux drivers/platform/x86/amd/pmc)
constexpr uint32_t kSmnPmcBaseLo    = 0x13B102E8u;
constexpr uint32_t kSmnPmcBaseHi    = 0x13B102ECu;
constexpr uint64_t kPmcBaseOffset   = 0x10000ull;
constexpr uint32_t kPmcMapSize      = 0x01000u;
constexpr uint32_t kPmcRegMsg       = 0x0538u;
constexpr uint32_t kPmcRegRsp       = 0x0980u;
constexpr uint32_t kPmcRegArg       = 0x09BCu;
constexpr uint32_t kPmcRegScr1      = 0x0D04u;     // MP1_EXT_SCRATCH1 (GfxoffStatus/GfxStatus/CpuOff/VddOff/Zstate/Dstate)
constexpr uint32_t kPmcRegScr4      = 0x0D10u;     // MP1_EXT_SCRATCH4 (MsgPortBusy/DfExitPend/Pc6Pend)
constexpr uint32_t kPmcRegScratch   = 0x0D14u;     // MP1_EXT_SCRATCH5 (SMU idlemask, Phoenix / YC)

// AMD Phoenix MP1 RSMU / ALIB SMN mailbox (AMD Phoenix SSDT1::A018 / A168 via PCI 00:00.0 SMN)
constexpr uint32_t kSmnRsmuMsg      = 0x03B10528u; // SSDT1 A153 (MSG)
constexpr uint32_t kSmnRsmuResp     = 0x03B10578u; // SSDT1 A146 (RESP)
constexpr uint32_t kSmnRsmuArg0     = 0x03B10998u; // SSDT1 A147..A152 (ARG0..ARG5)

constexpr uint8_t  kSmuMsgGetVer    = 0x02u;
constexpr uint8_t  kSmuMsgOsHint    = 0x03u;       // MSG_OS_HINT_RN
constexpr uint8_t  kSmuMsgLogHi     = 0x04u;
constexpr uint8_t  kSmuMsgLogLo     = 0x05u;
constexpr uint8_t  kSmuMsgLogStart  = 0x06u;
constexpr uint8_t  kSmuMsgLogReset  = 0x07u;
constexpr uint8_t  kSmuMsgLogDump   = 0x08u;       // SMU_MSG_LOG_DUMP_DATA (flushes smu_metrics to DRAM!)
constexpr uint8_t  kSmuMsgSupConstr = 0x09u;
constexpr uint32_t kPmcResultOk     = 0x01u;
constexpr uint8_t  kLapicPmVec      = 0xDEu;       // _lapic_interrupt_base (0xD0) + 0x0E (LAPIC_PM_INTERRUPT)

struct __attribute__((packed)) AmdSmuMetrics {
    uint32_t table_version;
    uint32_t hint_count;
    uint32_t s0i3_last_entry_status;
    uint32_t timein_s0i2;
    uint64_t timeentering_s0i3_lastcapture;
    uint64_t timeentering_s0i3_totaltime;
    uint64_t timeto_resume_to_os_lastcapture;
    uint64_t timeto_resume_to_os_totaltime;
    uint64_t timein_s0i3_lastcapture;
    uint64_t timein_s0i3_totaltime;
    uint64_t timein_swdrips_lastcapture;
    uint64_t timein_swdrips_totaltime;
    uint64_t timecondition_notmet_lastcapture[32];
    uint64_t timecondition_notmet_totaltime[32];
};

// Note: On AMD Phoenix Pro (AMD Pink Sardine USB4), SMU raw_metrics[10] (labeled USB3_1 in older tables)
// actually maps to USB4 NHI1 (1022:1669), while XHC1 (1022:15ba) is idlemask bit17 / raw_metrics[6].
static const char *const kPsIpNames[21] = {
    "DISPLAY", "CPU", "GFX", "VDD", "ACP", "VCN", "ISP", "NBIO",
    "DF", "USB3_0", "USB3_1/NHI1", "LAPIC", "USB3_2", "USB3_3", "USB3_4",
    "USB4_0", "USB4_1", "MPM", "JPEG", "IPU", "UMSCH"
};

/* Split remote-read fields (line 0: flag, inC3) from local-write counters (line 1) to eliminate
 * 16-core cache-line ping-pong when amdPmChooseCPU() scans gWake[0..15] under IF=0. */
struct alignas(64) CpuWakeSlot {
    /* Cache line 0: remote-read by amdPmChooseCPU / wait-loop */
    volatile uint32_t flag;
    volatile uint8_t  inC3;
    uint8_t  pad0[59];
    /* Cache line 1: local-CPU write-only in amdPmMachineIdle */
    uint32_t lastIdleUs;
    uint32_t effC3MinUs;
    uint64_t idleC1;
    uint64_t idleC2;
    uint64_t idleC3;
    uint64_t idleSkip;
    uint8_t  quietStreak;
    uint8_t  pad1[23];
};
static_assert(sizeof(CpuWakeSlot) == 128, "CpuWakeSlot size must be 2 cache lines");

static CpuWakeSlot  gWake[kMaxCpus];

// Per-CPU cache-line-aligned state for NinpiaCLPC (native XNU urgency/QoS -> Zen 4 per-core CPPC).
// Line 0 holds remote-read fields (caps/curTier/lastRunTier); lines 1..5 hold strictly local writes.
struct alignas(64) ClpcSlot {
    /* Cache line 0: read remotely by amdPmChooseCPU (written only on tier change / init) */
    NinpiaClpcCaps caps;
    uint8_t     cppcReady;
    uint8_t     curTier;
    uint8_t     lastRunTier;
    uint8_t     curEpp;
    uint8_t     curMaxPerf;
    uint8_t     curMinPerf;
    int8_t      curUrgency;
    uint8_t     pad0[53];
    /* Cache lines 1..5: strictly local-CPU hot write fields */
    uint64_t    lastReq;
    uint64_t    msrWrites;
    uint64_t    msrSkips;
    uint64_t    msrHystSkips;
    uint64_t    lastWriteTsc;
    uint64_t    maxCbTsc;
    uint64_t    tierCnt[NINPIA_CLPC_TIER_COUNT];
    uint64_t    tQosCnt[8];
    uint64_t    pQosCnt[8];
    uint64_t    rtGuardHits;
    uint64_t    lastRunStartTsc;
    uint64_t    offCoreCalls;
    uint64_t    offCoreBlock;
    uint64_t    thermAdjHits;
    uint32_t    busyBurstUs;
    uint32_t    pad1[11];
};
static_assert(sizeof(ClpcSlot) == 384, "ClpcSlot size must be 6 cache lines");

static ClpcSlot       gClpc[kMaxCpus];

struct alignas(64) ChooseSlot {
    uint64_t calls;
    uint64_t warm;
    uint64_t golden;
    uint64_t smtSpill;
    uint64_t fallback;
    uint64_t cc6Pack;
    uint64_t bgSmtPack;
    uint64_t ecorePack;
    uint64_t maxTsc;
    uint64_t pad[7];
};
static_assert(sizeof(ChooseSlot) == 128, "ChooseSlot size must be 2 cache lines");

static ChooseSlot     gChoose[kMaxCpus];
static int            gNoClpc        = 0;   // 1 if boot-arg -ninpia_s0ix_no_clpc left urgency/RT/choose hooks NULL
static int            gNoChoose      = 0;   // 1 if boot-arg -ninpia_s0ix_no_choose left pmChooseCPU NULL
static int            gNoOffCore     = 0;   // 1 if boot-arg -ninpia_s0ix_no_offcore left pmThreadGoingOffCore NULL
static int            gClpcSupported = 0;   // 1 if AuthenticAMD CPUID Fn8000_0008 EBX[27] (MSR CPPC)
static volatile int   gClpcMode      = 1;   // 0=off, 1=read-only telemetry (safe boot default), 2=active per-core HW CPPC
static volatile int   gChooseMode    = 1;   // 0=off, 1=telemetry dry-run (returns -1), 2=active preferred-core + SMT steering
static volatile int   gOffCoreMode   = 1;   // 0=off, 1=active pmThreadGoingOffCore (+0xE0) burst/idle telemetry
static int            gChooseMargin  = 12;  // cache-warmth hysteresis margin on preferredCPU highest perf
static int            gChoosePack    = 1;   // v22.3: 1=Battery CC6-aware core packing (0=off)
static int            gChooseBgSmt   = 1;   // v22.4: 1=Battery BG/UTIL SMT packing onto awake non-RT/FG core (0=off)
static volatile int   gEcoreCnt      = 2;   // v22.7: Battery Virtual E-Core count (0=off, 1=7P+1E, 2=6P+2E, max half phys cores)
static volatile uint32_t gEcoreMask  = 0u;  // v22.7: computed logical-CPU bitmask of lowest-ranked physical E-Cores
static int            gClpcDownHoldUs = 1500; // v22.3: asymmetric down-EPP WRMSR hold window (us, 0=off; RT/FG up-boost is always 0 us)
static int            gClpcBgUpHoldUs = 500;  // v22.10: non-RT/non-FG (BG<->UTIL<->NORM) up-bounce hold window (us, 0=off)
static volatile int   gClpcAc        = 1;   // 1=AC profile, 0=Battery profile (synced from ERAX & ninpiappcd)
alignas(64) static volatile int      gClpcRtActive = 0; // isolated cache line: read in amdPmMachineIdle
alignas(64) static volatile uint64_t gClpcRtCalls  = 0; // isolated cache line: written in amdPmActiveRTThreads
alignas(64) static int               gUiFastPids[NINPIA_UI_FAST_PIDS_MAX] = {};
static volatile uint32_t             gUiFastPidCount  = 0u;
static volatile uint64_t             gUiFastBoostHits = 0ull;
static uint64_t       gTscPerUs      = 3800ull;         // precomputed in lateInit() to avoid IF=0 divq
static uint64_t       gTscUsRecip32  = (1ull << 32) / 3800ull;

static inline uint32_t tscDeltaToUsFast(uint64_t dt) {
    /* Single 128-bit mul + >>32 shift (zero 64-bit divq in IF=0 scheduler/idle callbacks!) */
    const uint64_t us64 = static_cast<uint64_t>((static_cast<unsigned __int128>(dt) * gTscUsRecip32) >> 32);
    return (us64 > 1000000ull) ? 1000000u : static_cast<uint32_t>(us64);
}
static int            gClpcRtCstate  = 1;   // 0=off, 1=per-CPU RT->C2(<2ms), 2=per-CPU RT->C1(<2ms), 3=global RT->C2
static int            gClpcThermEn   = 1;   // 0=off, 1=thermal & sustained Battery duty closed-loop adjustment
static volatile int   gClpcThermTempC = 0;  // latest SoC/APU temp in degC pushed by ninpiappcd (0=unknown/disabled)
static NinpiaClpcProfile gClpcProf      = NINPIA_CLPC_DEFAULT_PROFILE_INIT;

static pmDispatch_t gPmDispatch;
static pmCallBacks_t gXnuPm;
static volatile bool gPmRegistered = false;

// Tunables (all safe defaults for Stage 1)
static int gCStateMode  = 0;   // 0=MWAIT C1, 1=IO 0x414 C2, 2=IO 0x415 C3/CC6
static int gPwrBtnWake  = 1;   // 1=ensure PM1_EN.PWRBTN_EN during halt
static int gNoRtcWake   = 0;   // 0=off, 1=clear PM1_EN.RTC_EN + PM1_STS.RTC_STS during BSP Deep Idle halt (never touch HPET IRQ8), 2=lid closed only
static int gIdleMode    = 0;   // Runtime MachineIdle C-state: 0=HLT C1 (stock XNU), 1=ACPI C2 (0x414), 2=ACPI C3/CC6 (0x415), 3=Adaptive C2/CC6
static int gIdleC3MinUs = 400; // Mode 3: base promote threshold to C3/CC6 (us)
static int gIdleAdaptC3 = 1;   // Mode 3 v22.2: 1=adaptive Battery CC6 threshold down to gIdleC3FloorUs during calm streaks
static int gIdleC3FloorUs = 160; // Mode 3 v22.2: adaptive Battery CC6 floor (us, clamped >= 120)
static int gIdleHoldMs  = 2500;// Post-S0i3 C1 & RSMU grace hold duration (ms, 0..30000)
static int gGpeMask     = static_cast<int>(kDefaultGpeMask); // GPE0_EN bits to arm during halt (default 0x4800 = EC0 0x0B | LID 0x0E)
static int gGpeOnly     = 0;   // 1=restrict GPE0_EN strictly to gGpeMask during BSP halt (blocks XHC 0.7s wireless dongle/BT wake)
static int gGpeClear    = 0;   // 1=write-1-clear wantGpe bits in GPE0_STS before enabling GPE0_EN in BSP halt
static int gGpioWake    = 0;   // bit0=arm GPIO pin(s) IntEn|IntMask|WakeS0i3, bit1=force Edge ActiveLow, bit2=unmask IOAPIC IRQ7
static int gGpioPin     = 0;   // primary FCH GPIO pin to arm (default 0 = PWR_BTN_L per SSDT17._AEI)
static int gGpioPin2    = -1;  // optional secondary FCH GPIO pin (-1 = disabled)
static int gEcDrain     = 0;   // 1=drain pending EC port 0x66 SCI_EVT before BSP halt
static int gEcMods      = 0;   // ERAX 0xFE0B0400 direct MMIO (skips WCAM): bit0=wake OSFG=1, bit1=MODS 0x81/0x80, bit2=S0I3 1/0, bit3=early onWake
static int gOsHint      = 0;   // 0=off (Stage 1), 1=send AMD PMC OS_HINT=1/0 (Stage 4)
static int gHpetFix     = 0;   // 0=off (Stage 1), 1=clear stopped HPET standing matches (Stage 4)
static int gD3Hot       = 0;   // 0=off, bitmask for PCIe D3hot during Deep Idle (0x100=any remaining D0 endpoint)
static int gLps0        = 0;   // 0=off, 1=call AMD Phoenix ACPI EC0.ECS3(5/6) Modern Standby hook
static int gPc6En       = 0;   // 0=off, 1=ensure AMD MSR 0xC0010292 bit 32 (PC6En) before CC6 halt
static int gAcpiPs3     = 0;   // 0=off, bitmask of ACPI devices for _PS3/_PS0 across sleep: 0x1=AZAL 0x2=I2CA 0x4=HDAU 0x8=XHC0 0x10=XHC1 0x20=XHC3 0x40=XHC4 0x80=NVME
static int gAspmL12     = 0;   // 0=off, 1=enable PCIe ASPM L1+L1.1+L1.2 on 0:1.2/1:0.0 & 0:2.2/2:0.0 across sleep
static int gTestMs      = 0;   // >0: BSP self-wakes after N ms (pause loop) to test full suspend/resume without IRQ
static int gTraceCmos   = 0;   // >0 (e.g. 0x7F): single-CPU IF=0 quiesce/halt/active CMOS trace byte
static int gTraceAwake  = 0;   // 0=safe default (no multi-core 0x70/0x71 writes that race AppleRTC); 1=enable awake black-box CMOS writes
static int gRsmuAuto    = 1;   // 1=apply AMD Phoenix ALIB RSMU battery profile early at boot (preserves pristine BIOS AC SMU state; -ninpia_s0ix_no_rsmu disables)
static int gNoIdle      = 0;   // 1 if boot-arg -ninpia_s0ix_no_idle left gPmDispatch.MachineIdle = nullptr (v18.1 parity)
static uint8_t gPmrdMask = 0;  // monotonic sleep/wake PMRD milestone bitmask (mirrored to CMOS 0x75 only when gTraceAwake != 0)
static volatile uint32_t gRsmuDcApplied = 0; // 1 once battery DC (28W/0x12) profile was applied and needs AC restore on hot-plug

// Live diagnostics / telemetry
static struct {
    int ready;
    int prevTrace;
    int prevAux;
    int prevS0i3;
    int prevImLo;
    int prevBringup;
    int prevPmrd;
    int prevPmCap;
    int ecReady;
    int ecRc;
    int acpiFound;
    int bootCpuNum;
    int isX2Apic;
    int cStateBase;
    int cStateCfg;
    int msrPmMiscLo;
    int msrPmMiscHi;
    int msrHwcrLo;
    int msrHwcrHi;
    int lapicLvtQ;
    int vgaPmcsr;
    int bus4Fn1Id;
    int sleepCount;
    int lastSleepType;
    int bspHalts;
    volatile SInt32 apHalts;
    volatile SInt32 apWakes;
    volatile SInt32 apLoops;
    int lastHaltMs;
    int lastHaltLoops;
    int totalHaltMs;
    int pm1EnBefore;
    int pm1StsWake;
    int gpe0EnBoot;
    int gpe0EnBefore;
    int gpe0StsWake;
    int pmcReady;
    int pmcSmuVer;
    int pmcIdleMaskBoot;
    int pmcIdleMaskSleep;
    int pmcIdleMaskQuiesce;
    int pmcIdleMaskActive;
    int pmcScr1Boot;
    int pmcScr1Sleep;
    int pmcScr1Quiesce;
    int pmcScr1Active;
    int pmcScr4Boot;
    int pmcScr4Quiesce;
    int pmcScr4Active;
    int pmcActiveIps;
    int pmcOsHintErr;
    int s0i3Status;
    int s0i3HintCount;
    int s0i3LastUs;
    int s0i3LastMs;
    int s0i3TotalUs;
    int fchS0i3Us;
    uint64_t fchS0i3Us64;
    int swDripsLastUs;
    int hpetFixCount;
    int d3HotCount;
    int vgaRestored;
    int rtcBlocked;
    int lidReopenAborts;
} gSt;

static uint64_t gLastHaltTsc = 0;
static uint64_t gTscPerMs    = 3800000ull; // calibrated at lateInit via clock_get_uptime
static bool     gIsX2Apic    = false;
static volatile uint32_t *gLapicReg = nullptr;
static uint16_t gCStateBase  = 0x0413u;    // verified from AMD MSR 0xC0010073 at lateInit

static inline uint64_t readMsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}
static inline void writeMsr(uint32_t msr, uint64_t val) {
    __asm__ volatile("wrmsr" :: "a"(static_cast<uint32_t>(val)), "d"(static_cast<uint32_t>(val >> 32)), "c"(msr));
}
static inline uint32_t readLapicReg(uint32_t off) {
    if (gIsX2Apic)
        return static_cast<uint32_t>(readMsr(0x800u + (off >> 4)));
    return gLapicReg ? gLapicReg[off / 4] : 0xFFFFFFFFu;
}
static inline void writeLapicReg(uint32_t off, uint32_t val) {
    if (gIsX2Apic)
        writeMsr(0x800u + (off >> 4), val);
    else if (gLapicReg)
        gLapicReg[off / 4] = val;
}
static inline void ensurePc6Enabled() {
    if (gPc6En) {
        uint64_t v = readMsr(0xC0010292u);
        if ((v & (1ull << 32)) == 0)
            writeMsr(0xC0010292u, v | (1ull << 32));
    }
}
static inline void sendDirectLapicIpi(uint32_t apicId, uint8_t vec) {
    if (gIsX2Apic) {
        __asm__ volatile("mfence" ::: "memory");
        writeMsr(0x830u, (static_cast<uint64_t>(apicId) << 32) | static_cast<uint32_t>(vec));
    } else if (gLapicReg) {
        for (int i = 0; i < 10000 && (gLapicReg[0x300 / 4] & 0x1000u); i++)
            __asm__ volatile("pause");
        gLapicReg[0x310 / 4] = apicId << 24;
        gLapicReg[0x300 / 4] = 0x00004000u | static_cast<uint32_t>(vec); // Fixed, Edge, Assert
    }
}

// Ring log readable via sysctl debug.ninpia_s0ix_stat
static char gLastSummary[1024] = "init";
static char gLastBlockers[1024] = "none";
static char gLastPciD0[1024] = "none";
static char gLastRawMetrics[1024] = "none";
static char gLastAcpiRc[1024] = "none";
static volatile uint32_t *gLivePmcReg = nullptr;
static NinpiaS0ix *gSelf = nullptr;
static volatile uint8_t  *gFchSmiReg  = nullptr; // 0xFED80200..0xFED803FF (SciMap @ +0x40, PM @ +0x100)
static volatile uint32_t *gFchGpioReg = nullptr; // 0xFED81500..0xFED818FF (GPIO0..183, 0xFC=MASTER, 0x2F8/0x2FC=WSTS)
static volatile uint32_t *gIoapicReg  = nullptr; // 0xFEC00000..0xFEC000FF
static volatile uint8_t  *gEcRamReg   = nullptr; // 0xFE0B0400..0xFE0B04FF (DSDT ERAX ByteAcc MMIO)
struct EcRamSnap {
    bool valid;
    uint8_t mver, sver, osfg, wcam, lidf, s0i3, mods, lids, acst;
};
static EcRamSnap gEcSnapBoot{};
static EcRamSnap gEcSnapSleepPre{};
static EcRamSnap gEcSnapSleepPost{};
static EcRamSnap gEcSnapWakePre{};
static EcRamSnap gEcSnapWakePost{};

struct RsmuSnap {
    bool valid;
    uint32_t msg, resp, arg[6];
};
static RsmuSnap gRsmuBoot{};
static struct {
    uint32_t msg, arg0, arg1, resp, out0;
    int rc;
    uint32_t okCnt, errCnt, deferCnt;
    uint32_t peekAddr, peekVal;
    uint32_t profileRuns, profileMw, profileP3t;
    char     profileMode[8];
} gRsmuLast{};

static inline void ecRamCapture(EcRamSnap &s) {
    volatile uint8_t *r = gEcRamReg;
    if (!r) { s.valid = false; return; }
    s.mver = r[0x00];
    s.sver = r[0x01];
    s.osfg = r[0x04];
    s.wcam = r[0x13];
    s.lidf = r[0x41];
    s.s0i3 = r[0x44];
    s.mods = r[0x54];
    s.lids = r[0x7F];
    s.acst = r[0x80];
    s.valid = true;
}
static uint32_t gIrq7Quiesce   = 0;
static uint32_t gIrq7HiQuiesce = 0;
static uint32_t gIrq9Quiesce   = 0;
static uint32_t gIrq9HiQuiesce = 0;
static uint8_t  gEcStsQuiesce  = 0;
static uint32_t gEcDrainedCnt  = 0;
static uint8_t  gEcLastCode    = 0;
static uint32_t gGpio0Quiesce  = 0;
static uint32_t gGpio0Wake     = 0;
static uint32_t gWsts0Wake     = 0;
static uint32_t gWsts1Wake     = 0;
static uint32_t gWakePinCount  = 0;
static uint16_t gWakePinIdx[16]{};
static uint32_t gWakePinVal[16]{};

static inline uint32_t ioapicRead(uint32_t reg) {
    if (!gIoapicReg) return 0xFFFFFFFFu;
    gIoapicReg[0] = reg;
    return gIoapicReg[4];
}
static inline void ioapicWrite(uint32_t reg, uint32_t val) {
    if (!gIoapicReg) return;
    gIoapicReg[0] = reg;
    gIoapicReg[4] = val;
}

static inline uint8_t pioInb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void pioOutb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(port));
}
static inline uint16_t pioInw(uint16_t port) {
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void pioOutw(uint16_t port, uint16_t v) {
    __asm__ volatile("outw %0, %1" :: "a"(v), "Nd"(port));
}
static inline uint32_t pioInl(uint16_t port) {
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void pioOutl(uint16_t port, uint32_t v) {
    __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(port));
}
static inline uint64_t readTsc() {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}
static inline uint64_t readTscFast() {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}
static inline void cpuidLeaf(uint32_t leaf, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0u));
}
static inline void doMonitor(const volatile void *addr) {
    __asm__ volatile("monitor" :: "a"(addr), "c"(0u), "d"(0u) : "memory");
}
static inline void doMwait(uint32_t hint, uint32_t ext) {
    __asm__ volatile("mwait" :: "a"(hint), "c"(ext) : "memory");
}
static inline uint64_t irqSaveDisable() {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void irqRestore(uint64_t flags) {
    if (flags & 0x200ull)
        __asm__ volatile("sti" ::: "memory");
}
static volatile uint32_t gCmosSpinLock = 0;
static inline uint64_t cmosLock() {
    const uint64_t irq = irqSaveDisable();
    while (__atomic_exchange_n(&gCmosSpinLock, 1u, __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile("pause");
    return irq;
}
static inline void cmosUnlock(uint64_t irq) {
    __atomic_store_n(&gCmosSpinLock, 0u, __ATOMIC_RELEASE);
    irqRestore(irq);
}
static inline uint8_t cmosRead(uint8_t idx) {
    const uint64_t irq = cmosLock();
    uint8_t v = (idx & 0x80u) ? (pioOutb(0x72u, idx), pioInb(0x73u))
                              : (pioOutb(0x70u, idx), pioInb(0x71u));
    cmosUnlock(irq);
    return v;
}
static inline void cmosWrite(uint8_t idx, uint8_t val) {
    const uint64_t irq = cmosLock();
    if (idx & 0x80u) { pioOutb(0x72u, idx); pioOutb(0x73u, val); }
    else             { pioOutb(0x70u, idx); pioOutb(0x71u, val); }
    cmosUnlock(irq);
}
// Single-CPU IF=0 safe CMOS trace (ONLY for onQuiesce / BSP amdPmCPUHalt / onActive / boot
// when APs are halted and AppleRTC cannot touch ports 0x70/0x71 concurrently).
static inline void traceMarkSync(uint8_t code) {
    const int idx = gTraceCmos;
    if (idx >= 0x38 && idx <= 0xFF)
        cmosWrite(static_cast<uint8_t>(idx), code);
}
static inline void traceAuxSync(uint8_t val) {
    const int idx = gTraceCmos;
    if (idx >= 0x39 && idx <= 0xFF)
        cmosWrite(static_cast<uint8_t>(idx - 1), val);
}
// Multi-core awake CMOS trace: gated behind gTraceAwake != 0 so normal runs NEVER race
// AppleRTC::getCurrentDateTime() / AppleRTC::disableAlarm() on Bank 0 ports 0x70/0x71.
static inline void pmrdReset(uint8_t val, bool clearCap) {
    __atomic_store_n(&gPmrdMask, val, __ATOMIC_RELEASE);
    if (gTraceAwake != 0 && gTraceCmos >= 0x38) {
        cmosWrite(0x75u, val);
        if (clearCap)
            cmosWrite(0x74u, 0x00u);
    }
}
static inline void pmrdMarkBit(uint8_t bit) {
    const uint8_t v = __atomic_or_fetch(&gPmrdMask, bit, __ATOMIC_ACQ_REL);
    if (gTraceAwake != 0 && gTraceCmos >= 0x38)
        cmosWrite(0x75u, v);
}
static inline void pmCapMark(uint8_t val) {
    if (gTraceAwake != 0 && gTraceCmos >= 0x38)
        cmosWrite(0x74u, val);
}
static inline void traceMark(uint8_t code) {
    if (gTraceAwake == 0)
        return;
    const int idx = gTraceCmos;
    if (idx >= 0x38 && idx <= 0xFF)
        cmosWrite(static_cast<uint8_t>(idx), code);
}
static inline void traceAux(uint8_t val) {
    if (gTraceAwake == 0)
        return;
    const int idx = gTraceCmos;
    if (idx >= 0x39 && idx <= 0xFF)
        cmosWrite(static_cast<uint8_t>(idx - 1), val);
}
static inline void traceByte(int back, uint8_t val) {
    if (gTraceAwake == 0)
        return;
    const int idx = gTraceCmos - back;
    if (gTraceCmos >= 0x38 && idx >= 0x38 && idx <= 0xFF)
        cmosWrite(static_cast<uint8_t>(idx), val);
}

static volatile bool gQuiesced = false;
static volatile bool gIdleSleepHold = false;
static volatile int  gLidClosedAtSleep = 0;
static uint32_t gIdleHoldTrips = 0;

enum : uint8_t {
    kTrBoot       = 0xA0,
    kTrSleepIn    = 0xA1,
    kTrSleepOut   = 0xA2,
    kTrApHalt     = 0xA3,
    kTrQuiesce    = 0xA4,
    kTrQuiesceEnd = 0xE1,
    kTrHaltEnter  = 0xE2,
    kTrHaltBad    = 0xE3,
    kTrHaltNon0   = 0xE4,
    kTrBspHaltIn  = 0xA5,
    kTrBspHaltOut = 0xA6,
    kTrActive     = 0xA7,
    kTrApWake     = 0xA8,
    kTrWakeOut    = 0xA9,
    kTrSetPwrWake     = 0xAA,
    kTrSetPwrWakeDone = 0xAC,
    kTrEcRestoreIn    = 0xAD,
    kTrEcRestoreOut   = 0xAE,
    kTrWakeHbBase     = 0xD0, // 0xD0..0xDF: 10ms..5000ms post-wake CMOS heartbeat (0xDF = +5000ms all clear)
};

// ---------------------------------------------------------------------------
// XNU pmDispatch_t callbacks (invoked with IF=0 during Deep Idle & AP halt)
// ---------------------------------------------------------------------------

static int amdPmIPIHandler(void *) {
    return 1;
}

static void clpcRefreshOneCpu(void *arg) {
    const bool enableIfOff = (arg != nullptr) && (*static_cast<const bool *>(arg));
    const int c = cpu_number();
    if (c < 0 || c >= static_cast<int>(kMaxCpus))
        return;
    ClpcSlot &sl = gClpc[c];
    const uint64_t cap1 = readMsr(NINPIA_MSR_CPPC_CAP1);
    const NinpiaClpcCaps caps = ninpia_clpc_parse_cap1(cap1);
    uint64_t en = readMsr(NINPIA_MSR_CPPC_ENABLE);
    if (enableIfOff && !(en & 1ull) && ninpia_clpc_caps_valid(&caps)) {
        writeMsr(NINPIA_MSR_CPPC_ENABLE, 1ull);
        const uint64_t curReq = readMsr(NINPIA_MSR_CPPC_REQ);
        if ((curReq & 0xFFull) == 0ull) {
            const uint8_t initMin = (caps.lnl >= caps.lowest && caps.lnl <= caps.highest) ? caps.lnl : caps.lowest;
            writeMsr(NINPIA_MSR_CPPC_REQ, ninpia_clpc_pack_req(caps.highest, initMin, 128u));
        }
        en = readMsr(NINPIA_MSR_CPPC_ENABLE);
    }
    const uint64_t req = readMsr(NINPIA_MSR_CPPC_REQ);
    sl.caps       = caps;
    sl.lastReq    = req;
    sl.curMaxPerf = static_cast<uint8_t>(req & 0xFFu);
    sl.curMinPerf = static_cast<uint8_t>((req >> 8) & 0xFFu);
    sl.curEpp     = static_cast<uint8_t>((req >> 24) & 0xFFu);
    const uint8_t ready = ((en & 1ull) != 0ull && ninpia_clpc_caps_valid(&caps)) ? 1u : 0u;
    __atomic_store_n(&sl.cppcReady, ready, __ATOMIC_RELEASE);
}

static void clpcUpdateEcoreMask() {
    uint8_t hi[kMaxCpus];
    for (uint32_t c = 0; c < kMaxCpus; c++)
        hi[c] = gClpc[c].caps.highest;
    const int cnt = __atomic_load_n(&gEcoreCnt, __ATOMIC_ACQUIRE);
    const uint32_t mask = ninpia_clpc_compute_ecore_mask(hi, static_cast<int>(kMaxCpus), cnt);
    __atomic_store_n(&gEcoreMask, mask, __ATOMIC_RELEASE);
}

static void clpcRefreshAllCpus(bool enableIfOff) {
    if (!gClpcSupported || gNoClpc)
        return;
    mp_rendezvous_no_intrs(clpcRefreshOneCpu, &enableIfOff);
    clpcUpdateEcoreMask();
}

// v22.2.1: Quiesce per-core CLPC WRMSRs and reset MSR_CPPC_REQ to a neutral wake-ready state
// (min=lnl, max=highest, epp=128 AC / 192 DC) before S0i3 teardown & wake grace hold.
static void clpcNeutralizeOneCpu(void *arg) {
    const bool isAc = (arg != nullptr) && (*static_cast<const bool *>(arg));
    const int c = cpu_number();
    if (c < 0 || c >= static_cast<int>(kMaxCpus))
        return;
    ClpcSlot &sl = gClpc[c];
    __atomic_store_n(&sl.cppcReady, 0u, __ATOMIC_RELEASE);
    sl.lastReq      = ~0ull;
    sl.lastWriteTsc = 0ull;
    const uint64_t en = readMsr(NINPIA_MSR_CPPC_ENABLE);
    uint64_t neutralReq = 0ull;
    if ((en & 1ull) != 0ull && ninpia_clpc_sleep_neutral_req(&sl.caps, isAc, &neutralReq)) {
        writeMsr(NINPIA_MSR_CPPC_REQ, neutralReq);
        sl.curMaxPerf = static_cast<uint8_t>(neutralReq & 0xFFu);
        sl.curMinPerf = static_cast<uint8_t>((neutralReq >> 8) & 0xFFu);
        sl.curEpp     = static_cast<uint8_t>((neutralReq >> 24) & 0xFFu);
    }
}

static void clpcNeutralizeForSleep() {
    if (!gClpcSupported || gNoClpc)
        return;
    if (__atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE) < 2)
        return;
    bool isAc = (__atomic_load_n(&gClpcAc, __ATOMIC_ACQUIRE) != 0);
    mp_rendezvous_no_intrs(clpcNeutralizeOneCpu, &isAc);
}

// Invoked synchronously from XNU _thread_tell_urgency on context switch / QoS update (IF=0).
// MUST stay O(1), 100% lock-free, zero-IPI, zero-alloc, zero-log (well below 5ms XNU assert).
static void amdPmThreadTellUrgency(int urgency, uint64_t rt_period, uint64_t rt_deadline) {
    const int mode = __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE);
    if (mode <= 0 || !gXnuPm.GetMyLCPU)
        return;
    x86_lcpu_t *lcpu = gXnuPm.GetMyLCPU();
    if (!lcpu || lcpu->cpu_num >= kMaxCpus)
        return;

    ClpcSlot &sl = gClpc[lcpu->cpu_num];
    const uint64_t t0 = readTscFast();
    const bool isAc = (__atomic_load_n(&gClpcAc, __ATOMIC_ACQUIRE) != 0);
    const uint32_t eMask = (!isAc && __atomic_load_n(&gEcoreCnt, __ATOMIC_ACQUIRE) > 0)
                               ? __atomic_load_n(&gEcoreMask, __ATOMIC_ACQUIRE)
                               : 0u;
    const bool isEcore = ninpia_clpc_is_ecore(static_cast<int>(lcpu->cpu_num), eMask);
    NinpiaClpcDecision dec = ninpia_clpc_decide_ex(&sl.caps, &gClpcProf, isAc, isEcore, urgency, rt_period, rt_deadline);
    if ((dec.tier == NINPIA_CLPC_TIER_BG || dec.tier == NINPIA_CLPC_TIER_UTIL)) {
        const uint32_t fastCnt = __atomic_load_n(&gUiFastPidCount, __ATOMIC_ACQUIRE);
        if (fastCnt > 0u) {
            const int curPid = proc_selfpid();
            if (ninpia_clpc_is_fast_pid(curPid, gUiFastPids, fastCnt)) {
                dec = ninpia_clpc_decide_ex(&sl.caps, &gClpcProf, isAc, false,
                                            NINPIA_URG_NORMAL, NINPIA_QOS_TIER_0, NINPIA_QOS_TIER_0);
                __atomic_fetch_add(&gUiFastBoostHits, 1ull, __ATOMIC_RELAXED);
            }
        }
    }
    if (gClpcThermEn != 0 && dec.should_write) {
        const uint64_t preReq = dec.req_msr;
        const int thermC = __atomic_load_n(&gClpcThermTempC, __ATOMIC_ACQUIRE);
        ninpia_clpc_thermal_adjust(&sl.caps, isAc, thermC, sl.busyBurstUs, &dec);
        if (dec.req_msr != preReq)
            sl.thermAdjHits++;
    }

    sl.tierCnt[dec.tier]++;
    if (urgency == NINPIA_URG_NORMAL) {
        sl.tQosCnt[rt_period & 7u]++;
        sl.pQosCnt[rt_deadline & 7u]++;
    }
    const uint8_t prevTier = sl.curTier;
    sl.curUrgency = static_cast<int8_t>(urgency);
    sl.curTier    = static_cast<uint8_t>(dec.tier);
    if (dec.tier != NINPIA_CLPC_TIER_IDLE) {
        sl.lastRunTier = static_cast<uint8_t>(dec.tier);
        if (prevTier == static_cast<uint8_t>(NINPIA_CLPC_TIER_IDLE) || sl.lastRunStartTsc == 0ull)
            sl.lastRunStartTsc = t0;
    } else if (sl.lastRunStartTsc != 0ull) {
        if (t0 > sl.lastRunStartTsc) {
            const uint32_t runUs = tscDeltaToUsFast(t0 - sl.lastRunStartTsc);
            sl.busyBurstUs = (runUs * 3u + sl.busyBurstUs) >> 2;
        }
        sl.lastRunStartTsc = 0ull;
    }

    if (mode >= 2 && dec.should_write &&
        __atomic_load_n(&sl.cppcReady, __ATOMIC_ACQUIRE) != 0u &&
        !gQuiesced && !__atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE)) {
        const int holdUsRaw = gClpcDownHoldUs;
        const uint32_t holdUs = (holdUsRaw <= 0) ? 0u : ((holdUsRaw > 20000) ? 20000u : static_cast<uint32_t>(holdUsRaw));
        const uint64_t holdTsc = static_cast<uint64_t>(holdUs) * gTscPerUs;
        const int bgUpRaw = gClpcBgUpHoldUs;
        const uint32_t bgUpUs = (bgUpRaw <= 0) ? 0u : ((bgUpRaw > 5000) ? 5000u : static_cast<uint32_t>(bgUpRaw));
        const uint64_t bgUpTsc = static_cast<uint64_t>(bgUpUs) * gTscPerUs;
        const NinpiaClpcWriteAction act = ninpia_clpc_should_write_msr_v2(
            sl.lastReq, dec.req_msr, dec.tier, t0, sl.lastWriteTsc, holdTsc, bgUpTsc);
        if (act == NINPIA_CLPC_WRITE_NOW) {
            writeMsr(NINPIA_MSR_CPPC_REQ, dec.req_msr);
            sl.lastReq      = dec.req_msr;
            sl.lastWriteTsc = t0;
            sl.curMaxPerf   = dec.max_perf;
            sl.curMinPerf   = dec.min_perf;
            sl.curEpp       = dec.epp;
            sl.msrWrites++;
        } else if (act == NINPIA_CLPC_WRITE_SKIP_HYST) {
            sl.msrHystSkips++;
        } else {
            sl.msrSkips++;
        }
    }

    const uint64_t dt = readTscFast() - t0;
    if (dt > sl.maxCbTsc)
        sl.maxCbTsc = dt;
}

static void amdPmActiveRTThreads(boolean_t active) {
    __atomic_store_n(&gClpcRtActive, active ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gClpcRtCalls, 1ull, __ATOMIC_RELAXED);
}

// v22.2.0: Invoked by XNU thread_dispatch via pmDispatch + 0xE0 when a thread leaves the CPU (IF=0).
// Strictly O(1), lock-free, zero pointer deref on old_thread (100% XNU-struct-agnostic).
static void amdPmThreadGoingOffCore(thread_t, boolean_t, uint64_t, boolean_t thread_runnable) {
    if (__atomic_load_n(&gOffCoreMode, __ATOMIC_ACQUIRE) <= 0 || !gXnuPm.GetMyLCPU)
        return;
    x86_lcpu_t *lcpu = gXnuPm.GetMyLCPU();
    if (!lcpu || lcpu->cpu_num >= kMaxCpus)
        return;
    ClpcSlot &sl = gClpc[lcpu->cpu_num];
    sl.offCoreCalls++;
    if (!thread_runnable) {
        sl.offCoreBlock++;
    } else if (sl.lastRunStartTsc != 0ull) {
        const uint64_t now = readTscFast();
        if (now > sl.lastRunStartTsc) {
            const uint32_t runUs = tscDeltaToUsFast(now - sl.lastRunStartTsc);
            sl.busyBurstUs = (runUs * 3u + sl.busyBurstUs) >> 2;
        }
        sl.lastRunStartTsc = now;
    }
}

// Invoked by XNU _choose_processor_smt via pmDispatch + 0xB8 (pset lock held, IF=0).
// O(N<=16) lock-free preferred-core + SMT-free steering; returning -1 falls back cleanly to XNU.
static int amdPmChooseCPU(int startCPU, int endCPU, int preferredCPU) {
    const int mode = __atomic_load_n(&gChooseMode, __ATOMIC_ACQUIRE);
    if (mode <= 0 || gQuiesced || __atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE) <= 0 ||
        !gXnuPm.GetLCPU || !gXnuPm.GetMyLCPU)
        return -1;
    if (startCPU < 0) startCPU = 0;
    if (endCPU >= static_cast<int>(kMaxCpus)) endCPU = static_cast<int>(kMaxCpus) - 1;
    if (startCPU > endCPU)
        return -1;

    const uint64_t t0 = readTscFast();
    NinpiaClpcCpuView views[kMaxCpus];
    for (int c = startCPU; c <= endCPU; c++) {
        x86_lcpu_t *lc = gXnuPm.GetLCPU(c);
        const uint8_t hi = gClpc[c].caps.highest;
        const bool on = (lc != nullptr && !lc->stopped &&
                         lc->state != LCPU_OFF && lc->state != LCPU_HALT &&
                         __atomic_load_n(&gWake[c].flag, __ATOMIC_ACQUIRE) == kWakeRunning &&
                         hi > 0u);
        const uint8_t ct = gClpc[c].curTier;
        views[c].highest  = hi;
        views[c].online   = on ? 1u : 0u;
        views[c].idle     = (on && ct == static_cast<uint8_t>(NINPIA_CLPC_TIER_IDLE)) ? 1u : 0u;
        views[c].in_c3    = (on && __atomic_load_n(&gWake[c].inC3, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
        views[c].cur_tier = ct;
    }

    const bool isBatt    = (__atomic_load_n(&gClpcAc, __ATOMIC_ACQUIRE) == 0);
    const bool packCc6   = (gChoosePack > 0) && isBatt;
    const bool packBgSmt = (gChooseBgSmt > 0) && isBatt;
    const uint32_t ecoreMask = (isBatt && __atomic_load_n(&gEcoreCnt, __ATOMIC_ACQUIRE) > 0)
                                   ? __atomic_load_n(&gEcoreMask, __ATOMIC_ACQUIRE)
                                   : 0u;
    const uint8_t prefLastTier = (preferredCPU >= 0 && preferredCPU < static_cast<int>(kMaxCpus))
                                     ? gClpc[preferredCPU].lastRunTier
                                     : static_cast<uint8_t>(NINPIA_CLPC_TIER_NORM);
    const NinpiaClpcChooseResult res = ninpia_clpc_choose_cpu_v3(
        startCPU, endCPU, preferredCPU, gChooseMargin, packCc6, packBgSmt, prefLastTier, ecoreMask,
        views, static_cast<int>(kMaxCpus));

    x86_lcpu_t *me = gXnuPm.GetMyLCPU();
    if (me && me->cpu_num < kMaxCpus) {
        ChooseSlot &cs = gChoose[me->cpu_num];
        cs.calls++;
        switch (res.reason) {
        case NINPIA_CHOOSE_WARM_PREFERRED: cs.warm++; break;
        case NINPIA_CHOOSE_GOLDEN_IDLE:    cs.golden++; break;
        case NINPIA_CHOOSE_SMT_SPILL:      cs.smtSpill++; break;
        case NINPIA_CHOOSE_CC6_PACK:       cs.cc6Pack++; break;
        case NINPIA_CHOOSE_BG_SMT_PACK:    cs.bgSmtPack++; break;
        case NINPIA_CHOOSE_ECORE_PACK:     cs.ecorePack++; break;
        default:                        cs.fallback++; break;
        }
        const uint64_t dt = readTscFast() - t0;
        if (dt > cs.maxTsc)
            cs.maxTsc = dt;
    }

    return (mode >= 2) ? res.cpu : -1;
}

static uint64_t amdPmMachineIdle(uint64_t) {
    const int mode = __atomic_load_n(&gIdleMode, __ATOMIC_ACQUIRE);
    const bool sleepHold = gQuiesced || __atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE);
    if (mode <= 0 || sleepHold || gCStateBase < 0x100u) {
        if (!sleepHold && gXnuPm.GetMyLCPU) {
            x86_lcpu_t *lcpu = gXnuPm.GetMyLCPU();
            if (lcpu && lcpu->cpu_num < kMaxCpus)
                gWake[lcpu->cpu_num].idleC1++;
        }
        __asm__ volatile("sti; hlt; cli" ::: "memory");
        return 0;
    }

    if (gXnuPm.InterruptPending && gXnuPm.InterruptPending()) {
        if (gXnuPm.GetMyLCPU) {
            x86_lcpu_t *lcpu = gXnuPm.GetMyLCPU();
            if (lcpu && lcpu->cpu_num < kMaxCpus)
                gWake[lcpu->cpu_num].idleSkip++;
        }
        return 0;
    }

    uint32_t cpu = kMaxCpus;
    if (gXnuPm.GetMyLCPU) {
        x86_lcpu_t *lcpu = gXnuPm.GetMyLCPU();
        if (lcpu && lcpu->cpu_num < kMaxCpus)
            cpu = lcpu->cpu_num;
    }

    bool useC3 = (mode == 2);
    if (mode == 3) {
        const uint32_t baseMinUs = (gIdleC3MinUs > 0) ? static_cast<uint32_t>(gIdleC3MinUs) : 400u;
        const uint32_t floorUs = (gIdleC3FloorUs > 0) ? static_cast<uint32_t>(gIdleC3FloorUs) : 160u;
        const bool isAc = (__atomic_load_n(&gClpcAc, __ATOMIC_ACQUIRE) != 0);
        uint32_t effMinUs = baseMinUs;
        if (cpu < kMaxCpus) {
            effMinUs = ninpia_clpc_adaptive_c3_min_us(
                gIdleAdaptC3 != 0,
                isAc,
                baseMinUs,
                floorUs,
                gClpc[cpu].lastRunTier,
                gWake[cpu].lastIdleUs,
                gClpc[cpu].busyBurstUs,
                gWake[cpu].quietStreak);
            gWake[cpu].effC3MinUs = effMinUs;
        }
        useC3 = (cpu < kMaxCpus) && (gWake[cpu].lastIdleUs >= effMinUs);
    }

    // NinpiaCLPC RT C-state guard: prevent deep CC6 exit-latency jitter on cores actively running RT
    // threads (120Hz WindowServer / CoreAudio) while preserving long-idle (>2ms) CC6 battery power.
    if (cpu < kMaxCpus && __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE) >= 2 && gClpcRtCstate > 0) {
        bool forceC1 = false;
        if (ninpia_clpc_idle_rt_guard(gClpcRtCstate, gClpc[cpu].lastRunTier,
                                   gWake[cpu].lastIdleUs,
                                   __atomic_load_n(&gClpcRtActive, __ATOMIC_ACQUIRE),
                                   &forceC1)) {
            gClpc[cpu].rtGuardHits++;
            gWake[cpu].quietStreak = 0u;
            if (forceC1) {
                gWake[cpu].idleC1++;
                __asm__ volatile("sti; hlt; cli" ::: "memory");
                return 0;
            }
            useC3 = false;
        }
    }

    const uint64_t t0 = (mode == 3) ? readTscFast() : 0ull;
    const uint16_t port = useC3 ? static_cast<uint16_t>(gCStateBase + 2u)
                                : static_cast<uint16_t>(gCStateBase + 1u);
    if (useC3 && cpu < kMaxCpus)
        __atomic_store_n(&gWake[cpu].inC3, 1u, __ATOMIC_RELEASE);
    (void)pioInb(port);
    (void)pioInb(gPortPmTmr); // ACPI PM_TMR flush (Linux acpi_idle_do_entry)
    if (useC3 && cpu < kMaxCpus)
        __atomic_store_n(&gWake[cpu].inC3, 0u, __ATOMIC_RELEASE);

    if (cpu < kMaxCpus) {
        if (useC3) gWake[cpu].idleC3++;
        else       gWake[cpu].idleC2++;
        if (mode == 3) {
            const uint64_t t1 = readTscFast();
            const uint32_t us = (t1 > t0) ? tscDeltaToUsFast(t1 - t0) : 0u;
            // Exponential moving average biased toward recent wake cadence (75% new, 25% old)
            gWake[cpu].lastIdleUs = (us * 3u + gWake[cpu].lastIdleUs) >> 2;
            if (us >= 140u) {
                if (gWake[cpu].quietStreak < 16u)
                    gWake[cpu].quietStreak++;
            } else {
                gWake[cpu].quietStreak = 0u;
            }
        }
    }
    return 0;
}

static void amdPmCPUHalt(void) {
    if (gQuiesced)
        traceMarkSync(kTrHaltEnter);
    if (!gXnuPm.GetMyLCPU) {
        if (gQuiesced) { traceAuxSync(0xF1); traceMarkSync(kTrHaltBad); }
        __asm__ volatile("cli; hlt");
        return;
    }
    x86_lcpu_t *lcpu = gXnuPm.GetMyLCPU();
    if (!lcpu) {
        if (gQuiesced) { traceAuxSync(0xF2); traceMarkSync(kTrHaltBad); }
        __asm__ volatile("cli; hlt");
        return;
    }
    const uint32_t cpu = lcpu->cpu_num;
    if (cpu >= kMaxCpus) {
        if (gQuiesced) { traceAuxSync(static_cast<uint8_t>(cpu & 0xFFu)); traceMarkSync(kTrHaltBad); }
        __asm__ volatile("cli; hlt");
        return;
    }

    if (cpu == 0) {
        // BSP Deep Idle halt (acpi_idle_kernel -> pmCPUHalt(PM_HALT_SLEEP))
        traceMarkSync(kTrBspHaltIn);
        // Re-assert wake enables right before halting in case handleSleepKernelCallback touched PM1_EN/GPE0_EN.
        const bool blockRtc = (gNoRtcWake == 1) ||
                              (gNoRtcWake == 2 && gEcRamReg != nullptr && (gEcRamReg[0x7Fu] & 1u) == 0);
        const uint16_t savedHaltPm1 = pioInw(gPortPm1En);
        uint16_t wantPm1 = savedHaltPm1;
        if (gPwrBtnWake)
            wantPm1 |= kPm1PwrBtnBit;
        if (blockRtc)
            wantPm1 &= static_cast<uint16_t>(~kPm1RtcBit);
        if (wantPm1 != savedHaltPm1)
            pioOutw(gPortPm1En, wantPm1);
        if (blockRtc) {
            pioOutw(gPortPm1Sts, kPm1RtcBit); // write-1-clear any pending RTC_STS after masking RTC_EN
            gSt.rtcBlocked++;
        }
        // Clamshell sleep-commit race guard: if this sleep started with the lid closed and the
        // user already reopened the lid during darkwakelinger -> Entering Sleep commit, abort
        // BEFORE gEcDrain/gGpeClear swallow the lid-open SCI/GPE and trap us in S0i3 with lid open!
        const bool lidClosedAtSleep = (__atomic_load_n(&gLidClosedAtSleep, __ATOMIC_ACQUIRE) != 0);
        const uint8_t lidNowPre = (gEcRamReg != nullptr) ? gEcRamReg[0x7Fu] : 0xFFu;
        if (ninpia_s0ix_should_abort_halt_for_lid(lidClosedAtSleep, lidNowPre)) {
            gSt.lidReopenAborts++;
            __atomic_store_n(&gWake[0].flag, kWakeRunning, __ATOMIC_RELEASE);
            lcpu->state   = LCPU_RUN;
            lcpu->stopped = FALSE;
            traceMarkSync(kTrBspHaltOut);
            gSt.bspHalts++;
            gSt.lastHaltMs = 0;
            gSt.lastHaltLoops = 0;
            return;
        }
        gIrq7Quiesce   = ioapicRead(0x1Eu);
        gIrq7HiQuiesce = ioapicRead(0x1Fu);
        gIrq9Quiesce   = ioapicRead(0x22u);
        gIrq9HiQuiesce = ioapicRead(0x23u);
        gEcStsQuiesce = pioInb(0x66u);
        if (gEcDrain != 0) {
            gEcDrainedCnt = 0;
            gEcLastCode = 0;
            for (int d = 0; d < 8 && (pioInb(0x66u) & 0x20u); d++) {
                int t = 0;
                for (; t < 500 && (pioInb(0x66u) & 0x02u); t++)
                    __asm__ volatile("pause");
                if (t >= 500) break;
                pioOutb(0x66u, 0x84u);
                t = 0;
                for (; t < 500 && !(pioInb(0x66u) & 0x01u); t++)
                    __asm__ volatile("pause");
                if (t >= 500) break;
                gEcLastCode = pioInb(0x62u);
                gEcDrainedCnt++;
            }
        }
        const uint32_t savedHaltGpe = pioInl(gPortGpe0En);
        gSt.gpe0EnBefore = static_cast<int>(savedHaltGpe);
        const uint32_t wantGpe = static_cast<uint32_t>(gGpeMask);
        bool gpeStrictApplied = false;
        const uint32_t effGpe = ninpia_s0ix_effective_gpe_en(
            savedHaltGpe, wantGpe, gGpeOnly, gGpioWake, &gpeStrictApplied);
        if (gGpeClear != 0 && wantGpe != 0 && (gpeStrictApplied || gGpeOnly == 0))
            pioOutl(gPortGpe0Sts, wantGpe);
        if (savedHaltGpe != effGpe)
            pioOutl(gPortGpe0En, effGpe);
        const uint64_t t0 = readTsc();
        const int testMs = gTestMs;
        const uint64_t maxTicks = (testMs > 0) ? (static_cast<uint64_t>(testMs) * gTscPerMs) : 0ull;
        uint32_t loops = 0;

        bool armedP1 = false, armedP2 = false, unmaskedIrq7 = false;
        uint32_t savP1 = 0, savP2 = 0, savIrq7 = 0;
        const int p1 = gGpioPin, p2 = gGpioPin2;
        gGpio0Quiesce = gFchGpioReg ? gFchGpioReg[0] : 0xFFFFFFFFu;
        if (gGpioWake != 0 && gFchGpioReg != nullptr) {
            auto armPin = [&](int p, uint32_t &savOut, bool &armedOut) {
                if (p < 0 || p >= 184 || p == 63) return;
                const uint32_t sav = gFchGpioReg[p];
                if (sav == 0xFFFFFFFFu) return;
                savOut = sav;
                uint32_t v = sav | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 28) | (1u << 29);
                if (gGpioWake & 2)
                    v = (v & ~(7u << 8)) | (1u << 9); // Edge, ActiveLow
                gFchGpioReg[p] = v;
                (void)gFchGpioReg[p];
                armedOut = true;
            };
            armPin(p1, savP1, armedP1);
            if (p2 != p1)
                armPin(p2, savP2, armedP2);
            if ((gGpioWake & 4) && gIoapicReg != nullptr) {
                savIrq7 = ioapicRead(0x1Eu);
                if (savIrq7 != 0xFFFFFFFFu && (savIrq7 & (1u << 16))) {
                    ioapicWrite(0x1Eu, savIrq7 & ~(1u << 16));
                    unmaskedIrq7 = true;
                }
            }
        }
        __atomic_store_n(&gWake[0].flag, kWakeWaiting, __ATOMIC_RELEASE);
        lcpu->state   = LCPU_HALT;
        lcpu->stopped = TRUE;

        for (;;) {
            if (gXnuPm.InterruptPending && gXnuPm.InterruptPending())
                break;
            if (__atomic_load_n(&gWake[0].flag, __ATOMIC_ACQUIRE) != kWakeWaiting)
                break;
            if (lidClosedAtSleep && gEcRamReg != nullptr &&
                ninpia_s0ix_should_abort_halt_for_lid(true, gEcRamReg[0x7Fu])) {
                gSt.lidReopenAborts++;
                break;
            }
            if (maxTicks && (readTsc() - t0) >= maxTicks)
                break;
            loops++;
            if (maxTicks) {
                __asm__ volatile("pause");
                continue;
            }
            const int mode = __atomic_load_n(&gCStateMode, __ATOMIC_ACQUIRE);
            if (mode <= 0) {
                doMonitor(&gWake[0].flag);
                if ((!gXnuPm.InterruptPending || !gXnuPm.InterruptPending()) &&
                    __atomic_load_n(&gWake[0].flag, __ATOMIC_ACQUIRE) == kWakeWaiting) {
                    doMwait(0u, 1u); // C1, break on interrupt even with IF=0
                }
            } else {
                ensurePc6Enabled();
                uint32_t savedLvt = 0;
                const bool maskLvt = (mode == 4);
                if (maskLvt) {
                    savedLvt = readLapicReg(0x320u);
                    if (!(savedLvt & 0x10000u))
                        writeLapicReg(0x320u, savedLvt | 0x10000u);
                }
                if (mode == 3)
                    __asm__ volatile("wbinvd" ::: "memory");
                const uint16_t port = (mode == 1) ? static_cast<uint16_t>(gCStateBase + 1u)
                                                  : static_cast<uint16_t>(gCStateBase + 2u);
                (void)pioInb(port);
                (void)pioInb(gPortPmTmr); // ACPI PM_TMR flush (Linux acpi_idle_do_entry)
                if (maskLvt && !(savedLvt & 0x10000u))
                    writeLapicReg(0x320u, savedLvt);
            }
        }

        if (gFchGpioReg != nullptr) {
            gGpio0Wake = gFchGpioReg[0];
            gWsts0Wake = gFchGpioReg[0x2F8 / 4];
            gWsts1Wake = gFchGpioReg[0x2FC / 4];
            gWakePinCount = 0;
            for (uint32_t i = 0; i < 184u; i++) {
                if (i == 63u) continue;
                const uint32_t v = gFchGpioReg[i];
                if (v != 0xFFFFFFFFu && (v & 0x30000000u)) {
                    if (gWakePinCount < 16u) {
                        gWakePinIdx[gWakePinCount] = static_cast<uint16_t>(i);
                        gWakePinVal[gWakePinCount] = v;
                        gWakePinCount++;
                    }
                }
            }
            if (armedP1) { gFchGpioReg[p1] = savP1 | 0x30000000u; (void)gFchGpioReg[p1]; }
            if (armedP2) { gFchGpioReg[p2] = savP2 | 0x30000000u; (void)gFchGpioReg[p2]; }
            if (armedP1 || armedP2) { gFchGpioReg[63] = gFchGpioReg[63] | (1u << 29); (void)gFchGpioReg[63]; }
        }
        if (unmaskedIrq7)
            ioapicWrite(0x1Eu, savIrq7);
        if (blockRtc)
            pioOutw(gPortPm1Sts, kPm1RtcBit); // clear any RTC_STS latched during sleep; awake PM1_EN keeps RTC_EN=0
        if (gpeStrictApplied && pioInl(gPortGpe0En) != savedHaltGpe)
            pioOutl(gPortGpe0En, savedHaltGpe);
        __atomic_store_n(&gWake[0].flag, kWakeRunning, __ATOMIC_RELEASE);
        lcpu->state   = LCPU_RUN;
        lcpu->stopped = FALSE;
        traceMarkSync(kTrBspHaltOut);

        const uint64_t dt = readTsc() - t0;
        gLastHaltTsc = dt;
        const int ms = gTscPerMs ? static_cast<int>(dt / gTscPerMs) : 0;
        gSt.bspHalts++;
        gSt.lastHaltMs = ms;
        gSt.lastHaltLoops = static_cast<int>(loops);
        gSt.totalHaltMs += ms;
        return;
    }

    // AP offline halt (cpu_thread_halt -> pmCPUHalt(PM_HALT_NORMAL)).
    // Returning from here jumps directly into _i386_init_slave_fast in _pmCPUHalt.
    if (gQuiesced) {
        traceAux(static_cast<uint8_t>(cpu & 0xFFu));
        traceMark(kTrHaltNon0);
    }
    if (OSIncrementAtomic(&gSt.apHalts) == 0)
        traceMark(kTrApHalt);
    __atomic_store_n(&gWake[cpu].flag, kWakeWaiting, __ATOMIC_RELEASE);
    lcpu->state   = LCPU_HALT;
    lcpu->stopped = TRUE;

    for (;;) {
        const uint32_t v = __atomic_load_n(&gWake[cpu].flag, __ATOMIC_ACQUIRE);
        if (v == kWakeGo)
            break;
        if (lcpu->state == LCPU_OFF) {
            for (;;)
                __asm__ volatile("cli; hlt");
        }
        OSIncrementAtomic(&gSt.apLoops);
        const int mode = __atomic_load_n(&gCStateMode, __ATOMIC_ACQUIRE);
        if (mode <= 0) {
            doMonitor(&gWake[cpu].flag);
            if (__atomic_load_n(&gWake[cpu].flag, __ATOMIC_ACQUIRE) == kWakeWaiting)
                doMwait(0u, 1u);
        } else {
            if (__atomic_load_n(&gWake[cpu].flag, __ATOMIC_ACQUIRE) == kWakeWaiting) {
                ensurePc6Enabled();
                uint32_t savedLvt = 0;
                const bool maskLvt = (mode == 4);
                if (maskLvt) {
                    savedLvt = readLapicReg(0x320u);
                    if (!(savedLvt & 0x10000u))
                        writeLapicReg(0x320u, savedLvt | 0x10000u);
                }
                if (mode == 3)
                    __asm__ volatile("wbinvd" ::: "memory");
                const uint16_t port = (mode == 1) ? static_cast<uint16_t>(gCStateBase + 1u)
                                                  : static_cast<uint16_t>(gCStateBase + 2u);
                (void)pioInb(port);
                (void)pioInb(gPortPmTmr);
                if (maskLvt && !(savedLvt & 0x10000u))
                    writeLapicReg(0x320u, savedLvt);
            }
        }
    }

    __atomic_store_n(&gWake[cpu].flag, kWakeRunning, __ATOMIC_RELEASE);
    lcpu->state   = LCPU_RUN;
    lcpu->stopped = FALSE;
    if (OSIncrementAtomic(&gSt.apWakes) == 0)
        traceMark(kTrApWake);
}

static kern_return_t amdPmExitHalt(x86_lcpu_t *lcpu) {
    if (!lcpu || lcpu->state != LCPU_HALT)
        return KERN_FAILURE;
    const uint32_t cpu = lcpu->cpu_num;
    if (cpu >= kMaxCpus)
        return KERN_FAILURE;

    uint32_t expected = kWakeWaiting;
    if (!__atomic_compare_exchange_n(&gWake[cpu].flag, &expected, kWakeGo,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (expected != kWakeGo)
            return KERN_FAILURE;
    }

    // IO-read C2/C3 (CC6) does not wake on memory write, and XNU's _cpu_PM_interrupt
    // skips sending IPIs when cpu_running == 0 (offline AP!). Send direct LAPIC PM IPI (0xDE).
    if (__atomic_load_n(&gCStateMode, __ATOMIC_ACQUIRE) >= 1) {
        sendDirectLapicIpi(lcpu->pnum, kLapicPmVec);
    }
    return KERN_SUCCESS;
}

static kern_return_t amdPmExitHaltToOff(x86_lcpu_t *lcpu) {
    if (lcpu)
        lcpu->state = LCPU_OFF;
    return KERN_SUCCESS;
}

// ---------------------------------------------------------------------------
// Sysctls
// ---------------------------------------------------------------------------

static int statSysctl(struct sysctl_oid *, void *arg1, int, struct sysctl_req *req) {
    const char *s = reinterpret_cast<const char *>(arg1);
    return SYSCTL_OUT(req, s, strlen(s) + 1);
}
static int pmcLiveSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int pcieAspmSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int ps3PulseSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int fchSciMapSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int gpioDiagSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int ioapicWakeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int ecRamSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int ecDumpSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int rsmuStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int rsmuSendSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int idleStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);
static int clpcModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req);
static int clpcAcSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req);
static int chooseModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req);
static int ecoreCntSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req);
static int uiFastPidsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req);
static int clpcStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req);

static int cstateSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = __atomic_load_n(&gCStateMode, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v < 0 || v > 4)
        return EINVAL;
    __atomic_store_n(&gCStateMode, v, __ATOMIC_RELEASE);
    return 0;
}

SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_cstate, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, cstateSysctl, "I",
            "Halt C-state: 0=MWAIT C1, 1=IO 0x414 C2, 2=IO 0x415 C3/CC6, 3=WBINVD+0x415, 4=maskLVT+0x415");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_pwrbtn, CTLFLAG_RW | CTLFLAG_LOCKED, &gPwrBtnWake, 0,
           "Ensure PM1_EN.PWRBTN_EN during Deep Idle halt");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_no_rtc_wake, CTLFLAG_RW | CTLFLAG_LOCKED, &gNoRtcWake, 0,
           "Block RTC alarm wakes during BSP Deep Idle halt (0=off, 1=always, 2=lid closed only)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_idle_cstate, CTLFLAG_RW | CTLFLAG_LOCKED, &gIdleMode, 0,
           "Runtime MachineIdle C-state: 0=HLT C1 (stock), 1=ACPI C2 0x414, 2=ACPI C3/CC6 0x415, 3=Adaptive C2/CC6");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_idle_c3_min_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gIdleC3MinUs, 0,
           "Adaptive mode 3 base threshold (us) to promote from C2 to C3/CC6");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_idle_adapt_c3, CTLFLAG_RW | CTLFLAG_LOCKED, &gIdleAdaptC3, 0,
           "Adaptive mode 3 v22.2 Battery CC6 threshold lowering (1=on, 0=static)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_idle_c3_floor_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gIdleC3FloorUs, 0,
           "Adaptive mode 3 v22.2 Battery CC6 floor (us, default 160, min 120)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_idle_hold_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gIdleHoldMs, 0,
           "Post-S0i3 grace hold (ms) keeping MachineIdle in C1 and deferring RSMU after wake");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_gpe_mask, CTLFLAG_RW | CTLFLAG_LOCKED, &gGpeMask, 0,
           "GPE0_EN wake bitmask to arm during Deep Idle halt (default 0x4800 = EC0 0x0B | LID 0x0E)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_gpe_only, CTLFLAG_RW | CTLFLAG_LOCKED, &gGpeOnly, 0,
           "1 restricts GPE0_EN strictly to gpe_mask during BSP halt (prevents XHC USB dongle/BT spurious wakes)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_gpe_clear, CTLFLAG_RW | CTLFLAG_LOCKED, &gGpeClear, 0,
           "1 clears wantGpe bits in GPE0_STS before enabling GPE0_EN in BSP halt");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_gpio_wake, CTLFLAG_RW | CTLFLAG_LOCKED, &gGpioWake, 0,
           "GPIO wake bitmask: 1=arm IntEn|IntMask|WakeS0i3, 2=Edge ActiveLow, 4=unmask IOAPIC IRQ7");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_gpio_pin, CTLFLAG_RW | CTLFLAG_LOCKED, &gGpioPin, 0,
           "Primary FCH GPIO pin index to arm during Deep Idle halt");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_gpio_pin2, CTLFLAG_RW | CTLFLAG_LOCKED, &gGpioPin2, 0,
           "Optional secondary FCH GPIO pin index (-1 disabled)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_ec_drain, CTLFLAG_RW | CTLFLAG_LOCKED, &gEcDrain, 0,
           "1 drains pending EC 0x66 SCI_EVT before BSP halt");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_ec_mods, CTLFLAG_RW | CTLFLAG_LOCKED, &gEcMods, 0,
           "Direct ERAX 0xFE0B0400 MMIO Modern Standby handshake (skips WCAM): bit0=wake OSFG=1, bit1=MODS 0x81/0x80, bit2=S0I3 1/0, bit3=early onWake");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_oshint, CTLFLAG_RW | CTLFLAG_LOCKED, &gOsHint, 0,
           "Send AMD Phoenix PMC OS_HINT=1/0 across Deep Idle (Stage 4)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_hpetfix, CTLFLAG_RW | CTLFLAG_LOCKED, &gHpetFix, 0,
           "Clear stopped HPET standing comparator matches before Deep Idle (Stage 4)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_d3hot, CTLFLAG_RW | CTLFLAG_LOCKED, &gD3Hot, 0,
           "D3hot bitmask: 0x1=driverless 0x2=GP18/19 0x4=GPP1 0x8=PSP 0x10=VGA(NSR) 0x20=GP17 0x40=WLAN+GPP6 0x80=VGA(force) 0x100=any-D0-ep");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_lps0, CTLFLAG_RW | CTLFLAG_LOCKED, &gLps0, 0,
           "Call AMD Phoenix ACPI EC0.ECS3(5/6) Modern Standby EC handshake on Deep Idle");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_pc6_en, CTLFLAG_RW | CTLFLAG_LOCKED, &gPc6En, 0,
           "Ensure AMD MSR 0xC0010292 bit 32 (PC6En) is set before CC6 halt");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_acpi_ps3, CTLFLAG_RW | CTLFLAG_LOCKED, &gAcpiPs3, 0,
           "ACPI _PS3/_PS0 sleep bitmask: 0x1=AZAL 0x2=I2CA 0x4=HDAU 0x8=XHC0 0x10=XHC1 0x20=XHC3 0x40=XHC4 0x80=NVME");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_aspm_l12, CTLFLAG_RW | CTLFLAG_LOCKED, &gAspmL12, 0,
           "Enable PCIe ASPM L1 + L1.1/L1.2 on 0:1.2/1:0.0 & 0:2.2/2:0.0 across sleep (0=off, 1=sleep)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_test_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &gTestMs, 0,
           "Dry-run self-wake timeout in ms (>0 exits BSP halt automatically via TSC)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_trace_cmos, CTLFLAG_RW | CTLFLAG_LOCKED, &gTraceCmos, 0,
           "CMOS byte index (0x38..0xFF, 0=off) for single-CPU IF=0 quiesce/halt/active milestone trace");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_trace_awake, CTLFLAG_RW | CTLFLAG_LOCKED, &gTraceAwake, 0,
           "0=no awake multi-core CMOS 0x70/0x71 writes (AppleRTC race-free default), 1=enable awake black-box trace");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_rsmu_auto, CTLFLAG_RW | CTLFLAG_LOCKED, &gRsmuAuto, 0,
           "Auto-apply AMD Phoenix ALIB RSMU battery profile on boot while preserving pristine BIOS AC SMU state (0=off, 1=on)");

#define S0IX_RO(name, field, desc) \
    SYSCTL_INT(_debug, OID_AUTO, name, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gSt.field, 0, desc)

S0IX_RO(ninpia_s0ix_ready,            ready,            "1 if pmKextRegister succeeded");
S0IX_RO(ninpia_s0ix_prev_trace,       prevTrace,        "CMOS trace byte read at boot");
S0IX_RO(ninpia_s0ix_prev_aux,         prevAux,          "CMOS aux byte (idx-1) read at boot");
S0IX_RO(ninpia_s0ix_prev_s0i3,        prevS0i3,         "CMOS S0i3 outcome flags (idx-2) read at boot (bit0=s0i3,bit3=vdd0,bit7=valid)");
S0IX_RO(ninpia_s0ix_prev_imlo,        prevImLo,         "CMOS idlemask_q low byte (idx-3) read at boot");
S0IX_RO(ninpia_s0ix_prev_bringup,     prevBringup,      "CMOS NinpiaKMD wake byte (0x7B) read at boot");
S0IX_RO(ninpia_s0ix_prev_pmrd,        prevPmrd,         "CMOS PMRD sleep/wake phase bitmask (0x75) read at boot");
S0IX_RO(ninpia_s0ix_prev_pmcap,       prevPmCap,        "CMOS PMRD last capability change byte (0x74) read at boot");
S0IX_RO(ninpia_s0ix_ec_ready,         ecReady,          "1 if ACPI EC0 with ECS3 method found");
S0IX_RO(ninpia_s0ix_ec_rc,            ecRc,             "Last EC0.ECS3(5/6) status (hi16=wake,lo16=sleep)");
S0IX_RO(ninpia_s0ix_acpi_found,       acpiFound,        "Bitmask of discovered ACPI _PS3 devices");
S0IX_RO(ninpia_s0ix_boot_cpu_num,     bootCpuNum,       "GetLCPU(0)->cpu_num at boot");
S0IX_RO(ninpia_s0ix_x2apic,           isX2Apic,         "1 if CPU is in x2APIC mode");
S0IX_RO(ninpia_s0ix_cbase,            cStateBase,       "AMD CStateBaseAddr MSR 0xC0010073");
S0IX_RO(ninpia_s0ix_cstate_cfg,       cStateCfg,        "AMD CStateCfg MSR 0xC0010296 (low 32 bits)");
S0IX_RO(ninpia_s0ix_msr_pm_misc_lo,   msrPmMiscLo,      "AMD PwrMgmtMisc MSR 0xC0010292 low 32 bits");
S0IX_RO(ninpia_s0ix_msr_pm_misc_hi,   msrPmMiscHi,      "AMD PwrMgmtMisc MSR 0xC0010292 high 32 bits (bit0=PC6En)");
S0IX_RO(ninpia_s0ix_msr_hwcr,         msrHwcrLo,        "AMD HWCR MSR 0xC0010015 low 32 bits");
S0IX_RO(ninpia_s0ix_msr_hwcr_hi,      msrHwcrHi,        "AMD HWCR MSR 0xC0010015 high 32 bits");
S0IX_RO(ninpia_s0ix_lapic_lvt_q,      lapicLvtQ,        "LAPIC LVT Timer (0x320) at quiesce (bit16=masked)");
S0IX_RO(ninpia_s0ix_vga_pmcsr,        vgaPmcsr,         "3:0.0 VGA PMCSR at boot (bit3=No_Soft_Reset)");
S0IX_RO(ninpia_s0ix_bus4_fn1,         bus4Fn1Id,        "Raw PCI CF8/CFC VID:DID at 04:00.1 (IPU)");
S0IX_RO(ninpia_s0ix_sleeps,           sleepCount,       "Deep Idle sleep cycles");
S0IX_RO(ninpia_s0ix_last_sleep_type,  lastSleepType,    "Last IOPMSystemSleepType");
S0IX_RO(ninpia_s0ix_bsp_halts,        bspHalts,         "BSP Deep Idle halt count");
S0IX_RO(ninpia_s0ix_ap_halts,         apHalts,          "AP halt count");
S0IX_RO(ninpia_s0ix_ap_wakes,         apWakes,          "AP fast-wake count");
S0IX_RO(ninpia_s0ix_ap_loops,         apLoops,          "Total AP halt loop iterations during last sleep");
S0IX_RO(ninpia_s0ix_last_ms,          lastHaltMs,       "Last BSP halt duration (ms)");
S0IX_RO(ninpia_s0ix_last_loops,       lastHaltLoops,    "Last BSP halt loop iterations");
S0IX_RO(ninpia_s0ix_total_ms,         totalHaltMs,      "Total BSP halt duration (ms)");
S0IX_RO(ninpia_s0ix_pm1_en_before,    pm1EnBefore,      "PM1_EN at quiesce");
S0IX_RO(ninpia_s0ix_pm1_sts_wake,     pm1StsWake,       "PM1_STS right after halt");
S0IX_RO(ninpia_s0ix_gpe0_en_boot,     gpe0EnBoot,       "GPE0_EN (32-bit) at boot while awake");
S0IX_RO(ninpia_s0ix_gpe0_en_before,   gpe0EnBefore,     "GPE0_EN (32-bit) at quiesce");
S0IX_RO(ninpia_s0ix_gpe0_sts_wake,    gpe0StsWake,      "GPE0_STS (32-bit) right after halt");
S0IX_RO(ninpia_s0ix_pmc_ready,        pmcReady,         "1 if AMD Phoenix PMC MMIO mapped");
S0IX_RO(ninpia_s0ix_pmc_smu_ver,      pmcSmuVer,        "AMD PMC SMU version (packed)");
S0IX_RO(ninpia_s0ix_pmc_idlemask_boot,pmcIdleMaskBoot,  "PMC scratch 0xD14 idlemask at boot");
S0IX_RO(ninpia_s0ix_pmc_idlemask_slp, pmcIdleMaskSleep, "PMC scratch 0xD14 idlemask at sleep");
S0IX_RO(ninpia_s0ix_pmc_idlemask_q,   pmcIdleMaskQuiesce,"PMC scratch 0xD14 idlemask at quiesce");
S0IX_RO(ninpia_s0ix_pmc_idlemask_act, pmcIdleMaskActive,"PMC scratch 0xD14 idlemask at active (first wake)");
S0IX_RO(ninpia_s0ix_pmc_scr1_boot,    pmcScr1Boot,      "MP1_EXT_SCRATCH1 (0xD04) at boot");
S0IX_RO(ninpia_s0ix_pmc_scr1_slp,     pmcScr1Sleep,     "MP1_EXT_SCRATCH1 (0xD04) at sleep");
S0IX_RO(ninpia_s0ix_pmc_scr1_q,       pmcScr1Quiesce,   "MP1_EXT_SCRATCH1 (0xD04) at quiesce");
S0IX_RO(ninpia_s0ix_pmc_scr1_act,     pmcScr1Active,    "MP1_EXT_SCRATCH1 (0xD04) at active");
S0IX_RO(ninpia_s0ix_pmc_scr4_boot,    pmcScr4Boot,      "MP1_EXT_SCRATCH4 (0xD10) at boot");
S0IX_RO(ninpia_s0ix_pmc_scr4_q,       pmcScr4Quiesce,   "MP1_EXT_SCRATCH4 (0xD10) at quiesce");
S0IX_RO(ninpia_s0ix_pmc_scr4_act,     pmcScr4Active,    "MP1_EXT_SCRATCH4 (0xD10) at active");
S0IX_RO(ninpia_s0ix_pmc_active_ips,   pmcActiveIps,     "SMU_MSG_GET_SUP_CONSTRAINTS bitmask");
S0IX_RO(ninpia_s0ix_pmc_oshint_err,   pmcOsHintErr,     "Last PMC OS_HINT status (0=ok)");
S0IX_RO(ninpia_s0ix_s0i3_status,      s0i3Status,       "smu_metrics.s0i3_last_entry_status");
S0IX_RO(ninpia_s0ix_s0i3_hints,       s0i3HintCount,    "smu_metrics.hint_count");
S0IX_RO(ninpia_s0ix_s0i3_last_us,     s0i3LastUs,       "smu_metrics.timein_s0i3_lastcapture (us)");
S0IX_RO(ninpia_s0ix_s0i3_last_ms,     s0i3LastMs,       "smu_metrics.timein_s0i3_lastcapture (ms, no 35.8-min wrap)");
S0IX_RO(ninpia_s0ix_s0i3_total_us,    s0i3TotalUs,      "smu_metrics.timein_s0i3_totaltime (us)");
S0IX_RO(ninpia_s0ix_fch_s0i3_us,      fchS0i3Us,        "FCH 0xFED81100 S0i3 residency (us)");
S0IX_RO(ninpia_s0ix_swdrips_last_us,  swDripsLastUs,    "smu_metrics.timein_swdrips_lastcapture (us)");
S0IX_RO(ninpia_s0ix_hpet_fixes,       hpetFixCount,     "HPET standing comparators cleared");
S0IX_RO(ninpia_s0ix_d3hot_count,      d3HotCount,       "PCIe devices placed in D3hot");
S0IX_RO(ninpia_s0ix_vga_restored,     vgaRestored,      "Count of S0i3 wakes where 3:0.0/0:8.1 PCI config was reset and restored");
S0IX_RO(ninpia_s0ix_rtc_blocked,      rtcBlocked,       "Count of BSP Deep Idle halts with RTC wake blocked");
S0IX_RO(ninpia_s0ix_lid_reopen_aborts,lidReopenAborts,  "Count of BSP S0i3 halts aborted because clamshell lid reopened during sleep commit");

SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            gLastSummary, 0, statSysctl, "A", "Last sleep/wake summary");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_blockers, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            gLastBlockers, 0, statSysctl, "A", "Last S0i3 per-IP blocker times");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_pci_d0, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            gLastPciD0, 0, statSysctl, "A", "PCI devices in D0 at onSleep()");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_raw_metrics, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            gLastRawMetrics, 0, statSysctl, "A", "Raw smu_metrics header and all non-zero [0..31]");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_pmc_live, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, pmcLiveSysctl, "A", "Live MP1_EXT_SCRATCH5/1/4 readout");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_pcie_aspm, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, pcieAspmSysctl, "A", "Live PCIe ASPM L1/L1SS/LTR state on L1SS-capable links");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_acpi_rc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            gLastAcpiRc, 0, statSysctl, "A", "Last ACPI _PS3/_PS0 pulse or sleep evaluation result");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_ps3_pulse, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, ps3PulseSysctl, "I", "Write bitmask to live-pulse ACPI _PS3 (+0x100=hold, +0x200=_PS0 only, +0x400=ASPM L1.2 on, +0x800=ASPM restore)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_fch_scimap, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, fchSciMapSysctl, "A", "Live FCH::SMI::SciMap[0..63] and FCH::PM[0x60..0x7F] readout");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_gpio_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, gpioDiagSysctl, "A", "Live AMDI0030 FCH GPIO 0xFED81500 and post-wake pin status snapshot");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_ioapic_wake, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, ioapicWakeSysctl, "A", "Live IOAPIC IRQ7/9, PM1/GPE0, and EC 0x66 wake diagnostics");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_ec_ram, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, ecRamSysctl, "A", "Live DSDT ERAX 0xFE0B0400 EC RAM fields and sleep/wake snapshots");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_ec_dump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, ecDumpSysctl, "A", "Live 256-byte hex dump of DSDT ERAX 0xFE0B0400 EC RAM");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_rsmu_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, rsmuStatSysctl, "A", "AMD Phoenix MP1 RSMU (0x03B10528) boot/live/last status via PCI 0:0:0 SMN");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_rsmu_send, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, rsmuSendSysctl, "A", "Send bounded RSMU cmd ('<msg> [arg0] [arg1]') or read SMN ('smn <addr>')");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_idle_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, idleStatSysctl, "A", "Runtime MachineIdle C1/C2/C3 entry counters");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_clpc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, clpcModeSysctl, "I", "NinpiaCLPC mode: 0=off, 1=telemetry(no WRMSR), 2=active per-core HW CPPC (-1=reset counters)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_clpc_ac, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, clpcAcSysctl, "I", "NinpiaCLPC power profile: 0=Battery, 1=AC");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_choose_cpu, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, chooseModeSysctl, "I", "NinpiaCLPC pmChooseCPU mode: 0=off, 1=telemetry(dry-run), 2=active preferred-core+SMT steering");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_choose_margin, CTLFLAG_RW | CTLFLAG_LOCKED, &gChooseMargin, 0,
           "NinpiaCLPC pmChooseCPU cache-warmth margin on preferredCPU highest perf (0..64, default 12)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_choose_pack, CTLFLAG_RW | CTLFLAG_LOCKED, &gChoosePack, 0,
           "NinpiaCLPC v22.3 Battery CC6-aware core packing in pmChooseCPU (0=off, 1=prefer shallow-idle clean core)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_choose_bg_smt, CTLFLAG_RW | CTLFLAG_LOCKED, &gChooseBgSmt, 0,
           "NinpiaCLPC v22.4 Battery BG/UTIL SMT packing onto awake non-RT/FG core when all clean cores are in CC6 (0=off, 1=on)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_ecore_cnt, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, ecoreCntSysctl, "I",
            "NinpiaCLPC v22.7 Battery Virtual E-Core cluster physical core count (0=off, 1=7P+1E, 2=6P+2E, max half phys cores)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_ui_fast_pids, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, uiFastPidsSysctl, "A",
            "NinpiaCLPC lock-free UI-fast PID list (comma-separated, max 8; promotes BG/UTIL icon & QuickLook daemons to FG)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_ecore_max_perf, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.ecore_max_perf, 0,
           "NinpiaCLPC v22.7 Battery Virtual E-Core BG/UTIL max_perf ceiling (0=use nominal/bg_cap, >0 clamped to [lnl,nominal])");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_down_hold_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcDownHoldUs, 0,
           "NinpiaCLPC v22.3 asymmetric down-EPP WRMSR hold window in us (0=off, default 1500; RT/FG up-boost is always 0 us)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_bg_up_hold_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcBgUpHoldUs, 0,
           "NinpiaCLPC v22.10 non-RT/non-FG up-bounce WRMSR hold window in us (0=off, default 500; RT/FG always bypass)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_rt_cstate, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcRtCstate, 0,
           "NinpiaCLPC RT idle guard: 0=off, 1=per-CPU RT->C2(<2ms), 2=per-CPU RT->C1(<2ms), 3=global RT->C2");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_bg_cap, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.bg_cap_mode, 0,
           "NinpiaCLPC BG max_perf nominal cap: 0=off, 1=Batt BG, 2=AC+Batt BG, 3=Batt BG+UTIL");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_use_task_qos, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.use_task_qos, 0,
           "NinpiaCLPC NORMAL QoS resolver: 0=thread_qos, 1=thread_qos w/ task_qos fallback, 2=XCPM max rank");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_rt_ac, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_rt_ac, 0, "NinpiaCLPC AC EPP for REAL_TIME");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_fg_ac, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_fg_ac, 0, "NinpiaCLPC AC EPP for FG (UI/UI-Init)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_norm_ac, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_norm_ac, 0, "NinpiaCLPC AC EPP for NORMAL");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_util_ac, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_util_ac, 0, "NinpiaCLPC AC EPP for UTILITY");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_bg_ac, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_bg_ac, 0, "NinpiaCLPC AC EPP for BACKGROUND");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_rt_dc, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_rt_dc, 0, "NinpiaCLPC Battery EPP for REAL_TIME");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_fg_dc, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_fg_dc, 0, "NinpiaCLPC Battery EPP for FG (UI/UI-Init)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_norm_dc, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_norm_dc, 0, "NinpiaCLPC Battery EPP for NORMAL");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_util_dc, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_util_dc, 0, "NinpiaCLPC Battery EPP for UTILITY");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_epp_bg_dc, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.epp_bg_dc, 0, "NinpiaCLPC Battery EPP for BACKGROUND");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_idle_epp_ac, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.idle_epp_ac, 0, "NinpiaCLPC AC idle EPP (-1=skip WRMSR, 0..255)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_idle_epp_dc, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.idle_epp_dc, 0, "NinpiaCLPC Battery idle EPP (-1=skip WRMSR, 0..255)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_dc_max_fg, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.dc_max_perf_fg, 0, "NinpiaCLPC v22.6 Battery FG max_perf ceiling (0=uncapped highest, >0 clamped to [nominal,highest]; Battery FG always uses min=lowest)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_dc_max_norm, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcProf.dc_max_perf_norm, 0, "NinpiaCLPC v22.6 Battery NORM max_perf ceiling (0=uncapped highest, >0 clamped to [nominal,highest])");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_offcore, CTLFLAG_RW | CTLFLAG_LOCKED, const_cast<int *>(&gOffCoreMode), 0, "NinpiaCLPC v22.2 pmThreadGoingOffCore (+0xE0) mode (0=off, 1=on)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_therm_en, CTLFLAG_RW | CTLFLAG_LOCKED, &gClpcThermEn, 0, "NinpiaCLPC v22.2 thermal & sustained Battery duty closed-loop (0=off, 1=on)");
SYSCTL_INT(_debug, OID_AUTO, ninpia_s0ix_clpc_therm_c, CTLFLAG_RW | CTLFLAG_LOCKED, const_cast<int *>(&gClpcThermTempC), 0, "NinpiaCLPC v22.2 live SoC/APU temperature in degC (pushed by ninpiappcd, 0=disabled)");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_s0ix_clpc_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, clpcStatSysctl, "A", "NinpiaCLPC per-core urgency/QoS scheduling telemetry and live EPP snapshot");

static struct sysctl_oid *const kOids[] = {
    &sysctl__debug_ninpia_s0ix_cstate, &sysctl__debug_ninpia_s0ix_pwrbtn, &sysctl__debug_ninpia_s0ix_no_rtc_wake,
    &sysctl__debug_ninpia_s0ix_idle_cstate, &sysctl__debug_ninpia_s0ix_idle_c3_min_us, &sysctl__debug_ninpia_s0ix_idle_adapt_c3, &sysctl__debug_ninpia_s0ix_idle_c3_floor_us, &sysctl__debug_ninpia_s0ix_idle_hold_ms, &sysctl__debug_ninpia_s0ix_gpe_mask,
    &sysctl__debug_ninpia_s0ix_gpe_only, &sysctl__debug_ninpia_s0ix_gpe_clear,
    &sysctl__debug_ninpia_s0ix_gpio_wake, &sysctl__debug_ninpia_s0ix_gpio_pin, &sysctl__debug_ninpia_s0ix_gpio_pin2,
    &sysctl__debug_ninpia_s0ix_ec_drain, &sysctl__debug_ninpia_s0ix_ec_mods,
    &sysctl__debug_ninpia_s0ix_oshint, &sysctl__debug_ninpia_s0ix_hpetfix, &sysctl__debug_ninpia_s0ix_d3hot,
    &sysctl__debug_ninpia_s0ix_lps0, &sysctl__debug_ninpia_s0ix_pc6_en,
    &sysctl__debug_ninpia_s0ix_acpi_ps3, &sysctl__debug_ninpia_s0ix_aspm_l12,
    &sysctl__debug_ninpia_s0ix_test_ms, &sysctl__debug_ninpia_s0ix_trace_cmos, &sysctl__debug_ninpia_s0ix_trace_awake, &sysctl__debug_ninpia_s0ix_rsmu_auto,
    &sysctl__debug_ninpia_s0ix_ready, &sysctl__debug_ninpia_s0ix_prev_trace, &sysctl__debug_ninpia_s0ix_prev_aux,
    &sysctl__debug_ninpia_s0ix_prev_s0i3, &sysctl__debug_ninpia_s0ix_prev_imlo, &sysctl__debug_ninpia_s0ix_prev_bringup,
    &sysctl__debug_ninpia_s0ix_prev_pmrd, &sysctl__debug_ninpia_s0ix_prev_pmcap,
    &sysctl__debug_ninpia_s0ix_ec_ready, &sysctl__debug_ninpia_s0ix_ec_rc, &sysctl__debug_ninpia_s0ix_acpi_found,
    &sysctl__debug_ninpia_s0ix_boot_cpu_num, &sysctl__debug_ninpia_s0ix_x2apic, &sysctl__debug_ninpia_s0ix_cbase,
    &sysctl__debug_ninpia_s0ix_cstate_cfg, &sysctl__debug_ninpia_s0ix_msr_pm_misc_lo, &sysctl__debug_ninpia_s0ix_msr_pm_misc_hi,
    &sysctl__debug_ninpia_s0ix_msr_hwcr, &sysctl__debug_ninpia_s0ix_msr_hwcr_hi, &sysctl__debug_ninpia_s0ix_lapic_lvt_q,
    &sysctl__debug_ninpia_s0ix_vga_pmcsr, &sysctl__debug_ninpia_s0ix_bus4_fn1,
    &sysctl__debug_ninpia_s0ix_sleeps, &sysctl__debug_ninpia_s0ix_last_sleep_type,
    &sysctl__debug_ninpia_s0ix_bsp_halts, &sysctl__debug_ninpia_s0ix_ap_halts, &sysctl__debug_ninpia_s0ix_ap_wakes,
    &sysctl__debug_ninpia_s0ix_ap_loops,
    &sysctl__debug_ninpia_s0ix_last_ms, &sysctl__debug_ninpia_s0ix_last_loops, &sysctl__debug_ninpia_s0ix_total_ms,
    &sysctl__debug_ninpia_s0ix_pm1_en_before, &sysctl__debug_ninpia_s0ix_pm1_sts_wake,
    &sysctl__debug_ninpia_s0ix_gpe0_en_boot, &sysctl__debug_ninpia_s0ix_gpe0_en_before, &sysctl__debug_ninpia_s0ix_gpe0_sts_wake,
    &sysctl__debug_ninpia_s0ix_pmc_ready, &sysctl__debug_ninpia_s0ix_pmc_smu_ver,
    &sysctl__debug_ninpia_s0ix_pmc_idlemask_boot, &sysctl__debug_ninpia_s0ix_pmc_idlemask_slp,
    &sysctl__debug_ninpia_s0ix_pmc_idlemask_q, &sysctl__debug_ninpia_s0ix_pmc_idlemask_act,
    &sysctl__debug_ninpia_s0ix_pmc_scr1_boot, &sysctl__debug_ninpia_s0ix_pmc_scr1_slp,
    &sysctl__debug_ninpia_s0ix_pmc_scr1_q, &sysctl__debug_ninpia_s0ix_pmc_scr1_act,
    &sysctl__debug_ninpia_s0ix_pmc_scr4_boot, &sysctl__debug_ninpia_s0ix_pmc_scr4_q, &sysctl__debug_ninpia_s0ix_pmc_scr4_act,
    &sysctl__debug_ninpia_s0ix_pmc_active_ips, &sysctl__debug_ninpia_s0ix_pmc_oshint_err,
    &sysctl__debug_ninpia_s0ix_s0i3_status, &sysctl__debug_ninpia_s0ix_s0i3_hints,
    &sysctl__debug_ninpia_s0ix_s0i3_last_us, &sysctl__debug_ninpia_s0ix_s0i3_last_ms, &sysctl__debug_ninpia_s0ix_s0i3_total_us, &sysctl__debug_ninpia_s0ix_fch_s0i3_us,
    &sysctl__debug_ninpia_s0ix_swdrips_last_us, &sysctl__debug_ninpia_s0ix_hpet_fixes, &sysctl__debug_ninpia_s0ix_d3hot_count,
    &sysctl__debug_ninpia_s0ix_vga_restored, &sysctl__debug_ninpia_s0ix_rtc_blocked, &sysctl__debug_ninpia_s0ix_lid_reopen_aborts,
    &sysctl__debug_ninpia_s0ix_stat, &sysctl__debug_ninpia_s0ix_blockers, &sysctl__debug_ninpia_s0ix_pci_d0,
    &sysctl__debug_ninpia_s0ix_raw_metrics, &sysctl__debug_ninpia_s0ix_pmc_live, &sysctl__debug_ninpia_s0ix_pcie_aspm,
    &sysctl__debug_ninpia_s0ix_acpi_rc, &sysctl__debug_ninpia_s0ix_ps3_pulse,
    &sysctl__debug_ninpia_s0ix_fch_scimap, &sysctl__debug_ninpia_s0ix_gpio_diag, &sysctl__debug_ninpia_s0ix_ioapic_wake,
    &sysctl__debug_ninpia_s0ix_ec_ram, &sysctl__debug_ninpia_s0ix_ec_dump,
    &sysctl__debug_ninpia_s0ix_rsmu_stat, &sysctl__debug_ninpia_s0ix_rsmu_send,
    &sysctl__debug_ninpia_s0ix_idle_stat,
    &sysctl__debug_ninpia_s0ix_clpc, &sysctl__debug_ninpia_s0ix_clpc_ac,
    &sysctl__debug_ninpia_s0ix_choose_cpu, &sysctl__debug_ninpia_s0ix_choose_margin,
    &sysctl__debug_ninpia_s0ix_choose_pack, &sysctl__debug_ninpia_s0ix_choose_bg_smt,
    &sysctl__debug_ninpia_s0ix_ecore_cnt, &sysctl__debug_ninpia_s0ix_ui_fast_pids, &sysctl__debug_ninpia_s0ix_ecore_max_perf, &sysctl__debug_ninpia_s0ix_clpc_down_hold_us, &sysctl__debug_ninpia_s0ix_clpc_bg_up_hold_us,
    &sysctl__debug_ninpia_s0ix_clpc_rt_cstate, &sysctl__debug_ninpia_s0ix_clpc_bg_cap, &sysctl__debug_ninpia_s0ix_clpc_use_task_qos,
    &sysctl__debug_ninpia_s0ix_clpc_epp_rt_ac, &sysctl__debug_ninpia_s0ix_clpc_epp_fg_ac, &sysctl__debug_ninpia_s0ix_clpc_epp_norm_ac,
    &sysctl__debug_ninpia_s0ix_clpc_epp_util_ac, &sysctl__debug_ninpia_s0ix_clpc_epp_bg_ac,
    &sysctl__debug_ninpia_s0ix_clpc_epp_rt_dc, &sysctl__debug_ninpia_s0ix_clpc_epp_fg_dc, &sysctl__debug_ninpia_s0ix_clpc_epp_norm_dc,
    &sysctl__debug_ninpia_s0ix_clpc_epp_util_dc, &sysctl__debug_ninpia_s0ix_clpc_epp_bg_dc,
    &sysctl__debug_ninpia_s0ix_clpc_idle_epp_ac, &sysctl__debug_ninpia_s0ix_clpc_idle_epp_dc,
    &sysctl__debug_ninpia_s0ix_clpc_dc_max_fg, &sysctl__debug_ninpia_s0ix_clpc_dc_max_norm,
    &sysctl__debug_ninpia_s0ix_offcore, &sysctl__debug_ninpia_s0ix_clpc_therm_en, &sysctl__debug_ninpia_s0ix_clpc_therm_c,
    &sysctl__debug_ninpia_s0ix_clpc_stat,
};

} // namespace

// ---------------------------------------------------------------------------
// IOService driver
// ---------------------------------------------------------------------------

class NinpiaS0ix : public IOService {
    OSDeclareDefaultStructors(NinpiaS0ix)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long ordinal, IOService *whichDevice) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override;
    void formatPcieAspm(char *out, size_t cap);
    void runPs3Pulse(uint32_t mask);
    void formatRsmuStat(char *out, size_t cap);
    int  rsmuSend(uint32_t msg, uint32_t arg0, uint32_t arg1, uint32_t *outResp, uint32_t *outArg0);
    int  applyRsmuProfile(int mode); // 0=auto from ERAX, 1=AC 54W, 2=DC 28W
    uint32_t smnPeek(uint32_t addr);

private:
    thread_call_t lateCall{nullptr};
    thread_call_t earlyRsmuCall{nullptr};
    thread_call_t wakeProbe100ms{nullptr};
    thread_call_t ecRestoreCall{nullptr};
    thread_call_t idleHoldCall{nullptr};
    IONotifier *pmInterest{nullptr};
    uint32_t wakeHbGen{0};
    bool sysctlsRegistered{false};
    bool pmJoined{false};
    bool ecS0i3Entered{false};
    bool ecModsArmed{false};
    bool ecS0i3Armed{false};
    bool ecRestoreNeedMods{false};
    bool ecRestoreNeedS0i3{false};
    bool ecRestoreNeedOsfg{false};
    bool ecRestoredEarly{false};
    bool sawDeepIdleSleep{false};
    uint32_t acpiPs3Entered{0};
    IOACPIPlatformDevice *ecDev{nullptr};
    static constexpr uint32_t kNumAcpiDevs = 8;
    IOACPIPlatformDevice *acpiDevs[kNumAcpiDevs]{}; // 0=AZAL 1=I2CA 2=HDAU 3=XHC0 4=XHC1 5=XHC3 6=XHC4 7=NVME

    // Quiesce/Active temporary state (IF=0)
    bool pwrBtnArmed{false};
    uint32_t gpeAddedMask{0};
    bool inDeepIdle{false};
    bool osHintSent{false};
    bool aspmActive{false};
    bool rsmuBootChecked{false};
    volatile uint32_t pulseBusy{0};
    volatile uint32_t rsmuProfBusy{0};

    // AMD Phoenix PMC MMIO, FCH SSC (0xFED81100), & SMU metrics DRAM mapping
    IOPCIDevice *rootPciDev{nullptr};
    IOMemoryMap *pmcMap{nullptr};
    volatile uint32_t *pmcReg{nullptr};
    IOMemoryMap *fchMap{nullptr};
    volatile uint32_t *fchReg{nullptr};
    IOMemoryMap *metricsMap{nullptr};
    volatile const uint8_t *metricsVirt{nullptr};
    IOLock *pmcLock{nullptr};

    // HPET MMIO mapping (0xFED00000) & xAPIC MMIO fallback
    IOMemoryMap *hpetMap{nullptr};
    volatile uint32_t *hpetReg{nullptr};
    IOMemoryMap *lapicMap{nullptr};
    IOMemoryMap *fchSmiMap{nullptr};
    IOMemoryMap *fchGpioMap{nullptr};
    IOMemoryMap *ioapicMap{nullptr};
    IOMemoryMap *ecRamMap{nullptr};

    // Cached PCIe endpoints & bridges for D0 diagnostics, ASPM/L1SS, & opt-in graduated D3hot
    struct PciSlot {
        IOPCIDevice *dev;
        uint8_t bus, devNum, fn, pmCap;
        uint8_t pcieCap, msiCap, msixCap;
        uint16_t l1ssCap, ltrCap;
        uint16_t vid, did;
        uint8_t d3Bit;      // bitmask in debug.ninpia_s0ix_d3hot (0 = never touch)
        bool isBridge;
        bool requireNsr;    // require PMCSR.No_Soft_Reset (bit 3) before D3hot (unless 0x80)
        bool d3Set;
        bool aspmSaved;
        bool vgaSnapSaved;
        uint16_t savedCmd;
        uint32_t savedHdr[16];
        uint16_t savedDevCtl, savedLnkCtl, savedDevCtl2;
        uint32_t savedMsi[6];
        uint16_t savedMsixCtrl;
        uint16_t aspmOrigLnkCtl;
        uint32_t aspmOrigL1ssCtl1;
    };
    static constexpr uint32_t kMaxPci = 48;
    PciSlot pciList[kMaxPci]{};
    uint32_t pciCount{0};

    static void lateInit(thread_call_param_t self, thread_call_param_t);
    static void earlyRsmuInit(thread_call_param_t self, thread_call_param_t attempt);
    static void onWakeProbeTimer(thread_call_param_t self, thread_call_param_t tag);
    static void onEcRestoreTimer(thread_call_param_t self, thread_call_param_t);
    static void onIdleHoldExpire(thread_call_param_t self, thread_call_param_t);
    static IOReturn onPmInterest(void *target, void *refCon, UInt32 messageType,
                                 IOService *provider, void *messageArgument, vm_size_t argSize);
    void armWakeProbes();
    bool ensureRootPciAndEcRam();
    void probeApicAndCState();
    void probeAcpiFadtPorts();
    void probeAcpiEc();
    void probeAcpiPowerDevs();
    void evalAcpiPs3(uint32_t mask, bool toPs3);
    void probePci();
    void vgaSavePci();
    void vgaRestorePciIfReset();
    void aspmSleep();
    void aspmWake();
    void pciSleep();
    void pciWake();
    void probePmc();
    void probeHpet();
    void hpetClearMatches();
    int pmcSendCmd(uint32_t arg, uint32_t *dataOut, uint8_t msg, bool wantData);
    bool pmcSetupMetrics();
    void pmcReadMetrics();
    void onSleep();
    void onWake();
    void onQuiesce();
    void onActive();
};

OSDefineMetaClassAndStructors(NinpiaS0ix, IOService)

bool NinpiaS0ix::start(IOService *provider) {
    if (!IOService::start(provider))
        return false;

    uint32_t off = 0;
    if (PE_parse_boot_argn("-ninpias0ixoff", &off, sizeof(off))) {
        IOLog("NinpiaS0ix: disabled by -ninpias0ixoff\n");
        return false;
    }
    uint32_t noRsmu = 0;
    if (PE_parse_boot_argn("-ninpia_s0ix_no_rsmu", &noRsmu, sizeof(noRsmu))) {
        gRsmuAuto = 0;
        IOLog("NinpiaS0ix: boot RSMU auto-sync disabled by -ninpia_s0ix_no_rsmu\n");
    }
    uint32_t noIdle = 0;
    if (PE_parse_boot_argn("-ninpia_s0ix_no_idle", &noIdle, sizeof(noIdle))) {
        gNoIdle = 1;
        IOLog("NinpiaS0ix: runtime MachineIdle callback disabled by -ninpia_s0ix_no_idle\n");
    }
    uint32_t noClpc = 0;
    if (PE_parse_boot_argn("-ninpia_s0ix_no_clpc", &noClpc, sizeof(noClpc))) {
        gNoClpc = 1;
        gNoChoose = 1;
        __atomic_store_n(&gClpcMode, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gChooseMode, 0, __ATOMIC_RELEASE);
        IOLog("NinpiaS0ix: NinpiaCLPC urgency/RT/choose callbacks disabled by -ninpia_s0ix_no_clpc\n");
    }
    uint32_t noChoose = 0;
    if (PE_parse_boot_argn("-ninpia_s0ix_no_choose", &noChoose, sizeof(noChoose))) {
        gNoChoose = 1;
        __atomic_store_n(&gChooseMode, 0, __ATOMIC_RELEASE);
        IOLog("NinpiaS0ix: NinpiaCLPC pmChooseCPU callback disabled by -ninpia_s0ix_no_choose\n");
    }
    uint32_t noOffCore = 0;
    if (PE_parse_boot_argn("-ninpia_s0ix_no_offcore", &noOffCore, sizeof(noOffCore))) {
        gNoOffCore = 1;
        __atomic_store_n(&gOffCoreMode, 0, __ATOMIC_RELEASE);
        IOLog("NinpiaS0ix: NinpiaCLPC pmThreadGoingOffCore callback disabled by -ninpia_s0ix_no_offcore\n");
    }

    // Detect AMD MSR CPPC hardware capability (CPUID Fn8000_0008 EBX[27])
    {
        uint32_t r[4] = {};
        cpuidLeaf(0u, r);
        const bool isAmd = (r[1] == 0x68747541u && r[3] == 0x69746E65u && r[2] == 0x444D4163u);
        if (isAmd) {
            cpuidLeaf(0x80000000u, r);
            if (r[0] >= 0x80000008u) {
                cpuidLeaf(0x80000008u, r);
                gClpcSupported = static_cast<int>((r[1] >> 27) & 1u);
            }
        }
    }

    // Optional CMOS trace byte (default: read-only check of 0x74..0x7F; write only when gTraceCmos != 0)
    uint32_t traceArg = 0;
    if (PE_parse_boot_argn("ninpia_s0ix_trace", &traceArg, sizeof(traceArg)) && traceArg >= 0x3Bu && traceArg <= 0xFFu) {
        gTraceCmos = static_cast<int>(traceArg);
        gSt.prevTrace = static_cast<int>(cmosRead(static_cast<uint8_t>(traceArg)));
        gSt.prevAux   = static_cast<int>(cmosRead(static_cast<uint8_t>(traceArg - 1)));
        gSt.prevS0i3  = static_cast<int>(cmosRead(static_cast<uint8_t>(traceArg - 2)));
        gSt.prevImLo    = static_cast<int>(cmosRead(static_cast<uint8_t>(traceArg - 3)));
        gSt.prevBringup = static_cast<int>(cmosRead(0x7Bu));
        gSt.prevPmrd    = static_cast<int>(cmosRead(0x75u));
        gSt.prevPmCap   = static_cast<int>(cmosRead(0x74u));
        traceMarkSync(kTrBoot);
    } else {
        gSt.prevTrace   = static_cast<int>(cmosRead(0x7Fu));
        gSt.prevAux     = static_cast<int>(cmosRead(0x7Eu));
        gSt.prevS0i3    = static_cast<int>(cmosRead(0x7Du));
        gSt.prevImLo    = static_cast<int>(cmosRead(0x7Cu));
        gSt.prevBringup = static_cast<int>(cmosRead(0x7Bu));
        gSt.prevPmrd    = static_cast<int>(cmosRead(0x75u));
        gSt.prevPmCap   = static_cast<int>(cmosRead(0x74u));
    }

    bzero(gWake, sizeof(gWake));
    for (uint32_t i = 0; i < kMaxCpus; i++)
        gWake[i].flag = kWakeRunning;

    bzero(gClpc, sizeof(gClpc));
    for (uint32_t i = 0; i < kMaxCpus; i++)
        gClpc[i].lastReq = ~0ull;
    bzero(gChoose, sizeof(gChoose));

    pmcLock = IOLockAlloc();

    // Populate halt/wake/IPI callbacks, runtime MachineIdle (defaults to stock sti; hlt; cli C1
    // unless debug.ninpia_s0ix_idle_cstate > 0; -ninpia_s0ix_no_idle leaves MachineIdle = nullptr), and
    // NinpiaCLPC urgency/RT hooks (safe read-only telemetry mode=1 at boot; -ninpia_s0ix_no_clpc disables).
    bzero(&gPmDispatch, sizeof(gPmDispatch));
    bzero(&gXnuPm, sizeof(gXnuPm));
    if (!gNoIdle)
        gPmDispatch.MachineIdle = amdPmMachineIdle;
    gPmDispatch.pmCPUHalt     = amdPmCPUHalt;
    gPmDispatch.exitHalt      = amdPmExitHalt;
    gPmDispatch.exitHaltToOff = amdPmExitHaltToOff;
    gPmDispatch.pmIPIHandler  = amdPmIPIHandler;
    if (!gNoClpc) {
        gPmDispatch.pmThreadTellUrgency = amdPmThreadTellUrgency;
        gPmDispatch.pmActiveRTThreads   = amdPmActiveRTThreads;
        if (!gNoChoose)
            gPmDispatch.pmChooseCPU     = amdPmChooseCPU;
        if (!gNoOffCore)
            gPmDispatch.pmThreadGoingOffCore = amdPmThreadGoingOffCore;
    }

    pmKextRegister(PM_DISPATCH_VERSION, &gPmDispatch, &gXnuPm);
    if (gXnuPm.initComplete)
        gXnuPm.initComplete();
    gPmRegistered = true;
    gSt.ready = 1;

    // Register platform sleep/wake/quiesce/active actions
    setProperty("IOPlatformSleepAction",   static_cast<unsigned long long>(kActionPriority), 32);
    setProperty("IOPlatformWakeAction",    static_cast<unsigned long long>(kActionPriority), 32);
    setProperty("IOPlatformQuiesceAction", static_cast<unsigned long long>(kActionPriority), 32);
    setProperty("IOPlatformActiveAction",  static_cast<unsigned long long>(kActionPriority), 32);
    setProperty("NinpiaS0ixReady", kOSBooleanTrue);

    // Defer sysctl registration & PCI/MMIO probes by 15s (bootloader-injected kext starts before BSD),
    // but run early RSMU AC/DC power-profile init at +2.5s (before phxboot / kernelmanagerd boot burst).
    lateCall = thread_call_allocate(&NinpiaS0ix::lateInit, this);
    earlyRsmuCall = thread_call_allocate(&NinpiaS0ix::earlyRsmuInit, this);
    wakeProbe100ms = thread_call_allocate(&NinpiaS0ix::onWakeProbeTimer, this);
    ecRestoreCall = thread_call_allocate(&NinpiaS0ix::onEcRestoreTimer, this);
    idleHoldCall = thread_call_allocate(&NinpiaS0ix::onIdleHoldExpire, this);
    if (earlyRsmuCall) {
        uint64_t earlyDl = 0;
        clock_interval_to_deadline(2500, kMillisecondScale, &earlyDl);
        thread_call_enter1_delayed(earlyRsmuCall, reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(0)), earlyDl);
    }
    if (lateCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(5000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(lateCall, deadline);
    }

    gSelf = this;
    registerService();
    IOLog("NinpiaS0ix: registered pmKextRegister(v%u) for AMD Deep Idle (cstate=%d)\n",
          PM_DISPATCH_VERSION, gCStateMode);
    return true;
}

static bool cppcIsSleepHeld() {
    return gQuiesced || __atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE);
}

static void cppcPostApplySync() {
    if (gClpcSupported && !gNoClpc && !cppcIsSleepHeld())
        clpcRefreshAllCpus(false);
}

void NinpiaS0ix::lateInit(thread_call_param_t self, thread_call_param_t) {
    NinpiaS0ix *me = static_cast<NinpiaS0ix *>(self);

    // Calibrate TSC ticks per ms over 20 ms
    const uint64_t t0 = readTsc();
    uint64_t ns0 = 0, ns1 = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns0);
    IOSleep(20);
    const uint64_t t1 = readTsc();
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns1);
    if (ns1 > ns0 && t1 > t0) {
        const uint64_t elapsedUs = (ns1 - ns0) / 1000ull;
        if (elapsedUs > 0) {
            gTscPerMs = ((t1 - t0) * 1000ull) / elapsedUs;
            const uint64_t perUs = gTscPerMs / 1000ull;
            if (perUs >= 500ull && perUs <= 20000ull) {
                gTscPerUs = perUs;
                gTscUsRecip32 = (1ull << 32) / perUs;
            }
        }
    }

    if (gXnuPm.GetLCPU) {
        x86_lcpu_t *c0 = gXnuPm.GetLCPU(0);
        gSt.bootCpuNum = c0 ? static_cast<int>(c0->cpu_num) : -1;
    } else {
        gSt.bootCpuNum = -2;
    }

    me->probeAcpiFadtPorts();
    gSt.gpe0EnBoot = static_cast<int>(pioInl(gPortGpe0En));

    me->probeApicAndCState();
    me->probeAcpiEc();
    me->probeAcpiPowerDevs();
    me->probePci();
    me->probePmc();
    me->probeHpet();

    if (gEcRamReg != nullptr)
        __atomic_store_n(&gClpcAc, (gEcRamReg[0x80] & 0x01u) ? 1 : 0, __ATOMIC_RELEASE);
    if (gClpcSupported && !gNoClpc)
        clpcRefreshAllCpus(false);

    for (struct sysctl_oid *o : kOids)
        sysctl_register_oid(o);
    me->sysctlsRegistered = true;
    ninpia::cppc::startEngine(&cppcIsSleepHeld, &cppcPostApplySync);

    if (!me->pmInterest)
        me->pmInterest = registerPrioritySleepWakeInterest(&NinpiaS0ix::onPmInterest, me, nullptr);

    snprintf(gLastSummary, sizeof(gLastSummary),
             "ready=1 tsc_khz=%llu x2apic=%d cbase=0x%x pmc=%d idlemask=0x%x hpet=%d",
             static_cast<unsigned long long>(gTscPerMs),
             gIsX2Apic ? 1 : 0, static_cast<unsigned>(gCStateBase),
             gSt.pmcReady, static_cast<unsigned>(gSt.pmcIdleMaskBoot),
             me->hpetReg ? 1 : 0);
    IOLog("NinpiaS0ix: lateInit done (%s)\n", gLastSummary);
}

void NinpiaS0ix::probeApicAndCState() {
    const uint64_t apicBase = readMsr(0x1Bu);
    gIsX2Apic = (apicBase & (1ull << 10)) != 0;
    if (!gIsX2Apic) {
        const uint64_t phys = apicBase & 0xFFFFF000ull;
        if (phys) {
            if (IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, 0x1000u, kIODirectionInOut)) {
                lapicMap = md->map(kIOMapInhibitCache);
                md->release();
                if (lapicMap)
                    gLapicReg = reinterpret_cast<volatile uint32_t *>(lapicMap->getVirtualAddress());
            }
        }
    }
    const uint64_t cbase = readMsr(0xC0010073u) & 0xFFFFu;
    if (cbase >= 0x100u && cbase <= 0xFFF0u)
        gCStateBase = static_cast<uint16_t>(cbase);
    gSt.isX2Apic   = gIsX2Apic ? 1 : 0;
    gSt.cStateBase = static_cast<int>(gCStateBase);
    gSt.cStateCfg  = static_cast<int>(readMsr(0xC0010296u) & 0xFFFFFFFFull);
    const uint64_t pmMisc = readMsr(0xC0010292u);
    gSt.msrPmMiscLo = static_cast<int>(pmMisc & 0xFFFFFFFFull);
    gSt.msrPmMiscHi = static_cast<int>((pmMisc >> 32) & 0xFFFFFFFFull);
    const uint64_t hwcr = readMsr(0xC0010015u);
    gSt.msrHwcrLo   = static_cast<int>(hwcr & 0xFFFFFFFFull);
    gSt.msrHwcrHi   = static_cast<int>((hwcr >> 32) & 0xFFFFFFFFull);
}

void NinpiaS0ix::probeAcpiFadtPorts() {
    IOPlatformExpert *pe = getPlatform();
    if (!pe)
        return;
    OSObject *tablesObj = pe->copyProperty("ACPI Tables");
    if (OSDictionary *tables = OSDynamicCast(OSDictionary, tablesObj)) {
        if (OSData *facp = OSDynamicCast(OSData, tables->getObject("FACP"))) {
            const ninpia::AcpiPmPorts p = ninpia::parseAcpiFadtPmPorts(
                static_cast<const uint8_t *>(facp->getBytesNoCopy()),
                static_cast<size_t>(facp->getLength()));
            if (p.fromFadt) {
                gPortPm1Sts  = p.pm1Sts;
                gPortPm1En   = p.pm1En;
                gPortPmTmr   = p.pmTmr;
                gPortGpe0Sts = p.gpe0Sts;
                gPortGpe0En  = p.gpe0En;
                IOLog("NinpiaS0ix: ACPI FADT ports pm1=0x%x/0x%x tmr=0x%x gpe0=0x%x/0x%x\n",
                      gPortPm1Sts, gPortPm1En, gPortPmTmr, gPortGpe0Sts, gPortGpe0En);
            }
        }
    }
    OSSafeReleaseNULL(tablesObj);
}

void NinpiaS0ix::probeAcpiEc() {
    OSDictionary *match = IOService::serviceMatching("IOACPIPlatformDevice");
    if (!match)
        return;
    OSIterator *iter = IOService::getMatchingServices(match);
    match->release();
    if (!iter)
        return;

    while (IOService *s = OSDynamicCast(IOService, iter->getNextObject())) {
        IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, s);
        if (!dev)
            continue;
        if (dev->validateObject("ECS3") == kIOReturnSuccess) {
            dev->retain();
            ecDev = dev;
            gSt.ecReady = 1;
            break;
        }
    }
    iter->release();

    if (ecDev && !pmJoined) {
        PMinit();
        IOService *pmParent = OSDynamicCast(IOService, ecDev->getClient());
        if (!pmParent)
            pmParent = getPMRootDomain();
        if (pmParent) {
            pmParent->joinPMtree(this);
            static IOPMPowerState kPmStates[2] = {
                { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
                { 1, IOPMDeviceUsable, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
            };
            registerPowerDriver(this, kPmStates, 2);
            pmJoined = true;
        }
        IOLog("NinpiaS0ix: ACPI EC0.ECS3 ready (pmParent=%s)\n", pmParent ? pmParent->getName() : "none");
    }
}

void NinpiaS0ix::probeAcpiPowerDevs() {
    static const char *const kNames[kNumAcpiDevs] = {
        "AZAL", "I2CA", "HDAU", "XHC0", "XHC1", "XHC3", "XHC4", "NVME"
    };
    const IORegistryPlane *plane = IORegistryEntry::getPlane("IOACPIPlane");
    if (!plane)
        return;
    IORegistryIterator *it = IORegistryIterator::iterateOver(plane, kIORegistryIterateRecursively);
    if (!it)
        return;
    int found = 0;
    while (IORegistryEntry *e = it->getNextObject()) {
        IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, e);
        if (!dev)
            continue;
        const char *nm = dev->getName(plane);
        if (!nm)
            continue;
        for (uint32_t i = 0; i < kNumAcpiDevs; i++) {
            if (!acpiDevs[i] && strcmp(nm, kNames[i]) == 0 &&
                dev->validateObject("_PS3") == kIOReturnSuccess) {
                dev->retain();
                acpiDevs[i] = dev;
                found |= (1 << i);
            }
        }
    }
    it->release();
    gSt.acpiFound = found;
    IOLog("NinpiaS0ix: ACPI _PS3 devices found mask=0x%x\n", static_cast<unsigned>(found));
}

void NinpiaS0ix::evalAcpiPs3(uint32_t mask, bool toPs3) {
    static const char *const kNames[kNumAcpiDevs] = {
        "AZAL", "I2CA", "HDAU", "XHC0", "XHC1", "XHC3", "XHC4", "NVME"
    };
    const char *method = toPs3 ? "_PS3" : "_PS0";
    size_t pos = 0;
    if (toPs3) gLastAcpiRc[0] = '\0';
    else pos = strlen(gLastAcpiRc);
    for (uint32_t i = 0; i < kNumAcpiDevs; i++) {
        if (!(mask & (1u << i)) || !acpiDevs[i])
            continue;
        IOReturn r = acpiDevs[i]->evaluateObject(method);
        if (pos + 28 < sizeof(gLastAcpiRc)) {
            int w = snprintf(gLastAcpiRc + pos, sizeof(gLastAcpiRc) - pos, "%s%s.%s=0x%x",
                             pos ? " " : "", kNames[i], method, static_cast<unsigned>(r));
            if (w > 0) pos += static_cast<size_t>(w);
        }
    }
}

IOReturn NinpiaS0ix::setPowerState(unsigned long ordinal, IOService *whichDevice) {
    (void)whichDevice;
    if (ordinal == 0) {
        uint32_t st = 0;
        if (IOPMrootDomain *rd = getPMRootDomain()) {
            OSObject *prop = rd->copyProperty("IOPMSystemSleepType");
            if (OSNumber *n = OSDynamicCast(OSNumber, prop))
                st = n->unsigned32BitValue();
            OSSafeReleaseNULL(prop);
        }
        if (st == 7u) {
            if (wakeProbe100ms) {
                __atomic_fetch_add(&wakeHbGen, 1u, __ATOMIC_RELEASE);
                thread_call_cancel(wakeProbe100ms);
            }
            if (ecRestoreCall)
                thread_call_cancel(ecRestoreCall);
            if (idleHoldCall)
                thread_call_cancel(idleHoldCall);
            ecRestoreNeedMods = false;
            ecRestoreNeedS0i3 = false;
            ecRestoreNeedOsfg = false;
            ecRestoredEarly = false;
            sawDeepIdleSleep = true;
            if (gEcRamReg != nullptr && ninpia_s0ix_is_ec_lid_closed(gEcRamReg[0x7Fu]))
                __atomic_store_n(&gLidClosedAtSleep, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleSleepHold, true, __ATOMIC_RELEASE);
            gIdleHoldTrips++;
            // Quiesce per-core CPPC writes and restore neutral wake-ready MSR_CPPC_REQ across all
            // online cores BEFORE GPU/EC/SMU S0i3 teardown starts (eliminates low-EPP/400MHz wake stall).
            clpcNeutralizeForSleep();
            if (gEcRamReg != nullptr) {
                ecRamCapture(gEcSnapSleepPre);
                gEcSnapWakePre.valid = false;
                gEcSnapWakePost.valid = false;
                const int em = gEcMods;
                bool wrote = false;
                if (em & 2) {
                    gEcRamReg[0x54] = 0x81u; // MODS = 0x81 (Modern Standby entry, skips WCAM)
                    ecModsArmed = true;
                    wrote = true;
                }
                if (em & 4) {
                    gEcRamReg[0x44] = 0x01u; // S0I3 = 1
                    ecS0i3Armed = true;
                    wrote = true;
                }
                if (wrote) {
                    OSSynchronizeIO();
                    IOSleep(10);
                }
                ecRamCapture(gEcSnapSleepPost);
            }
            if (ecDev && gLps0 != 0) {
                OSNumber *arg = OSNumber::withNumber(5ull, 32);
                OSObject *params[1] = { arg };
                IOReturn r = arg ? ecDev->evaluateObject("ECS3", nullptr, params, 1) : kIOReturnNoMemory;
                OSSafeReleaseNULL(arg);
                ecS0i3Entered = true;
                gSt.ecRc = (gSt.ecRc & ~0xFFFF) | (static_cast<int>(r) & 0xFFFF);
                IOLog("NinpiaS0ix: EC0.ECS3(5) sleep -> 0x%x\n", static_cast<unsigned>(r));
            }
            const uint32_t ps3m = static_cast<uint32_t>(gAcpiPs3) & 0xFFu;
            if (ps3m) {
                evalAcpiPs3(ps3m, true);
                acpiPs3Entered = ps3m;
            }
        }
    } else {
        const bool wasDeepIdle = sawDeepIdleSleep;
        if (sawDeepIdleSleep) {
            sawDeepIdleSleep = false;
            traceMark(kTrSetPwrWake);
        }
        if (acpiPs3Entered) {
            evalAcpiPs3(acpiPs3Entered, false);
            acpiPs3Entered = 0;
        }
        if (ecDev && ecS0i3Entered) {
            ecS0i3Entered = false;
            OSNumber *arg = OSNumber::withNumber(6ull, 32);
            OSObject *params[1] = { arg };
            IOReturn r = arg ? ecDev->evaluateObject("ECS3", nullptr, params, 1) : kIOReturnNoMemory;
            OSSafeReleaseNULL(arg);
            gSt.ecRc = (gSt.ecRc & 0xFFFF) | ((static_cast<int>(r) & 0xFFFF) << 16);
            IOLog("NinpiaS0ix: EC0.ECS3(6) wake -> 0x%x\n", static_cast<unsigned>(r));
        }
        if (gEcRamReg != nullptr && (wasDeepIdle || ecModsArmed || ecS0i3Armed || ecRestoredEarly)) {
            if (ecRestoredEarly) {
                ecModsArmed = false;
                ecS0i3Armed = false;
                // Early restore already ran in onWake(); idempotently verify EC latched MODS=0x80 & OSFG=1 before 0xAC
                bool needFix = false;
                if ((gEcMods & 2) && gEcRamReg[0x54] != 0x80u) {
                    gEcRamReg[0x54] = 0x80u;
                    OSSynchronizeIO();
                    IOSleep(10);
                    needFix = true;
                }
                if ((gEcMods & 4) && gEcRamReg[0x44] != 0x00u) {
                    gEcRamReg[0x44] = 0x00u;
                    OSSynchronizeIO();
                    needFix = true;
                }
                if ((gEcMods & 1) && gEcRamReg[0x04] != 0x01u) {
                    gEcRamReg[0x04] = 0x01u;
                    OSSynchronizeIO();
                    IOSleep(5);
                    needFix = true;
                }
                if (needFix)
                    ecRamCapture(gEcSnapWakePost);
            } else {
                ecRestoreNeedMods = ecModsArmed;
                ecModsArmed = false;
                ecRestoreNeedS0i3 = ecS0i3Armed;
                ecS0i3Armed = false;
                ecRestoreNeedOsfg = (wasDeepIdle && (gEcMods & 1) != 0);
                if ((ecRestoreNeedMods || ecRestoreNeedS0i3 || ecRestoreNeedOsfg) && ecRestoreCall != nullptr) {
                    uint64_t d = 0;
                    clock_interval_to_deadline(1000, kMillisecondScale, &d);
                    thread_call_enter_delayed(ecRestoreCall, d);
                }
            }
        }
        ecRestoredEarly = false;
        if (wasDeepIdle) {
            traceMark(kTrSetPwrWakeDone);
            pmrdMarkBit(0x08u);
            armWakeProbes();
            const int holdMs = (gIdleHoldMs < 0) ? 0 : ((gIdleHoldMs > 30000) ? 30000 : gIdleHoldMs);
            if (holdMs > 0 && idleHoldCall) {
                uint64_t dh = 0;
                clock_interval_to_deadline(static_cast<uint32_t>(holdMs), kMillisecondScale, &dh);
                thread_call_enter_delayed(idleHoldCall, dh);
            } else {
                if (gEcRamReg != nullptr)
                    __atomic_store_n(&gClpcAc, (gEcRamReg[0x80] & 0x01u) ? 1 : 0, __ATOMIC_RELEASE);
                if (gClpcSupported && !gNoClpc && __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE) >= 2)
                    clpcRefreshAllCpus(true);
                __atomic_store_n(&gIdleSleepHold, false, __ATOMIC_RELEASE);
            }
        } else if (__atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE)) {
            if (idleHoldCall) {
                uint64_t d1 = 0;
                clock_interval_to_deadline(1000, kMillisecondScale, &d1);
                thread_call_enter_delayed(idleHoldCall, d1);
            } else {
                __atomic_store_n(&gIdleSleepHold, false, __ATOMIC_RELEASE);
            }
        }
    }
    return IOPMAckImplied;
}

void NinpiaS0ix::probePci() {
    // Raw CF8/CFC check of 04:00.1 (AMD Phoenix IPU/NPU 1022:1502)
    pioOutl(0xCF8u, 0x80000000u | (4u << 16) | (0u << 11) | (1u << 8));
    gSt.bus4Fn1Id = static_cast<int>(pioInl(0xCFCu));

    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match)
        return;
    OSIterator *iter = IOService::getMatchingServices(match);
    match->release();
    if (!iter)
        return;

    while (IOService *s = OSDynamicCast(IOService, iter->getNextObject())) {
        if (pciCount >= kMaxPci)
            break;
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, s);
        if (!pci)
            continue;
        UInt8 pmCap = 0;
        if (!pci->findPCICapability(kIOPCIPowerManagementCapability, &pmCap) ||
            pmCap < 0x40u || (pmCap & 3u) != 0 || pmCap > 0xF8u)
            continue;
        const uint8_t bus = pci->getBusNumber();
        const uint8_t dev = pci->getDeviceNumber();
        const uint8_t fn  = pci->getFunctionNumber();
        const uint16_t vid = pci->configRead16(kIOPCIConfigVendorID);
        const uint16_t did = pci->configRead16(kIOPCIConfigDeviceID);
        if (vid == 0xFFFFu)
            continue;
        const uint8_t hdrType = pci->configRead8(kIOPCIConfigHeaderType) & 0x7Fu;
        const bool isBridge = (hdrType == 1u);

        if (vid == 0x1002u && did == 0x15bfu)
            gSt.vgaPmcsr = static_cast<int>(pci->configRead16(pmCap + 4));

        // Graduated opt-in D3hot bitmask (debug.ninpia_s0ix_d3hot):
        //   0x01: driverless endpoints 3:0.1 (1002:1640 HDAU), 4:0.0 & 5:0.0 (1022:14ec Dummy)
        //   0x02: internal bridges 0:8.2 (GP18/IPU) & 0:8.3 (GP19/USB4+XHC)
        //   0x04: NVMe root port 0:1.2 (1022:14ed GPP1)
        //   0x08: AMD PSP 3:0.2 (1022:15c7 APSP)
        //   0x10: Radeon 780M VGA 3:0.0 (1002:15bf) [requires PMCSR.No_Soft_Reset]
        //   0x20: GPU internal bridge 0:8.1 (GP17)  [only when 0x10 also set]
        //   0x40: Intel AX200 WLAN 2:0.0 (8086:2723) + root port 0:2.2 (1022:14ee GPP6)
        uint8_t d3Bit = 0;
        bool reqNsr = false;
        if (ninpia::isAmdUsb4Nhi1(vid, did))
            gHasUsb4Nhi1 = true;

        if ((vid == 0x1002u && did == 0x1640u) || (vid == 0x1022u && did == 0x14ecu)) {
            d3Bit = 0x01u;
        } else if (isBridge && bus == 0 && dev == 8 && (fn == 2 || fn == 3)) {
            d3Bit = 0x02u;
        } else if (isBridge && bus == 0 && dev == 1 && fn == 2) {
            d3Bit = 0x04u;
        } else if (vid == 0x1022u && did == 0x15c7u) {
            d3Bit = 0x08u;
        } else if (ninpia::isSupportedAmdApuGpu(vid, did)) {
            d3Bit = 0x10u;
            reqNsr = true;
        } else if (isBridge && bus == 0 && dev == 8 && fn == 1) {
            d3Bit = 0x20u;
        } else if ((vid == 0x8086u && did == 0x2723u) || (isBridge && bus == 0 && dev == 2 && fn == 2)) {
            d3Bit = 0x40u;
        }

        UInt8 pcieCap = 0, msiCap = 0, msixCap = 0;
        if (!pci->findPCICapability(kIOPCIPCIExpressCapability, &pcieCap) ||
            pcieCap < 0x40u || (pcieCap & 3u) != 0 || pcieCap > 0xD4u) pcieCap = 0;
        if (!pci->findPCICapability(kIOPCIMSICapability, &msiCap) ||
            msiCap < 0x40u || (msiCap & 3u) != 0 || msiCap > 0xE8u) msiCap = 0;
        if (!pci->findPCICapability(0x11u, &msixCap) ||
            msixCap < 0x40u || (msixCap & 3u) != 0 || msixCap > 0xF4u) msixCap = 0;
        uint16_t l1ssCap = 0, ltrCap = 0;
        if (pcieCap) {
            IOByteCount off = 0;
            if (pci->extendedFindPCICapability(static_cast<UInt32>(kIOPCIExpressL1PMSubstatesCapability), &off) &&
                off >= 0x100u && (off & 3u) == 0 && off <= 0xFF0u)
                l1ssCap = static_cast<uint16_t>(off);
            off = 0;
            if (pci->extendedFindPCICapability(static_cast<UInt32>(kIOPCIExpressLatencyTolerenceReportingCapability), &off) &&
                off >= 0x100u && (off & 3u) == 0 && off <= 0xFF8u)
                ltrCap = static_cast<uint16_t>(off);
        }

        pci->retain();
        PciSlot &sl  = pciList[pciCount++];
        sl.dev       = pci;
        sl.bus       = bus;
        sl.devNum    = dev;
        sl.fn        = fn;
        sl.pmCap     = static_cast<uint8_t>(pmCap);
        sl.pcieCap   = static_cast<uint8_t>(pcieCap);
        sl.msiCap    = static_cast<uint8_t>(msiCap);
        sl.msixCap   = static_cast<uint8_t>(msixCap);
        sl.l1ssCap   = l1ssCap;
        sl.ltrCap    = ltrCap;
        sl.vid       = vid;
        sl.did       = did;
        sl.d3Bit     = d3Bit;
        sl.isBridge  = isBridge;
        sl.requireNsr = reqNsr;
        sl.d3Set     = false;
        sl.aspmSaved = false;
        sl.vgaSnapSaved = false;
    }
    iter->release();
}

void NinpiaS0ix::onWakeProbeTimer(thread_call_param_t self, thread_call_param_t packed) {
    NinpiaS0ix *me = static_cast<NinpiaS0ix *>(self);
    if (!me || me->inDeepIdle || gQuiesced || gTraceAwake == 0)
        return;
    const int idx = gTraceCmos;
    if (idx < 0x38 || idx > 0xFF)
        return;
    const uintptr_t raw = reinterpret_cast<uintptr_t>(packed);
    const uint32_t step = static_cast<uint32_t>(raw & 0xFFu);
    const uint32_t gen  = static_cast<uint32_t>((raw >> 8) & 0xFFFFFFu);
    if (step > 15u || gen != (__atomic_load_n(&me->wakeHbGen, __ATOMIC_ACQUIRE) & 0xFFFFFFu))
        return;
    const uint8_t code = static_cast<uint8_t>(kTrWakeHbBase + step);
    const uint8_t cur  = cmosRead(static_cast<uint8_t>(idx));
    // Never overwrite a hang marker inside NinpiaKMD (0xB1..0xB3/0xB5) or onEcRestoreTimer (0xAD)
    if (cur == kTrWakeOut || cur == kTrSetPwrWake || cur == kTrSetPwrWakeDone ||
        cur == kTrEcRestoreOut || cur == 0xB4u ||
        (cur >= kTrWakeHbBase && cur <= static_cast<uint8_t>(kTrWakeHbBase + 15u)))
        cmosWrite(static_cast<uint8_t>(idx), code);
    // Cumulative schedule: 10,20,30,40,50,75,100,125,150,200,300,500,1000,2000,3500,5000 ms
    static constexpr uint32_t kStepDeltaMs[16] = {
        10u, 10u, 10u, 10u, 25u, 25u, 25u, 25u, 50u, 100u, 200u, 500u, 1000u, 1500u, 1500u, 0u
    };
    if (step < 15u && me->wakeProbe100ms) {
        uint64_t dl = 0;
        clock_interval_to_deadline(kStepDeltaMs[step], kMillisecondScale, &dl);
        const uintptr_t next = (static_cast<uintptr_t>(gen) << 8) | static_cast<uintptr_t>(step + 1u);
        thread_call_enter1_delayed(me->wakeProbe100ms, reinterpret_cast<thread_call_param_t>(next), dl);
    }
}

void NinpiaS0ix::onEcRestoreTimer(thread_call_param_t self, thread_call_param_t) {
    NinpiaS0ix *me = static_cast<NinpiaS0ix *>(self);
    if (!me || me->inDeepIdle || gEcRamReg == nullptr)
        return;
    const bool doMods = me->ecRestoreNeedMods;
    const bool doS0i3 = me->ecRestoreNeedS0i3;
    const bool doOsfg = me->ecRestoreNeedOsfg;
    me->ecRestoreNeedMods = false;
    me->ecRestoreNeedS0i3 = false;
    me->ecRestoreNeedOsfg = false;
    if (!doMods && !doS0i3 && !doOsfg)
        return;

    traceMark(kTrEcRestoreIn);
    if (!gEcSnapWakePre.valid)
        ecRamCapture(gEcSnapWakePre);
    bool didMods = false;
    if (doMods) {
        gEcRamReg[0x54] = 0x80u; // MODS = 0x80 (Modern Standby exit, skips WCAM)
        OSSynchronizeIO();
        didMods = true;
    }
    if (doS0i3) {
        gEcRamReg[0x44] = 0x00u; // S0I3 = 0
        OSSynchronizeIO();
    }
    if (didMods)
        IOSleep(20);
    if (doOsfg) {
        gEcRamReg[0x04] = 0x01u; // OSFG = 1 (re-enable EC _Q0C/_Q0D clamshell SCI)
        OSSynchronizeIO();
        IOSleep(20);
    }
    ecRamCapture(gEcSnapWakePost);
    traceMark(kTrEcRestoreOut);
}

void NinpiaS0ix::onIdleHoldExpire(thread_call_param_t self, thread_call_param_t) {
    NinpiaS0ix *me = static_cast<NinpiaS0ix *>(self);
    if (!me || me->inDeepIdle || me->sawDeepIdleSleep || gQuiesced)
        return;
    if (gEcRamReg != nullptr)
        __atomic_store_n(&gClpcAc, (gEcRamReg[0x80] & 0x01u) ? 1 : 0, __ATOMIC_RELEASE);
    if (gClpcSupported && !gNoClpc && __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE) >= 2)
        clpcRefreshAllCpus(true);
    __atomic_store_n(&gIdleSleepHold, false, __ATOMIC_RELEASE);
}

IOReturn NinpiaS0ix::onPmInterest(void *target, void *, UInt32 messageType,
                               IOService *, void *messageArgument, vm_size_t argSize) {
    (void)target;
    switch (messageType) {
        case kIOMessageSystemWillSleep: {
            const uint8_t lidByte = (gEcRamReg != nullptr) ? gEcRamReg[0x7Fu] : 0xFFu;
            __atomic_store_n(&gLidClosedAtSleep, ninpia_s0ix_is_ec_lid_closed(lidByte) ? 1 : 0, __ATOMIC_RELEASE);
            pmrdReset(0x01u, true);
            break;
        }
        case kIOMessageSystemWillNotSleep:
            __atomic_store_n(&gLidClosedAtSleep, 0, __ATOMIC_RELEASE);
            break;
        case kIOMessageSystemWillPowerOn:
            pmrdMarkBit(0x20u);
            break;
        case kIOMessageSystemHasPoweredOn:
            __atomic_store_n(&gLidClosedAtSleep, 0, __ATOMIC_RELEASE);
            pmrdMarkBit(0x40u);
            break;
        case kIOMessageSystemCapabilityChange:
            if (messageArgument && (argSize == 0 || argSize >= sizeof(IOPMSystemCapabilityChangeParameters))) {
                const auto *p = static_cast<const IOPMSystemCapabilityChangeParameters *>(messageArgument);
                const uint8_t packed = static_cast<uint8_t>(((p->changeFlags & 0x03u) << 6) |
                                                            (p->toCapabilities & 0x3Fu));
                pmCapMark(packed);
                if (p->toCapabilities & kIOPMSystemCapabilityGraphics) {
                    if (p->changeFlags & kIOPMSystemCapabilityWillChange)
                        pmrdMarkBit(0x10u);
                    if (p->changeFlags & kIOPMSystemCapabilityDidChange)
                        pmrdMarkBit(0x80u);
                }
            }
            break;
        default:
            break;
    }
    return kIOReturnSuccess;
}

void NinpiaS0ix::armWakeProbes() {
    if (gTraceAwake == 0 || gTraceCmos < 0x38 || !wakeProbe100ms)
        return;
    const uint32_t gen = __atomic_add_fetch(&wakeHbGen, 1u, __ATOMIC_ACQ_REL) & 0xFFFFFFu;
    uint64_t d0 = 0;
    clock_interval_to_deadline(10u, kMillisecondScale, &d0);
    const uintptr_t packed = (static_cast<uintptr_t>(gen) << 8) | 0u;
    thread_call_enter1_delayed(wakeProbe100ms, reinterpret_cast<thread_call_param_t>(packed), d0);
}

static inline uint32_t msiWritableDwords(uint16_t msiCtl) {
    const bool is64 = (msiCtl & 0x0080u) != 0;
    const bool pvm  = (msiCtl & 0x0100u) != 0;
    if (is64) return pvm ? 5u : 4u; // +4 AddrLo, +8 AddrHi, +12 Data, (+16 Mask)
    return pvm ? 4u : 3u;           // +4 Addr, +8 Data, (+12 Mask)
}

static void saveMsiRegs(IOPCIDevice *dev, uint8_t msiCap, uint32_t savedMsi[6]) {
    if (!msiCap)
        return;
    savedMsi[0] = dev->configRead32(msiCap);
    const uint32_t nDw = msiWritableDwords(static_cast<uint16_t>(savedMsi[0] >> 16));
    for (uint32_t k = 1; k < nDw; k++)
        savedMsi[k] = dev->configRead32(static_cast<UInt8>(msiCap + k * 4));
}

static bool restoreMsiRegs(IOPCIDevice *dev, uint8_t msiCap, const uint32_t savedMsi[6], bool force) {
    if (!msiCap)
        return false;
    const uint16_t savedCtl = static_cast<uint16_t>(savedMsi[0] >> 16);
    if (!force && (savedCtl & 1u) == 0)
        return false;
    const uint32_t nDw = msiWritableDwords(savedCtl);
    bool diff = force;
    if (!diff) {
        if (dev->configRead16(static_cast<UInt8>(msiCap + 2)) != savedCtl)
            diff = true;
        for (uint32_t k = 1; !diff && k < nDw; k++) {
            if (dev->configRead32(static_cast<UInt8>(msiCap + k * 4)) != savedMsi[k])
                diff = true;
        }
    }
    if (!diff)
        return false;
    dev->configWrite16(static_cast<UInt8>(msiCap + 2), static_cast<uint16_t>(savedCtl & ~1u));
    for (uint32_t k = 1; k < nDw; k++)
        dev->configWrite32(static_cast<UInt8>(msiCap + k * 4), savedMsi[k]);
    dev->configWrite16(static_cast<UInt8>(msiCap + 2), savedCtl);
    return true;
}

void NinpiaS0ix::vgaSavePci() {
    for (uint32_t i = 0; i < pciCount; i++) {
        PciSlot &sl = pciList[i];
        // Save 0:8.1 (GP17 GPU bridge) and 3:0.0 (Radeon 780M VGA) read-only before sleep
        if (!(sl.d3Bit == 0x10u || sl.d3Bit == 0x20u))
            continue;
        sl.vgaSnapSaved = false;
        const uint16_t cmd = sl.dev->configRead16(kIOPCIConfigCommand);
        if (cmd == 0xFFFFu)
            continue;
        for (uint32_t k = 0; k < 16; k++)
            sl.savedHdr[k] = sl.dev->configRead32(static_cast<UInt8>(k * 4));
        sl.savedCmd = cmd;
        if (sl.pcieCap) {
            sl.savedDevCtl  = sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x08));
            sl.savedLnkCtl  = sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x10));
            sl.savedDevCtl2 = sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x28));
        }
        if (sl.msiCap)
            saveMsiRegs(sl.dev, sl.msiCap, sl.savedMsi);
        if (sl.msixCap)
            sl.savedMsixCtrl = sl.dev->configRead16(static_cast<UInt8>(sl.msixCap + 2));
        sl.vgaSnapSaved = true;
    }
}

void NinpiaS0ix::vgaRestorePciIfReset() {
    // Pass 0: bridge 0:8.1 first; Pass 1: 3:0.0 VGA second. Only write if hardware actually lost state!
    bool restoredAny = false;
    for (int pass = 0; pass < 2; pass++) {
        const bool wantBridge = (pass == 0);
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.vgaSnapSaved || sl.d3Set || sl.isBridge != wantBridge)
                continue;
            const uint16_t pm = sl.dev->configRead16(sl.pmCap + 4);
            if (pm != 0xFFFFu && (pm & 3u) != 0) {
                sl.dev->configWrite16(sl.pmCap + 4, static_cast<uint16_t>(pm & ~0x8003u));
                IODelay(10000);
                restoredAny = true;
            }
            const uint16_t cmd = sl.dev->configRead16(kIOPCIConfigCommand);
            bool needRestore = (cmd == 0xFFFFu) || ((cmd & 0x0006u) != (sl.savedCmd & 0x0006u));
            if (sl.isBridge) {
                if (sl.dev->configRead32(0x18) != sl.savedHdr[6])
                    needRestore = true;
                if (needRestore) {
                    for (uint32_t k = 6; k <= 15; k++)
                        sl.dev->configWrite32(static_cast<UInt8>(k * 4), sl.savedHdr[k]);
                    sl.dev->configWrite16(kIOPCIConfigCommand, sl.savedCmd);
                    restoredAny = true;
                }
            } else {
                for (uint32_t k = 4; k <= 9; k++) {
                    if (sl.dev->configRead32(static_cast<UInt8>(k * 4)) != sl.savedHdr[k]) {
                        needRestore = true;
                        break;
                    }
                }
                if (needRestore) {
                    sl.dev->configWrite32(0x0C, sl.savedHdr[3]);
                    for (uint32_t k = 4; k <= 9; k++)
                        sl.dev->configWrite32(static_cast<UInt8>(k * 4), sl.savedHdr[k]);
                    sl.dev->configWrite32(0x30, sl.savedHdr[12]);
                    sl.dev->configWrite32(0x3C, sl.savedHdr[15]);
                    if (sl.pcieCap) {
                        sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x08), sl.savedDevCtl);
                        sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x10), sl.savedLnkCtl);
                        sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x28), sl.savedDevCtl2);
                    }
                    if (sl.msiCap)
                        restoreMsiRegs(sl.dev, sl.msiCap, sl.savedMsi, true);
                    if (sl.msixCap)
                        sl.dev->configWrite16(static_cast<UInt8>(sl.msixCap + 2), sl.savedMsixCtrl);
                    sl.dev->configWrite16(kIOPCIConfigCommand, sl.savedCmd);
                    restoredAny = true;
                } else {
                    // Even when BARs survived S0i3, independently verify MSI / MSI-X / PCIe control words
                    if (sl.pcieCap) {
                        if (sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x08)) != sl.savedDevCtl) {
                            sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x08), sl.savedDevCtl);
                            restoredAny = true;
                        }
                        if (sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x28)) != sl.savedDevCtl2) {
                            sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x28), sl.savedDevCtl2);
                            restoredAny = true;
                        }
                    }
                    if (restoreMsiRegs(sl.dev, sl.msiCap, sl.savedMsi, false))
                        restoredAny = true;
                    if (sl.msixCap && (sl.savedMsixCtrl & 0x8000u) != 0) {
                        if (sl.dev->configRead16(static_cast<UInt8>(sl.msixCap + 2)) != sl.savedMsixCtrl) {
                            sl.dev->configWrite16(static_cast<UInt8>(sl.msixCap + 2), sl.savedMsixCtrl);
                            restoredAny = true;
                        }
                    }
                }
            }
            sl.vgaSnapSaved = false;
        }
    }
    if (restoredAny)
        gSt.vgaRestored++;
}

void NinpiaS0ix::formatPcieAspm(char *out, size_t cap) {
    size_t pos = 0;
    out[0] = '\0';
    for (uint32_t i = 0; i < pciCount; i++) {
        const PciSlot &sl = pciList[i];
        if (!sl.l1ssCap || !sl.pcieCap)
            continue;
        const uint16_t lnkCtl  = sl.dev->configRead16(static_cast<IOByteCount>(sl.pcieCap + 0x10));
        const uint16_t devCtl2 = sl.dev->configRead16(static_cast<IOByteCount>(sl.pcieCap + 0x28));
        const uint32_t c1      = sl.dev->configRead32(static_cast<IOByteCount>(sl.l1ssCap + 8));
        const uint32_t c2      = sl.dev->configRead32(static_cast<IOByteCount>(sl.l1ssCap + 12));
        if (pos + 96 < cap) {
            int w = snprintf(out + pos, cap - pos,
                             "%s%x:%x.%x(%04x:%04x) ASPM=%u LTR=%u L1SS=0x%x/0x%x",
                             pos ? "; " : "", sl.bus, sl.devNum, sl.fn, sl.vid, sl.did,
                             lnkCtl & 3u, (devCtl2 >> 10) & 1u, c1, c2);
            if (w > 0) pos += static_cast<size_t>(w);
        }
    }
    if (pos == 0)
        snprintf(out, cap, "none");
}

void NinpiaS0ix::aspmSleep() {
    if (aspmActive)
        return;
    // Follow PCIe r6.0 5.5.4 / Linux aspm.c: clear ASPM L1 (ep first), enable L1.1+L1.2 (port first), set ASPM L1 (port first)
    // Pass 0: save originals & clear ASPM L1 (endpoints first, then ports)
    for (int wantBridge = 0; wantBridge <= 1; wantBridge++) {
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.l1ssCap || !sl.pcieCap || sl.isBridge != (wantBridge != 0))
                continue;
            const uint16_t lnk = sl.dev->configRead16(static_cast<IOByteCount>(sl.pcieCap + 0x10));
            const uint32_t c1  = sl.dev->configRead32(static_cast<IOByteCount>(sl.l1ssCap + 8));
            if (lnk == 0xFFFFu || c1 == 0xFFFFFFFFu)
                continue;
            sl.aspmOrigLnkCtl   = lnk;
            sl.aspmOrigL1ssCtl1 = c1;
            sl.aspmSaved        = true;
            if (lnk & 3u)
                sl.dev->configWrite16(static_cast<IOByteCount>(sl.pcieCap + 0x10), static_cast<uint16_t>(lnk & ~3u));
        }
    }
    // Pass 1: enable PCI-PM L1.1/L1.2 & ASPM L1.1/L1.2 (0x0F) — ports first, then endpoints
    for (int wantBridge = 1; wantBridge >= 0; wantBridge--) {
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.aspmSaved || sl.isBridge != (wantBridge != 0))
                continue;
            const uint32_t capReg = sl.dev->configRead32(static_cast<IOByteCount>(sl.l1ssCap + 4));
            const uint32_t enMask = capReg & 0x0Fu; // only enable substates advertised by L1SubCap[3:0]
            if (enMask)
                sl.dev->configWrite32(static_cast<IOByteCount>(sl.l1ssCap + 8), sl.aspmOrigL1ssCtl1 | enMask);
        }
    }
    // Pass 2: enable ASPM L1 (bit 1) — ports first, then endpoints
    for (int wantBridge = 1; wantBridge >= 0; wantBridge--) {
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.aspmSaved || sl.isBridge != (wantBridge != 0))
                continue;
            sl.dev->configWrite16(static_cast<IOByteCount>(sl.pcieCap + 0x10),
                                  static_cast<uint16_t>((sl.aspmOrigLnkCtl & ~3u) | 2u));
        }
    }
    aspmActive = true;
}

void NinpiaS0ix::aspmWake() {
    if (!aspmActive)
        return;
    // PCIe r6.0 §5.5.4: disable ASPM L1 (endpoints first), then restore L1SS on both ends
    // BEFORE re-enabling ASPM L1 on either port or endpoint.
    for (int wantBridge = 0; wantBridge <= 1; wantBridge++) {
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.aspmSaved || sl.isBridge != (wantBridge != 0))
                continue;
            const uint16_t lnk = sl.dev->configRead16(static_cast<IOByteCount>(sl.pcieCap + 0x10));
            if (lnk != 0xFFFFu && (lnk & 3u))
                sl.dev->configWrite16(static_cast<IOByteCount>(sl.pcieCap + 0x10), static_cast<uint16_t>(lnk & ~3u));
        }
    }
    // Pass 1: restore L1SS Ctl1 (ports first, then endpoints) while ASPM L1 is disabled on both ends
    for (int wantBridge = 1; wantBridge >= 0; wantBridge--) {
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.aspmSaved || sl.isBridge != (wantBridge != 0))
                continue;
            sl.dev->configWrite32(static_cast<IOByteCount>(sl.l1ssCap + 8), sl.aspmOrigL1ssCtl1);
        }
    }
    // Pass 2: restore Link Control / ASPM L1 (ports first, then endpoints)
    for (int wantBridge = 1; wantBridge >= 0; wantBridge--) {
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.aspmSaved || sl.isBridge != (wantBridge != 0))
                continue;
            sl.dev->configWrite16(static_cast<IOByteCount>(sl.pcieCap + 0x10), sl.aspmOrigLnkCtl);
            sl.aspmSaved = false;
        }
    }
    aspmActive = false;
}

void NinpiaS0ix::runPs3Pulse(uint32_t mask) {
    if (__atomic_exchange_n(&pulseBusy, 1u, __ATOMIC_ACQ_REL) != 0u)
        return;
    const uint32_t im0 = pmcReg ? pmcReg[kPmcRegScratch / 4] : 0u;
    const uint32_t devMask = mask & 0xFFu;
    const bool hold     = (mask & 0x100u) != 0;
    const bool ps0Only  = (mask & 0x200u) != 0;
    const bool doAspmOn = (mask & 0x400u) != 0;
    const bool doAspmOf = (mask & 0x800u) != 0;

    if (doAspmOn)
        aspmSleep();
    if (devMask) {
        if (ps0Only)
            evalAcpiPs3(devMask, false);
        else
            evalAcpiPs3(devMask, true);
    }
    IOSleep(80);
    const uint32_t im1 = pmcReg ? pmcReg[kPmcRegScratch / 4] : 0u;
    if (devMask && !hold && !ps0Only) {
        evalAcpiPs3(devMask, false);
        IOSleep(40);
    }
    if (doAspmOf && aspmActive)
        aspmWake();
    const uint32_t im2 = pmcReg ? pmcReg[kPmcRegScratch / 4] : 0u;

    char tail[160];
    snprintf(tail, sizeof(tail), " | im: 0x%08x -> 0x%08x -> 0x%08x (xor=0x%08x)",
             im0, im1, im2, im0 ^ im1);
    const size_t cur = strlen(gLastAcpiRc);
    if (cur + strlen(tail) + 1 < sizeof(gLastAcpiRc))
        strlcat(gLastAcpiRc, tail, sizeof(gLastAcpiRc));
    else
        snprintf(gLastAcpiRc, sizeof(gLastAcpiRc), "mask=0x%x%s", mask, tail);
    IOLog("NinpiaS0ix: pulse(0x%x): %s\n", mask, gLastAcpiRc);
    __atomic_store_n(&pulseBusy, 0u, __ATOMIC_RELEASE);
}

void NinpiaS0ix::pciSleep() {
    size_t pos = 0;
    gLastPciD0[0] = '\0';
    int putD3 = 0;
    const uint32_t mask = static_cast<uint32_t>(gD3Hot);

    for (uint32_t i = 0; i < pciCount; i++)
        pciList[i].d3Set = false;

    // Pass 0: endpoints first (snapshot endpoints BEFORE Pass 1 puts bridges in D3hot so
    // devices behind 0:8.1/2/3 like 5:0.3/4 xHCI are never hidden by 0xFFFF reads!)
    for (int pass = 0; pass < 2; pass++) {
        const bool wantBridge = (pass == 1);
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (sl.isBridge != wantBridge)
                continue;
            const bool vgaForce = (sl.d3Bit == 0x10u) && ((mask & 0x80u) != 0);
            const bool anyEp    = (!sl.isBridge) && ((mask & 0x100u) != 0) && (sl.d3Bit != 0x10u);
            if (!((sl.d3Bit && (mask & sl.d3Bit)) || vgaForce || anyEp))
                continue;
            if (sl.d3Bit == 0x20u && !(mask & 0x90u))
                continue; // never D3hot GP17 unless VGA (0x10 or 0x80) is also D3hot
            const uint16_t pm = sl.dev->configRead16(sl.pmCap + 4);
            if (pm == 0xFFFFu || (pm & 3u) != 0)
                continue;
            if (sl.requireNsr && !vgaForce && !(pm & 0x0008u))
                continue; // refuse to D3hot VGA unless No_Soft_Reset or explicit 0x80 force
            for (uint32_t k = 0; k < 16; k++)
                sl.savedHdr[k] = sl.dev->configRead32(static_cast<UInt8>(k * 4));
            sl.savedCmd = sl.dev->configRead16(kIOPCIConfigCommand);
            if (sl.pcieCap) {
                sl.savedDevCtl  = sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x08));
                sl.savedLnkCtl  = sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x10));
                sl.savedDevCtl2 = sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x28));
            }
            if (sl.msiCap)
                saveMsiRegs(sl.dev, sl.msiCap, sl.savedMsi);
            if (sl.msixCap)
                sl.savedMsixCtrl = sl.dev->configRead16(static_cast<UInt8>(sl.msixCap + 2));
            if (!sl.isBridge && sl.d3Bit == 0x01u && (sl.savedCmd & kIOPCICommandBusMaster)) {
                sl.dev->configWrite16(kIOPCIConfigCommand,
                                      static_cast<uint16_t>(sl.savedCmd & ~kIOPCICommandBusMaster));
            }
            sl.dev->configWrite16(sl.pmCap + 4, static_cast<uint16_t>((pm & ~0x8003u) | 3u));
            IODelay(200);
            sl.d3Set = true;
            putD3++;
        }
        // Snapshot endpoints right after Pass 0 (before Pass 1 puts bridges in D3hot), and bridges after Pass 1
        for (uint32_t i = 0; i < pciCount; i++) {
            const PciSlot &sl = pciList[i];
            if (sl.isBridge != wantBridge)
                continue;
            const uint16_t pm = sl.dev->configRead16(sl.pmCap + 4);
            if (pm == 0xFFFFu)
                continue;
            if ((pm & 3u) == 0 || sl.d3Set) {
                if (pos + 36 < sizeof(gLastPciD0)) {
                    int w = snprintf(gLastPciD0 + pos, sizeof(gLastPciD0) - pos,
                                     "%s%x:%x.%x(%04x:%04x)=D%u%s",
                                     pos ? " " : "", sl.bus, sl.devNum, sl.fn, sl.vid, sl.did,
                                     pm & 3u, sl.d3Set ? "*" : "");
                    if (w > 0) pos += static_cast<size_t>(w);
                }
            }
        }
    }
    gSt.d3HotCount = putD3;
    if (pos == 0)
        snprintf(gLastPciD0, sizeof(gLastPciD0), "all-D3");
}

void NinpiaS0ix::pciWake() {
    // Pass 0: bridges FIRST; Pass 1: endpoints SECOND
    for (int pass = 0; pass < 2; pass++) {
        const bool wantBridge = (pass == 0);
        bool any = false;
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.d3Set || sl.isBridge != wantBridge)
                continue;
            if (!wantBridge) {
                for (int w = 0; w < 100 && sl.dev->configRead16(0) == 0xFFFFu; w++)
                    IODelay(1000);
            }
            const uint16_t pm = sl.dev->configRead16(sl.pmCap + 4);
            if (pm != 0xFFFFu) {
                sl.dev->configWrite16(sl.pmCap + 4, static_cast<uint16_t>(pm & ~0x8003u));
                any = true;
            }
        }
        if (any)
            IODelay(10000);
        for (uint32_t i = 0; i < pciCount; i++) {
            PciSlot &sl = pciList[i];
            if (!sl.d3Set || sl.isBridge != wantBridge)
                continue;
            if (!sl.isBridge) {
                for (int w = 0; w < 50; w++) {
                    const uint16_t vidNow = sl.dev->configRead16(0);
                    const uint16_t pmNow  = (vidNow != 0xFFFFu) ? sl.dev->configRead16(sl.pmCap + 4) : 0xFFFFu;
                    if (vidNow != 0xFFFFu && pmNow != 0xFFFFu && (pmNow & 3u) == 0u)
                        break;
                    IODelay(1000);
                }
                if (sl.dev->configRead16(0) == 0xFFFFu) {
                    sl.d3Set = false;
                    continue;
                }
            }
            if (sl.isBridge) {
                if (sl.dev->configRead32(0x18) != sl.savedHdr[6]) {
                    for (uint32_t k = 6; k <= 15; k++)
                        sl.dev->configWrite32(static_cast<UInt8>(k * 4), sl.savedHdr[k]);
                }
            } else {
                bool reset = false;
                for (uint32_t k = 4; k <= 9; k++) {
                    if (sl.dev->configRead32(static_cast<UInt8>(k * 4)) != sl.savedHdr[k]) {
                        reset = true;
                        break;
                    }
                }
                if (reset) {
                    sl.dev->configWrite32(0x0C, sl.savedHdr[3]);
                    for (uint32_t k = 4; k <= 9; k++)
                        sl.dev->configWrite32(static_cast<UInt8>(k * 4), sl.savedHdr[k]);
                    sl.dev->configWrite32(0x30, sl.savedHdr[12]);
                    sl.dev->configWrite32(0x3C, sl.savedHdr[15]);
                    if (sl.pcieCap) {
                        sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x08), sl.savedDevCtl);
                        sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x10), sl.savedLnkCtl);
                        sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x28), sl.savedDevCtl2);
                    }
                    if (sl.msiCap)
                        restoreMsiRegs(sl.dev, sl.msiCap, sl.savedMsi, true);
                    if (sl.msixCap)
                        sl.dev->configWrite16(static_cast<UInt8>(sl.msixCap + 2), sl.savedMsixCtrl);
                } else {
                    if (sl.pcieCap) {
                        if (sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x08)) != sl.savedDevCtl)
                            sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x08), sl.savedDevCtl);
                        if (sl.dev->configRead16(static_cast<UInt8>(sl.pcieCap + 0x28)) != sl.savedDevCtl2)
                            sl.dev->configWrite16(static_cast<UInt8>(sl.pcieCap + 0x28), sl.savedDevCtl2);
                    }
                    (void)restoreMsiRegs(sl.dev, sl.msiCap, sl.savedMsi, false);
                    if (sl.msixCap && (sl.savedMsixCtrl & 0x8000u) != 0) {
                        if (sl.dev->configRead16(static_cast<UInt8>(sl.msixCap + 2)) != sl.savedMsixCtrl)
                            sl.dev->configWrite16(static_cast<UInt8>(sl.msixCap + 2), sl.savedMsixCtrl);
                    }
                }
            }
            sl.dev->configWrite16(kIOPCIConfigCommand, sl.savedCmd);
            sl.d3Set = false;
        }
    }
}

bool NinpiaS0ix::ensureRootPciAndEcRam() {
    // 1. Map ERAX 0xFE0B0400 (DSDT EC RAM) once if not yet mapped
    if (!gEcRamReg) {
        IOMemoryDescriptor *emd = IOMemoryDescriptor::withPhysicalAddress(0xFE0B0400ull, 0x100u, kIODirectionInOut);
        if (emd) {
            IOMemoryMap *emap = emd->map(kIOMapInhibitCache);
            emd->release();
            if (emap) {
                volatile uint8_t *er = reinterpret_cast<volatile uint8_t *>(emap->getVirtualAddress());
                if (er[0x00] == 0xFFu && er[0x01] == 0xFFu && er[0x04] == 0xFFu && er[0x7F] == 0xFFu) {
                    IOLog("NinpiaS0ix: ERAX 0xFE0B0400 read all-FF, unmapping\n");
                    emap->release();
                } else {
                    bool installed = false;
                    if (pmcLock) IOLockLock(pmcLock);
                    if (!ecRamMap) {
                        ecRamMap = emap;
                        gEcRamReg = er;
                        ecRamCapture(gEcSnapBoot);
                        installed = true;
                    }
                    if (pmcLock) IOLockUnlock(pmcLock);
                    if (installed) {
                        IOLog("NinpiaS0ix: mapped ERAX 0xFE0B0400 (mver=0x%02x osfg=0x%02x wcam=0x%02x mods=0x%02x s0i3=0x%02x lids=0x%02x acst=0x%02x)\n",
                              gEcSnapBoot.mver, gEcSnapBoot.osfg, gEcSnapBoot.wcam,
                              gEcSnapBoot.mods, gEcSnapBoot.s0i3, gEcSnapBoot.lids, gEcSnapBoot.acst);
                    } else {
                        emap->release();
                    }
                }
            }
        }
    }

    // 2. Find & retain AMD Phoenix Root Complex (00:00.0, 1022:14e8) once
    if (!rootPciDev) {
        OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
        if (match) {
            OSIterator *iter = IOService::getMatchingServices(match);
            match->release();
            if (iter) {
                IOPCIDevice *found = nullptr;
                while (IOService *s = OSDynamicCast(IOService, iter->getNextObject())) {
                    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, s);
                    if (!pci)
                        continue;
                    if (pci->getBusNumber() == 0 && pci->getDeviceNumber() == 0 && pci->getFunctionNumber() == 0) {
                        uint16_t vid = pci->configRead16(kIOPCIConfigVendorID);
                        uint16_t did = pci->configRead16(kIOPCIConfigDeviceID);
                        if (vid == 0x1022u && did == 0x14e8u) {
                            pci->retain();
                            found = pci;
                            break;
                        }
                    }
                }
                iter->release();
                if (found) {
                    bool installed = false;
                    if (pmcLock) IOLockLock(pmcLock);
                    if (!rootPciDev) {
                        rootPciDev = found;
                        installed = true;
                    }
                    if (pmcLock) IOLockUnlock(pmcLock);
                    if (!installed)
                        found->release();
                }
            }
        }
    }

    // 3. One-time read-only boot snapshot of MP1 RSMU mailbox (0x03B10528/0x03B10578/0x03B10998)
    if (rootPciDev && !gRsmuBoot.valid) {
        bool captured = false;
        if (pmcLock) IOLockLock(pmcLock);
        if (!gRsmuBoot.valid) {
            rootPciDev->configWrite32(0x60, kSmnRsmuMsg);
            gRsmuBoot.msg = rootPciDev->configRead32(0x64);
            rootPciDev->configWrite32(0x60, kSmnRsmuResp);
            gRsmuBoot.resp = rootPciDev->configRead32(0x64);
            for (uint32_t i = 0; i < 6u; i++) {
                rootPciDev->configWrite32(0x60, kSmnRsmuArg0 + i * 4u);
                gRsmuBoot.arg[i] = rootPciDev->configRead32(0x64);
            }
            gRsmuBoot.valid = true;
            captured = true;
        }
        if (pmcLock) IOLockUnlock(pmcLock);
        if (captured) {
            IOLog("NinpiaS0ix: RSMU boot snap msg=0x%x resp=0x%x arg0=0x%x arg1=0x%x\n",
                  gRsmuBoot.msg, gRsmuBoot.resp, gRsmuBoot.arg[0], gRsmuBoot.arg[1]);
        }
    }
    return rootPciDev != nullptr;
}

void NinpiaS0ix::earlyRsmuInit(thread_call_param_t self, thread_call_param_t attemptParam) {
    NinpiaS0ix *me = static_cast<NinpiaS0ix *>(self);
    const uintptr_t attempt = reinterpret_cast<uintptr_t>(attemptParam);
    if (!me->ensureRootPciAndEcRam() || !gEcRamReg) {
        if (attempt < 6u && me->earlyRsmuCall) {
            uint64_t dl = 0;
            clock_interval_to_deadline(1000, kMillisecondScale, &dl);
            thread_call_enter1_delayed(me->earlyRsmuCall, reinterpret_cast<thread_call_param_t>(attempt + 1u), dl);
        }
        return;
    }
    if (gRsmuAuto != 0 && !me->rsmuBootChecked) {
        if (me->applyRsmuProfile(0) == 0)
            me->rsmuBootChecked = true;
    }
}

void NinpiaS0ix::probePmc() {
    if (!ensureRootPciAndEcRam()) {
        IOLog("NinpiaS0ix: AMD Phoenix root complex (1022:14e8) not found\n");
        return;
    }
    if (gRsmuAuto != 0 && !rsmuBootChecked && gEcRamReg) {
        if (applyRsmuProfile(0) == 0)
            rsmuBootChecked = true;
    }

    // Read AMD PMC MMIO base via SMN index 0x60 / data 0x64
    if (pmcLock) IOLockLock(pmcLock);
    rootPciDev->configWrite32(0x60, kSmnPmcBaseLo);
    const uint32_t lo = rootPciDev->configRead32(0x64) & 0xFFF00000u;
    rootPciDev->configWrite32(0x60, kSmnPmcBaseHi);
    const uint32_t hi = rootPciDev->configRead32(0x64) & 0x0000FFFFu;
    if (pmcLock) IOLockUnlock(pmcLock);
    const uint64_t base = (static_cast<uint64_t>(hi) << 32) | lo;
    if (!base || base == 0xFFFFFFFF00000000ull || lo == 0xFFF00000u) {
        IOLog("NinpiaS0ix: invalid PMC SMN base lo=0x%x hi=0x%x\n", lo, hi);
        return;
    }

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        base + kPmcBaseOffset, kPmcMapSize, kIODirectionInOut);
    if (!md)
        return;
    pmcMap = md->map(kIOMapInhibitCache);
    md->release();
    if (!pmcMap)
        return;

    pmcReg = reinterpret_cast<volatile uint32_t *>(pmcMap->getVirtualAddress());
    const uint32_t idlemask = pmcReg[kPmcRegScratch / 4];
    if (idlemask == 0xFFFFFFFFu) {
        pmcReg = nullptr;
        OSSafeReleaseNULL(pmcMap);
        return;
    }
    gLivePmcReg = pmcReg;
    gSt.pmcReady = 1;
    gSt.pmcIdleMaskBoot = static_cast<int>(idlemask);
    gSt.pmcScr1Boot     = static_cast<int>(pmcReg[kPmcRegScr1 / 4]);
    gSt.pmcScr4Boot     = static_cast<int>(pmcReg[kPmcRegScr4 / 4]);
    setProperty("NinpiaPMCBase", base + kPmcBaseOffset, 64);
    IOLog("NinpiaS0ix: mapped AMD Phoenix PMC @ 0x%llx (idlemask=0x%08x)\n",
          static_cast<unsigned long long>(base + kPmcBaseOffset), idlemask);

    // Map FCH SSC (0xFED81100) for hardware 48 MHz S0i3 entry/exit residency counter
    if (IOMemoryDescriptor *fmd = IOMemoryDescriptor::withPhysicalAddress(0xFED81100ull, 0x800u, kIODirectionIn)) {
        fchMap = fmd->map(kIOMapInhibitCache);
        fmd->release();
        if (fchMap)
            fchReg = reinterpret_cast<volatile uint32_t *>(fchMap->getVirtualAddress());
    }
    // Map FCH SMI/PM (0xFED80200..0xFED803FF), FCH GPIO (0xFED81500..0xFED818FF), IOAPIC (0xFEC00000..0xFEC000FF)
    if (IOMemoryDescriptor *smd = IOMemoryDescriptor::withPhysicalAddress(0xFED80200ull, 0x200u, kIODirectionIn)) {
        fchSmiMap = smd->map(kIOMapInhibitCache);
        smd->release();
        if (fchSmiMap)
            gFchSmiReg = reinterpret_cast<volatile uint8_t *>(fchSmiMap->getVirtualAddress());
    }
    if (IOMemoryDescriptor *gmd = IOMemoryDescriptor::withPhysicalAddress(0xFED81500ull, 0x400u, kIODirectionInOut)) {
        fchGpioMap = gmd->map(kIOMapInhibitCache);
        gmd->release();
        if (fchGpioMap)
            gFchGpioReg = reinterpret_cast<volatile uint32_t *>(fchGpioMap->getVirtualAddress());
    }
    if (IOMemoryDescriptor *imd = IOMemoryDescriptor::withPhysicalAddress(0xFEC00000ull, 0x100u, kIODirectionInOut)) {
        ioapicMap = imd->map(kIOMapInhibitCache);
        imd->release();
        if (ioapicMap)
            gIoapicReg = reinterpret_cast<volatile uint32_t *>(ioapicMap->getVirtualAddress());
    }
}

void NinpiaS0ix::probeHpet() {
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        0xFED00000ull, 0x1000u, kIODirectionInOut);
    if (!md)
        return;
    hpetMap = md->map(kIOMapInhibitCache);
    md->release();
    if (!hpetMap)
        return;
    hpetReg = reinterpret_cast<volatile uint32_t *>(hpetMap->getVirtualAddress());
    const uint32_t cap0 = hpetReg[0];
    const uint32_t cap1 = hpetReg[1];
    if (cap0 == 0xFFFFFFFFu || cap1 == 0xFFFFFFFFu || (cap0 & 0xFFu) == 0) {
        hpetReg = nullptr;
        OSSafeReleaseNULL(hpetMap);
    }
}

void NinpiaS0ix::hpetClearMatches() {
    if (!hpetReg)
        return;
    const uint32_t gcap = hpetReg[0];
    uint32_t ntim = ((gcap >> 8) & 0x1Fu) + 1u;
    if (ntim > 32u) ntim = 32u;
    if (hpetReg[0x10 / 4] & 1u)
        return; // HPET running; do not touch active timers
    const uint32_t cntLo = hpetReg[0xF0 / 4];
    const uint32_t cntHi = hpetReg[0xF4 / 4];
    const uint32_t repl  = (cntLo == 0xFFFFFFFFu) ? 0xFFFFFFFEu : 0xFFFFFFFFu;
    int fixed = 0;
    for (uint32_t t = 0; t < ntim; t++) {
        const uint32_t base = (0x100u + t * 0x20u) / 4u;
        if (base + 3u >= 256u)
            break;
        const uint32_t cfg = hpetReg[base];
        if (cfg & (1u << 2))
            continue; // INT_ENB_CNF set
        const bool is64 = ((cfg & (1u << 5)) != 0) && ((cfg & (1u << 8)) == 0);
        const uint32_t cmpLo = hpetReg[base + 2u];
        const uint32_t cmpHi = is64 ? hpetReg[base + 3u] : 0u;
        if (cmpLo == cntLo && (!is64 || cmpHi == cntHi)) {
            hpetReg[base + 2u] = repl;
            if (is64) hpetReg[base + 3u] = 0xFFFFFFFFu;
            fixed++;
        }
    }
    if (fixed) {
        OSSynchronizeIO();
        gSt.hpetFixCount += fixed;
    }
}

int NinpiaS0ix::pmcSendCmd(uint32_t arg, uint32_t *dataOut, uint8_t msg, bool wantData) {
    if (!pmcReg || !pmcLock)
        return -1;
    IOLockLock(pmcLock);

    // Wait for prior command to settle
    uint32_t val = 0;
    for (int i = 0; i < 10000; i++) {
        val = pmcReg[kPmcRegRsp / 4];
        if (val != 0) break;
        IODelay(50);
    }
    if (val == 0) {
        IOLockUnlock(pmcLock);
        return -2;
    }

    pmcReg[kPmcRegRsp / 4] = 0;
    pmcReg[kPmcRegArg / 4] = arg;
    OSSynchronizeIO();
    pmcReg[kPmcRegMsg / 4] = msg;
    OSSynchronizeIO();

    val = 0;
    for (int i = 0; i < 10000; i++) {
        val = pmcReg[kPmcRegRsp / 4];
        if (val != 0) break;
        IODelay(50);
    }
    int rc = 0;
    if (val == 0) {
        rc = -3;
    } else if (val == kPmcResultOk) {
        if (wantData && dataOut) {
            IODelay(2500);
            *dataOut = pmcReg[kPmcRegArg / 4];
        }
    } else {
        rc = static_cast<int>(val);
    }
    IOLockUnlock(pmcLock);
    return rc;
}

uint32_t NinpiaS0ix::smnPeek(uint32_t addr) {
    if (!rootPciDev || !pmcLock)
        return 0xFFFFFFFFu;
    IOLockLock(pmcLock);
    rootPciDev->configWrite32(0x60, addr);
    const uint32_t v = rootPciDev->configRead32(0x64);
    IOLockUnlock(pmcLock);
    gRsmuLast.peekAddr = addr;
    gRsmuLast.peekVal  = v;
    return v;
}

int NinpiaS0ix::rsmuSend(uint32_t msg, uint32_t arg0, uint32_t arg1, uint32_t *outResp, uint32_t *outArg0) {
    if (!rootPciDev || !pmcLock)
        return -1;
    if (inDeepIdle || sawDeepIdleSleep || gQuiesced || __atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE)) {
        gRsmuLast.deferCnt++;
        return -5;
    }
    IOLockLock(pmcLock);
    auto rd = [&](uint32_t a) -> uint32_t {
        rootPciDev->configWrite32(0x60, a);
        return rootPciDev->configRead32(0x64);
    };
    auto wr = [&](uint32_t a, uint32_t v) {
        rootPciDev->configWrite32(0x60, a);
        rootPciDev->configWrite32(0x64, v);
    };

    uint32_t resp = 0;
    for (int i = 0; i < 500; i++) {
        resp = rd(kSmnRsmuResp);
        if (resp != 0 && resp != 0xFFFFFFFFu) break;
        IODelay(100);
    }
    if (resp == 0 || resp == 0xFFFFFFFFu) {
        gRsmuLast.msg = msg; gRsmuLast.arg0 = arg0; gRsmuLast.arg1 = arg1;
        gRsmuLast.resp = resp; gRsmuLast.out0 = 0; gRsmuLast.rc = -2;
        gRsmuLast.errCnt++;
        IOLockUnlock(pmcLock);
        IOLog("NinpiaS0ix: RSMU abort msg=0x%x initial resp=0x%x\n", msg, resp);
        return -2;
    }

    wr(kSmnRsmuResp, 0);
    bool cleared = false;
    for (int i = 0; i < 500; i++) {
        resp = rd(kSmnRsmuResp);
        if (resp == 0) { cleared = true; break; }
        wr(kSmnRsmuResp, 0);
        IODelay(100);
    }
    if (!cleared) {
        gRsmuLast.msg = msg; gRsmuLast.arg0 = arg0; gRsmuLast.arg1 = arg1;
        gRsmuLast.resp = resp; gRsmuLast.out0 = 0; gRsmuLast.rc = -3;
        gRsmuLast.errCnt++;
        IOLockUnlock(pmcLock);
        IOLog("NinpiaS0ix: RSMU resp did not clear (0x%x)\n", resp);
        return -3;
    }

    wr(kSmnRsmuArg0 + 0u, arg0);
    wr(kSmnRsmuArg0 + 4u, arg1);
    for (uint32_t i = 2u; i < 6u; i++)
        wr(kSmnRsmuArg0 + i * 4u, 0);
    wr(kSmnRsmuMsg, msg);

    resp = 0;
    for (int i = 0; i < 2500; i++) {
        resp = rd(kSmnRsmuResp);
        if (resp != 0) break;
        IODelay(100);
    }
    const uint32_t out0 = rd(kSmnRsmuArg0);
    int rc = (resp == 0) ? -4 : ((resp == 1u) ? 0 : static_cast<int>(resp));
    gRsmuLast.msg = msg; gRsmuLast.arg0 = arg0; gRsmuLast.arg1 = arg1;
    gRsmuLast.resp = resp; gRsmuLast.out0 = out0; gRsmuLast.rc = rc;
    if (rc == 0) gRsmuLast.okCnt++; else gRsmuLast.errCnt++;
    if (outResp) *outResp = resp;
    if (outArg0) *outArg0 = out0;
    IOLockUnlock(pmcLock);
    IOLog("NinpiaS0ix: RSMU msg=0x%x arg0=%u(0x%x) arg1=0x%x -> resp=0x%x out0=0x%x rc=%d\n",
          msg, arg0, arg0, arg1, resp, out0, rc);
    return rc;
}

int NinpiaS0ix::applyRsmuProfile(int mode) {
    if (!rootPciDev || !pmcLock)
        return -1;
    if (inDeepIdle || sawDeepIdleSleep || gQuiesced || __atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE)) {
        gRsmuLast.deferCnt++;
        IOLog("NinpiaS0ix: RSMU profile deferred during S0i3 sleep/wake grace\n");
        return -5;
    }
    if (__atomic_exchange_n(&rsmuProfBusy, 1u, __ATOMIC_ACQ_REL) != 0u)
        return -5;
    uint8_t acst = 0, brsc = 0, dp56 = 0;
    bool isAc = true;
    bool batPresent = true;
    if (mode == 0) {
        if (!gEcRamReg) {
            __atomic_store_n(&rsmuProfBusy, 0u, __ATOMIC_RELEASE);
            return -10;
        }
        acst = gEcRamReg[0x80];
        brsc = gEcRamReg[0x93];
        dp56 = gEcRamReg[0x56];
        isAc = (acst & 0x01u) != 0;
        batPresent = (acst & 0x02u) != 0;
    } else if (mode == 1) {
        isAc = true;
    } else if (mode == 3 || mode == 4) {
        /* Explicit Battery Eco (15W) / Ultra-Eco (10W): strictly guard AC power so
         * pristine BIOS AC SMU state is NEVER overwritten with DC 0x12 while plugged in. */
        if (gEcRamReg) {
            acst = gEcRamReg[0x80];
            brsc = gEcRamReg[0x93];
            dp56 = gEcRamReg[0x56];
            isAc = (acst & 0x01u) != 0;
            batPresent = (acst & 0x02u) != 0;
            if (isAc) {
                __atomic_store_n(&rsmuProfBusy, 0u, __ATOMIC_RELEASE);
                return applyRsmuProfile(0);
            }
        } else {
            isAc = false;
        }
    } else {
        isAc = false;
    }

    // Exact AMD Phoenix DSDT (EC0._REG / EC0._Q0A / ADP1._PSR / ITS0 / P3TA/P3TO/P3TD)
    uint32_t pwrMw = 54000u;
    uint32_t p3tMw = 150000u;
    uint32_t srcMsg = 0x11u; // AC
    const char *modeTag = isAc ? "ac" : "dc";
    if (!isAc) {
        srcMsg = 0x12u;      // DC
        p3tMw  = 100000u;    // P3TD
        if (mode == 4) {
            pwrMw   = 10000u; // ITS0 Row 1 (Battery Ultra-Eco 10W)
            modeTag = "dc-10w";
        } else if (mode == 3) {
            pwrMw   = 15000u; // ITS0 Row 2 (Battery White-Mac Eco 15W)
            modeTag = "dc-15w";
        } else if (mode == 0 && brsc > 0 && brsc <= 15u) {
            pwrMw = (dp56 & 0x01u) ? 10000u : 15000u; // ITS0 Row 1 / Row 2
        } else if (mode == 0 && (dp56 & 0x01u)) {
            pwrMw = 10000u;
        } else if (mode == 0 && (dp56 & 0x02u)) {
            pwrMw = 15000u;
        } else if (mode == 0 && (dp56 & 0x04u)) {
            pwrMw = 20000u;
        } else {
            pwrMw = 28000u;  // ITS0 Row 4 (DSDT _Q0A battery normal profile)
        }
    } else {
        // On AC cold-boot, BIOS already initializes full 54W SMU state cleanly (msg=0x49 a0=0x190,
        // throttler=0); overriding AC with raw ALIB 0x11/P3TA=150W caused intermittent +0..150ms
        // post-S0i3 wake lockups on AC. Preserve pristine BIOS AC state unless battery DC (28W/0x12)
        // was previously applied (Battery->AC hot-plug) or explicit mode==1 ("ac") was requested.
        if (mode == 0 && __atomic_load_n(&gRsmuDcApplied, __ATOMIC_ACQUIRE) == 0u) {
            const bool first = (gRsmuLast.profileMode[0] == '\0');
            gRsmuLast.profileMw  = 54000u;
            gRsmuLast.profileP3t = 0u;
            snprintf(gRsmuLast.profileMode, sizeof(gRsmuLast.profileMode), "ac-bios");
            if (first) {
                IOLog("NinpiaS0ix: RSMU auto: AC with pristine BIOS SMU state (dc_dirty=0, acst=0x%02x), skipping override\n",
                      acst);
            }
            __atomic_store_n(&rsmuProfBusy, 0u, __ATOMIC_RELEASE);
            return 0;
        }
        srcMsg = 0x11u;      // AC
        if (mode == 0 && (!batPresent || (brsc > 0 && brsc <= 15u))) {
            p3tMw = 120000u; // P3TO
            pwrMw = 40000u;  // ITS0 Row 7
        } else {
            p3tMw = 150000u; // P3TA
            pwrMw = 54000u;  // ITS0 Row 10
        }
    }

    NinpiaRsmuCmd seq[8];
    const uint32_t seqCnt = ninpia_rsmu_build_profile_seq(isAc, pwrMw, p3tMw, seq);
    int lastRc = 0;
    for (uint32_t i = 0; i < seqCnt; i++) {
        uint32_t r = 0, o = 0;
        int rc = rsmuSend(seq[i].msg, seq[i].arg, 0, &r, &o);
        if (rc != 0) {
            lastRc = rc;
            if (rc == -2 || rc == -3 || rc == -5)
                break; // mailbox unreachable/busy/deferred: stop immediately
        }
    }
    if (lastRc == 0)
        __atomic_store_n(&gRsmuDcApplied, isAc ? 0u : 1u, __ATOMIC_RELEASE);
    gRsmuLast.profileRuns++;
    gRsmuLast.profileMw  = pwrMw;
    gRsmuLast.profileP3t = p3tMw;
    snprintf(gRsmuLast.profileMode, sizeof(gRsmuLast.profileMode), "%s", modeTag);
    IOLog("NinpiaS0ix: RSMU profile applied (%s: %umW p3t=%umW msg=0x%x acst=0x%02x brsc=%u dp56=0x%02x rc=%d)\n",
          gRsmuLast.profileMode, pwrMw, p3tMw, srcMsg, acst, brsc, dp56, lastRc);
    __atomic_store_n(&rsmuProfBusy, 0u, __ATOMIC_RELEASE);
    return lastRc;
}

void NinpiaS0ix::formatRsmuStat(char *out, size_t cap) {
    if (!rootPciDev || !pmcLock) {
        snprintf(out, cap, "rootpci_unavailable");
        return;
    }
    IOLockLock(pmcLock);
    auto rd = [&](uint32_t a) -> uint32_t {
        rootPciDev->configWrite32(0x60, a);
        return rootPciDev->configRead32(0x64);
    };
    const uint32_t lmsg  = rd(kSmnRsmuMsg);
    const uint32_t lresp = rd(kSmnRsmuResp);
    const uint32_t la0   = rd(kSmnRsmuArg0);
    const uint32_t la1   = rd(kSmnRsmuArg0 + 4u);
    IOLockUnlock(pmcLock);
    snprintf(out, cap,
             "boot: msg=0x%x resp=0x%x a0=0x%x a1=0x%x | live: msg=0x%x resp=0x%x a0=0x%x a1=0x%x | prof: auto=%d runs=%u mode=%s %umW p3t=%umW dc_dirty=%u | last: msg=0x%x arg=0x%x(%u) resp=0x%x out=0x%x rc=%d ok=%u err=%u def=%u | peek: 0x%x=0x%x",
             gRsmuBoot.msg, gRsmuBoot.resp, gRsmuBoot.arg[0], gRsmuBoot.arg[1],
             lmsg, lresp, la0, la1,
             gRsmuAuto, gRsmuLast.profileRuns, gRsmuLast.profileMode[0] ? gRsmuLast.profileMode : "none",
             gRsmuLast.profileMw, gRsmuLast.profileP3t,
             __atomic_load_n(&gRsmuDcApplied, __ATOMIC_ACQUIRE),
             gRsmuLast.msg, gRsmuLast.arg0, gRsmuLast.arg0, gRsmuLast.resp, gRsmuLast.out0,
             gRsmuLast.rc, gRsmuLast.okCnt, gRsmuLast.errCnt, gRsmuLast.deferCnt,
             gRsmuLast.peekAddr, gRsmuLast.peekVal);
}

bool NinpiaS0ix::pmcSetupMetrics() {
    if (!pmcReg)
        return false;
    if (gSt.pmcSmuVer == 0) {
        uint32_t ver = 0;
        if (pmcSendCmd(0, &ver, kSmuMsgGetVer, true) == 0)
            gSt.pmcSmuVer = static_cast<int>(ver);
    }
    if (gSt.pmcActiveIps == 0) {
        uint32_t ips = 0;
        if (pmcSendCmd(0, &ips, kSmuMsgSupConstr, true) == 0)
            gSt.pmcActiveIps = static_cast<int>(ips);
    }
    if (!metricsVirt) {
        uint32_t lo = 0, hi = 0;
        if (pmcSendCmd(0, &lo, kSmuMsgLogLo, true) == 0 &&
            pmcSendCmd(0, &hi, kSmuMsgLogHi, true) == 0) {
            const uint64_t phys = (static_cast<uint64_t>(hi) << 32) | lo;
            if (phys) {
                IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
                    phys, sizeof(AmdSmuMetrics), kIODirectionInOut);
                if (md) {
                    metricsMap = md->map(kIOMapInhibitCache);
                    md->release();
                    if (metricsMap)
                        metricsVirt = reinterpret_cast<volatile const uint8_t *>(metricsMap->getVirtualAddress());
                }
            }
        }
    }
    if (!metricsVirt)
        return false;
    volatile uint32_t *z = const_cast<volatile uint32_t *>(reinterpret_cast<volatile const uint32_t *>(metricsVirt));
    for (size_t i = 0; i < sizeof(AmdSmuMetrics) / 4; i++)
        z[i] = 0;
    OSSynchronizeIO();
    (void)pmcSendCmd(0, nullptr, kSmuMsgLogReset, false);
    (void)pmcSendCmd(0, nullptr, kSmuMsgLogStart, false);
    return true;
}

void NinpiaS0ix::pmcReadMetrics() {
    if (!metricsVirt)
        return;
    AmdSmuMetrics m;
    bzero(&m, sizeof(m));
    const volatile uint32_t *src = reinterpret_cast<volatile const uint32_t *>(metricsVirt);
    uint32_t *dst = reinterpret_cast<uint32_t *>(&m);
    for (size_t i = 0; i < sizeof(m) / 4; i++)
        dst[i] = src[i];

    gSt.s0i3Status    = static_cast<int>(m.s0i3_last_entry_status);
    gSt.s0i3HintCount = static_cast<int>(m.hint_count);
    gSt.s0i3LastUs    = static_cast<int>(m.timein_s0i3_lastcapture);
    gSt.s0i3LastMs    = static_cast<int>(m.timein_s0i3_lastcapture / 1000ull);
    gSt.s0i3TotalUs   = static_cast<int>(m.timein_s0i3_totaltime);
    gSt.swDripsLastUs = static_cast<int>(m.timein_swdrips_lastcapture);

    size_t pos = 0;
    gLastBlockers[0] = '\0';
    const uint32_t activeMask = static_cast<uint32_t>(gSt.pmcActiveIps);
    // Phoenix table_version == 3 stores 16-entry stride (0..14 real IPs, [15] static, [16..30] totaltime)
    const int maxIps = (m.table_version == 3u) ? 15 : 21;
    for (int i = 0; i < maxIps && pos + 32 < sizeof(gLastBlockers); i++) {
        if (activeMask && !(activeMask & (1u << i)))
            continue;
        if (m.timecondition_notmet_lastcapture[i] > 0) {
            const char *ipName = (i == 10 && !gHasUsb4Nhi1) ? "USB3_1" : kPsIpNames[i];
            int w = snprintf(gLastBlockers + pos, sizeof(gLastBlockers) - pos,
                             "%s%s=%llu",
                             pos ? " " : "", ipName,
                             static_cast<unsigned long long>(m.timecondition_notmet_lastcapture[i]));
            if (w > 0) pos += static_cast<size_t>(w);
        }
    }
    if (pos == 0)
        snprintf(gLastBlockers, sizeof(gLastBlockers), "none");

    // Persist S0i3 outcome flags & idlemask_q low byte to CMOS (idx-2, idx-3) for post-reboot forensics
    uint8_t s0i3Flags = 0x80u;
    if (m.s0i3_last_entry_status != 0)                s0i3Flags |= 0x01u;
    if (m.timein_s0i3_lastcapture > 0)                s0i3Flags |= 0x02u;
    if (gSt.fchS0i3Us64 > 0)                          s0i3Flags |= 0x04u;
    if (m.timecondition_notmet_lastcapture[3] == 0)   s0i3Flags |= 0x08u; // VDD == 0
    if (m.timecondition_notmet_lastcapture[0] == 0)   s0i3Flags |= 0x10u; // DISPLAY == 0
    if (m.timecondition_notmet_lastcapture[5] == 0)   s0i3Flags |= 0x20u; // VCN == 0
    if (gSt.pmcOsHintErr != 0)                        s0i3Flags |= 0x40u;
    traceByte(2, s0i3Flags);
    if (m.timein_s0i3_lastcapture > 0) {
        uint64_t ds = m.timein_s0i3_lastcapture / 100000ull; // 0.1s ticks in real S0i3
        if (ds < 1) ds = 1;
        if (ds > 255) ds = 255;
        traceByte(3, static_cast<uint8_t>(ds));
    } else {
        traceByte(3, static_cast<uint8_t>(gSt.pmcIdleMaskQuiesce & 0xFF));
    }

    // Dump raw smu_metrics header + all non-zero [0..31] entries
    size_t rpos = 0;
    int rw = snprintf(gLastRawMetrics, sizeof(gLastRawMetrics),
                      "ver=%u s0i2=%u ent=%llu res=%llu",
                      m.table_version, m.timein_s0i2,
                      static_cast<unsigned long long>(m.timeentering_s0i3_lastcapture),
                      static_cast<unsigned long long>(m.timeto_resume_to_os_lastcapture));
    if (rw > 0) rpos = static_cast<size_t>(rw);
    for (int i = 0; i < 32 && rpos + 32 < sizeof(gLastRawMetrics); i++) {
        if (m.timecondition_notmet_lastcapture[i] != 0) {
            int w = snprintf(gLastRawMetrics + rpos, sizeof(gLastRawMetrics) - rpos,
                             " [%d]=%llu", i,
                             static_cast<unsigned long long>(m.timecondition_notmet_lastcapture[i]));
            if (w > 0) rpos += static_cast<size_t>(w);
        }
    }
}

void NinpiaS0ix::onSleep() {
    traceMark(kTrSleepIn);
    uint32_t st = 0;
    if (IOPMrootDomain *rd = getPMRootDomain()) {
        OSObject *prop = rd->copyProperty("IOPMSystemSleepType");
        if (OSNumber *n = OSDynamicCast(OSNumber, prop))
            st = n->unsigned32BitValue();
        OSSafeReleaseNULL(prop);
    }
    gSt.lastSleepType = static_cast<int>(st);
    inDeepIdle = (st == 7u);
    osHintSent = false;
    if (!inDeepIdle) {
        traceMark(static_cast<uint8_t>(0xB0u | (st & 0x0Fu)));
        return;
    }

    gSt.sleepCount++;
    gSt.apLoops = 0;
    // Reset wake phase bits (2..7) in CMOS 0x75 on every Deep Idle sleep so prev_pmrd is never stale.
    const uint8_t keepWillSleep = static_cast<uint8_t>(__atomic_load_n(&gPmrdMask, __ATOMIC_ACQUIRE) & 0x01u);
    pmrdReset(static_cast<uint8_t>(keepWillSleep | 0x02u), keepWillSleep == 0u);
    if (wakeProbe100ms) {
        __atomic_fetch_add(&wakeHbGen, 1u, __ATOMIC_RELEASE);
        thread_call_cancel(wakeProbe100ms);
    }
    if (idleHoldCall)
        thread_call_cancel(idleHoldCall);
    __atomic_store_n(&gIdleSleepHold, true, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < kMaxCpus; i++) {
        __atomic_store_n(&gClpc[i].cppcReady, 0u, __ATOMIC_RELEASE);
        gClpc[i].lastReq = ~0ull;
    }
    vgaSavePci();
    if (gAspmL12)
        aspmSleep();
    pciSleep();
    IODelay(2000);
    if (pmcReg) {
        gSt.pmcIdleMaskSleep = static_cast<int>(pmcReg[kPmcRegScratch / 4]);
        gSt.pmcScr1Sleep     = static_cast<int>(pmcReg[kPmcRegScr1 / 4]);
    }

    if (gHpetFix)
        hpetClearMatches();

    if (gOsHint && pmcReg) {
        (void)pmcSetupMetrics();
        int rc = pmcSendCmd(1u, nullptr, kSmuMsgOsHint, false);
        gSt.pmcOsHintErr = rc;
        if (rc == 0)
            osHintSent = true;
    }
    traceMark(kTrSleepOut);
}

void NinpiaS0ix::onQuiesce() {
    // Runs on BSP with IF=0 right before pmCPUHalt(PM_HALT_SLEEP)
    pwrBtnArmed = false;
    gpeAddedMask = 0;
    if (!inDeepIdle)
        return;
    traceMarkSync(kTrQuiesce);
    gSt.lapicLvtQ = static_cast<int>(readLapicReg(0x320u));
    if (pmcReg) {
        gSt.pmcIdleMaskQuiesce = static_cast<int>(pmcReg[kPmcRegScratch / 4]);
        gSt.pmcScr1Quiesce     = static_cast<int>(pmcReg[kPmcRegScr1 / 4]);
        gSt.pmcScr4Quiesce     = static_cast<int>(pmcReg[kPmcRegScr4 / 4]);
    }

    const uint16_t pm1En = pioInw(gPortPm1En);
    gSt.pm1EnBefore = static_cast<int>(pm1En);
    if (gPwrBtnWake && !(pm1En & kPm1PwrBtnBit)) {
        pioOutw(gPortPm1Sts, kPm1PwrBtnBit); // clear stale PWRBTN_STS
        pioOutw(gPortPm1En, static_cast<uint16_t>(pm1En | kPm1PwrBtnBit));
        pwrBtnArmed = true;
    }

    const uint32_t gpeEn = pioInl(gPortGpe0En);
    gSt.gpe0EnBefore = static_cast<int>(gpeEn);
    const uint32_t wantMask = static_cast<uint32_t>(gGpeMask);
    const uint32_t addMask  = wantMask & ~gpeEn;
    if (addMask) {
        pioOutl(gPortGpe0En, gpeEn | addMask);
        gpeAddedMask = addMask;
    }
    gQuiesced = true;
    // Encode (sleepCount nibble << 4) | (apHalts nibble) in single-CPU IF=0 CMOS 0x7E so
    // post-reboot forensics can distinguish current-boot quiesce (e.g. 0x1F) from stale 0x0F.
    const uint8_t qAux = static_cast<uint8_t>(((static_cast<uint32_t>(gSt.sleepCount) & 0x0Fu) << 4) |
                                              (static_cast<uint32_t>(gSt.apHalts) & 0x0Fu));
    traceAuxSync(qAux);
    traceMarkSync(kTrQuiesceEnd);
}

void NinpiaS0ix::onActive() {
    // Runs on BSP with IF=0 right after pmCPUHalt(PM_HALT_SLEEP) returns
    gQuiesced = false;
    if (!inDeepIdle)
        return;
    if (pmcReg) {
        gSt.pmcIdleMaskActive = static_cast<int>(pmcReg[kPmcRegScratch / 4]);
        gSt.pmcScr1Active     = static_cast<int>(pmcReg[kPmcRegScr1 / 4]);
        gSt.pmcScr4Active     = static_cast<int>(pmcReg[kPmcRegScr4 / 4]);
    }

    gSt.pm1StsWake  = static_cast<int>(pioInw(gPortPm1Sts));
    gSt.gpe0StsWake = static_cast<int>(pioInl(gPortGpe0Sts));

    if (pwrBtnArmed) {
        const uint16_t pm1En = pioInw(gPortPm1En);
        pioOutw(gPortPm1En, static_cast<uint16_t>(pm1En & ~kPm1PwrBtnBit));
        pwrBtnArmed = false;
    }
    if (gpeAddedMask) {
        const uint32_t cur = pioInl(gPortGpe0En);
        pioOutl(gPortGpe0En, cur & ~gpeAddedMask);
        gpeAddedMask = 0;
    }
    traceMarkSync(kTrActive);
}

void NinpiaS0ix::onWake() {
    if (!inDeepIdle)
        return;
    if (osHintSent && pmcReg) {
        int rc = pmcSendCmd(0u, nullptr, kSmuMsgOsHint, false);
        if (rc != 0)
            gSt.pmcOsHintErr = rc;
        (void)pmcSendCmd(0u, nullptr, kSmuMsgLogDump, false);
        IODelay(2500);
        if (fchReg) {
            const uint64_t entry = (static_cast<uint64_t>(fchReg[0x34 / 4]) << 32) | fchReg[0x30 / 4];
            const uint64_t exitT = (static_cast<uint64_t>(fchReg[0x3C / 4]) << 32) | fchReg[0x38 / 4];
            const uint64_t us64  = (exitT > entry) ? ((exitT - entry) / 48ull) : 0ull;
            gSt.fchS0i3Us64 = us64;
            gSt.fchS0i3Us   = static_cast<int>(us64);
        }
        pmcReadMetrics();
        osHintSent = false;
    }
    pciWake();
    vgaRestorePciIfReset();
    if (gAspmL12)
        aspmWake();
    if (gEcRamReg != nullptr) {
        ecRamCapture(gEcSnapWakePre);
        if (gEcMods & 8) {
            bool didEarly = false;
            if (ecModsArmed) {
                ecModsArmed = false;
                gEcRamReg[0x54] = 0x80u;
                OSSynchronizeIO();
                IODelay(5000);
                didEarly = true;
            }
            if (ecS0i3Armed) {
                ecS0i3Armed = false;
                gEcRamReg[0x44] = 0x00u;
                OSSynchronizeIO();
                didEarly = true;
            }
            if (gEcMods & 1) {
                gEcRamReg[0x04] = 0x01u;
                OSSynchronizeIO();
                didEarly = true;
            }
            if (didEarly) {
                ecRestoredEarly = true;
                ecRamCapture(gEcSnapWakePost);
            }
        }
    }
    inDeepIdle = false;
    __atomic_store_n(&gLidClosedAtSleep, 0, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < kMaxCpus; i++) {
        gWake[i].lastIdleUs = 0u;
        gWake[i].quietStreak = 0u;
    }
    if (idleHoldCall) {
        int holdMs = (gIdleHoldMs < 0) ? 0 : ((gIdleHoldMs > 30000) ? 30000 : gIdleHoldMs);
        if (holdMs > 0 && holdMs < 1500) holdMs = 1500;
        uint64_t dh = 0;
        clock_interval_to_deadline(static_cast<uint32_t>(holdMs), kMillisecondScale, &dh);
        thread_call_enter_delayed(idleHoldCall, dh);
    }
    traceMark(kTrWakeOut);
    pmrdMarkBit(0x04u);
    armWakeProbes();

    snprintf(gLastSummary, sizeof(gLastSummary),
             "sleeps=%d type=%d cstate=%d halt_ms=%d loops=%d pm1_sts=0x%04x gpe0_sts=0x%08x idlemask=0x%08x s0i3=%d(%dus) swdrips=%dus",
             gSt.sleepCount, gSt.lastSleepType, gCStateMode, gSt.lastHaltMs, gSt.lastHaltLoops,
             gSt.pm1StsWake & 0xFFFF, gSt.gpe0StsWake, gSt.pmcIdleMaskSleep,
             gSt.s0i3Status, gSt.s0i3LastUs, gSt.swDripsLastUs);
    IOLog("NinpiaS0ix: wake: %s\n", gLastSummary);
}

IOReturn NinpiaS0ix::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                       void *param1, void *param2, void *param3, void *param4) {
    if (functionName) {
        if (functionName->isEqualTo("IOPlatformSleepAction"))   { onSleep();   return kIOReturnSuccess; }
        if (functionName->isEqualTo("IOPlatformWakeAction"))    { onWake();    return kIOReturnSuccess; }
        if (functionName->isEqualTo("IOPlatformQuiesceAction")) { onQuiesce(); return kIOReturnSuccess; }
        if (functionName->isEqualTo("IOPlatformActiveAction"))  { onActive();  return kIOReturnSuccess; }
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void NinpiaS0ix::stop(IOService *provider) {
    if (earlyRsmuCall) {
        thread_call_cancel_wait(earlyRsmuCall);
        thread_call_free(earlyRsmuCall);
        earlyRsmuCall = nullptr;
    }
    if (lateCall) {
        thread_call_cancel_wait(lateCall);
        thread_call_free(lateCall);
        lateCall = nullptr;
    }
    if (wakeProbe100ms) {
        __atomic_fetch_add(&wakeHbGen, 1u, __ATOMIC_RELEASE);
        thread_call_cancel_wait(wakeProbe100ms);
        thread_call_free(wakeProbe100ms);
        wakeProbe100ms = nullptr;
    }
    if (ecRestoreCall) {
        thread_call_cancel_wait(ecRestoreCall);
        thread_call_free(ecRestoreCall);
        ecRestoreCall = nullptr;
    }
    if (idleHoldCall) {
        thread_call_cancel_wait(idleHoldCall);
        thread_call_free(idleHoldCall);
        idleHoldCall = nullptr;
    }
    __atomic_store_n(&gClpcMode, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gChooseMode, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleSleepHold, false, __ATOMIC_RELEASE);
    if (pmInterest) {
        pmInterest->remove();
        pmInterest = nullptr;
    }
    ninpia::cppc::stopEngine();
    if (sysctlsRegistered) {
        for (struct sysctl_oid *o : kOids)
            sysctl_unregister_oid(o);
        sysctlsRegistered = false;
    }
    if (gPmRegistered) {
        pmUnRegister(&gPmDispatch);
        gPmRegistered = false;
        gSt.ready = 0;
    }
    if (pmJoined) {
        PMstop();
        pmJoined = false;
    }
    IOService::stop(provider);
}

void NinpiaS0ix::free() {
    gSelf = nullptr;
    gLivePmcReg = nullptr;
    OSSafeReleaseNULL(ecDev);
    for (uint32_t i = 0; i < kNumAcpiDevs; i++)
        OSSafeReleaseNULL(acpiDevs[i]);
    for (uint32_t i = 0; i < pciCount; i++)
        OSSafeReleaseNULL(pciList[i].dev);
    pciCount = 0;
    metricsVirt = nullptr;
    OSSafeReleaseNULL(metricsMap);
    OSSafeReleaseNULL(rootPciDev);
    fchReg = nullptr;
    OSSafeReleaseNULL(fchMap);
    pmcReg = nullptr;
    OSSafeReleaseNULL(pmcMap);
    hpetReg = nullptr;
    OSSafeReleaseNULL(hpetMap);
    gFchSmiReg = nullptr;
    OSSafeReleaseNULL(fchSmiMap);
    gFchGpioReg = nullptr;
    OSSafeReleaseNULL(fchGpioMap);
    gIoapicReg = nullptr;
    OSSafeReleaseNULL(ioapicMap);
    gEcRamReg = nullptr;
    OSSafeReleaseNULL(ecRamMap);
    gLapicReg = nullptr;
    OSSafeReleaseNULL(lapicMap);
    if (pmcLock) {
        IOLockFree(pmcLock);
        pmcLock = nullptr;
    }
    IOService::free();
}

namespace {

static int pmcLiveSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[128];
    volatile uint32_t *r = gLivePmcReg;
    if (!r) {
        snprintf(buf, sizeof(buf), "pmc_unmapped");
    } else {
        const uint32_t im = r[kPmcRegScratch / 4];
        const uint32_t s1 = r[kPmcRegScr1 / 4];
        const uint32_t s4 = r[kPmcRegScr4 / 4];
        snprintf(buf, sizeof(buf), "idlemask=0x%08x scr1=0x%08x scr4=0x%08x", im, s1, s4);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int pcieAspmSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[1024];
    buf[0] = '\0';
    if (gSelf)
        gSelf->formatPcieAspm(buf, sizeof(buf));
    else
        snprintf(buf, sizeof(buf), "not_ready");
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int ps3PulseSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)oidp; (void)arg1; (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (gSelf && val != 0)
        gSelf->runPs3Pulse(static_cast<uint32_t>(val));
    return 0;
}

static int fchSciMapSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[1024];
    volatile uint8_t *r = gFchSmiReg;
    if (!r) {
        snprintf(buf, sizeof(buf), "fch_smi_unmapped");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }
    size_t pos = 0;
    for (uint32_t i = 0; i < 64u && pos + 16 < sizeof(buf); i++) {
        const uint8_t m = r[0x40u + i];
        int w = snprintf(buf + pos, sizeof(buf) - pos, "%s%u:%u", pos ? " " : "", i, m & 0x1Fu);
        if (w > 0) pos += static_cast<size_t>(w);
    }
    const volatile uint32_t *pm = reinterpret_cast<const volatile uint32_t *>(r + 0x160u);
    for (uint32_t j = 0; j < 8u && pos + 20 < sizeof(buf); j++) {
        int w = snprintf(buf + pos, sizeof(buf) - pos, " pm%02x=%08x", 0x60u + j * 4u, pm[j]);
        if (w > 0) pos += static_cast<size_t>(w);
    }
    return SYSCTL_OUT(req, buf, pos + 1);
}

static int gpioDiagSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[1536];
    volatile uint32_t *g = gFchGpioReg;
    if (!g) {
        snprintf(buf, sizeof(buf), "fch_gpio_unmapped");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }
    size_t pos = 0;
    int w = snprintf(buf, sizeof(buf),
                     "g0=0x%08x g23=0x%08x g40=0x%08x master=0x%08x wsts0=0x%08x wsts1=0x%08x",
                     g[0], g[23], g[40], g[63], g[0x2F8 / 4], g[0x2FC / 4]);
    if (w > 0) pos = static_cast<size_t>(w);
    for (uint32_t i = 0; i < 184u && pos + 24 < sizeof(buf); i++) {
        if (i == 63u) continue;
        const uint32_t v = g[i];
        if (v != 0xFFFFFFFFu && (v & 0x3000E800u)) {
            w = snprintf(buf + pos, sizeof(buf) - pos, " p%u=0x%08x", i, v);
            if (w > 0) pos += static_cast<size_t>(w);
        }
    }
    if (pos + 80 < sizeof(buf)) {
        w = snprintf(buf + pos, sizeof(buf) - pos,
                     " | wake: g0_q=0x%08x g0_w=0x%08x w0=0x%08x w1=0x%08x n=%u",
                     gGpio0Quiesce, gGpio0Wake, gWsts0Wake, gWsts1Wake, gWakePinCount);
        if (w > 0) pos += static_cast<size_t>(w);
    }
    for (uint32_t k = 0; k < gWakePinCount && k < 16u && pos + 24 < sizeof(buf); k++) {
        w = snprintf(buf + pos, sizeof(buf) - pos, " wp%u=0x%08x", gWakePinIdx[k], gWakePinVal[k]);
        if (w > 0) pos += static_cast<size_t>(w);
    }
    return SYSCTL_OUT(req, buf, pos + 1);
}

static int ioapicWakeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[512];
    // Never write live IOAPIC IOREGSEL (0xFEC00000) at runtime: AppleAPICInterruptController
    // owns IOREGSEL/IOWIN concurrently. Report the quiesce-captured IRQ7/IRQ9 snapshots only.
    const uint16_t pm1Sts = pioInw(gPortPm1Sts), pm1En = pioInw(gPortPm1En);
    const uint32_t gpeSts = pioInl(gPortGpe0Sts), gpeEn = pioInl(gPortGpe0En);
    const uint8_t  ecSts  = pioInb(0x66u);
    int w = snprintf(buf, sizeof(buf),
                     "irq7_q=0x%08x_%08x irq9_q=0x%08x_%08x pm1_sts=0x%04x pm1_en=0x%04x gpe0_sts=0x%08x gpe0_en=0x%08x ec66=0x%02x | q: irq7=0x%08x irq9=0x%08x ec66=0x%02x drained=%u(0x%02x)",
                     gIrq7Quiesce, gIrq7HiQuiesce, gIrq9Quiesce, gIrq9HiQuiesce,
                     pm1Sts, pm1En, gpeSts, gpeEn, ecSts,
                     gIrq7Quiesce, gIrq9Quiesce, gEcStsQuiesce, gEcDrainedCnt, gEcLastCode);
    const size_t len = (w > 0 && static_cast<size_t>(w) < sizeof(buf)) ? static_cast<size_t>(w) : strlen(buf);
    return SYSCTL_OUT(req, buf, len + 1);
}

static void appendEcSnap(char *buf, size_t cap, size_t &pos, const char *tag, const EcRamSnap &s) {
    if (!s.valid || pos + 96 >= cap)
        return;
    int w = snprintf(buf + pos, cap - pos,
                     "%s%s: mver=%02x sver=%02x osfg=%02x wcam=%02x lidf=%02x s0i3=%02x mods=%02x lids=%02x acst=%02x",
                     pos ? " | " : "", tag,
                     s.mver, s.sver, s.osfg, s.wcam, s.lidf, s.s0i3, s.mods, s.lids, s.acst);
    if (w > 0) {
        const size_t rem = (pos < cap) ? (cap - 1 - pos) : 0;
        const size_t n = static_cast<size_t>(w);
        pos += (n < rem) ? n : rem;
    }
}

static int ecRamSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[768];
    buf[0] = '\0';
    if (!gEcRamReg) {
        snprintf(buf, sizeof(buf), "erax_unmapped");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }
    EcRamSnap live{};
    ecRamCapture(live);
    size_t pos = 0;
    appendEcSnap(buf, sizeof(buf), pos, "live", live);
    appendEcSnap(buf, sizeof(buf), pos, "boot", gEcSnapBoot);
    appendEcSnap(buf, sizeof(buf), pos, "slp0", gEcSnapSleepPre);
    appendEcSnap(buf, sizeof(buf), pos, "slp1", gEcSnapSleepPost);
    appendEcSnap(buf, sizeof(buf), pos, "wk0",  gEcSnapWakePre);
    appendEcSnap(buf, sizeof(buf), pos, "wk1",  gEcSnapWakePost);
    return SYSCTL_OUT(req, buf, pos + 1);
}

static int ecDumpSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[768];
    volatile uint8_t *r = gEcRamReg;
    if (!r) {
        snprintf(buf, sizeof(buf), "erax_unmapped");
        return SYSCTL_OUT(req, buf, strlen(buf) + 1);
    }
    size_t pos = 0;
    for (uint32_t row = 0; row < 256u && pos + 44 < sizeof(buf); row += 16u) {
        int w = snprintf(buf + pos, sizeof(buf) - pos, "%s%02x:", row ? " " : "", row);
        if (w > 0) pos += static_cast<size_t>(w);
        for (uint32_t col = 0; col < 16u && pos + 3 < sizeof(buf); col++) {
            w = snprintf(buf + pos, sizeof(buf) - pos, "%02x", r[row + col]);
            if (w > 0) pos += static_cast<size_t>(w);
        }
    }
    return SYSCTL_OUT(req, buf, pos + 1);
}

static bool parseU32Tok(const char *&p, uint32_t &out) {
    while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\n' || *p == '\r') p++;
    if (!*p) return false;
    uint32_t base = 10u;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16u;
        p += 2;
    }
    uint32_t v = 0;
    bool any = false;
    while (*p) {
        uint32_t d = 99u;
        if (*p >= '0' && *p <= '9') d = static_cast<uint32_t>(*p - '0');
        else if (base == 16u && *p >= 'a' && *p <= 'f') d = static_cast<uint32_t>(*p - 'a' + 10);
        else if (base == 16u && *p >= 'A' && *p <= 'F') d = static_cast<uint32_t>(*p - 'A' + 10);
        else break;
        v = v * base + d;
        any = true;
        p++;
    }
    if (!any) return false;
    out = v;
    return true;
}

static int rsmuStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[512];
    if (gSelf)
        gSelf->formatRsmuStat(buf, sizeof(buf));
    else
        snprintf(buf, sizeof(buf), "not_ready");
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static bool rsmuMsgAllowed(uint32_t msg) {
    switch (msg) {
    case 0x01u: // TestMessage
    case 0x02u: // GetSmuVersion
    case 0x11u: // SetACPowerSource
    case 0x12u: // SetDCPowerSource
    case 0x14u: // SetStapmLimit
    case 0x15u: // SetFastPptLimit
    case 0x16u: // SetSlowPptLimit
    case 0x17u: // SetSlowPptTimeConstant
    case 0x18u: // SetStapmTimeConstant
    case 0x19u: // SetTctlTempLimit
    case 0x20u: // SetP3tPeakPowerLimit
        return true;
    default:
        return false;
    }
}

static int rsmuSendSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char cmd[96] = "idle";
    int changed = 0;
    int err = sysctl_io_string(req, cmd, sizeof(cmd), 0, &changed);
    if (err || !changed || !gSelf)
        return err;
    const char *p = cmd;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "auto", 4) == 0 && (p[4] == '\0' || p[4] == ' ' || p[4] == '\n')) {
        return (gSelf->applyRsmuProfile(0) == -5) ? EBUSY : 0;
    }
    if (strncmp(p, "ac", 2) == 0 && (p[2] == '\0' || p[2] == ' ' || p[2] == '\n')) {
        return (gSelf->applyRsmuProfile(1) == -5) ? EBUSY : 0;
    }
    if (strncmp(p, "dc15", 4) == 0 && (p[4] == '\0' || p[4] == ' ' || p[4] == '\n')) {
        return (gSelf->applyRsmuProfile(3) == -5) ? EBUSY : 0;
    }
    if (strncmp(p, "dc10", 4) == 0 && (p[4] == '\0' || p[4] == ' ' || p[4] == '\n')) {
        return (gSelf->applyRsmuProfile(4) == -5) ? EBUSY : 0;
    }
    if (strncmp(p, "dc", 2) == 0 && (p[2] == '\0' || p[2] == ' ' || p[2] == '\n')) {
        return (gSelf->applyRsmuProfile(2) == -5) ? EBUSY : 0;
    }
    if (p[0] == 's' && p[1] == 'm' && p[2] == 'n' && (p[3] == ' ' || p[3] == '\t')) {
        p += 3;
        uint32_t addr = 0;
        if (!parseU32Tok(p, addr) || (addr & 3u) != 0)
            return EINVAL;
        (void)gSelf->smnPeek(addr);
        return 0;
    }
    uint32_t msg = 0, arg0 = 0, arg1 = 0;
    if (!parseU32Tok(p, msg))
        return EINVAL;
    if (!rsmuMsgAllowed(msg))
        return EPERM;
    (void)parseU32Tok(p, arg0);
    (void)parseU32Tok(p, arg1);
    uint32_t resp = 0, out0 = 0;
    const int rc = gSelf->rsmuSend(msg, arg0, arg1, &resp, &out0);
    return (rc == -5) ? EBUSY : 0;
}

static int idleStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[256];
    uint64_t c1 = 0, c2 = 0, c3 = 0, skip = 0;
    for (uint32_t i = 0; i < kMaxCpus; i++) {
        c1   += gWake[i].idleC1;
        c2   += gWake[i].idleC2;
        c3   += gWake[i].idleC3;
        skip += gWake[i].idleSkip;
    }
    const uint64_t tot = c1 + c2 + c3;
    const uint64_t pct = tot ? ((c3 * 100ull) / tot) : 0ull;
    int w = snprintf(buf, sizeof(buf),
                     "no_idle=%d mode=%d c3_min_us=%d adapt=%d floor_us=%d hold=%d trips=%u c1=%llu c2=%llu c3=%llu skip=%llu c3_pct=%llu%%",
                     gNoIdle, gIdleMode, gIdleC3MinUs, gIdleAdaptC3, gIdleC3FloorUs,
                     __atomic_load_n(&gIdleSleepHold, __ATOMIC_ACQUIRE) ? 1 : 0,
                     gIdleHoldTrips, c1, c2, c3, skip, pct);
    const size_t len = (w > 0 && static_cast<size_t>(w) < sizeof(buf)) ? static_cast<size_t>(w) : strlen(buf);
    return SYSCTL_OUT(req, buf, len + 1);
}

static int clpcModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    const int prev = __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE);
    int v = prev;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v == -1) {
        for (uint32_t i = 0; i < kMaxCpus; i++) {
            gClpc[i].msrWrites    = 0;
            gClpc[i].msrSkips     = 0;
            gClpc[i].msrHystSkips = 0;
            gClpc[i].maxCbTsc     = 0;
            gClpc[i].rtGuardHits  = 0;
            gClpc[i].offCoreCalls = 0;
            gClpc[i].offCoreBlock = 0;
            gClpc[i].thermAdjHits = 0;
            for (int t = 0; t < NINPIA_CLPC_TIER_COUNT; t++) gClpc[i].tierCnt[t] = 0;
            for (int q = 0; q < 8; q++) { gClpc[i].tQosCnt[q] = 0; gClpc[i].pQosCnt[q] = 0; }
            gChoose[i].calls = gChoose[i].warm = gChoose[i].golden = gChoose[i].smtSpill = gChoose[i].fallback = gChoose[i].cc6Pack = gChoose[i].bgSmtPack = gChoose[i].ecorePack = gChoose[i].maxTsc = 0;
        }
        __atomic_store_n(&gClpcRtCalls, 0ull, __ATOMIC_RELEASE);
        return 0;
    }
    if (v < 0 || v > 2)
        return EINVAL;
    if (v > 0 && gNoClpc)
        return ENODEV;
    if (v == 2) {
        if (!gClpcSupported)
            return ENODEV;
        if (prev != 2 && !cppcIsSleepHeld())
            clpcRefreshAllCpus(true);
    } else if (v == 1 && gClpcSupported && prev != 1 && !cppcIsSleepHeld()) {
        clpcRefreshAllCpus(false);
    }
    __atomic_store_n(&gClpcMode, v, __ATOMIC_RELEASE);
    return 0;
}

static int clpcAcSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = __atomic_load_n(&gClpcAc, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v != 0 && v != 1)
        return EINVAL;
    __atomic_store_n(&gClpcAc, v, __ATOMIC_RELEASE);
    return 0;
}

static int chooseModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    const int prev = __atomic_load_n(&gChooseMode, __ATOMIC_ACQUIRE);
    int v = prev;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v < 0 || v > 2)
        return EINVAL;
    if (v > 0 && (gNoClpc || gNoChoose))
        return ENODEV;
    if (v == 2 && prev != 2 && gClpcSupported)
        clpcRefreshAllCpus(false);
    __atomic_store_n(&gChooseMode, v, __ATOMIC_RELEASE);
    return 0;
}

static int ecoreCntSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = __atomic_load_n(&gEcoreCnt, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v < 0 || v > 4)
        return EINVAL;
    __atomic_store_n(&gEcoreCnt, v, __ATOMIC_RELEASE);
    clpcUpdateEcoreMask();
    return 0;
}

static int uiFastPidsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char out[160];
    const uint32_t curCnt = __atomic_load_n(&gUiFastPidCount, __ATOMIC_ACQUIRE);
    size_t pos = 0;
    for (uint32_t i = 0u; i < curCnt && i < NINPIA_UI_FAST_PIDS_MAX; i++) {
        const int w = snprintf(out + pos, sizeof(out) - pos, "%s%d", (i ? "," : ""), gUiFastPids[i]);
        if (w > 0 && static_cast<size_t>(w) < sizeof(out) - pos) pos += static_cast<size_t>(w);
    }
    const int w2 = snprintf(out + pos, sizeof(out) - pos, "%shits=%llu", (pos ? " " : ""),
                            static_cast<unsigned long long>(__atomic_load_n(&gUiFastBoostHits, __ATOMIC_RELAXED)));
    if (w2 > 0 && static_cast<size_t>(w2) < sizeof(out) - pos) pos += static_cast<size_t>(w2);
    out[pos < sizeof(out) ? pos : sizeof(out) - 1] = '\0';

    int err = SYSCTL_OUT(req, out, strlen(out) + 1);
    if (err || !req->newptr)
        return err;

    char in[128];
    const size_t nlen = (req->newlen < sizeof(in) - 1) ? req->newlen : (sizeof(in) - 1);
    err = SYSCTL_IN(req, in, nlen);
    if (err)
        return err;
    in[nlen] = '\0';

    int parsed[NINPIA_UI_FAST_PIDS_MAX] = {};
    const uint32_t n = ninpia_clpc_parse_fast_pids(in, parsed, NINPIA_UI_FAST_PIDS_MAX);
    // Publish with count=0 barrier so lock-free IF=0 readers never observe half-written PIDs.
    __atomic_store_n(&gUiFastPidCount, 0u, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < NINPIA_UI_FAST_PIDS_MAX; i++) {
        gUiFastPids[i] = (i < n) ? parsed[i] : 0;
    }
    __atomic_store_n(&gUiFastPidCount, n, __ATOMIC_RELEASE);
    return 0;
}

static int clpcStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[1536];
    uint64_t writes = 0, skips = 0, hystSkips = 0, maxTsc = 0, rtGuard = 0, offCalls = 0, offBlk = 0, thermHits = 0;
    uint64_t tier[NINPIA_CLPC_TIER_COUNT] = {};
    uint64_t tq[8] = {}, pq[8] = {};
    uint32_t readyCpus = 0, seenCpus = 0;

    for (uint32_t i = 0; i < kMaxCpus; i++) {
        const ClpcSlot &sl = gClpc[i];
        writes    += sl.msrWrites;
        skips     += sl.msrSkips;
        hystSkips += sl.msrHystSkips;
        rtGuard   += sl.rtGuardHits;
        offCalls  += sl.offCoreCalls;
        offBlk    += sl.offCoreBlock;
        thermHits += sl.thermAdjHits;
        if (sl.maxCbTsc > maxTsc) maxTsc = sl.maxCbTsc;
        uint64_t cTot = 0;
        for (int t = 0; t < NINPIA_CLPC_TIER_COUNT; t++) { tier[t] += sl.tierCnt[t]; cTot += sl.tierCnt[t]; }
        for (int q = 0; q < 8; q++) { tq[q] += sl.tQosCnt[q]; pq[q] += sl.pQosCnt[q]; }
        if (__atomic_load_n(&sl.cppcReady, __ATOMIC_ACQUIRE) != 0u) readyCpus++;
        if (cTot > 0 || sl.caps.highest > 0) seenCpus++;
    }

    const uint64_t maxNs = (gTscPerMs > 0) ? ((maxTsc * 1000000ull) / gTscPerMs) : 0ull;
    const uint64_t totalSkips = skips + hystSkips;
    const uint64_t reqTot = writes + totalSkips;
    const uint64_t dedupPct = reqTot ? ((totalSkips * 100ull) / reqTot) : 0ull;

    size_t pos = 0;
    auto append = [&](int w) {
        if (w <= 0) return;
        const size_t rem = (pos < sizeof(buf)) ? (sizeof(buf) - 1 - pos) : 0;
        const size_t n = static_cast<size_t>(w);
        pos += (n < rem) ? n : rem;
    };

    uint64_t chCalls = 0, chWarm = 0, chGolden = 0, chSmt = 0, chFb = 0, chCc6 = 0, chBgSmt = 0, chEcore = 0, chMaxTsc = 0;
    for (uint32_t i = 0; i < kMaxCpus; i++) {
        chCalls  += gChoose[i].calls;
        chWarm   += gChoose[i].warm;
        chGolden += gChoose[i].golden;
        chSmt    += gChoose[i].smtSpill;
        chFb     += gChoose[i].fallback;
        chCc6    += gChoose[i].cc6Pack;
        chBgSmt  += gChoose[i].bgSmtPack;
        chEcore  += gChoose[i].ecorePack;
        if (gChoose[i].maxTsc > chMaxTsc) chMaxTsc = gChoose[i].maxTsc;
    }
    const uint64_t chMaxNs = (gTscPerMs > 0) ? ((chMaxTsc * 1000000ull) / gTscPerMs) : 0ull;

    append(snprintf(buf + pos, sizeof(buf) - pos,
                    "no_clpc=%d sup=%d mode=%d ac=%d cpus=%u ready=%u rt_act=%d rt_calls=%llu rt_cstate=%d rt_guard=%llu bg_cap=%d dcfg=%d dcnm=%d ecore=%d(mask=0x%x,cap=%d) hold_us=%d bghold_us=%d max_cb_ns=%llu wr=%llu skip=%llu hyst=%llu dedup=%llu%%\n"
                    "choose: no=%d mode=%d margin=%d pack=%d bgpack=%d calls=%llu warm=%llu golden=%llu cc6pack=%llu bgsmt=%llu ecorepack=%llu smt=%llu fb=%llu max_ns=%llu\n"
                    "offcore: no=%d mode=%d calls=%llu blk=%llu therm_en=%d therm_c=%d adj=%llu\n"
                    "tiers: idle=%llu rt=%llu fg=%llu norm=%llu util=%llu bg=%llu\n"
                    "tqos[0..7]: %llu %llu %llu %llu %llu %llu %llu %llu\n"
                    "pqos[0..7]: %llu %llu %llu %llu %llu %llu %llu %llu\n"
                    "cpus:",
                    gNoClpc, gClpcSupported, __atomic_load_n(&gClpcMode, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&gClpcAc, __ATOMIC_ACQUIRE),
                    seenCpus, readyCpus,
                    __atomic_load_n(&gClpcRtActive, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&gClpcRtCalls, __ATOMIC_ACQUIRE),
                    gClpcRtCstate, rtGuard, gClpcProf.bg_cap_mode,
                    gClpcProf.dc_max_perf_fg, gClpcProf.dc_max_perf_norm,
                    __atomic_load_n(&gEcoreCnt, __ATOMIC_ACQUIRE),
                    __atomic_load_n(&gEcoreMask, __ATOMIC_ACQUIRE),
                    gClpcProf.ecore_max_perf,
                    gClpcDownHoldUs, gClpcBgUpHoldUs,
                    maxNs, writes, skips, hystSkips, dedupPct,
                    gNoChoose, __atomic_load_n(&gChooseMode, __ATOMIC_ACQUIRE), gChooseMargin, gChoosePack, gChooseBgSmt,
                    chCalls, chWarm, chGolden, chCc6, chBgSmt, chEcore, chSmt, chFb, chMaxNs,
                    gNoOffCore, __atomic_load_n(&gOffCoreMode, __ATOMIC_ACQUIRE), offCalls, offBlk,
                    gClpcThermEn, __atomic_load_n(&gClpcThermTempC, __ATOMIC_ACQUIRE), thermHits,
                    tier[0], tier[1], tier[2], tier[3], tier[4], tier[5],
                    tq[0], tq[1], tq[2], tq[3], tq[4], tq[5], tq[6], tq[7],
                    pq[0], pq[1], pq[2], pq[3], pq[4], pq[5], pq[6], pq[7]));

    static const char kTierChar[NINPIA_CLPC_TIER_COUNT] = { 'I', 'R', 'F', 'N', 'U', 'B' };
    for (uint32_t i = 0; i < kMaxCpus && pos + 24 < sizeof(buf); i++) {
        const ClpcSlot &sl = gClpc[i];
        if (sl.caps.highest == 0 && sl.tierCnt[0] == 0 && sl.tierCnt[3] == 0)
            continue;
        const uint8_t tc = (sl.curTier < NINPIA_CLPC_TIER_COUNT) ? sl.curTier : 3u;
        append(snprintf(buf + pos, sizeof(buf) - pos, " %u:%c/%u/%u(%u)",
                        i, kTierChar[tc], sl.curEpp, sl.curMaxPerf, sl.caps.highest));
    }
    return SYSCTL_OUT(req, buf, pos + 1);
}

} // namespace
