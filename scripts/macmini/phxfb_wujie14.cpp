// PhxFB: the 780M's display as an IOFramebuffer that PhxAccel (NMXAccel) composites for WindowServer.
// Like NullMoth's NMIntelFB (phase 1), it takes over the mode the firmware (GOP) already lit, at boot in place of the
// firmware framebuffer (IONDRV), and writes nothing to the display engine: the scan-out surface is the boot console's
// (IOPlatformExpert::getConsoleInfo), the accelerator's display pipe copies each finished frame into a write-combined CPU
// mapping of it, and a timer at the panel's refresh (measured on the display engine, measureRefresh) stands in for the VBL
// interrupt WindowServer paces an accelerated display on.
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <libkern/OSAtomic.h>
#include <IOKit/IOCommandGate.h>
#include <sys/sysctl.h>
#include "nvrm_vram_abi.h"
#include "nvrm_gpuva_abi.h"
#include "phx_panel_timing.h"
#include "phxscale_tables_wujie14.h"

void phxAgdcInstall();   // phxagdc.cpp: the AppleGraphicsDeviceControl that reports this panel (debug.phxagdc)
void phxAgdcRemove();
void phxHoldInit(IOService *fb, unsigned bootHoldSec);   // phxagdc.cpp: debug.phxfb_hold keeps this framebuffer (and so the GPU) busy
void phxHoldAdd(IOService *fb);

#define PFBLOG(fmt, ...) IOLog("PhxFB: " fmt "\n", ##__VA_ARGS__)

static int gAlias = 1;
static bool gAliasSysctl;
SYSCTL_INT(_debug, OID_AUTO, phxfb_alias, CTLFLAG_RW | CTLFLAG_LOCKED, &gAlias, 0,
           "1 = frames are copied into the scan-out through its system-RAM address (the carve-out), 0 = through the GPU's BAR");

// DCN 3.1.4 hardware zero-copy scanout (VMID 15 flat 4 KiB PTEs -> scattered system-RAM IOSurface pages).
// Global across Head 0 (eDP), Head 1 (HDMI), Head 2 (USB-C DP#1), Head 3 (USB-C DP#2): 20 x 40 MiB VA slots (5 per head).
// Default OFF (0) for 100% safe boot; enable live via: sudo sysctl -w debug.phxfb_zerocopy=1
volatile int gPhxZeroCopy = 0;
volatile bool gPhxBlDark = false;
volatile uint64_t gPhxHead0CopySeq = 0;
static int gWakeDeflash = 1;
static SInt64 gBlDeflashOk = 0, gBlDeflashTmo = 0, gBlDeflashFlipMs = 0, gBlDeflashLastMs = 0, gBlZeroGuard = 0;
static SInt64 gZcFlips = 0, gZcFlipsH1 = 0, gZcFlipsH2 = 0, gZcFlipsH3 = 0, gZcHits = 0, gZcMisses = 0, gZcFaults = 0, gZcFlipUs = 0;
static int phxfb_zerocopy_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zerocopy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, phxfb_zerocopy_sysctl, "I",
            "1 = DCN 3.1.4 VMID15 hardware zero-copy scanout (opt-in), 0 = SSE copy baseline");
static int phxfb_bldark_sysctl SYSCTL_HANDLER_ARGS {
    int v = gPhxBlDark ? 1 : 0;
    return sysctl_handle_int(oidp, &v, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_bl_dark, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            NULL, 0, phxfb_bldark_sysctl, "I",
            "1 = head 0 panel marked dark (gPhxBlDark); 0 = awake");
SYSCTL_INT(_debug, OID_AUTO, phxfb_wake_deflash, CTLFLAG_RW | CTLFLAG_LOCKED, &gWakeDeflash, 0,
           "1 = cut PANEL_BLON before zcDisable and hold PANEL_BLON on display wake until fresh frame latches on OTG0");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_deflash_ok,      CTLFLAG_RD | CTLFLAG_LOCKED, &gBlDeflashOk,     "display wakes revealed after fresh-frame OTG0 VSYNC latch");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_deflash_tmo,     CTLFLAG_RD | CTLFLAG_LOCKED, &gBlDeflashTmo,    "display wakes revealed via 250ms safety timeout");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_deflash_flip_ms, CTLFLAG_RD | CTLFLAG_LOCKED, &gBlDeflashFlipMs, "wait duration (ms) from displayPower(true) to first fresh flip");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_deflash_last_ms, CTLFLAG_RD | CTLFLAG_LOCKED, &gBlDeflashLastMs, "wait duration (ms) of latest display-wake reveal");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_bl_zero_guard,   CTLFLAG_RD | CTLFLAG_LOCKED, &gBlZeroGuard,     "post-wake transient linear-brightness=0 cuts suppressed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_flips,    CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFlips,   "DCN zero-copy frames flipped (all heads)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_flips_h1, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFlipsH1, "DCN zero-copy frames flipped on head 1 (HDMI)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_flips_h2, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFlipsH2, "DCN zero-copy frames flipped on head 2 (USB-C DP#1)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_flips_h3, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFlipsH3, "DCN zero-copy frames flipped on head 3 (USB-C DP#2)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_hits,     CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHits,    "DCN zero-copy PTE cache hits");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_misses,   CTLFLAG_RD | CTLFLAG_LOCKED, &gZcMisses,  "DCN zero-copy PTE cache misses (page walk + TLB reload)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_faults,   CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFaults,  "DCN VM faults caught by circuit breaker");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_flip_us,  CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFlipUs,  "latest DCN zero-copy flip duration in microseconds");

static constexpr unsigned kZcMaxHeads     = 4;
static constexpr unsigned kZcSlotsPerHead = 5;   // 5 x 40 MiB per head -> 20 total slots
static constexpr unsigned kZcTotalSlots   = kZcMaxHeads * kZcSlotsPerHead; // 20
static constexpr uint64_t kZcSlotPages    = 10240ull;                  // 40 MiB per slot (covers 2880x1800, 3840x2400, 3840x2160)
static constexpr uint64_t kZcSlotBytes    = kZcSlotPages * 4096ull;    // 0x02800000
static constexpr uint64_t kZcPtOff        = 0x02600000ull;             // BAR0 VRAM +38 MiB
static constexpr uint64_t kZcPtBytes      = kZcTotalSlots * kZcSlotPages * 8ull; // 0x00190000 (1600 KiB, < 0x2800000 DMUB CW3)
static constexpr uint64_t kZcVaBase       = 0x00007FFE00000000ull;     // High 47-bit VA outside FB & SYS_APERTURE
static constexpr uint64_t kZcPteSysFlags  = 0x77ull | (4ull << 48);    // VALID | SYSTEM | SNOOPED | EXEC | R | W | MTYPE 4
static constexpr uint64_t kZcPteVramFlags = 0x71ull;                   // Safe VRAM fallback PTE

static IOLock *gZcLock = nullptr;
static IOMemoryMap *gZcPtMap = nullptr;
static uint64_t gZcFbPhys = 0, gZcHomeMc0 = 0, gZcPdAddr = 0;
static bool gZcCtxInited = false;
static volatile bool gZcGlobalTripped = false;
static void zcDisableAllHeads();

// The VBL tick. XNU's timer coalescing moves a kernel deadline by up to an eighth of its delay, at most 1 ms, so a
// 120 Hz tick could land anywhere in the first millisecond after the vblank it stands for. The system-critical urgency
// that is never moved is not exported to kexts (thread_call_enter_delayed_with_leeway), so the tick is armed 1.5 ms
// early and re-armed for its deadline from there, each stage with an eighth of the previous slop, until less than
// 50 us remain (debug.phxfb_vbl_staged, 0 = one plain deadline). The lateness of each tick is summed for the
// measurements, and nvrm-accel.cpp times its presents against the last tick (gPhxVblLastAbs, gPhxFrameAbs).
static int gVblStaged = 1;
static SInt64 gVblN, gVblLateUsSum, gVblLateUsMax;
// Per head (IOFBDependentIndex; the accelerator has room for five): panel = 0, HDMI = 1 (phxfb2=1), USB-C DP = 2 (phxfb3=1).
enum { kPhxHeads = 5 };
uint64_t gPhxVblLastAbs[kPhxHeads], gPhxFrameAbs[kPhxHeads];
volatile uint64_t gPhxVblSeq[kPhxHeads];   // ticks so far, counted before the handlers run: the display pipe completes on the next one
SYSCTL_INT(_debug, OID_AUTO, phxfb_vbl_staged, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblStaged, 0,
           "1 = the VBL tick is armed early and re-armed until its deadline (little coalescing slop), 0 = one plain deadline");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_n, CTLFLAG_RD | CTLFLAG_LOCKED, &gVblN, "VBL ticks fired");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_late_us_sum, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLateUsSum, "microseconds the VBL ticks fired past their deadlines, summed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_late_us_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLateUsMax, "the latest VBL tick, microseconds past its deadline (writable: 0 restarts it)");

static struct sysctl_oid *const kFbOids[] = { &sysctl__debug_phxfb_alias, &sysctl__debug_phxfb_vbl_staged, &sysctl__debug_phxfb_vbl_n,
                                              &sysctl__debug_phxfb_vbl_late_us_sum, &sysctl__debug_phxfb_vbl_late_us_max,
                                              &sysctl__debug_phxfb_zerocopy, &sysctl__debug_phxfb_bl_dark,
                                              &sysctl__debug_phxfb_wake_deflash, &sysctl__debug_phxfb_deflash_ok,
                                              &sysctl__debug_phxfb_deflash_tmo, &sysctl__debug_phxfb_deflash_flip_ms,
                                              &sysctl__debug_phxfb_deflash_last_ms, &sysctl__debug_phxfb_bl_zero_guard,
                                              &sysctl__debug_phxfb_zc_flips, &sysctl__debug_phxfb_zc_flips_h1, &sysctl__debug_phxfb_zc_flips_h2, &sysctl__debug_phxfb_zc_flips_h3,
                                              &sysctl__debug_phxfb_zc_hits,
                                              &sysctl__debug_phxfb_zc_misses, &sysctl__debug_phxfb_zc_faults,
                                              &sysctl__debug_phxfb_zc_flip_us };

// The panel's backlight is the display block's PWM (DCN 3.1.4 PWRSEQ0, segment 2 base 0x34c0): ACPI's _BCM only asks the
// GPU driver through ATIF (AFN7), and the firmware leaves the PWM on at full duty (period 4000, 12 bits). It is set as
// Linux's panel_cntl does without DMUB: lock the group, write the active count, unlock, wait for the pending update.
// tools/phxctl/phxbl does the same from user space. -phxbloff leaves the panel without a brightness control.
enum : uint32_t { kBlPwrSeq = 0x34c0 + 0x2f14, kBlCntl = 0x34c0 + 0x2f19, kBlPeriod = 0x34c0 + 0x2f1b, kBlLock = 0x34c0 + 0x2f1c };
// The firmware runs both PWM generators, PWRSEQ0 and PWRSEQ1 (+0x6c), at full duty, and PWRSEQ0 alone left the panel's
// brightness as it was (2026-10-25: eDP DPCD 0x721 says the panel follows its PWM pin): both get the level.
static constexpr uint32_t kBlSeqs[] = { 0, 0x2f85 - 0x2f19 };
static constexpr uint32_t kBlMax = 1024;   // the brightness parameter's range
class PhxAMDFB;
static bool gFbSelfHead2();
static bool gFbSelfHead3();
static IOService *phxBacklightCreate(PhxAMDFB *fb);
static PhxAMDFB *gPhxPanel = nullptr;   // head 0
static volatile bool gWsAsleep = false; // WindowServer has the displays asleep (kIOWindowServerActiveAttribute 4)
static thread_call_t gPanelCall = nullptr;

// External heads: head 1 (HDMI, +0x06000000, 48 MiB), head 2 (USB-C DP#1, +0x0A000000, 48 MiB),
// head 3 (USB-C DP#2, +0x0D000000, 44 MiB) -> ends at 0x0FC00000, clear of VCN (0x4000000..0x4AB1000) & PSP TMR (0x10000000).
enum { kPhxExtHeads = 3 };
static constexpr uint64_t headVramOff(unsigned head) {
    return head == 1 ? 0x06000000ull : head == 2 ? 0x0A000000ull : 0x0D000000ull;
}
static constexpr uint64_t headVramBytes(unsigned head) {
    return head == 3 ? (44ull << 20) : (48ull << 20);
}
struct PhxFB1Config {
    uint32_t version;          // 1
    uint32_t online;           // 1 = a monitor is lit with the mode below, 0 = nothing connected
    uint32_t width, height, pitchPixels, refreshMilliHz;
    uint32_t pixelClockKHz, hTotal, hSyncStart, hSyncEnd, vTotal, vSyncStart, vSyncEnd;
    uint32_t syncFlags;        // bit 0 = positive hsync, bit 1 = positive vsync
    uint32_t edidLen;          // 0, or a multiple of 128
    uint8_t  edid[1024];
};

static volatile UInt32 gAllocCookieSeq = 1;
static inline uint64_t nextAllocCookie() {
    uint32_t c = (uint32_t)OSIncrementAtomic(&gAllocCookieSeq);
    return 0x5048580000000000ull | (c ? c : 1);
}

class PhxAMDFB : public IOFramebuffer {
    OSDeclareDefaultStructors(PhxAMDFB)
private:
    IOPCIDevice *fPCI = nullptr;
    IOMemoryMap *fSurfMap = nullptr;   // write-combined CPU view of the scan-out surface through the BAR
    // The same surface through its system-RAM address: the 780M's VRAM is a carve-out of system memory, and amdgpu maps
    // it there on APUs rather than through the BAR. Through the BAR a 2560x1600 frame took ~110 ms to copy (~7 fps, the
    // whole desktop lagged, 2026-10-20). This view comes out write-back although it asks for write-combined (frames
    // copied with plain stores stayed in the CPU cache: stripes), so the display pipe writes it with non-temporal stores.
    IOMemoryMap *fAliasMap = nullptr;
    IOMemoryMap *fMmio = nullptr;      // BAR5, for the backlight PWM
    IOService *fBacklight = nullptr;   // the brightness parameter handler, named "backlight"
    unsigned fAliasTries = 0;
    volatile UInt32 fAliasBusy = 0;
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl[4], fConnect;   // IOFramebuffer itself and, when it asks, IOAccelDisplayPipe each register a VBL handler
    unsigned fHead = 0;                // 0 = built-in panel, 1 = HDMI (phxfb2=1), 2 = USB-C DP (phxfb3=1)
    PhxAMDFB *fExt[kPhxExtHeads] = {}; // head 0 owns the extra heads it created
    bool extOnline() const { for (PhxAMDFB *e : fExt) if (e && e->fOnline) return true; return false; }
    volatile bool fOnline = true, fVblRun = false;
    IODisplayModeID fModeID = 1;       // bumped on each external mode update
    PhxFB1Config fCfg = {};
    uint32_t fConnPower = 1;
    thread_call_t fVblTimer = nullptr;
    uint64_t fVblNext = 0;
    volatile bool fStopping = false;
    bool fBeside = false;   // another framebuffer (the firmware's IONDRV one) already drives this GPU: not the console
    IOPhysicalAddress fBase = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0;
    static constexpr uint64_t kFrameNs = 16666667ull;   // 60 Hz, when the refresh cannot be measured
    uint64_t fFrameNs = kFrameNs;
    uint32_t fRefreshMilliHz = 60000, fNativeRefreshMilliHz = 60000, fHTotal = 0, fVTotal = 0;
    IODisplayModeID fCurModeID = 1;
    bool fHiRes = false;         // advertise kDisplayModeValidForHiResFlag (-phxhidpioff disables)
    bool fXModes = false;        // advertise DCN3.14 DSCL0 scaled rasters (-phxscaleoff disables)
    bool fDualRefresh = false;   // advertise 60 Hz paired modes alongside 120 Hz (-phxrefreshoff disables)
    // Scaled rasters for WUJIE 14 (2880x1800 panel):
    //   x=0: 3360x2100 -> 1680x1050 HiDPI (pitch 3392, 64-px aligned)
    //   x=1: 3840x2400 -> 1920x1200 HiDPI (pitch 3840, 64-px aligned)
    //   x=2: 2560x1600 -> 1280x800  HiDPI (pitch 2560, 64-px aligned)
    static constexpr uint32_t kXW[3]     = { 3360, 3840, 2560 };
    static constexpr uint32_t kXH[3]     = { 2100, 2400, 1600 };
    static constexpr uint32_t kXPitch[3] = { 3392, 3840, 2560 };
    static_assert(kXPitch[0] % 64 == 0 && kXPitch[1] % 64 == 0 && kXPitch[2] % 64 == 0,
                  "HUBP0 surface pitch must be a multiple of 64 pixels");
    // 36 MiB buffer at VRAM +0x16000000: 22 MiB above 74 MiB PSP TMR (0x10000000..0x14A00000),
    // and 122 MiB below DMUB mailbox at top of 512 MiB UMA carve-out (0x1FE00000).
    static constexpr uint64_t kXOff = 0x16000000ull, kXBytes = 0x2400000ull;
    int fXCur = -1;              // active scaled slot (0..2), -1 = native 2880x1800
    unsigned fXTick = 0;
    IOMemoryMap *fXMap = nullptr;
    uint64_t fXPhys = 0, fXMc = 0;
    IOLock *fXLock = nullptr;
    enum { kXSaveMax = 40 };
    PhxRegVal fXSave[kXSaveMax] = {};
    unsigned fXSaveN = 0;
    phx::PanelTiming fPanelTiming = {};
    bool fPanelTimingValid = false;
    // Per-head Zero-Copy slot cache (maps into shared global 18-slot DCN_VM_CTX15 PTE table via gZcPtMap)
    struct ZcSlot {
        IOMemoryDescriptor *md = nullptr;
        uint64_t cookie = 0;
        uint64_t numPages = 0;
        uint64_t dirtyPages = 0;
        uint64_t lastUse = 0;
        bool valid = false;
    };
    ZcSlot fZcSlots[kZcSlotsPerHead] = {};
    uint64_t fZcLastVa = 0, fZcUseSeq = 0;
    uint32_t fZcOrigTlb = 0, fZcOrigSysLo = 0, fZcOrigSysHi = 0, fZcLastPitch = 0;
    bool fZcHeadArmed = false, fZcActive = false;
    static constexpr unsigned kBootHoldSec = 120;   // the boot daemon releases it sooner (debug.phxfb_hold=0)
    // The accelerator is NullMoth's, written against an NVIDIA RM: it backs each IOAccel surface with "VRAM" from the
    // framebuffer (nvAllocVram) and a GPU address from the RM (nvGpuVaAlloc/Map). On the 780M nothing on the GPU reads
    // those surfaces -- the display pipe copies finished frames by CPU, and RADV keeps its own GPU addresses in
    // PhxBringup -- so VRAM here is physically contiguous system memory (the 780M has no other kind) and a GPU address
    // is a number from a private range that never enters a page table. Without them every surface_flush WindowServer
    // makes failed ("failed to alloc GART space"), 30 times a second, and no frame reached the panel (2026-10-20).
    static constexpr uint64_t kVaBase = 0x100000000000ull, kVaSize = 1ull << 40, kVramCap = 1024ull << 20;
    IORangeAllocator *fVa = nullptr;
    volatile SInt64 fVramBytes = 0;
    volatile SInt32 fHandles = 0;
    unsigned fRmLogged = 0;
    // VRAM comes from one physically contiguous pool taken at start, while memory is still unfragmented: allocated one
    // by one, a 16 MB surface found no contiguous run hours into a session, and when WindowServer re-allocated its frame
    // on display wake the panel kept the frame from before the display slept (2026-10-21). An allocation is a
    // sub-descriptor of the pool (its handle); past the pool each one is contiguous memory of its own, as before.
    static constexpr uint64_t kPoolTry[3] = { 512ull << 20, 256ull << 20, 128ull << 20 };
    IOBufferMemoryDescriptor *fPool = nullptr;
    IORangeAllocator *fPoolRange = nullptr;
    uint8_t *fPoolKva = nullptr;
    uint64_t fPoolPhys = 0, fPoolBytes = 0;

    void poolInit() {
        for (uint64_t bytes : kPoolTry) {
            IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
            if (b && b->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(b);
            if (!b) continue;
            fPoolRange = IORangeAllocator::withRange(bytes, PAGE_SIZE, 0, IORangeAllocator::kLocking);
            if (!fPoolRange) { b->complete(); b->release(); return; }
            fPool = b; fPoolKva = (uint8_t *)b->getBytesNoCopy(); fPoolBytes = bytes;
            fPoolPhys = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
            PFBLOG("VRAM pool: %llu MB at phys 0x%llx", bytes >> 20, fPoolPhys);
            return;
        }
        PFBLOG("VRAM pool: no contiguous run of %llu MB or less, every allocation on its own", kPoolTry[2] >> 20);
    }
    void poolFree() {
        OSSafeReleaseNULL(fPoolRange);
        if (fPool) { fPool->complete(); OSSafeReleaseNULL(fPool); }
        fPoolKva = nullptr; fPoolPhys = fPoolBytes = 0;
    }

    bool poolAlloc(NVRMVramRequest *r, uint64_t bytes) {
        IORangeScalar off = 0;
        if (!fPoolRange || !fPoolRange->allocate(bytes, &off, PAGE_SIZE)) return false;
        IOSubMemoryDescriptor *s = IOSubMemoryDescriptor::withSubRange(fPool, off, bytes, kIODirectionInOut);
        if (!s) { fPoolRange->deallocate(off, bytes); return false; }
        bzero(fPoolKva + off, bytes);
        r->handle = s; r->kva = fPoolKva + off; r->actualSize = bytes; r->allocationCookie = nextAllocCookie();
        r->phys = fPoolPhys + off;
        return true;
    }

    IOReturn vramAlloc(NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION || !r->size) return kIOReturnBadArgument;
        if (r->size > kVramCap) return kIOReturnNoMemory;
        const uint64_t bytes = round_page_64(r->size);
        if (!bytes || bytes > kVramCap) return kIOReturnNoMemory;
        if ((uint64_t)OSAddAtomic64((SInt64)bytes, &fVramBytes) + bytes > kVramCap) {
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes refused, %lld already out (cap %llu)", bytes, fVramBytes, kVramCap);
            return kIOReturnNoMemory;
        }
        if (poolAlloc(r, bytes)) {
            r->mappedTotal = (uint64_t)fVramBytes;
            if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes at phys 0x%llx from the pool (%lld out)", bytes, r->phys, fVramBytes);
            return kIOReturnSuccess;
        }
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
        if (b && b->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(b);
        if (!b) {
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            if (fRmLogged++ < 16) PFBLOG("VRAM: no contiguous %llu bytes", bytes);
            return kIOReturnNoMemory;
        }
        bzero(b->getBytesNoCopy(), bytes);
        r->handle = b; r->kva = b->getBytesNoCopy(); r->actualSize = bytes; r->allocationCookie = nextAllocCookie();
        r->phys = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        r->mappedTotal = (uint64_t)fVramBytes;
        if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes at phys 0x%llx (%lld out)", bytes, r->phys, fVramBytes);
        return kIOReturnSuccess;
    }
    IOReturn vramFree(NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        if (IOSubMemoryDescriptor *s = OSDynamicCast(IOSubMemoryDescriptor, (OSObject *)r->handle)) {
            const uint64_t off = (uint64_t)((uint8_t *)r->kva - fPoolKva), len = s->getLength();
            if (!fPoolRange || (uint8_t *)r->kva < fPoolKva || off + len > fPoolBytes) return kIOReturnBadArgument;
            OSAddAtomic64(-(SInt64)len, &fVramBytes);
            fPoolRange->deallocate(off, len);
            s->release();
            return kIOReturnSuccess;
        }
        IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)r->handle);
        if (!b) return kIOReturnBadArgument;
        OSAddAtomic64(-(SInt64)b->getLength(), &fVramBytes);
        b->complete(); b->release();
        return kIOReturnSuccess;
    }
    IOReturn rmCall(const OSSymbol *fn, void *p1) {
        if (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES)) {
            NVRMRmHandles *h = (NVRMRmHandles *)p1;
            if (!h || h->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
            h->kapiDevice = this; h->hClient = 0x50480001; h->hDevice = 0x50480002; h->hSubDevice = 0x50480003;
            return kIOReturnSuccess;
        }
        NVRMGpuVaRequest *g = (NVRMGpuVaRequest *)p1;
        if (!g || g->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
        if (fn->isEqualTo(NVRM_GPUVA_FN_ALLOC)) {
            if (!g->size || g->size > kVaSize) { g->status = 1; return kIOReturnNoSpace; }
            const uint64_t len = round_page_64(g->size);
            uint64_t align = g->align > PAGE_SIZE ? g->align : PAGE_SIZE;
            if (align & (align - 1)) align = PAGE_SIZE;
            IORangeScalar off = 0;
            if (!fVa || !len || !fVa->allocate(len, &off, align)) { g->status = 1; return kIOReturnNoSpace; }
            g->gpuva = kVaBase + off; g->hVirt = (unsigned)OSIncrementAtomic(&fHandles) + 1; g->status = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_MAP)) {   // nothing to map: no GPU work reaches these surfaces
            g->hMemory = (unsigned)OSIncrementAtomic(&fHandles) + 1; g->status = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_FREE)) {
            if (!(g->flags & NVRM_GPUVA_FLAG_UNMAP_ONLY) && fVa && g->gpuva >= kVaBase && g->gpuva - kVaBase < kVaSize)
                fVa->deallocate(g->gpuva - kVaBase, round_page_64(g->size));
            g->status = 0;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        PhxAMDFB *me = (PhxAMDFB *)p0;
        if (me->fStopping || !me->fVblRun) return;
        const unsigned hd = me->fHead;
        const bool dark = (!hd) && me->fBlDark;
        if (!dark) {
            const uint64_t at = mach_absolute_time(), due = me->fVblNext;
            uint64_t near; nanoseconds_to_absolutetime(50000, &near);
            if (gVblStaged && due > at + near) { thread_call_enter_delayed(me->fVblTimer, due); return; }   // an early stage
            if (!hd && due && at > due) {
                uint64_t ns; absolutetime_to_nanoseconds(at - due, &ns);
                const SInt64 us = (SInt64)(ns / 1000);
                OSAddAtomic64(us, &gVblLateUsSum);
                if (us > gVblLateUsMax) gVblLateUsMax = us;
            }
            if (!hd) OSAddAtomic64(1, &gVblN);
            gPhxVblLastAbs[hd] = due ? due : at;   // the vblank this tick stands for
        }
        __atomic_add_fetch(&gPhxVblSeq[hd], 1, __ATOMIC_RELEASE);
        if (!hd && !dark && me->fXCur >= 0 && (++me->fXTick & 15) == 0) me->scaleCheck();
        // Always deliver VBL notifications even when dark (at relaxed 60 ms heartbeat) so
        // IOAccelDisplayPipe::display_change_handler(event=0x90) never deadlocks waiting to drain a transaction!
        for (const Irq &q : me->fVbl) {
            const IOFBInterruptProc proc = __atomic_load_n(&q.proc, __ATOMIC_ACQUIRE);
            if (proc) proc(q.target, q.ref);
        }
        if (!hd && !dark && __atomic_load_n(&me->fBlWaitFlip, __ATOMIC_ACQUIRE)) me->blDeflashCheckVbl();
        if (dark) {
            uint64_t period; nanoseconds_to_absolutetime(60000000ull, &period); // ~16 Hz heartbeat while display off
            const uint64_t now = mach_absolute_time();
            me->fVblNext = now + period;
            thread_call_enter_delayed(me->fVblTimer, me->fVblNext);
            return;
        }
        uint64_t period; nanoseconds_to_absolutetime(me->fFrameNs, &period);
        const uint64_t now = mach_absolute_time();
        me->fVblNext = (me->fVblNext && me->fVblNext + period > now) ? me->fVblNext + period : now + period;
        uint64_t lead; nanoseconds_to_absolutetime(1500000, &lead);
        thread_call_enter_delayed(me->fVblTimer, gVblStaged ? me->fVblNext - lead : me->fVblNext);
    }

    void vblStart() {
        if (!fVblTimer) return;
        nanoseconds_to_absolutetime(fFrameNs, &gPhxFrameAbs[fHead]);
        uint64_t d; clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
        fVblNext = d; fVblRun = true;
        thread_call_enter_delayed(fVblTimer, d);
    }
    void vblStop() {
        fVblRun = false;
        if (fVblTimer) thread_call_cancel(fVblTimer);
        gPhxFrameAbs[fHead] = 0;   // the display pipe then completes its transactions at once
    }
    void publishMode() {
        setProperty("PhxFBWidth", fWidth, 32); setProperty("PhxFBHeight", fHeight, 32);   // the AGDC's timing reads these
        setProperty("PhxFBRefreshMilliHz", fRefreshMilliHz, 32);
        if (fHTotal) { setProperty("PhxFBHTotal", fHTotal, 32); setProperty("PhxFBVTotal", fVTotal, 32); }
        if (fHead) {
            setProperty("PhxFBVramOffset", headVramOff(fHead), 64); setProperty("PhxFBPitchPixels", fRowBytes / 4, 32);
            setProperty("PhxFBOnline", fOnline ? kOSBooleanTrue : kOSBooleanFalse);
        }
    }
    bool startSecond(IOService *provider);

    // The firmware lit the panel at its native refresh, which the VBL timer and the mode must report: they said 60 Hz while
    // the panel scanned at 120 (OTG frame counter: 392 frames in 3.28 s), and WindowServer composited at 60 fps (2026-10-20).
    // Read-only: OTG0's H/V totals (DCN 3.1.4: segment 2 base 0x34c0 + 0x1b2a / 0x1b2f) and its frame counter (+0x1b4c)
    // over ~2 s: a one-frame endpoint error is 0.42% at 120 Hz, versus 16.7% over 50 ms.
    void measureRefresh() {
        fPanelTimingValid = false;
        fPanelTiming = {};
        IOMemoryMap *mm = fPCI ? fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5) : nullptr;
        if (!mm || mm->getLength() < 0x5100u * 4) { OSSafeReleaseNULL(mm); PFBLOG("refresh: no MMIO view, 60 Hz assumed"); return; }
        const volatile uint32_t *r = (const volatile uint32_t *)mm->getVirtualAddress();
        const auto timingBefore = phx::readOtgTiming(r);
        const uint32_t ctl = r[0x34c0 + 0x1b41];
        if (!(ctl & 1)) {
            mm->release();
            PFBLOG("refresh: OTG0 not enabled (ctl 0x%x), 60 Hz assumed", ctl);
            return;
        }
        const uint32_t ht = r[0x34c0 + 0x1b2a] + 1, vt = r[0x34c0 + 0x1b2f] + 1;
        const uint32_t c0 = r[0x34c0 + 0x1b4c] & 0xffffff; const uint64_t t0 = mach_absolute_time();
        IOSleep(2000);
        const uint32_t c1 = r[0x34c0 + 0x1b4c] & 0xffffff; const uint64_t t1 = mach_absolute_time();
        const auto timingAfter = phx::readOtgTiming(r);
        mm->release();
        uint64_t ns; absolutetime_to_nanoseconds(t1 - t0, &ns);
        const uint32_t frames = (c1 - c0) & 0xffffff;
        if (!ns || frames < 2 || ht < 100 || vt < 100) { PFBLOG("refresh: OTG0 irregular (ctl 0x%x, %u frames), 60 Hz assumed", ctl, frames); return; }
        uint32_t mhz = (uint32_t)(((uint64_t)frames * 1000000000000ull) / ns);
        static const uint32_t kStd[] = { 48000, 50000, 60000, 75000, 90000, 100000, 120000, 144000, 165000, 240000 };
        for (uint32_t k : kStd) if (mhz > k * 49 / 50 && mhz < k * 51 / 50) { mhz = k; break; }
        if (mhz < 24000 || mhz > 360000) { PFBLOG("refresh: %u mHz measured, out of range - 60 Hz assumed", mhz); return; }
        fRefreshMilliHz = mhz; fHTotal = ht; fVTotal = vt;
        fFrameNs = 1000000000000ull / mhz;
        fPanelTimingValid = phx::decodePanelTiming(timingBefore, timingAfter, fWidth, fHeight, mhz, fPanelTiming);
        PFBLOG("refresh: OTG0 %ux%u totals, %u frames in %llu us -> %u.%03u Hz", ht, vt, frames, ns / 1000, mhz / 1000, mhz % 1000);
    }

public:
    void setHead(unsigned h, IOPhysicalAddress base) { fHead = h; fBase = base; }
    unsigned head() const { return fHead; }
    const PhxFB1Config &config() const { return fCfg; }
    uint32_t connPower() const { return fConnPower; }
    // External port hardware state read directly from DCN MMIO (no GPU wake):
    //   bit 0: HDMI HPD (0x53dc)    bit 1: DIG1 BE_EN (0x5672)   bit 2: DAL DMUB running (0x36a3==3)  bit 3: OTG1 (0x5081)
    //   bit 4: USB-C#1 HPD2 (0x53e4) bit 5: DIG2 BE_EN (0x5772) bit 6: OTG2 (0x5101) bit 7: head 2 exists
    //   bit 8: USB-C#2 HPD3 (0x53ec) bit 9: DIG3 BE_EN (0x5872) bit 10: OTG3 (0x5181) bit 11: head 3 exists
    bool gpuSleeping() const {
        return fPCI && fPCI->getProperty("phx-gpu-sleeping") == kOSBooleanTrue;
    }
    bool waitGpuAwake(unsigned maxMs) const {
        if (!fPCI) return true;
        for (unsigned elapsed = 0; elapsed < maxMs; elapsed += 5) {
            if (fPCI->getProperty("phx-gpu-sleeping") != kOSBooleanTrue) return true;
            IOSleep(5);
        }
        return fPCI->getProperty("phx-gpu-sleeping") != kOSBooleanTrue;
    }
    int hwState() const {
        if (!fMmio || gpuSleeping()) return -1;
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        return (int)(((r[0x53dc] >> 4) & 1) | (r[0x5672] & 1) << 1 | (r[0x36a3] == 3 ? 4u : 0u) | (r[0x5081] & 1) << 3 |
                     ((r[0x53e4] >> 4) & 1) << 4 | (r[0x5772] & 1) << 5 | (r[0x5101] & 1) << 6 | (gFbSelfHead2() ? 0x80u : 0u) |
                     ((r[0x53ec] >> 4) & 1) << 8 | (r[0x5872] & 1) << 9 | (r[0x5181] & 1) << 10 | (gFbSelfHead3() ? 0x800u : 0u));
    }
    IOReturn applyConfig(const PhxFB1Config &c) {
        if (!fHead || !fSurfMap) return kIOReturnNotReady;
        if (c.version != 1 || c.edidLen > sizeof c.edid || (c.edidLen & 127)) return kIOReturnBadArgument;
        const uint32_t pitch = c.pitchPixels ? c.pitchPixels : c.width;
        if (c.online && (c.width < 640 || c.height < 400 || c.width > 8192 || c.height > 8192 || pitch < c.width ||
                         (uint64_t)pitch * 4 * c.height > headVramBytes(fHead) || c.refreshMilliHz < 20000 || c.refreshMilliHz > 360000 ||
                         c.hTotal <= c.width || c.vTotal <= c.height || !c.pixelClockKHz))
            return kIOReturnBadArgument;
        zcDisable();
        if (fOnline) { fOnline = false; vblStop(); }
        if (c.online) {
            fCfg = c; fCfg.pitchPixels = pitch;
            fWidth = c.width; fHeight = c.height; fRowBytes = pitch * 4;
            fRefreshMilliHz = c.refreshMilliHz; fHTotal = c.hTotal; fVTotal = c.vTotal;
            fFrameNs = 1000000000000ull / c.refreshMilliHz;
            fModeID++;
            volatile uint32_t *px = (volatile uint32_t *)fSurfMap->getVirtualAddress();
            for (uint64_t i = 0, n = (uint64_t)pitch * c.height; i < n; i++) px[i] = 0xff000000u;
            if (!fAliasMap) fAliasTries = 0;   // allow aliasMap() to verify non-zero carve-out now that head is lit
            fOnline = true;
            vblStart();
        } else fCfg.online = 0;
        publishMode();
        PFBLOG("head %u: %s (%ux%u pitch %u, %u mHz, mode id %d, EDID %u bytes)", fHead, fOnline ? "online" : "offline", fWidth, fHeight,
               fRowBytes / 4, fRefreshMilliHz, (int)fModeID, fCfg.edidLen);
        if (fConnect.proc) fConnect.proc(fConnect.target, fConnect.ref);
        if (gPhxPanel) gPhxPanel->panelOnline();
        return kIOReturnSuccess;
    }
    // the backlight as 0..kBlMax of full duty; false without a running PWM
    bool backlightRead(uint32_t *level) {
        if (!fMmio || gpuSleeping() || !level) return false;
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        const uint32_t pc = r[kBlPeriod], cntl = r[kBlCntl];
        if (pc == 0xFFFFFFFFu || cntl == 0xFFFFFFFFu) return false;
        const uint32_t period = pc & 0xffff, bits = (pc >> 16) & 0xf;
        const uint64_t full = bits ? ((uint64_t)0x10000 * period) >> bits : 0;
        if (!full || !(cntl >> 31)) return false;
        const uint64_t l = (uint64_t)(cntl & 0xffff) * kBlMax / full;
        *level = l > kBlMax ? kBlMax : (uint32_t)l;
        return true;
    }
    // level 0 is dark, as on a MacBook: AppleBacklightDisplay puts the panel to sleep with brightness 0
    bool backlightWrite(uint32_t level) {
        if (!fMmio || gpuSleeping()) return false;
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        if (level > kBlMax) level = kBlMax;
        uint64_t frac = (uint64_t)level * 0x10000 / kBlMax;   // 16.16
        if (level && frac < 0x10000 / 100) frac = 0x10000 / 100;   // above dark, at least 1 % of full duty
        bool any = false;
        for (uint32_t q : kBlSeqs) {
            const uint32_t pc = r[kBlPeriod + q], cntl = r[kBlCntl + q];
            if (pc == 0xFFFFFFFFu || cntl == 0xFFFFFFFFu) continue;
            const uint32_t period = pc & 0xffff, bits = (pc >> 16) & 0xf;
            if (!period || !bits || !(cntl >> 31)) continue;
            const uint64_t duty = frac * period;
            const uint64_t cnt64 = (duty >> bits) + ((duty >> (bits - 1)) & 1);
            const uint32_t cnt = cnt64 > 0xffffu ? 0xffffu : (uint32_t)cnt64;
            r[kBlLock + q] = r[kBlLock + q] | 0x80000000u | 1u;                 // IGNORE_MASTER_LOCK_EN, REG_LOCK
            r[kBlCntl + q] = (cntl & ~0xffffu) | cnt;                           // BL_ACTIVE_INT_FRAC_CNT
            r[kBlLock + q] = (r[kBlLock + q] | 0x80000000u) & ~1u;
            for (int i = 0; i < 100 && (r[kBlLock + q] & 0x100); i++) IODelay(100);   // REG_UPDATE_PENDING
            any = true;
        }
        if (level == 0) {
            const uint32_t pwrSeq = r[kBlPwrSeq];
            if (pwrSeq != 0xFFFFFFFFu) {
                r[kBlPwrSeq] = pwrSeq & ~1u;     // cut PANEL_BLON
                (void)r[kBlPwrSeq];              // flush posted MMIO write before scanout changes
            }
        } else {
            const uint32_t pwrSeq = r[kBlPwrSeq];
            const uint32_t otg0   = r[0x5001u];   // OTG0_OTG_CONTROL (bit 0 = OTG_MASTER_EN)
            const uint32_t vid0   = r[0x55CCu];   // DP0_DP_VID_STREAM_CNTL (bit 0 = ENABLE)
            const uint32_t dpg0   = r[0x4D14u];   // DPG0_DPG_CONTROL (bit 0 = DPG_EN black curtain)
            if (pwrSeq != 0xFFFFFFFFu && (pwrSeq & 0x10u) &&
                otg0 != 0xFFFFFFFFu && (otg0 & 1u) &&
                vid0 != 0xFFFFFFFFu && (vid0 & 1u) &&
                dpg0 != 0xFFFFFFFFu && ((dpg0 & 1u) == 0u)) {
                r[kBlPwrSeq] = pwrSeq | 1u;       // enable PANEL_BLON only when eDP pipe is live & uncurtained
            }
        }
        return any;
    }
    // Display sleep left the backlight lit over a black or torn frame (2026-10-25). Besides brightness 0, a connection
    // powered down goes dark and gets its level back on power-up; a brightness set while dark waits.
    bool fBlDark = false;
    IOLock *fBlLock = nullptr;
    volatile bool fBlWaitFlip = false;
    volatile bool fBlFlipSeen = false;
    volatile bool fBlRevealQueued = false;
    volatile uint32_t fBlWakeGen = 0;
    uint32_t fBlPendingLvl = kBlMax;
    uint64_t fBlWakeCopySeq = 0;
    uint64_t fBlWakeAbs = 0, fBlFlipAbs = 0, fBlWaitDeadline = 0, fBlWakeZeroGraceEnd = 0;
    uint32_t fBlSaved = kBlMax;
    uint32_t fBlLastOn = 0, fLidEvents = 0;
    bool fLidClosed = false;
    uint64_t fLidGraceEnd = 0;
    uint32_t fBlUser = 0;
    thread_call_t fBlSaveCall = nullptr;
    thread_call_t fBlRevealCall = nullptr;
    void clearHomeBlack() {
        if (fHead || !fXLock) return;
        IOLockLock(fXLock);
        if (fBlDark && !fZcActive && !gpuSleeping()) {
            if (fXCur >= 0 && fXMap) {
                xClear(fXCur);
            } else if (fXCur < 0 && fAliasMap && fWidth && fHeight && fRowBytes >= fWidth * 4 &&
                       fAliasMap->getLength() >= (uint64_t)fRowBytes * fHeight) {
                uint64_t *px = (uint64_t *)fAliasMap->getVirtualAddress();
                const uint64_t n = ((uint64_t)fRowBytes * fHeight) / 8;
                for (uint64_t i = 0; i < n; i++)
                    __builtin_nontemporal_store(0xff000000ff000000ull, &px[i]);
                __asm__ __volatile__("sfence" ::: "memory");
            }
        }
        IOLockUnlock(fXLock);
    }
    void kickReveal() {
        if (!fBlRevealCall || fStopping) return;
        if (!__atomic_exchange_n(&fBlRevealQueued, true, __ATOMIC_ACQ_REL)) {
            thread_call_enter(fBlRevealCall);
        }
    }
    // Called from vblFire() AFTER fVbl handlers (0 us VBL stall): only handles SSE copy & 250ms timeout fallback.
    void blDeflashCheckVbl() {
        if (fHead || fBlDark || !__atomic_load_n(&fBlWaitFlip, __ATOMIC_ACQUIRE)) return;
        const bool copyDone = (__atomic_load_n(&gPhxHead0CopySeq, __ATOMIC_ACQUIRE) != fBlWakeCopySeq);
        const bool timedOut = (mach_absolute_time() >= fBlWaitDeadline);
        if (copyDone || timedOut) kickReveal();
    }
    // Dedicated off-VBL kernel thread: polls DCN HUBP0 EARLIEST_INUSE at 1 ms resolution and lights PANEL_BLON
    // the exact millisecond the fresh VMID15 surface latches (never stalling vblFire() or zcFlip()).
    static void blRevealRun(thread_call_param_t p0, thread_call_param_t) {
        PhxAMDFB *me = static_cast<PhxAMDFB *>(p0);
        if (!me || me->fStopping || me->fHead) return;
        const uint32_t gen = __atomic_load_n(&me->fBlWakeGen, __ATOMIC_ACQUIRE);
        if (me->fBlDark || !__atomic_load_n(&me->fBlWaitFlip, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&me->fBlRevealQueued, false, __ATOMIC_RELEASE);
            return;
        }
        bool ready = false;
        const bool zcFlipSeen = __atomic_load_n(&me->fBlFlipSeen, __ATOMIC_ACQUIRE);
        const bool copySeen = (!zcFlipSeen) && (__atomic_load_n(&gPhxHead0CopySeq, __ATOMIC_ACQUIRE) != me->fBlWakeCopySeq);
        if (zcFlipSeen) {
            for (unsigned ms = 0; ms < 35; ms++) {
                if (me->fStopping || me->fBlDark || !__atomic_load_n(&me->fBlWaitFlip, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&me->fBlWakeGen, __ATOMIC_ACQUIRE) != gen) {
                    __atomic_store_n(&me->fBlRevealQueued, false, __ATOMIC_RELEASE);
                    return;
                }
                if (me->fMmio && !me->gpuSleeping()) {
                    volatile uint32_t *r = (volatile uint32_t *)me->fMmio->getVirtualAddress();
                    const uint32_t ehi = r[kEarliestHi];
                    if (ehi != 0xFFFFFFFFu && (((ehi >> 28) & 0xFu) == 15u)) {
                        ready = true;
                        break;
                    }
                } else {
                    break;
                }
                IOSleep(1);
            }
            ready = true;   // if OTG0 did not report VMID15 within 35ms, reveal safely (4-reg S0i3 gate still applies)
        } else if (copySeen) {
            uint32_t otg0 = 0;
            bool otgLive = false;
            if (me->fMmio && !me->gpuSleeping()) {
                volatile uint32_t *r = (volatile uint32_t *)me->fMmio->getVirtualAddress();
                const uint32_t ctl = r[0x34c0 + 0x1b41];
                otgLive = (ctl != 0xFFFFFFFFu) && ((ctl & 1u) != 0);
                if (otgLive) otg0 = r[0x34c0 + 0x1b4c] & 0xffffffu;
            }
            for (unsigned ms = 0; ms < 25; ms++) {
                if (me->fStopping || me->fBlDark || !__atomic_load_n(&me->fBlWaitFlip, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&me->fBlWakeGen, __ATOMIC_ACQUIRE) != gen) {
                    __atomic_store_n(&me->fBlRevealQueued, false, __ATOMIC_RELEASE);
                    return;
                }
                if (otgLive && me->fMmio && !me->gpuSleeping()) {
                    volatile uint32_t *r = (volatile uint32_t *)me->fMmio->getVirtualAddress();
                    if ((r[0x34c0 + 0x1b4c] & 0xffffffu) != otg0) break;
                } else {
                    break;
                }
                IOSleep(1);
            }
            ready = true;
        }
        const uint64_t now = mach_absolute_time();
        const bool timedOut = (!ready) && (now >= me->fBlWaitDeadline);
        if (!ready && !timedOut) {
            __atomic_store_n(&me->fBlRevealQueued, false, __ATOMIC_RELEASE);
            return;
        }
        if (me->fBlLock) IOLockLock(me->fBlLock);
        if (!me->fStopping && me->fBlWaitFlip && !me->fBlDark &&
            __atomic_load_n(&me->fBlWakeGen, __ATOMIC_ACQUIRE) == gen) {
            const uint32_t lvl = me->fBlPendingLvl;
            const uint64_t wakeAbs = me->fBlWakeAbs;
            const uint64_t flipAbs = me->fBlFlipAbs;
            __atomic_store_n(&me->fBlWaitFlip, false, __ATOMIC_RELEASE);
            __atomic_store_n(&me->fBlFlipSeen, false, __ATOMIC_RELEASE);
            __atomic_store_n(&me->fBlRevealQueued, false, __ATOMIC_RELEASE);
            uint64_t grace = 0;
            nanoseconds_to_absolutetime(300000000ull, &grace);
            me->fBlWakeZeroGraceEnd = now + grace;
            me->backlightWrite(lvl);
            uint64_t ns = 0, flipNs = 0;
            if (now > wakeAbs) absolutetime_to_nanoseconds(now - wakeAbs, &ns);
            if (flipAbs > wakeAbs) absolutetime_to_nanoseconds(flipAbs - wakeAbs, &flipNs);
            gBlDeflashFlipMs = (SInt64)(flipNs / 1000000ull);
            gBlDeflashLastMs = (SInt64)(ns / 1000000ull);
            if (ready) OSIncrementAtomic64(&gBlDeflashOk);
            else OSIncrementAtomic64(&gBlDeflashTmo);
            me->trace("deflash", ready ? 0x6f6b2020 : 0x746d6f20, ((uint64_t)gBlDeflashLastMs << 16) | (lvl & 0xffffu));
        } else {
            __atomic_store_n(&me->fBlRevealQueued, false, __ATOMIC_RELEASE);
        }
        if (me->fBlLock) IOLockUnlock(me->fBlLock);
    }
    static void blSave(thread_call_param_t me, thread_call_param_t) {
        PhxAMDFB *fb = static_cast<PhxAMDFB *>(me);
        IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (!opts) return;
        const uint32_t v = fb->fBlUser;
        if (v) if (OSData *d = OSData::withBytes(&v, sizeof v)) { opts->setProperty("phx-backlight", d); d->release(); }
        opts->release();
    }
    static uint32_t blLoad() {
        uint32_t v = 0;
        IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (!opts) return 0;
        OSObject *o = opts->copyProperty("phx-backlight");
        if (OSData *d = OSDynamicCast(OSData, o)) if (d->getLength() == sizeof v) memcpy(&v, d->getBytesNoCopy(), sizeof v);
        OSSafeReleaseNULL(o);
        opts->release();
        return v >= kBlMax / 64 && v <= kBlMax ? v : 0;
    }
    void blRemember(uint32_t level) {
        if (!level || level == fBlUser) return;
        fBlUser = level > kBlMax ? kBlMax : level;
        if (!fBlSaveCall) fBlSaveCall = thread_call_allocate(blSave, this);
        uint64_t d; clock_interval_to_deadline(5, kSecondScale, &d);
        if (fBlSaveCall) thread_call_enter_delayed(fBlSaveCall, d);
    }
    void blReapply() {
        uint32_t now = 0;
        if (fHead || !fBacklight || !fBlUser || fBlDark || !fOnline || __atomic_load_n(&fBlWaitFlip, __ATOMIC_ACQUIRE)) return;
        if (fBlLock) IOLockLock(fBlLock);
        if (!fBlDark && !fBlWaitFlip && backlightRead(&now) && now && (now > fBlUser + kBlMax / 100 || now + kBlMax / 100 < fBlUser)) {
            backlightWrite(fBlUser); PFBLOG("backlight: back to the user's level %u (was %u)", fBlUser, now);
        }
        if (fBlLock) IOLockUnlock(fBlLock);
    }
    bool backlightSet(uint32_t level) {
        const uint32_t clamped = level > kBlMax ? kBlMax : level;
        if (fBlLock) IOLockLock(fBlLock);
        if (level >= 64) { fBlSaved = clamped; fBlLastOn = fBlSaved; }
        else if (level) { fBlLastOn = clamped; }
        blRemember(level);
        if (fBlDark) { if (fBlLock) IOLockUnlock(fBlLock); return true; }
        if (fBlWaitFlip) {
            if (level) fBlPendingLvl = clamped;
            if (fBlLock) IOLockUnlock(fBlLock);
            return true;
        }
        if (!level && !fLidClosed && mach_absolute_time() < fLidGraceEnd) {
            if (fBlLock) IOLockUnlock(fBlLock);
            return true;
        }
        if (!level && gWakeDeflash && mach_absolute_time() < fBlWakeZeroGraceEnd) {
            OSIncrementAtomic64(&gBlZeroGuard);
            if (fBlLock) IOLockUnlock(fBlLock);
            return true;
        }
        const bool ok = backlightWrite(level);
        if (fBlLock) IOLockUnlock(fBlLock);
        return ok;
    }
    void lidChanged(bool closed) {
        fLidClosed = closed;
        setProperty("PhxLid", ++fLidEvents << 1 | (closed ? 1u : 0u), 32);
        trace("lid", 0x20202020, closed);
        panelOnline();
    }
    void panelOnline() {
        if (fHead || !fBacklight) return;
        const bool want = !(fLidClosed && extOnline());
        if (want == fOnline) return;
        if (want && gWsAsleep) { trace("panel", 0x77616974, 1); return; }
        fOnline = want;
        uint32_t now = 0;
        if (!want) {
            if (fBlLock) IOLockLock(fBlLock);
            __atomic_store_n(&fBlWaitFlip, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fBlFlipSeen, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fBlRevealQueued, false, __ATOMIC_RELEASE);
            backlightWrite(0);
            if (fBlLock) IOLockUnlock(fBlLock);
            zcDisable();
        }
        else {
            uint64_t grace; nanoseconds_to_absolutetime(30000000000ull, &grace);
            bool doReapply = false;
            if (fBlLock) IOLockLock(fBlLock);
            fLidGraceEnd = mach_absolute_time() + grace;
            if (fBlDark) { if (!fBlSaved) fBlSaved = fBlLastOn; }
            else if (backlightRead(&now) && !now && (fBlUser || fBlLastOn)) backlightWrite(fBlUser ? fBlUser : fBlLastOn);
            else doReapply = true;
            if (fBlLock) IOLockUnlock(fBlLock);
            if (doReapply) blReapply();
        }
        trace("panel", 0x20202020, want);
        PFBLOG("panel %s (lid %s)", want ? "online" : "offline", fLidClosed ? "closed" : "open");
        IOFBInterruptProc cproc = __atomic_load_n(&fConnect.proc, __ATOMIC_ACQUIRE);
        if (cproc) cproc(fConnect.target, fConnect.ref);
    }
    static IOReturn fbEvent(OSObject *self, void *, IOFramebuffer *, IOIndex event, void *info) {
        if (event == kIOFBNotifyClamshellChange) static_cast<PhxAMDFB *>(self)->lidChanged(info == kOSBooleanTrue);
        return kIOReturnSuccess;
    }
    void displayPower(bool on) {
        if (fHead || !fBacklight || on == !fBlDark) return;
        if (!on) {
            if (fBlLock) IOLockLock(fBlLock);
            __atomic_add_fetch(&fBlWakeGen, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&fBlWaitFlip, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fBlFlipSeen, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fBlRevealQueued, false, __ATOMIC_RELEASE);
            uint32_t cur = 0;
            if (backlightRead(&cur) && cur >= 64) fBlSaved = cur;
            if (fBlSaved < 64) fBlSaved = fBlUser ? fBlUser : (fBlLastOn ? fBlLastOn : kBlMax / 2);
            fBlDark = true;
            gPhxBlDark = true;
            backlightWrite(0);   // cut PANEL_BLON first so zcDisable() never flashes stale homeMc
            if (fBlLock) IOLockUnlock(fBlLock);
            const bool wasZc = zcDisable();
            if (wasZc && gWakeDeflash) clearHomeBlack();
        } else {
            bool deferBl = false;
            uint32_t lvl = kBlMax;
            if (fBlLock) IOLockLock(fBlLock);
            lvl = fBlUser ? fBlUser : (fBlSaved >= 64 ? fBlSaved : kBlMax);
            if (gWakeDeflash && fBlRevealCall && !gpuSleeping()) {
                uint64_t tmo = 0;
                nanoseconds_to_absolutetime(250000000ull, &tmo);
                __atomic_add_fetch(&fBlWakeGen, 1, __ATOMIC_RELEASE);
                fBlPendingLvl = lvl;
                fBlWakeCopySeq = __atomic_load_n(&gPhxHead0CopySeq, __ATOMIC_ACQUIRE);
                fBlFlipAbs = 0;
                __atomic_store_n(&fBlFlipSeen, false, __ATOMIC_RELEASE);
                __atomic_store_n(&fBlRevealQueued, false, __ATOMIC_RELEASE);
                fBlWakeAbs = mach_absolute_time();
                fBlWaitDeadline = fBlWakeAbs + tmo;
                __atomic_store_n(&fBlWaitFlip, true, __ATOMIC_RELEASE);
                deferBl = true;
            }
            fBlDark = false;
            gPhxBlDark = false;
            if (fBlLock) IOLockUnlock(fBlLock);
            fVblNext = 0;
            scaleCheck();
            if (!deferBl) {
                if (fBlLock) IOLockLock(fBlLock);
                if (!fBlDark) backlightWrite(lvl);
                if (fBlLock) IOLockUnlock(fBlLock);
            }
            if (fVblTimer) {
                uint64_t d; clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
                fVblNext = d;
                thread_call_enter_delayed(fVblTimer, d);
            }
        }
        if (fBacklight) fBacklight->setProperty("PhxDark", fBlDark);
        PFBLOG("backlight: display power %s, level %u", on ? "on" : "off", fBlSaved);
    }
    bool backlightDark() const { return fBlDark; }
    uint32_t backlightLevel() {
        uint32_t now = 0;
        if (fBlDark) return fBlSaved ? fBlSaved : (fBlUser ? fBlUser : fBlLastOn);
        if (fBlUser) return fBlUser;
        return backlightRead(&now) && now ? now : fBlLastOn;
    }
    // which calls reach the panel, newest first, as the registry property PhxTrace (the brightness slider moved and no
    // brightness parameter arrived, 2026-10-25); the log does not reach the unified log
    char fTrace[16][48] = {}; unsigned fTraceN = 0;
    void trace(const char *what, uint32_t a, uint64_t v) {
        char line[48]; snprintf(line, sizeof line, "%s %c%c%c%c=0x%llx", what, (char)(a >> 24), (char)(a >> 16), (char)(a >> 8), (char)a,
                                (unsigned long long)v);
        if (fTraceN && !strcmp(line, fTrace[(fTraceN - 1) % 16])) return;   // repeats of the last call
        strlcpy(fTrace[fTraceN++ % 16], line, sizeof fTrace[0]);
        char all[16 * 48 + 16] = ""; for (unsigned i = 0; i < 16 && i < fTraceN; i++) { strlcat(all, fTrace[(fTraceN - 1 - i) % 16], sizeof all); strlcat(all, "; ", sizeof all); }
        setProperty("PhxTrace", all);
    }
    // the built-in panel is a TFT: AppleBacklightDisplay then drives it (brightness, dimming), as on a MacBook
    IOReturn getAppleSense(IOIndex idx, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override {
        if (fHead || idx != 0 || !fBacklight) return kIOReturnUnsupported;
        if (senseType) *senseType = 0;
        if (primary) *primary = 0;
        if (extended) *extended = 0;
        if (displayType) *displayType = 2;   // kPanelTFTConnect (IOMacOSVideo.h, the NDRV headers)
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn enableController() override { return kIOReturnSuccess; }
    bool isConsoleDevice() override { return !fBeside; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override {
        if (aperture != kIOFBSystemAperture) return nullptr;
        return IODeviceMemory::withRange(fBase, (IOPhysicalLength)fRowBytes * fHeight);
    }
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    static const PhxRegVal *xTable(int x, unsigned *n) {
        switch (x) {
        case 0: *n = sizeof kScale3360 / sizeof kScale3360[0]; return kScale3360;
        case 1: *n = sizeof kScale3840 / sizeof kScale3840[0]; return kScale3840;
        default: *n = sizeof kScale2560 / sizeof kScale2560[0]; return kScale2560;
        }
    }
    bool decodeMode(IODisplayModeID mode, int *outX, uint32_t *outMhz) const {
        if (mode < 1 || mode > 8) return false;
        const bool is60 = ((mode & 1) == 0);
        if (is60 && !fDualRefresh) return false;
        const int slot = (int)((mode - 1) / 2);
        int x = -1;
        if (slot > 0) {
            if (!fXModes) return false;
            x = slot - 1;
        }
        if (outX) *outX = x;
        if (outMhz) *outMhz = is60 ? 60000u : fNativeRefreshMilliHz;
        return true;
    }
    bool carveOut(uint64_t *phys, uint64_t *mc, uint64_t *size) {
        *phys = *mc = *size = 0;
        if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
            while (OSObject *o = it->getNextObject()) {
                IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                OSNumber *p = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-phys")) : nullptr;
                OSNumber *m = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-mc-base")) : nullptr;
                OSNumber *z = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-size")) : nullptr;
                if (p && m && z) { *phys = p->unsigned64BitValue(); *mc = m->unsigned64BitValue(); *size = z->unsigned64BitValue(); break; }
            }
            it->release();
        }
        return *phys && *mc && *size >= kXOff + kXBytes;
    }
    enum : uint32_t {
        kOtg0Lock = 0x504a, kSclMode = 0x41bb, kHubpCntl = 0x3ab3,
        kPitch = 0x3ac7, kVmidSet = 0x3ac9, kAddr = 0x3aca, kAddrHi = 0x3acb,
        kEarliestLo = 0x3ae5, kEarliestHi = 0x3ae6,
        kSysApLo = 0x3af5, kSysApHi = 0x3af6, kTlbCntl = 0x3b03,
        kCtx15Cntl = 0x3a82, kCtx15BaseHi = 0x3a83, kCtx15BaseLo = 0x3a84,
        kCtx15StartHi = 0x3a85, kCtx15StartLo = 0x3a86, kCtx15EndHi = 0x3a87, kCtx15EndLo = 0x3a88,
        kFaultCntl = 0x3a8b, kFaultStat = 0x3a8c, kFaultAddrHi = 0x3a8d, kFaultAddrLo = 0x3a8e,
    };
    uint32_t hubpReg(uint32_t h0Reg) const { return h0Reg + fHead * 0xDCu; }
    bool pipeLiveForZc(volatile uint32_t *r) const {
        if (!r || gpuSleeping()) return false;
        const uint32_t otgReg = (!fHead) ? 0x5001u : (fHead == 1) ? 0x5081u : (fHead == 2) ? 0x5101u : 0x5181u;
        const uint32_t v = r[otgReg];
        return v != 0xFFFFFFFFu && (v & 1u) != 0;
    }
    static bool zcWaitBaseReady(volatile uint32_t *r) {
        for (unsigned i = 0; i < 4000; i++) {
            const uint32_t v = r[kCtx15BaseLo];
            if (v == 0xFFFFFFFFu) return false;
            if (v & 1u) return true;
            IODelay(5);
        }
        return false;
    }
    void zcWaitVmid0Locked(volatile uint32_t *r) {
        if (!pipeLiveForZc(r)) return;
        const uint32_t reg = hubpReg(kEarliestHi);
        for (unsigned i = 0; i < 50; i++) {
            if (((r[reg] >> 28) & 0xFu) != 15u) return;
            IOSleep(1);
        }
    }
    bool zcInitGlobalLocked(volatile uint32_t *r) {
        if (gZcCtxInited && (r[kCtx15BaseLo] == (uint32_t)(gZcPdAddr & 0xFFFFFFFFu)) && (r[kCtx15BaseLo] & 1u))
            return true;
        if (!gZcPtMap) {
            uint64_t phys = 0, mc = 0, size = 0;
            if (!carveOut(&phys, &mc, &size) || size < kZcPtOff + kZcPtBytes) {
                PFBLOG("zerocopy: carveOut unavailable (phys 0x%llx mc 0x%llx size 0x%llx)", phys, mc, size);
                return false;
            }
            IODeviceMemory *dm = IODeviceMemory::withRange(phys + kZcPtOff, kZcPtBytes);
            if (dm) { gZcPtMap = dm->map(kIOMapWriteCombineCache); dm->release(); }
            if (!gZcPtMap) {
                PFBLOG("zerocopy: failed to map %llu KiB global PTE table at 0x%llx",
                       (unsigned long long)(kZcPtBytes >> 10), phys + kZcPtOff);
                return false;
            }
            gZcFbPhys = phys;
            gZcHomeMc0 = mc;
            gZcPdAddr = (phys + kZcPtOff) | 1ull;
        }
        uint64_t *pt = (uint64_t *)gZcPtMap->getVirtualAddress();
        const uint64_t safePte = (gZcFbPhys & 0x0000FFFFFFFFF000ull) | kZcPteVramFlags;
        for (uint64_t i = 0; i < kZcTotalSlots * kZcSlotPages; i++)
            __builtin_nontemporal_store(safePte, &pt[i]);
        __asm__ __volatile__("sfence" ::: "memory");

        r[kFaultCntl] = 1u;
        r[kFaultCntl] = 0u;

        const uint64_t startPfn = kZcVaBase >> 12;
        const uint64_t endPfn   = (kZcVaBase + kZcTotalSlots * kZcSlotBytes - 4096ull) >> 12;
        r[kCtx15StartHi] = (uint32_t)((startPfn >> 32) & 0xFu);
        r[kCtx15StartLo] = (uint32_t)(startPfn & 0xFFFFFFFFu);
        r[kCtx15EndHi]   = (uint32_t)((endPfn >> 32) & 0xFu);
        r[kCtx15EndLo]   = (uint32_t)(endPfn & 0xFFFFFFFFu);
        r[kCtx15Cntl]    = 0u; // depth=0 flat 4 KiB PTE table
        r[kCtx15BaseHi]  = (uint32_t)((gZcPdAddr >> 32) & 0xFFFFFFFFu);
        r[kCtx15BaseLo]  = (uint32_t)(gZcPdAddr & 0xFFFFFFFFu);
        if (!zcWaitBaseReady(r)) {
            PFBLOG("zerocopy: DCN_VM_CTX15 global ready poll timed out (BASE_LO=0x%08x)", r[kCtx15BaseLo]);
            r[kCtx15BaseHi] = 0; r[kCtx15BaseLo] = 0;
            gZcCtxInited = false;
            return false;
        }
        gZcCtxInited = true;
        PFBLOG("zerocopy: DCN_VM_CTX15 global armed (%ux40MiB PT @ 0x%llx, VA 0x%llx)",
               kZcTotalSlots, gZcFbPhys + kZcPtOff, kZcVaBase);
        return true;
    }
    void zcHeadArmLocked(volatile uint32_t *r) {
        if (!fZcHeadArmed) {
            fZcOrigTlb   = r[hubpReg(kTlbCntl)];
            fZcOrigSysLo = r[hubpReg(kSysApLo)];
            fZcOrigSysHi = r[hubpReg(kSysApHi)];
        }
        if (fHead > 0) {
            const uint32_t sysLo = r[kSysApLo] ? r[kSysApLo] : 0x00200000u;
            const uint32_t sysHi = r[kSysApHi] ? r[kSysApHi] : 0x0800003fu;
            r[hubpReg(kSysApLo)] = sysLo;
            r[hubpReg(kSysApHi)] = sysHi;
        }
        r[hubpReg(kTlbCntl)] = 0x19u; // ENABLE_L1_TLB=1 | SYSTEM_ACCESS_MODE=3
        fZcHeadArmed = true;
        fZcLastPitch = 0;
    }
    void zcReturnHomeUnderZcLock(volatile uint32_t *r, bool teardownHead) {
        if (r && (fZcActive || (pipeLiveForZc(r) && (r[hubpReg(kVmidSet)] & 0xFu) == 15u))) {
            if (pipeLiveForZc(r)) {
                const uint64_t homeMc = !fHead
                    ? ((fXCur >= 0 && fXMc) ? fXMc : gZcHomeMc0)
                    : (gZcHomeMc0 + headVramOff(fHead));
                const uint32_t homePitch = (!fHead && fXCur >= 0) ? (kXPitch[fXCur] - 1u) : ((fRowBytes / 4u) - 1u);
                r[hubpReg(kPitch)]   = homePitch;
                r[hubpReg(kVmidSet)] = 0u;
                r[hubpReg(kAddrHi)]  = (uint32_t)((homeMc >> 32) & 0xFFFFu);
                r[hubpReg(kAddr)]    = (uint32_t)(homeMc & 0xFFFFFFFFu);
                zcWaitVmid0Locked(r);
            }
            fZcActive = false;
            fZcLastVa = 0;
            fZcLastPitch = 0;
        }
        if (teardownHead && fZcHeadArmed) {
            if (r && pipeLiveForZc(r)) {
                r[hubpReg(kTlbCntl)] = fZcOrigTlb;
                if (fHead > 0) {
                    r[hubpReg(kSysApLo)] = fZcOrigSysLo;
                    r[hubpReg(kSysApHi)] = fZcOrigSysHi;
                }
            }
            if (gZcPtMap && gZcFbPhys) {
                uint64_t *ptBase = (uint64_t *)gZcPtMap->getVirtualAddress() + (uint64_t)(fHead * kZcSlotsPerHead) * kZcSlotPages;
                const uint64_t safePte = (gZcFbPhys & 0x0000FFFFFFFFF000ull) | kZcPteVramFlags;
                for (uint64_t i = 0; i < (uint64_t)kZcSlotsPerHead * kZcSlotPages; i++)
                    __builtin_nontemporal_store(safePte, &ptBase[i]);
                __asm__ __volatile__("sfence" ::: "memory");
                if (r && gZcCtxInited && (r[kCtx15BaseLo] & 1u)) {
                    r[kCtx15BaseLo] = (uint32_t)(gZcPdAddr & 0xFFFFFFFFu);
                    (void)zcWaitBaseReady(r);
                }
            }
            for (unsigned i = 0; i < kZcSlotsPerHead; i++) {
                if (fZcSlots[i].valid && fZcSlots[i].md) {
                    fZcSlots[i].md->complete(kIODirectionOut);
                    fZcSlots[i].md->release();
                }
                fZcSlots[i] = {};
            }
            fZcHeadArmed = false;
            fZcActive = false;
            fZcLastVa = 0;
            fZcLastPitch = 0;
            PFBLOG("zerocopy: head %u returned home (VMID=0) and released pinned slots", fHead);
        }
    }
    // Caller (Head 0 setScaled/scaleCheck) already holds fXLock
    void zcReturnHomeLocked(bool teardownHead) {
        if (!gZcLock) return;
        IOLockLock(gZcLock);
        volatile uint32_t *r = fMmio ? (volatile uint32_t *)fMmio->getVirtualAddress() : nullptr;
        zcReturnHomeUnderZcLock(r, teardownHead);
        IOLockUnlock(gZcLock);
    }
    IOReturn zcFlip(struct NVRMFlipRequest *f) {
        if (!f || !fMmio || !gZcLock || fHead >= kZcMaxHeads) return kIOReturnNotReady;
        if (!fHead && !fXLock) return kIOReturnNotReady;
        if (gpuSleeping()) return kIOReturnNotReady;
        if (!gPhxZeroCopy || gZcGlobalTripped || fStopping) return kIOReturnUnsupported;
        if (!fHead && (fBlDark || !fOnline)) return kIOReturnUnsupported;
        if (fHead > 0 && (!fOnline || fConnPower == 0)) return kIOReturnUnsupported;
        IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, (OSObject *)f->kapiMemory);
        if (!md) return kIOReturnBadArgument;

        const uint64_t t0 = mach_absolute_time();
        if (!fHead) IOLockLock(fXLock);
        IOLockLock(gZcLock);
        auto unlockAll = [&]() {
            IOLockUnlock(gZcLock);
            if (!fHead) IOLockUnlock(fXLock);
        };

        if (gpuSleeping()) {
            unlockAll();
            return kIOReturnNotReady;
        }
        if (!gPhxZeroCopy || gZcGlobalTripped || fStopping ||
            (!fHead && (fBlDark || !fOnline)) || (fHead > 0 && (!fOnline || fConnPower == 0))) {
            unlockAll();
            return kIOReturnUnsupported;
        }
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        if (!pipeLiveForZc(r)) {
            unlockAll();
            return kIOReturnUnsupported;
        }
        if (fHead > 0) {
            const uint32_t hc = r[hubpReg(kHubpCntl)];
            if (hc == 0xFFFFFFFFu || (hc & 1u) != 0) {
                unlockAll();
                return kIOReturnUnsupported;
            }
        }
        const uint32_t expW = (!fHead && fXCur >= 0) ? kXW[fXCur] : fWidth;
        const uint32_t expH = (!fHead && fXCur >= 0) ? kXH[fXCur] : fHeight;
        if (f->width != expW || f->height != expH || f->pitch < 4u * expW || (f->pitch & 255u) != 0) {
            unlockAll();
            return kIOReturnUnsupported;
        }
        const uint64_t totalBytes = round_page_64((uint64_t)f->height * f->pitch);
        const uint64_t numPages = totalBytes >> 12;
        if (numPages == 0 || numPages > kZcSlotPages || md->getLength() < totalBytes) {
            unlockAll();
            return kIOReturnBadArgument;
        }

        if (!zcInitGlobalLocked(r)) {
            unlockAll();
            return kIOReturnNotReady;
        }
        if (!fZcHeadArmed || r[hubpReg(kTlbCntl)] != 0x19u || (fHead && r[hubpReg(kSysApLo)] == 0))
            zcHeadArmLocked(r);

        // Circuit breaker: abort all heads immediately to SSE if DCN ever reports a VM fault
        const uint32_t fst = r[kFaultStat];
        if (fst == 0xFFFFFFFFu) {
            unlockAll();
            return kIOReturnNotReady;
        }
        if (fst != 0) {
            const uint32_t fhi = r[kFaultAddrHi], flo = r[kFaultAddrLo];
            OSIncrementAtomic64(&gZcFaults);
            gZcGlobalTripped = true;
            gPhxZeroCopy = 0;
            PFBLOG("zerocopy: head %u FAULT TRIP! FAULT_STAT=0x%08x FAULT_ADDR=0x%x_%08x -- auto-reverted to SSE",
                   fHead, fst, fhi, flo);
            zcReturnHomeUnderZcLock(r, true);
            unlockAll();
            zcDisableAllHeads();
            return kIOReturnError;
        }

        // 1. Lookup cached slot for this head
        int slot = -1;
        for (unsigned i = 0; i < kZcSlotsPerHead; i++) {
            if (fZcSlots[i].valid && fZcSlots[i].md == md &&
                fZcSlots[i].cookie == f->allocationCookie && fZcSlots[i].numPages == numPages) {
                slot = (int)i;
                break;
            }
        }
        if (slot >= 0) {
            fZcSlots[slot].lastUse = ++fZcUseSeq;
            OSIncrementAtomic64(&gZcHits);
        } else {
            // 2. Cache miss: choose an idle slot not matching this head's EARLIEST_INUSE or last flipped VA
            const uint32_t ehi = r[hubpReg(kEarliestHi)], elo = r[hubpReg(kEarliestLo)];
            const bool eVmid15 = ((ehi >> 28) & 0xFu) == 15u;
            const uint64_t curEarliest = eVmid15 ? (((uint64_t)(ehi & 0xFFFFu) << 32) | elo) : 0ull;
            uint64_t bestAge = ~0ull;
            for (unsigned i = 0; i < kZcSlotsPerHead; i++) {
                const uint64_t sva = kZcVaBase + (uint64_t)(fHead * kZcSlotsPerHead + i) * kZcSlotBytes;
                if (sva == curEarliest || sva == fZcLastVa) continue;
                if (!fZcSlots[i].valid) { slot = (int)i; break; }
                if (fZcSlots[i].lastUse < bestAge) { bestAge = fZcSlots[i].lastUse; slot = (int)i; }
            }
            if (slot < 0) { unlockAll(); return kIOReturnBusy; }

            // Pin new descriptor BEFORE touching the evicted slot
            md->retain();
            if (md->prepare(kIODirectionOut) != kIOReturnSuccess) {
                md->release();
                unlockAll();
                return kIOReturnVMError;
            }

            const unsigned globalSlot = fHead * kZcSlotsPerHead + (unsigned)slot;
            uint64_t *ptBase = (uint64_t *)gZcPtMap->getVirtualAddress() + (uint64_t)globalSlot * kZcSlotPages;
            IOByteCount off = 0;
            uint64_t pageIdx = 0;
            bool walkOk = true;
            while (pageIdx < numPages) {
                IOByteCount segLen = 0;
                const addr64_t pa = md->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
                if (!pa || (pa & 0xFFFull) || segLen < 4096 || (segLen & 0xFFFull) || pa >= (1ull << 48)) {
                    PFBLOG("zerocopy: head %u bad physical segment off=0x%llx pa=0x%llx len=0x%llx",
                           fHead, (unsigned long long)off, (unsigned long long)pa, (unsigned long long)segLen);
                    walkOk = false;
                    break;
                }
                const uint64_t segPages = segLen >> 12;
                for (uint64_t j = 0; j < segPages && pageIdx < numPages; j++, pageIdx++) {
                    const uint64_t pte = ((pa + (j << 12)) & 0x0000FFFFFFFFF000ull) | kZcPteSysFlags;
                    __builtin_nontemporal_store(pte, &ptBase[pageIdx]);
                }
                off += segLen;
            }
            auto rollbackSlot = [&](uint64_t writtenPages, bool waitLatch) {
                const uint64_t safePte = (gZcFbPhys & 0x0000FFFFFFFFF000ull) | kZcPteVramFlags;
                uint64_t wipeEnd = writtenPages;
                if (fZcSlots[slot].dirtyPages > wipeEnd) wipeEnd = fZcSlots[slot].dirtyPages;
                if (wipeEnd > kZcSlotPages) wipeEnd = kZcSlotPages;
                for (uint64_t wi = 0; wi < wipeEnd; wi++)
                    __builtin_nontemporal_store(safePte, &ptBase[wi]);
                __asm__ __volatile__("sfence" ::: "memory");
                if (!gpuSleeping()) {
                    r[kCtx15BaseLo] = (uint32_t)(gZcPdAddr & 0xFFFFFFFFu);
                    if (waitLatch) (void)zcWaitBaseReady(r);
                }
                if (fZcSlots[slot].valid && fZcSlots[slot].md) {
                    fZcSlots[slot].md->complete(kIODirectionOut);
                    fZcSlots[slot].md->release();
                }
                fZcSlots[slot] = {};
            };
            if (!walkOk) {
                rollbackSlot(pageIdx, true);
                md->complete(kIODirectionOut);
                md->release();
                unlockAll();
                return kIOReturnVMError;
            }
            const uint64_t safePte = (gZcFbPhys & 0x0000FFFFFFFFF000ull) | kZcPteVramFlags;
            const uint64_t clearEnd = fZcSlots[slot].dirtyPages < kZcSlotPages ? fZcSlots[slot].dirtyPages : kZcSlotPages;
            for (; pageIdx < clearEnd; pageIdx++)
                __builtin_nontemporal_store(safePte, &ptBase[pageIdx]);
            __asm__ __volatile__("sfence" ::: "memory");

            // Invalidate DCN VMID15 TLB by re-latching PT_BASE_LO32
            r[kCtx15BaseLo] = (uint32_t)(gZcPdAddr & 0xFFFFFFFFu);
            if (!zcWaitBaseReady(r)) {
                rollbackSlot(pageIdx, false);
                md->complete(kIODirectionOut);
                md->release();
                unlockAll();
                return kIOReturnTimeout;
            }

            if (fZcSlots[slot].valid && fZcSlots[slot].md) {
                fZcSlots[slot].md->complete(kIODirectionOut);
                fZcSlots[slot].md->release();
            }
            fZcSlots[slot].md = md;
            fZcSlots[slot].cookie = f->allocationCookie;
            fZcSlots[slot].numPages = numPages;
            fZcSlots[slot].dirtyPages = numPages;
            fZcSlots[slot].lastUse = ++fZcUseSeq;
            fZcSlots[slot].valid = true;
            OSIncrementAtomic64(&gZcMisses);
            if (gZcMisses <= 16) {
                PFBLOG("zerocopy: head %u cached slot %d (g%u) -> cookie 0x%llx (%ux%u pitch %u, %llu pages)",
                       fHead, slot, globalSlot, (unsigned long long)f->allocationCookie, f->width, f->height, f->pitch,
                       (unsigned long long)numPages);
            }
        }

        // 3. Atomic HUBPn flip (pitch -> VMID=15 -> ADDR_HI -> ADDR_LO)
        const uint64_t va = kZcVaBase + (uint64_t)(fHead * kZcSlotsPerHead + (unsigned)slot) * kZcSlotBytes;
        const uint32_t pitchReg = (f->pitch / 4u) - 1u;
        if (pitchReg != fZcLastPitch) { r[hubpReg(kPitch)] = pitchReg; fZcLastPitch = pitchReg; }
        r[hubpReg(kVmidSet)] = 15u;
        r[hubpReg(kAddrHi)]  = (uint32_t)((va >> 32) & 0xFFFFu);
        r[hubpReg(kAddr)]    = (uint32_t)(va & 0xFFFFFFFFu);
        fZcActive = true;
        fZcLastVa = va;
        bool needRevealKick = false;
        if (!fHead && __atomic_load_n(&fBlWaitFlip, __ATOMIC_ACQUIRE) && !__atomic_load_n(&fBlFlipSeen, __ATOMIC_RELAXED)) {
            fBlFlipAbs = mach_absolute_time();
            __atomic_store_n(&fBlFlipSeen, true, __ATOMIC_RELEASE);
            needRevealKick = true;
        }
        OSIncrementAtomic64(&gZcFlips);
        if (fHead == 1) OSIncrementAtomic64(&gZcFlipsH1);
        else if (fHead == 2) OSIncrementAtomic64(&gZcFlipsH2);
        else if (fHead == 3) OSIncrementAtomic64(&gZcFlipsH3);
        uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        gZcFlipUs = (SInt64)(ns / 1000);
        f->flipResult = (int)(fHead * kZcSlotsPerHead + (unsigned)slot);
        unlockAll();
        if (needRevealKick) kickReveal();
        return kIOReturnSuccess;
    }
public:
    // Fast home switch for transient ZC -> SSE fallback (e.g. a single 10-bit l10r frame):
    // switches HUBP0 to VMID=0/homeMc in ~2 us without sleeping for VSYNC or tearing down pinned fZcSlots.
    void zcHomeSoft() {
        if (!gZcLock || !fMmio || gpuSleeping() || !gPhxZeroCopy || (!fHead && fBlDark)) {
            zcDisable();
            return;
        }
        if (!fHead && fXLock) IOLockLock(fXLock);
        IOLockLock(gZcLock);
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        if (fZcActive || (pipeLiveForZc(r) && (r[hubpReg(kVmidSet)] & 0xFu) == 15u)) {
            if (pipeLiveForZc(r)) {
                const uint64_t homeMc = !fHead
                    ? ((fXCur >= 0 && fXMc) ? fXMc : gZcHomeMc0)
                    : (gZcHomeMc0 + headVramOff(fHead));
                const uint32_t homePitch = (!fHead && fXCur >= 0) ? (kXPitch[fXCur] - 1u) : ((fRowBytes / 4u) - 1u);
                r[hubpReg(kPitch)]   = homePitch;
                r[hubpReg(kVmidSet)] = 0u;
                r[hubpReg(kAddrHi)]  = (uint32_t)((homeMc >> 32) & 0xFFFFu);
                r[hubpReg(kAddr)]    = (uint32_t)(homeMc & 0xFFFFFFFFu);
            }
            fZcActive = false;
            fZcLastPitch = 0;
        }
        IOLockUnlock(gZcLock);
        if (!fHead && fXLock) IOLockUnlock(fXLock);
    }
    bool zcDisable() {
        if (!gZcLock) return false;
        if (!fHead && fXLock) IOLockLock(fXLock);
        IOLockLock(gZcLock);
        const bool wasActive = fZcActive || fZcHeadArmed;
        if (fMmio && !gpuSleeping()) {
            volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
            zcReturnHomeUnderZcLock(r, true);
        } else {
            for (unsigned i = 0; i < kZcSlotsPerHead; i++) {
                if (fZcSlots[i].valid && fZcSlots[i].md) {
                    fZcSlots[i].md->complete(kIODirectionOut);
                    fZcSlots[i].md->release();
                }
                fZcSlots[i] = {};
            }
            fZcHeadArmed = false; fZcActive = false; fZcLastVa = 0; fZcLastPitch = 0;
        }
        IOLockUnlock(gZcLock);
        if (!fHead && fXLock) IOLockUnlock(fXLock);
        return wasActive;
    }
    void zcTeardownGlobalLocked(volatile uint32_t *r) {
        if (!r || !gZcCtxInited) return;
        r[kCtx15BaseHi]  = 0;
        r[kCtx15BaseLo]  = 0;
        r[kCtx15Cntl]    = 0;
        r[kCtx15StartHi] = 0;
        r[kCtx15StartLo] = 0;
        r[kCtx15EndHi]   = 0;
        r[kCtx15EndLo]   = 0;
        gZcCtxInited = false;
        PFBLOG("zerocopy: DCN_VM_CTX15 global disarmed");
    }
    void zcTeardownGlobal() {
        if (!gZcLock) return;
        IOLockLock(gZcLock);
        if (fMmio && !gpuSleeping())
            zcTeardownGlobalLocked((volatile uint32_t *)fMmio->getVirtualAddress());
        else
            gZcCtxInited = false;
        IOLockUnlock(gZcLock);
    }
private:
    void xSave(volatile uint32_t *r) {
        unsigned n; const PhxRegVal *t = xTable(0, &n);
        fXSaveN = 0;
        for (unsigned i = 0; i < n && fXSaveN < kXSaveMax; i++) fXSave[fXSaveN++] = { t[i].reg, r[t[i].reg] };
        static const uint16_t kMore[] = { kSclMode, kPitch, kAddrHi, kAddr };
        for (uint16_t g : kMore) if (fXSaveN < kXSaveMax) fXSave[fXSaveN++] = { g, r[g] };
    }
    void xProgram(int x) {
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        r[kOtg0Lock] = 1;
        if (x < 0) {
            for (unsigned i = 0; i < fXSaveN; i++) r[fXSave[i].reg] = fXSave[i].val;
        } else {
            const uint32_t cur = (r[kSclMode] >> 12) & 1;
            r[kSclMode] = 1u | (cur << 8);
            unsigned n; const PhxRegVal *t = xTable(x, &n);
            for (unsigned i = 0; i < n; i++) r[t[i].reg] = t[i].val;
            const unsigned cn = sizeof kCoef116 / sizeof kCoef116[0];
            for (unsigned i = 0; i < cn; i++) r[kCoef116[i].reg] = kCoef116[i].val;
            r[kSclMode] = 1u | ((cur ^ 1u) << 8);
            r[kPitch] = kXPitch[x] - 1;
            r[kAddrHi] = (uint32_t)(fXMc >> 32);
            r[kAddr] = (uint32_t)fXMc;
        }
        r[kOtg0Lock] = 0;
    }
    void xClear(int x) {
        uint64_t *px = (uint64_t *)fXMap->getVirtualAddress();
        for (uint64_t i = 0, n = (uint64_t)kXPitch[x] * kXH[x] / 2; i < n; i++)
            __builtin_nontemporal_store(0xff000000ff000000ull, &px[i]);
        __asm__ __volatile__("sfence" ::: "memory");
    }
    void scaleCheck() {
        if (fXCur < 0 || !fMmio || !fXLock || gpuSleeping() || !IOLockTryLock(fXLock)) return;
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        const bool vpLost = r[0x3aaa] != ((kXH[fXCur] << 16) | kXW[fXCur]);
        const bool addrLost = !fZcActive && (r[kAddr] != (uint32_t)fXMc);
        if (fXCur >= 0 && (vpLost || addrLost)) {
            PFBLOG("scale: pipe 0 lost %ux%u setup (addr 0x%x, vp 0x%x): re-programming",
                   kXW[fXCur], kXH[fXCur], r[kAddr], r[0x3aaa]);
            if (fZcActive) zcReturnHomeLocked(true);
            if (fXMap) xClear(fXCur);
            xProgram(fXCur);
        }
        IOLockUnlock(fXLock);
    }
    IOReturn setScaled(int x) {
        if (!fMmio || !fXLock) return kIOReturnUnsupported;
        IOLockLock(fXLock);
        if (x != fXCur && (fZcActive || fZcHeadArmed)) zcReturnHomeLocked(true);
        IOReturn ret = kIOReturnSuccess;
        if (x >= 0 && !fXMap) {
            uint64_t phys, mc, size;
            if (!carveOut(&phys, &mc, &size)) {
                PFBLOG("scale: carve-out unavailable (phys 0x%llx mc 0x%llx size 0x%llx): %ux%u refused",
                       phys, mc, size, kXW[x], kXH[x]);
                ret = kIOReturnNotReady;
            } else if (IODeviceMemory *dm = IODeviceMemory::withRange(phys + kXOff, kXBytes)) {
                fXMap = dm->map(kIOMapWriteCombineCache); dm->release();
                if (fXMap) {
                    fXPhys = phys + kXOff; fXMc = mc + kXOff;
                    const volatile uint32_t *p = (const volatile uint32_t *)fXMap->getVirtualAddress();
                    unsigned nz = 0; for (uint64_t w = 0; w < kXBytes / 4; w += 4096) nz += p[w] != 0;
                    PFBLOG("scale: buffer at VRAM +0x%llx = phys 0x%llx, MC 0x%llx (%u/%llu non-zero)",
                           kXOff, fXPhys, fXMc, nz, kXBytes / 4 / 4096);
                }
            }
            if (!fXMap && ret == kIOReturnSuccess) { PFBLOG("scale: buffer map failed"); ret = kIOReturnNoMemory; }
        }
        if (ret == kIOReturnSuccess && x != fXCur) {
            volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
            if (x >= 0) {
                if (fXCur < 0) xSave(r);
                xClear(x);
            }
            const int was = fXCur;
            fXCur = x;
            xProgram(x);
            PFBLOG("scale: %ux%u -> %ux%u (pitch %u)", was >= 0 ? kXW[was] : fWidth, was >= 0 ? kXH[was] : fHeight,
                   x >= 0 ? kXW[x] : fWidth, x >= 0 ? kXH[x] : fHeight, x >= 0 ? kXPitch[x] : (fRowBytes / 4));
            setProperty("PhxFBScaledMode", x >= 0 ? kXW[x] : 0, 32);
        }
        IOLockUnlock(fXLock);
        return ret;
    }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override {
        if (fHead) return 1;
        IOItemCount n = 0;
        for (IODisplayModeID m = 1; m <= 8; m++) if (decodeMode(m, nullptr, nullptr)) n++;
        return n;
    }
    IOReturn getDisplayModes(IODisplayModeID *modes) override {
        if (!modes) return kIOReturnSuccess;
        if (fHead) { modes[0] = fModeID; return kIOReturnSuccess; }
        IOItemCount idx = 0;
        for (IODisplayModeID m = 1; m <= 8; m++) if (decodeMode(m, nullptr, nullptr)) modes[idx++] = m;
        return kIOReturnSuccess;
    }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        if (fHead) {
            if (mode != fModeID || !info) return kIOReturnBadArgument;
            bzero(info, sizeof(*info));
            info->maxDepthIndex = 0; info->nominalWidth = fWidth; info->nominalHeight = fHeight;
            info->refreshRate = (IOFixed1616)(((uint64_t)fRefreshMilliHz << 16) / 1000);
            info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag | kFramebufferSupportsGammaCorrection;
            if (fHiRes && fWidth >= 2048 && fHeight >= 1152) info->flags |= kDisplayModeValidForHiResFlag;
            return kIOReturnSuccess;
        }
        int x = -1; uint32_t mhz = 0;
        if (!info || !decodeMode(mode, &x, &mhz)) return kIOReturnBadArgument;
        bzero(info, sizeof(*info));
        info->maxDepthIndex = 0;
        info->nominalWidth = (x >= 0) ? kXW[x] : fWidth;
        info->nominalHeight = (x >= 0) ? kXH[x] : fHeight;
        info->refreshRate = (IOFixed1616)(((uint64_t)mhz << 16) / 1000);
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kFramebufferSupportsGammaCorrection;
        if (mode == 1) info->flags |= kDisplayModeDefaultFlag;
        if (fHiRes) info->flags |= kDisplayModeValidForHiResFlag;
        return kIOReturnSuccess;
    }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override {
        if (fHead) {
            if (mode != fModeID || depth != 0 || aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
            bzero(pi, sizeof(*pi));
            pi->bytesPerRow = fRowBytes; pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
            pi->componentCount = 3; pi->bitsPerComponent = 8;
            pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
            strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
            pi->activeWidth = fWidth; pi->activeHeight = fHeight;
            return kIOReturnSuccess;
        }
        int x = -1; uint32_t mhz = 0;
        if (depth != 0 || aperture != kIOFBSystemAperture || !pi || !decodeMode(mode, &x, &mhz)) return kIOReturnUnsupportedMode;
        bzero(pi, sizeof(*pi));
        pi->bytesPerRow = (x >= 0) ? kXPitch[x] * 4 : fRowBytes; pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3; pi->bitsPerComponent = 8;
        pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
        strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
        pi->activeWidth = (x >= 0) ? kXW[x] : fWidth; pi->activeHeight = (x >= 0) ? kXH[x] : fHeight;
        return kIOReturnSuccess;
    }
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { if (mode) *mode = fHead ? fModeID : fCurModeID; if (depth) *depth = 0; return kIOReturnSuccess; }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { if (mode) *mode = fHead ? fModeID : 1; if (depth) *depth = 0; return kIOReturnSuccess; }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        if (fHead) return (mode == fModeID && depth == 0) ? kIOReturnSuccess : kIOReturnUnsupported;
        int x = -1; uint32_t mhz = 0;
        if (depth != 0 || !decodeMode(mode, &x, &mhz)) return kIOReturnUnsupported;
        if (x != fXCur) {
            IOReturn r = setScaled(x);
            if (r != kIOReturnSuccess) return r;
        }
        fCurModeID = mode;
        fRefreshMilliHz = mhz;
        fFrameNs = 1000000000000ull / mhz;
        nanoseconds_to_absolutetime(fFrameNs, &gPhxFrameAbs[0]);
        setProperty("PhxFBRefreshMilliHz", fRefreshMilliHz, 32);
        return kIOReturnSuccess;
    }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        if (fHead) {
            if (mode != fModeID || !info) return kIOReturnUnsupportedMode;
            bzero(info, sizeof(*info));
            info->appleTimingID = kIOTimingIDInvalid;
            if (fCfg.pixelClockKHz) {
                IODetailedTimingInformationV2 *d = &info->detailedInfo.v2;
                info->flags = kIODetailedTimingValid;
                d->pixelClock = d->minPixelClock = d->maxPixelClock = (UInt64)fCfg.pixelClockKHz * 1000;
                d->horizontalActive = fCfg.width; d->horizontalBlanking = fCfg.hTotal - fCfg.width;
                d->horizontalSyncOffset = fCfg.hSyncStart - fCfg.width; d->horizontalSyncPulseWidth = fCfg.hSyncEnd - fCfg.hSyncStart;
                d->verticalActive = fCfg.height; d->verticalBlanking = fCfg.vTotal - fCfg.height;
                d->verticalSyncOffset = fCfg.vSyncStart - fCfg.height; d->verticalSyncPulseWidth = fCfg.vSyncEnd - fCfg.vSyncStart;
                d->horizontalSyncConfig = (fCfg.syncFlags & 1) ? kIOSyncPositivePolarity : 0;
                d->verticalSyncConfig = (fCfg.syncFlags & 2) ? kIOSyncPositivePolarity : 0;
                d->numLinks = 1;
            }
            return kIOReturnSuccess;
        }
        if (!info || !decodeMode(mode, nullptr, nullptr)) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        return kIOReturnSuccess;
    }
    IOItemCount getConnectionCount() override { return 1; }
    bool hasDDCConnect(IOIndex) override { return fHead && fOnline && fCfg.edidLen >= 128; }
    IOReturn getDDCBlock(IOIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits, UInt8 *data, IOByteCount *length) override {
        if (!fHead || !fOnline || blockType != kIODDCBlockTypeEDID || !data || !length || blockNumber < 1 ||
            blockNumber > fCfg.edidLen / 128u) return kIOReturnUnsupported;
        const IOByteCount n = *length < 128 ? *length : 128;
        memcpy(data, fCfg.edid + (blockNumber - 1) * 128u, n); *length = n;
        return kIOReturnSuccess;
    }
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType) {
            for (Irq &q : fVbl) if (!q.proc) {
                q.target = target; q.ref = ref; __atomic_store_n(&q.proc, proc, __ATOMIC_RELEASE);
                PFBLOG("VBL handler %u: %s", (unsigned)(&q - fVbl), target ? target->getMetaClass()->getClassName() : "(no target)");
                if (iref) *iref = &q;
                return kIOReturnSuccess;
            }
            PFBLOG("VBL handler refused: all %u taken", (unsigned)(sizeof fVbl / sizeof fVbl[0]));
            return kIOReturnNoResources;
        }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *iref) override {
        for (Irq &q : fVbl) if (iref == &q) __atomic_store_n(&q.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
        if (iref == &fConnect) {
            __atomic_store_n(&fConnect.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
            fConnect.target = nullptr;
            fConnect.ref = nullptr;
        }
        return kIOReturnSuccess;
    }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    IOCommandGate *fWakeGate = nullptr;
    bool fSysSlept = false;

    void familyDidWake() {
        IOWorkLoop *wl = getWorkLoop();
        if (!fWakeGate && wl) {
            fWakeGate = IOCommandGate::commandGate(this);
            if (fWakeGate && wl->addEventSource(fWakeGate) != kIOReturnSuccess) OSSafeReleaseNULL(fWakeGate);
        }
        if (!fWakeGate) {
            PFBLOG("system wake: no command gate on workloop, delivering direct");
            deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)true);
            deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)false);
            deliverFramebufferNotification(kIOFBNotifyDidPowerOn, (void *)false);
            pagingState = true;
            return;
        }
        fWakeGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &PhxAMDFB::familyDidWakeGated));
    }

    IOReturn familyDidWakeGated(void *, void *, void *, void *) {
        deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)true);
        deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)false);
        deliverFramebufferNotification(kIOFBNotifyDidPowerOn, (void *)false);
        pagingState = true;
        if (fWakeGate) fWakeGate->commandWakeup(&fServerConnect, false);
        PFBLOG("system wake: clients told DidWake, pagingState on, WindowServer woken");
        return kIOReturnSuccess;
    }
public:
    void forceWake() {
        if (!fHead) {
            gWsAsleep = false;
            if (fBlDark) {
                PFBLOG("forceWake: clearing stuck fBlDark/gPhxBlDark via displayPower(true)");
                displayPower(true);
            } else {
                gPhxBlDark = false;
            }
        }
        familyDidWake();
        blReapply();
    }

    // power and connection answers: acknowledge at once, never queue on the controller thread.
    // On wake, deliver DidWake, set pagingState, and wake WindowServer sleeping on fServerConnect.
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        if (ordinal == 0) {
            if (fHead) { fConnPower = 0; zcDisable(); }
            displayPower(false);
            fSysSlept = true;
            handleEvent(kIOFBNotifyWillPowerOff);
        } else {
            (void)waitGpuAwake(500);
            displayPower(true);
            if (!pagingState && fSysSlept) { fSysSlept = false; familyDidWake(); }
            else handleEvent(kIOFBNotifyDidPowerOn);
        }
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        trace("attr", attribute, value);
        if (attribute == kIOWindowServerActiveAttribute) {
            const uintptr_t st = value & 0xf;
            if (fHead) { if (st == 4) fConnPower = 0; else if (st <= 1) fConnPower = 1; }
            if (st == 4) gWsAsleep = true;
            else if (st <= 1 && gWsAsleep) {
                gWsAsleep = false;
                if (gPanelCall) { uint64_t d; clock_interval_to_deadline(1500, kMillisecondScale, &d); thread_call_enter_delayed(gPanelCall, d); }
            }
            return kIOReturnSuccess;
        }
        if (attribute == kIOPowerAttribute) {
            if (value) {
                if (fSysSlept || gpuSleeping())
                    (void)waitGpuAwake(500);
                displayPower(true);
                if (!pagingState && fSysSlept) { fSysSlept = false; familyDidWake(); }
                else handleEvent(kIOFBNotifyDidPowerOn);
                return kIOReturnSuccess;
            }
            displayPower(false);
            fSysSlept = true;
            handleEvent(kIOFBNotifyWillPowerOff);
            return kIOReturnSuccess;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        trace("conn", attribute, value);
        switch (attribute) {
        case kConnectionPower:
            fConnPower = value != 0;
            if (!fConnPower && fHead) zcDisable();
            displayPower(value != 0);
            return kIOReturnSuccess;
        case kConnectionSyncEnable:
            if (!fHead) return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
            fConnPower = (value & (kIOHSyncDisable | kIOVSyncDisable | kIOCSyncDisable)) == 0;
            return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override {
        if (attr == kConnectionSupportsHLDDCSense && fHead && idx == 0) return kIOReturnSuccess;
        if (idx != 0 || !value) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable: *value = fOnline ? 1 : 0; return kIOReturnSuccess;
        case kConnectionFlags: *value = fHead ? 0 : kIOConnectionBuiltIn; return kIOReturnSuccess;
        case kConnectionSyncEnable:
            if (!fHead) return IOFramebuffer::getAttributeForConnection(idx, attr, value);
            *value = kIOHSyncDisable | kIOVSyncDisable | kIOCSyncDisable | kIONoSeparateSyncControl; return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            *value = 0x00000002; return kIOReturnSuccess;
        default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
        }
    }
    IOReturn connectFlags(IOIndex connectIndex, IODisplayModeID mode, IOOptionBits *flags) override {
        if (!flags) return kIOReturnBadArgument;
        if (fHead) {
            *flags = (connectIndex == 0) ? (kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag) : 0;
            return kIOReturnSuccess;
        }
        *flags = (connectIndex == 0 && decodeMode(mode, nullptr, nullptr))
            ? (kDisplayModeValidFlag | kDisplayModeSafeFlag | (mode == 1 ? kDisplayModeDefaultFlag : 0))
            : 0;
        return kIOReturnSuccess;
    }
    // The accelerator's display pipe asks for the scan-out: its CPU mapping (frames are copied in) and its physical
    // address in the GPU's VRAM aperture. With no address the pipe got no framebuffer resource, and IOAcceleratorFamily
    // marks a display pipe active only once one exists (init_framebuffer_resource sets +0x298): every WindowServer
    // transaction ended kIOReturnNotReady and no frame reached the panel (2026-10-20).
    // The scan-out through the carve-out, once PhxBringup has published where the carve-out sits (phx-fb-phys) and only
    // if that view holds the pixels the BAR shows. NULL (copy through the BAR) until then.
    IOMemoryMap *aliasMap() {
        if (fAliasMap || fAliasTries >= 3 || !fOnline) return fAliasMap;
        if (!OSCompareAndSwap(0, 1, &fAliasBusy)) return nullptr;
        if (!fAliasMap && fAliasTries < 3 && fOnline) {
            fAliasTries++;
            uint64_t fbPhys = 0, barOff = ~0ull;
            if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
                while (OSObject *o = it->getNextObject()) {
                    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                    OSNumber *n = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-phys")) : nullptr;
                    if (n) { fbPhys = n->unsigned64BitValue(); break; }
                }
                it->release();
            }
            for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount(); i++) {
                IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
                if (dm && fBase >= dm->getPhysicalAddress() && fBase - dm->getPhysicalAddress() < dm->getLength()) {
                    barOff = fBase - dm->getPhysicalAddress();
                    break;
                }
            }
            const uint64_t phys = fbPhys + barOff, bytes = fHead ? headVramBytes(fHead) : (uint64_t)fRowBytes * fHeight;
            IOMemoryMap *m = nullptr;
            if (fbPhys && barOff != ~0ull)
                if (IODeviceMemory *dm = IODeviceMemory::withRange(phys, bytes)) { m = dm->map(kIOMapWriteCombineCache); dm->release(); }
            if (m) {
                const volatile uint32_t *a = (const volatile uint32_t *)m->getVirtualAddress();
                const volatile uint32_t *b = (const volatile uint32_t *)fSurfMap->getVirtualAddress();
                const uint64_t words = bytes / 4, step = words / 4096 ? words / 4096 : 1;
                unsigned same = 0, nz = 0, n = 0;
                for (uint64_t w = 0; w < words; w += step, n++) { const uint32_t x = a[w], y = b[w]; same += x == y; nz += y != 0; }
                PFBLOG("alias: head %u scan-out at BAR offset 0x%llx = system RAM 0x%llx: %u of %u samples match the BAR (%u non-zero)",
                       fHead, barOff, phys, same, n, nz);
                if (same == n && nz) fAliasMap = m; else m->release();
            } else {
                PFBLOG("alias: head %u carve-out 0x%llx, scan-out BAR offset 0x%llx: no system-RAM view, copying through the BAR", fHead, fbPhys, barOff);
            }
        }
        fAliasBusy = 0;
        return fAliasMap;
    }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
            NVRMVramRequest *r = (NVRMVramRequest *)p1;
            if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
            if (!fSurfMap) return kIOReturnNotReady;
            if (!fHead) {
                if (const int x = fXCur; x >= 0 && fXMap) {
                    r->kva = (void *)fXMap->getVirtualAddress();
                    r->phys = fXPhys;
                    r->actualSize = round_page_64((uint64_t)kXPitch[x] * 4 * kXH[x]);
                    r->width = kXW[x]; r->height = kXH[x]; r->pitch = kXPitch[x] * 4;
                    return kIOReturnSuccess;
                }
            }
            IOMemoryMap *alias = gAlias ? aliasMap() : nullptr;
            r->kva = (void *)(alias ? alias : fSurfMap)->getVirtualAddress();
            r->phys = fBase; r->actualSize = round_page_64((uint64_t)fRowBytes * fHeight);
            r->width = fWidth; r->height = fHeight; r->pitch = fRowBytes;
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_ALLOC)) {
            return vramAlloc((NVRMVramRequest *)p1);
        }
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_FREE)) {
            return vramFree((NVRMVramRequest *)p1);
        }
        if (fn && (fn->isEqualTo("nvFlipToSurfacePure") || fn->isEqualTo(NVRM_FLIP_FN))) {
            if (fHead >= kZcMaxHeads) return kIOReturnUnsupported;
            struct NVRMFlipRequest *f = (struct NVRMFlipRequest *)p1;
            if (!f || f->version != NVRM_FLIP_ABI_VERSION) return kIOReturnBadArgument;
            const bool home = (f->flags & 1u) != 0;
            if (home) {
                zcHomeSoft();
                f->flipResult = 0;
                return kIOReturnSuccess;
            }
            return zcFlip(f);
        }
        if (fn && (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES) || fn->isEqualTo(NVRM_GPUVA_FN_ALLOC) || fn->isEqualTo(NVRM_GPUVA_FN_MAP) ||
                   fn->isEqualTo(NVRM_GPUVA_FN_FREE))) {
            return rmCall(fn, p1);
        }
        return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }
};

OSDefineMetaClassAndStructors(PhxAMDFB, IOFramebuffer)

static PhxAMDFB *gPhxPrimaryFB = nullptr;
static PhxAMDFB *gFbSelf[1 + kPhxExtHeads] = {};
static bool gFbSelfHead2() { return gFbSelf[2] != nullptr; }
static bool gFbSelfHead3() { return gFbSelf[3] != nullptr; }
static void phxFb1Install();

static void zcDisableAllHeads()
{
    for (int h = (int)kZcMaxHeads - 1; h >= 0; h--)
        if (gFbSelf[h]) gFbSelf[h]->zcDisable();
    if (gPhxPrimaryFB) gPhxPrimaryFB->zcTeardownGlobal();
}

static int phxfb_zerocopy_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gPhxZeroCopy;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 0 && v != 1) return EINVAL;
    if (v == 0) {
        gPhxZeroCopy = 0;
        zcDisableAllHeads();
    } else {
        gZcGlobalTripped = false;
        gPhxZeroCopy = 1;
    }
    return 0;
}

// The panel's brightness as a display parameter. IOGraphics looks for parameter handlers under the framebuffer, and
// takes a built-in TFT panel for a backlit one (AppleBacklightDisplay) only while a service named "backlight" exists.
class PhxBacklight : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(PhxBacklight)
    PhxAMDFB *fFB = nullptr;
    uint32_t fLevel = kBlMax;
    const OSSymbol *fProbeBrightSym = nullptr;
    const OSSymbol *fProbeLinearSym = nullptr;
public:
    static PhxBacklight *withFramebuffer(PhxAMDFB *fb) {
        PhxBacklight *b = new PhxBacklight;
        if (b && !b->init()) OSSafeReleaseNULL(b);
        if (b) {
            b->fFB = fb;
            fb->backlightRead(&b->fLevel);
            // Interned OSSymbols match IOGraphicsFamily's probe keys without adding KPI symbol link deps
            b->fProbeBrightSym = OSSymbol::withCStringNoCopy(kIODisplayBrightnessProbeKey);
            b->fProbeLinearSym = OSSymbol::withCStringNoCopy(kIODisplayLinearBrightnessProbeKey);
        }
        return b;
    }
    void free() override {
        OSSafeReleaseNULL(fProbeBrightSym);
        OSSafeReleaseNULL(fProbeLinearSym);
        IODisplayParameterHandler::free();
    }
    bool setDisplay(IODisplay *display) override {
        if (!display) return true;
        OSObject *p = display->copyProperty(gIODisplayParametersKey);
        OSDictionary *cur = OSDynamicCast(OSDictionary, p);
        OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(2);
        OSSafeReleaseNULL(p);
        if (!params) return false;
        fLevel = fFB->backlightLevel();
        if (!fLevel) fFB->backlightRead(&fLevel);
        IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, kBlMax);
        IODisplay::setParameter(params, gIODisplayBrightnessKey, (SInt32)fLevel);
        // CoreBrightness sets the linear ones, as an Intel MacBook's framebuffer offers them
        const OSSymbol *linear[] = { gIODisplayLinearBrightnessKey, gIODisplayUsableLinearBrightnessKey };
        for (const OSSymbol *k : linear) { IODisplay::addParameter(params, k, 0, kBlMax); IODisplay::setParameter(params, k, (SInt32)fLevel); }
        // CoreDisplay::Display::GetUserBrightness() / RefreshUserBrightness() probe these keys to map
        // linear <-> perceptual slider brightness; without them GetUserBrightness() returns 1.0 (max) on error!
        if (fProbeBrightSym) {
            IODisplay::addParameter(params, fProbeBrightSym, 0, kBlMax);
            IODisplay::setParameter(params, fProbeBrightSym, (SInt32)fLevel);
        }
        if (fProbeLinearSym) {
            IODisplay::addParameter(params, fProbeLinearSym, 0, kBlMax);
            IODisplay::setParameter(params, fProbeLinearSym, (SInt32)fLevel);
        }
        // Display power-state parameter so AppleBacklightDisplay does not signal power via brightness 0/1/255
        IODisplay::addParameter(params, gIODisplayPowerStateKey, 0, kIODisplayPowerStateOn);
        IODisplay::setParameter(params, gIODisplayPowerStateKey, kIODisplayPowerStateOn);
        display->setProperty(gIODisplayParametersKey, params);
        params->release();
        PFBLOG("backlight: brightness parameter on %s, %u of %u (probe keys enabled)", display->getName(), fLevel, kBlMax);
        return true;
    }
    uint32_t fSets = 0;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) override {
        // Handle probe conversions purely in IODisplayParameters (1:1 linear <-> user) without touching hardware PWM
        if ((fProbeBrightSym && paramName == fProbeBrightSym) ||
            (fProbeLinearSym && paramName == fProbeLinearSym)) {
            const uint32_t clamped = value > kBlMax ? kBlMax : value;
            if (params) {
                if (fProbeBrightSym) IODisplay::setParameter(params, fProbeBrightSym, (SInt32)clamped);
                if (fProbeLinearSym) IODisplay::setParameter(params, fProbeLinearSym, (SInt32)clamped);
            }
            return true;
        }
        setProperty("PhxLastParam", const_cast<OSSymbol *>(paramName)); setProperty("PhxLastValue", value, 32); setProperty("PhxSets", ++fSets, 32);
        fFB->trace(paramName->getCStringNoCopy(), 0x20202020, value);
        if (paramName == gIODisplayPowerStateKey) {
            fFB->displayPower(value != kIODisplayPowerStateOff);
            setProperty("PhxDark", fFB->backlightDark());
            return true;
        }
        setProperty("PhxDark", fFB->backlightDark());
        if (paramName != gIODisplayBrightnessKey && paramName != gIODisplayLinearBrightnessKey
            && paramName != gIODisplayUsableLinearBrightnessKey) return false;
        if (paramName == gIODisplayBrightnessKey && value == 0) {
            fFB->displayPower(false);
            fLevel = 0;
            setProperty("PhxDark", fFB->backlightDark());
            return true;
        } else if (paramName == gIODisplayBrightnessKey && value > 0 && fFB->backlightDark()) {
            fFB->displayPower(true);
        }
        if (!fFB->backlightSet(value)) return false;
        fLevel = value > kBlMax ? kBlMax : value;
        if (params) {
            IODisplay::setParameter(params, gIODisplayBrightnessKey, (SInt32)fLevel);
            IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, (SInt32)fLevel);
            IODisplay::setParameter(params, gIODisplayUsableLinearBrightnessKey, (SInt32)fLevel);
        }
        setProperty("PhxDark", fFB->backlightDark());
        return true;
    }
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *d = OSDynamicCast(OSDictionary, properties);
        if (OSCollectionIterator *it = d ? OSCollectionIterator::withCollection(d) : nullptr) {
            while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) fFB->trace(k->getCStringNoCopy(), 0x2a2a2a2a, 0);
            it->release();
        }
        return kIOReturnUnsupported;
    }
    bool doUpdate() override { return true; }
};
OSDefineMetaClassAndStructors(PhxBacklight, IODisplayParameterHandler)

static IOService *phxBacklightCreate(PhxAMDFB *fb)
{
    PhxBacklight *b = PhxBacklight::withFramebuffer(fb);
    if (!b) return nullptr;
    b->setName("backlight");
    if (!b->attach(fb)) { b->release(); return nullptr; }
    b->registerService();
    return b;
}

// One boot per arming: `nvram phxfb-boot=1` lets the next start take the panel, and start removes the variable and
// commits NVRAM at once, so a boot that panics after this point comes back on the firmware framebuffer without hands.
static bool takeBootArming()
{
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return false;
    OSObject *o = opts->copyProperty("phxfb-boot");
    const bool armed = o != nullptr;
    bool stuck = false;
    OSSafeReleaseNULL(o);
    if (armed) {
        opts->removeProperty("phxfb-boot");
        if (OSString *why = OSString::withCString("phxfb")) { opts->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", why); why->release(); }
        o = opts->copyProperty("phxfb-boot");
        stuck = o != nullptr;
        PFBLOG("NVRAM phxfb-boot taken (%s)", stuck ? "STILL SET: removal refused, not taking the panel" : "removed and committed");
        OSSafeReleaseNULL(o);
    }
    opts->release();
    return armed && !stuck;
}

static int gFbWakes = 0;
static int sysctl_fbwake SYSCTL_HANDLER_ARGS {
    int v = gFbWakes;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v) for (PhxAMDFB *fb : gFbSelf) if (fb) { fb->forceWake(); gFbWakes++; IOLog("PhxFB: wake forced (%d)\n", gFbWakes); }
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_wake, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_fbwake, "I",
            "write 1 after a system wake, once the GPU is up again: lets WindowServer back into the framebuffer");

static int sysctl_fblid SYSCTL_HANDLER_ARGS {
    int v = -1;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (gFbSelf[0] && (v == 0 || v == 1)) gFbSelf[0]->lidChanged(v == 1);
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb_lid, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_fblid, "I",
            "test: 1 = act as if the lid closed, 0 = as if it opened (the panel leaves the desktop beside an external monitor)");

static bool gFb0WakeSysctl = false;
static void phxFbWakeInstall(PhxAMDFB *fb) {
    if (!gFbSelf[0]) gFbSelf[0] = fb;
    if (!gFb0WakeSysctl) {
        sysctl_register_oid(&sysctl__debug_phxfb_wake);
        sysctl_register_oid(&sysctl__debug_phxfb_lid);
        gFb0WakeSysctl = true;
    }
}

// debug.phxfb1_* for head 1 (HDMI) and debug.phxfb2_* for head 2 (USB-C DP, phxfb3=1): arg2 is head index
static int sysctl_fbNconfig SYSCTL_HANDLER_ARGS {
    PhxAMDFB *fb = (arg2 >= 1 && arg2 <= kPhxExtHeads) ? gFbSelf[arg2] : nullptr;
    if (!fb) return ENXIO;
    if (!req->newptr) { PhxFB1Config c = fb->config(); c.version = 1; return SYSCTL_OUT(req, &c, sizeof c); }
    if (req->newlen != sizeof(PhxFB1Config)) return EINVAL;
    PhxFB1Config *c = (PhxFB1Config *)IOMalloc(sizeof(PhxFB1Config));
    if (!c) return ENOMEM;
    int err = SYSCTL_IN(req, c, sizeof *c);
    if (!err) { const IOReturn r = fb->applyConfig(*c); err = r == kIOReturnSuccess ? 0 : r == kIOReturnBadArgument ? EINVAL : ENXIO; }
    IOFree(c, sizeof(PhxFB1Config));
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb1_config, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 1, sysctl_fbNconfig, "S,PhxFB1Config",
            "head 1 (HDMI): the mode and EDID of the monitor user space has lit, or offline");
SYSCTL_PROC(_debug, OID_AUTO, phxfb2_config, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 2, sysctl_fbNconfig, "S,PhxFB1Config",
            "head 2 (USB-C DP#1, phxfb3=1): the mode and EDID of the monitor user space has lit, or offline");
SYSCTL_PROC(_debug, OID_AUTO, phxfb3_config, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 3, sysctl_fbNconfig, "S,PhxFB1Config",
            "head 3 (USB-C DP#2): the mode and EDID of the monitor user space has lit, or offline");
static int sysctl_fbNpower SYSCTL_HANDLER_ARGS {
    int v = (arg2 >= 1 && arg2 <= kPhxExtHeads && gFbSelf[arg2]) ? (int)gFbSelf[arg2]->connPower() : -1;
    return sysctl_handle_int(oidp, &v, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb1_power, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 1, sysctl_fbNpower, "I",
            "head 1: the connection power WindowServer last asked for (0 = display sleep)");
SYSCTL_PROC(_debug, OID_AUTO, phxfb2_power, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 2, sysctl_fbNpower, "I",
            "head 2: the connection power WindowServer last asked for (0 = display sleep)");
SYSCTL_PROC(_debug, OID_AUTO, phxfb3_power, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 3, sysctl_fbNpower, "I",
            "head 3: the connection power WindowServer last asked for (0 = display sleep)");
static int sysctl_fb1hw SYSCTL_HANDLER_ARGS {
    int v = gFbSelf[1] ? gFbSelf[1]->hwState() : -1;
    return sysctl_handle_int(oidp, &v, 0, req);
}
SYSCTL_PROC(_debug, OID_AUTO, phxfb1_hw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_fb1hw, "I",
            "external ports: bits 0..3 HDMI, bits 4..7 USB-C#1, bits 8..11 USB-C#2");
static struct sysctl_oid *const kFb1Oids[] = { &sysctl__debug_phxfb1_config, &sysctl__debug_phxfb1_power, &sysctl__debug_phxfb1_hw };
static struct sysctl_oid *const kFb2Oids[] = { &sysctl__debug_phxfb2_config, &sysctl__debug_phxfb2_power };
static struct sysctl_oid *const kFb3Oids[] = { &sysctl__debug_phxfb3_config, &sysctl__debug_phxfb3_power };
static bool gFb1Sysctl = false, gFb2Sysctl = false, gFb3Sysctl = false;
static void phxFb1Install() {
    if (!gFb1Sysctl && gFbSelf[1]) { for (auto *o : kFb1Oids) sysctl_register_oid(o); gFb1Sysctl = true; }
    if (!gFb2Sysctl && gFbSelf[2]) { for (auto *o : kFb2Oids) sysctl_register_oid(o); gFb2Sysctl = true; }
    if (!gFb3Sysctl && gFbSelf[3]) { for (auto *o : kFb3Oids) sysctl_register_oid(o); gFb3Sysctl = true; }
}

// External head (head 1 = HDMI, head 2 = USB-C DP): created by head 0's start(), attached to the same PCI device.
// Starts offline; user space (hdmid + fb1cfg) programs DCN pipe 1/2 and calls debug.phxfb1_config / phxfb2_config.
bool PhxAMDFB::startSecond(IOService *provider)
{
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI || !fBase) return false;
    bool inBar = false;
    for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount(); i++) {
        IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
        if (dm && fBase >= dm->getPhysicalAddress() && fBase - dm->getPhysicalAddress() + headVramBytes(fHead) <= dm->getLength()) inBar = true;
    }
    if (!inBar) { PFBLOG("head %u: VRAM 0x%llx + %llu MB is outside the GPU's BARs", fHead, headVramOff(fHead), headVramBytes(fHead) >> 20); return false; }
    char arg[8];
    fHiRes = !PE_parse_boot_argn("-phxhidpioff", arg, sizeof arg);
    fBeside = true; fOnline = false;
    fWidth = 2560; fHeight = 1440; fRowBytes = 2560 * 4; fRefreshMilliHz = 60000; fFrameNs = kFrameNs;
    if (IODeviceMemory *sm = IODeviceMemory::withRange(fBase, (IOPhysicalLength)headVramBytes(fHead))) {
        fSurfMap = sm->map(kIOMapWriteCombineCache); sm->release();
    }
    if (!fSurfMap) { PFBLOG("head %u: its VRAM at 0x%llx would not map", fHead, (unsigned long long)fBase); return false; }
    fMmio = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    if (fMmio && fMmio->getLength() < 0x5900u * 4) OSSafeReleaseNULL(fMmio);
    uint32_t v = 0;
    PE_parse_boot_argn("phxfb2", &v, sizeof v);
    setProperty("IOFBDependentID", 0x50485846ull << 32 | (v == 2 ? 2 : 1), 64);
    setProperty("IOFBDependentIndex", (uint64_t)fHead, 32);
    setProperty("PhxFBHead", (uint64_t)fHead, 32);
    if (!IOFramebuffer::start(provider)) { OSSafeReleaseNULL(fMmio); OSSafeReleaseNULL(fSurfMap); return false; }
    setProperty("IOFBGammaWidth", 8ull, 32);
    setProperty("IOFBGammaCount", 256ull, 32);
    setProperty("DisplayGammaChannels", 3ull, 32);
    setProperty("DisplayGammaEntryCount", 256ull, 32);
    setProperty("DisplayGammaEntrySize", 1ull, 32);
    publishMode();
    fVblTimer = thread_call_allocate(vblFire, this);
    static IOPMPowerState states[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    PMinit();
    registerPowerDriver(this, states, 2);
    gFbSelf[fHead] = this;
    phxFb1Install();
    PFBLOG("head %u published, offline: VRAM offset 0x%llx (physical 0x%llx), %llu MB, HiDPI=%d", fHead, headVramOff(fHead), (unsigned long long)fBase,
           headVramBytes(fHead) >> 20, fHiRes ? 1 : 0);
    return true;
}

bool PhxAMDFB::start(IOService *provider)
{
    if (fHead) return startSecond(provider);
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI) return false;

    char arg[8];
    if (PE_parse_boot_argn("-phxfboff", arg, sizeof arg)) { PFBLOG("-phxfboff: leaving the firmware framebuffer"); return false; }
    if (!takeBootArming()) { PFBLOG("NVRAM phxfb-boot not set: leaving the firmware framebuffer this boot"); return false; }
    if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject())
            if (o != this && OSDynamicCast(IOFramebuffer, o)) fBeside = true;
        it->release();
    }
    PE_Video v;
    bzero(&v, sizeof(v));
    IOPlatformExpert *pe = getPlatform();
    if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess || !v.v_baseAddr || v.v_depth != 32 || !v.v_width || !v.v_height ||
        v.v_rowBytes < v.v_width * 4 || v.v_width > 16384 || v.v_height > 16384) {
        PFBLOG("no usable boot console (base 0x%lx %lux%lu depth %lu row %lu): leaving the firmware framebuffer",
               v.v_baseAddr, v.v_width, v.v_height, v.v_depth, v.v_rowBytes);
        return false;
    }
    fWidth = (uint32_t)v.v_width; fHeight = (uint32_t)v.v_height; fRowBytes = (uint32_t)v.v_rowBytes;
    uint64_t base = v.v_baseAddr;
    if (base >= 0xFFFF800000000000ull) {
        const volatile uint32_t *con = (const volatile uint32_t *)(uintptr_t)base;
        const uint32_t probeWords = 64u * 1024u / 4u;
        uint64_t found = 0;
        for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount() && !found; i++) {
            IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
            if (!dm || dm->getLength() < (IOByteCount)fRowBytes * fHeight) continue;
            IODeviceMemory *sub = IODeviceMemory::withSubRange(dm, 0, 64u * 1024u);
            IOMemoryMap *m = sub ? sub->map(kIOMapInhibitCache) : nullptr;
            OSSafeReleaseNULL(sub);
            if (!m) continue;
            const volatile uint32_t *bar = (const volatile uint32_t *)m->getVirtualAddress();
            uint32_t same = 0, nz = 0;
            for (uint32_t w = 0; w < probeWords; w++) { const uint32_t a = con[w], b = bar[w]; same += a == b; nz += a != 0; }
            PFBLOG("BAR index %u at 0x%llx: %u of %u words match the console (%u non-zero)", i,
                   (unsigned long long)dm->getPhysicalAddress(), same, probeWords, nz);
            if (same == probeWords && nz) found = dm->getPhysicalAddress();
            m->release();
        }
        if (!found) { PFBLOG("the console surface is in none of the GPU's BARs: leaving the firmware framebuffer"); return false; }
        base = found;
    }
    base &= ~(uint64_t)PAGE_MASK;
    fBase = (IOPhysicalAddress)base;
    PFBLOG("console: %ux%u row %u depth %lu at physical 0x%llx", fWidth, fHeight, fRowBytes, v.v_depth, (unsigned long long)fBase);
    if (IODeviceMemory *sm = IODeviceMemory::withRange(fBase, (IOPhysicalLength)32ull * 1024ull * 1024ull)) {
        fSurfMap = sm->map(kIOMapWriteCombineCache); sm->release();
    }
    if (!fSurfMap) { PFBLOG("the console surface at 0x%llx would not map write-combined", (unsigned long long)fBase); return false; }

    setProperty("IOFBDependentID", 0x50485846ull << 32 | 1, 64);   // 'PHXF'
    setProperty("IOFBDependentIndex", 0ull, 32);

    fMmio = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    if (fMmio && fMmio->getLength() < (kBlLock + kBlSeqs[1] + 1) * 4) OSSafeReleaseNULL(fMmio);
    uint32_t bl = 0;
    if (PE_parse_boot_argn("-phxbloff", arg, sizeof arg)) PFBLOG("backlight: -phxbloff, no brightness control");
    else if (!backlightRead(&bl)) PFBLOG("backlight: the PWM is not running (no MMIO view, or off), no brightness control");
    else if (!(fBacklight = phxBacklightCreate(this))) PFBLOG("backlight: the handler would not attach");
    else {
        PFBLOG("backlight: PWM at %u of %u", bl, kBlMax); fBlLastOn = bl;
        if (const uint32_t u = blLoad()) { fBlUser = fBlLastOn = fBlSaved = u; backlightWrite(u); PFBLOG("backlight: the user's level %u from NVRAM", u); }
    }

    measureRefresh();
    fNativeRefreshMilliHz = fRefreshMilliHz;
    fCurModeID = 1;
    fXLock = IOLockAlloc();
    fBlLock = IOLockAlloc();
    fHiRes = !PE_parse_boot_argn("-phxhidpioff", arg, sizeof arg);
    fXModes = fHiRes && fMmio && fXLock && fWidth == 2880 && fHeight == 1800 && !PE_parse_boot_argn("-phxscaleoff", arg, sizeof arg);
    fDualRefresh = (fNativeRefreshMilliHz >= 100000) && !PE_parse_boot_argn("-phxrefreshoff", arg, sizeof arg);
    setProperty("PhxFBHiResModeFlag", fHiRes);
    setProperty("PhxFBScaledModesEnabled", fXModes);
    setProperty("PhxFBDualRefreshEnabled", fDualRefresh);
    PFBLOG("modes: HiDPI=%d scaled=%d dualRefresh=%d (%u modes)", fHiRes, fXModes, fDualRefresh, (unsigned)getDisplayModeCount());

    if (!IOFramebuffer::start(provider)) {
        if (fBlLock) { IOLockFree(fBlLock); fBlLock = nullptr; }
        if (fXLock) { IOLockFree(fXLock); fXLock = nullptr; }
        if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
        OSSafeReleaseNULL(fMmio); OSSafeReleaseNULL(fSurfMap); return false;
    }
    gPhxPrimaryFB = this;

    fVa = IORangeAllocator::withRange(kVaSize - 1, PAGE_SIZE, 0, IORangeAllocator::kLocking);
    poolInit();
    setProperty("built-in", kOSBooleanTrue);
    setProperty("IOFBGammaWidth", 8ull, 32);
    setProperty("IOFBGammaCount", 256ull, 32);
    setProperty("DisplayGammaChannels", 3ull, 32);
    setProperty("DisplayGammaEntryCount", 256ull, 32);
    setProperty("DisplayGammaEntrySize", 1ull, 32);
    publishMode();
    fBlRevealCall = thread_call_allocate(blRevealRun, this);
    fVblTimer = thread_call_allocate(vblFire, this);
    vblStart();
    static IOPMPowerState states[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    PMinit();
    registerPowerDriver(this, states, 2);
    phxFbWakeInstall(this);
    addFramebufferNotification(&PhxAMDFB::fbEvent, this, nullptr);
    gPhxPanel = this;
    gPanelCall = thread_call_allocate([](thread_call_param_t, thread_call_param_t) { if (gPhxPanel) gPhxPanel->panelOnline(); }, nullptr);
    phxHoldInit(this, kBootHoldSec);
    phxAgdcInstall();
    if (!gAliasSysctl) { for (auto *o : kFbOids) sysctl_register_oid(o); gAliasSysctl = true; }
    PFBLOG("panel published: %ux%u row %u at 0x%llx (vbl timer %s)", fWidth, fHeight, fRowBytes,
           (unsigned long long)fBase, fVblTimer ? "running" : "MISSING");

    if (!gZcLock) gZcLock = IOLockAlloc();
    uint32_t two = 0, three = 0, four = 1;
    PE_parse_boot_argn("phxfb2", &two, sizeof two);
    PE_parse_boot_argn("phxfb3", &three, sizeof three);
    PE_parse_boot_argn("phxfb4", &four, sizeof four);
    for (unsigned h = 1; h <= kPhxExtHeads && two && (h == 1 || (three && (h == 2 || four))); h++) {
        PhxAMDFB *s = OSTypeAlloc(PhxAMDFB);
        if (s && s->init(nullptr)) {
            s->setHead(h, fBase + headVramOff(h));
            if (!s->attach(provider)) OSSafeReleaseNULL(s);
            else if (!s->start(provider)) { s->detach(provider); OSSafeReleaseNULL(s); }
        } else OSSafeReleaseNULL(s);
        fExt[h - 1] = s;
        if (!s) { PFBLOG("head %u would not start", h); break; }
    }
    return true;
}

void PhxAMDFB::stop(IOService *provider)
{
    fStopping = true;
    fVblRun = false;
    if (gPhxPrimaryFB == this) gPhxPrimaryFB = nullptr;
    if (gPhxPanel == this) gPhxPanel = nullptr;
    for (PhxAMDFB *&e : fExt) if (e) { e->terminate(kIOServiceRequired | kIOServiceSynchronous); OSSafeReleaseNULL(e); }
    // Drain all timers and thread_call workers BEFORE unregistering / freeing locks and MMIO maps
    if (gPanelCall && !fHead) { thread_call_cancel(gPanelCall); while (!thread_call_free(gPanelCall)) { thread_call_cancel(gPanelCall); IOSleep(5); } gPanelCall = nullptr; }
    if (fVblTimer) { thread_call_cancel(fVblTimer); while (!thread_call_free(fVblTimer)) { thread_call_cancel(fVblTimer); IOSleep(5); } fVblTimer = nullptr; }
    if (fBlRevealCall) { thread_call_cancel(fBlRevealCall); while (!thread_call_free(fBlRevealCall)) { thread_call_cancel(fBlRevealCall); IOSleep(5); } fBlRevealCall = nullptr; }
    if (fBlSaveCall) { thread_call_cancel(fBlSaveCall); while (!thread_call_free(fBlSaveCall)) { thread_call_cancel(fBlSaveCall); IOSleep(5); } fBlSaveCall = nullptr; }
    if (fHead) {
        zcDisable();
        if (gFbSelf[fHead] == this) gFbSelf[fHead] = nullptr;
        if (fHead == 1 && gFb1Sysctl) { for (auto *o : kFb1Oids) sysctl_unregister_oid(o); gFb1Sysctl = false; }
        if (fHead == 2 && gFb2Sysctl) { for (auto *o : kFb2Oids) sysctl_unregister_oid(o); gFb2Sysctl = false; }
        if (fHead == 3 && gFb3Sysctl) { for (auto *o : kFb3Oids) sysctl_unregister_oid(o); gFb3Sysctl = false; }
    } else {
        gPhxZeroCopy = 0;
        zcDisableAllHeads();
        if (gFbSelf[0] == this) gFbSelf[0] = nullptr;
        if (gFb0WakeSysctl) { sysctl_unregister_oid(&sysctl__debug_phxfb_wake); sysctl_unregister_oid(&sysctl__debug_phxfb_lid); gFb0WakeSysctl = false; }
        phxAgdcRemove();
        if (gAliasSysctl) { for (auto *o : kFbOids) sysctl_unregister_oid(o); gAliasSysctl = false; }
        OSSafeReleaseNULL(gZcPtMap);
        if (gZcLock) { IOLockFree(gZcLock); gZcLock = nullptr; }
    }
    if (fBacklight) { fBacklight->terminate(); OSSafeReleaseNULL(fBacklight); }
    if (fWakeGate) { if (IOWorkLoop *wl = getWorkLoop()) wl->removeEventSource(fWakeGate); OSSafeReleaseNULL(fWakeGate); }
    OSSafeReleaseNULL(fAliasMap);
    OSSafeReleaseNULL(fXMap);
    if (fXLock) { IOLockFree(fXLock); fXLock = nullptr; }
    OSSafeReleaseNULL(fVa);
    poolFree();
    if (fBlLock) { IOLockFree(fBlLock); fBlLock = nullptr; }
    gPhxFrameAbs[fHead] = 0;
    OSSafeReleaseNULL(fMmio);
    OSSafeReleaseNULL(fSurfMap);
    PMstop();
    IOFramebuffer::stop(provider);
}
