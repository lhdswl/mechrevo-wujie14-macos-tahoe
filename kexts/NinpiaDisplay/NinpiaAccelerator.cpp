/*
 * NinpiaAccelerator.cpp — Clean-room macOS Tahoe IOGraphicsAccelerator2 + AGDC implementation.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaAccelerator.hpp"
#include "NinpiaFramebuffer.hpp"
#include "ninpia/NinpiaBoardProfile.hpp"
#include "ninpia/NinpiaKmdAbi.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>

/* Direct Apple Tahoe KC ABI declarations (verified in BootKC/SysKC) */
struct IOAccelDisplayPipeTransaction2 {
    IOSurface *getPlaneIOSurface(unsigned int plane, unsigned int buf) const;
};

class IOSurface : public OSObject {
public:
    uint32_t getWidth() const;
    uint32_t getHeight() const;
    uint32_t getBytesPerRow() const;
    uint32_t getSurfaceID() const;
    uint32_t getPixelFormat() const;
    size_t getAllocSize() const;
    IOMemoryDescriptor *getMemoryDescriptor() const;
};

OSDefineMetaClassAndStructors(NinpiaEventMachine, IOAccelEventMachineFast2);
OSDefineMetaClassAndStructors(NinpiaDisplayPipe, IOAccelDisplayPipe);
OSDefineMetaClassAndStructors(NinpiaDisplayMachine, IOAccelDisplayMachine);
OSDefineMetaClassAndStructors(NinpiaSurface, IOAccelSurface);
OSDefineMetaClassAndStructors(IOAccelNinpiaProxy, IOUserClient);
OSDefineMetaClassAndStructors(NinpiaTask, IOAccelTask);
OSDefineMetaClassAndStructors(NinpiaSysMemory, IOAccelSysMemory);
OSDefineMetaClassAndStructors(NinpiaVidMemory, IOAccelVidMemory);
OSDefineMetaClassAndStructors(NinpiaMemoryMap, IOAccelMemoryMap);
OSDefineMetaClassAndStructors(NinpiaResource, IOAccelResource2);
OSDefineMetaClassAndStructors(Ninpia2DContext, IOAccel2DContext2);
OSDefineMetaClassAndStructors(NinpiaGLContext, IOAccelGLContext2);
OSDefineMetaClassAndStructors(NinpiaCLContext, IOAccelCLContext2);
OSDefineMetaClassAndStructors(NinpiaVideoContext, IOAccelVideoContext2);
OSDefineMetaClassAndStructors(NinpiaAGDC, AppleGraphicsDeviceControl);
OSDefineMetaClassAndStructors(NinpiaAccelerator, IOGraphicsAccelerator2);

namespace {

static NinpiaAccelerator *gAccel = nullptr;
static volatile SInt64 gIopOkAll = 0;
static volatile SInt64 gIopOkH0  = 0;
static volatile int32_t gHeadAsyncBusy[NinpiaAMDFramebuffer::kMaxHeads] = {};
static volatile uint32_t gHeadConsecSurfTmo[NinpiaAMDFramebuffer::kMaxHeads] = {};
static volatile SInt64 gSurfWaitHits = 0;
static volatile SInt64 gSurfWaitTimeouts = 0;
static volatile SInt64 gSurfWaitSkips = 0;
static volatile SInt64 gSurfSwapHits = 0;
static volatile SInt64 gSurfNonDispSyncs = 0;
static volatile SInt64 gAsyncFlips = 0;
static volatile SInt64 gVsyncWaits = 0;
static volatile SInt64 gHwLatchWaits = 0;
static volatile SInt64 gVsyncLate  = 0;
static int gSurfGpuSync  = 1;
static int gDispVsync    = 1;
static int gAv1Cap       = 1;
static int gHevcBoardId  = 1;

static constexpr uint32_t kSurfTableCap = 256u;
struct SurfPendingEntry {
    uint32_t surfaceId;
    uint32_t pending;
};
static SurfPendingEntry gSurfTable[kSurfTableCap] = {};
static uint32_t gSurfActiveCount = 0u;
static ninpia::display::DisplaySwapchainRing gDisplaySwapRing = {};
static IOLock *gSurfLock = nullptr;

static int av1CapSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gAv1Cap;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr) {
        gAv1Cap = (val != 0) ? 1 : 0;
        if (gAccel)
            gAccel->syncAv1Capabilities(gAv1Cap != 0);
    }
    return err;
}

static bool applyRootHevcBoardId(bool enable) {
    IORegistryEntry *root = IORegistryEntry::getRegistryRoot();
    if (!root)
        return false;
    if (enable) {
        /* AppleGVAHEVCEncoder checks the IORegistry Root node's "board-id" property
         * (leaving IOPlatformExpertDevice SMBIOS untouched as MacBookPro16,1) to enable
         * AMD GPU HEVC 8/10-bit VideoToolbox hardware encode instead of returning -12903. */
        static const char kAmdHevcBoardId[] = "Mac-27AD2F918AE68F61";
        OSData *data = OSData::withBytes(kAmdHevcBoardId, sizeof(kAmdHevcBoardId));
        if (!data)
            return false;
        const bool ok = root->setProperty("board-id", data);
        data->release();
        if (ok)
            gHevcBoardId = 1;
        return ok;
    }
    root->removeProperty("board-id");
    gHevcBoardId = 0;
    return true;
}

static int hevcBoardIdSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gHevcBoardId;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr)
        return applyRootHevcBoardId(val != 0) ? 0 : ENOMEM;
    return err;
}

static int resumeSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr && val != 0)
        NinpiaAccelerator::resumeDisplayPipes();
    return err;
}

static int dispStatSysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[320];
    int n = snprintf(buf, sizeof(buf),
                     "iop_all=%lld iop_h0=%lld surf_sync=%d surf_waits=%lld surf_tmo=%lld surf_skip=%lld async=%lld vsync=%d(w=%lld,hw_w=%lld,late=%lld) swap=%lld/%lld",
                     static_cast<long long>(gIopOkAll),
                     static_cast<long long>(gIopOkH0),
                     gSurfGpuSync,
                     static_cast<long long>(gSurfWaitHits),
                     static_cast<long long>(gSurfWaitTimeouts),
                     static_cast<long long>(gSurfWaitSkips),
                     static_cast<long long>(gAsyncFlips),
                     gDispVsync,
                     static_cast<long long>(gVsyncWaits),
                     static_cast<long long>(gHwLatchWaits),
                     static_cast<long long>(gVsyncLate),
                     static_cast<long long>(gSurfSwapHits),
                     static_cast<long long>(gSurfNonDispSyncs));
    if (n < 0) n = 0;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1);
}

SYSCTL_QUAD(_debug, OID_AUTO, ninpia_disp_iop_ok, CTLFLAG_RD | CTLFLAG_LOCKED,
            (SInt64 *)&gIopOkAll, "Total completed WindowServer DisplayPipe transactions");
SYSCTL_QUAD(_debug, OID_AUTO, ninpia_disp_iop_ok_h0, CTLFLAG_RD | CTLFLAG_LOCKED,
            (SInt64 *)&gIopOkH0, "Head 0 completed WindowServer DisplayPipe transactions");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_disp_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, dispStatSysctl, "A", "DisplayPipe & IOSurface sync telemetry");
SYSCTL_INT(_debug, OID_AUTO, ninpia_disp_surf_gpu_on, CTLFLAG_RW | CTLFLAG_LOCKED,
           &gSurfGpuSync, 0, "1 = enable host IOSurface GPU-pending tracking");
SYSCTL_INT(_debug, OID_AUTO, ninpia_disp_vsync, CTLFLAG_RW | CTLFLAG_LOCKED,
           &gDispVsync, 0, "1 = pace DisplayPipe transaction completion on VBL");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_hevc_boardid, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, hevcBoardIdSysctl, "I",
            "1 = publish Root board-id for AppleGVA HEVC HW encode; 0 = remove");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_av1_cap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, av1CapSysctl, "I", "1 = publish IOAVDAV1DecodeCapabilities");
SYSCTL_PROC(_debug, OID_AUTO, ninpia_disp_resume, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, resumeSysctl, "I", "Write 1 to resume stalled display pipes after wake");

static struct sysctl_oid *const kAccelOids[] = {
    &sysctl__debug_ninpia_disp_iop_ok,
    &sysctl__debug_ninpia_disp_iop_ok_h0,
    &sysctl__debug_ninpia_disp_stat,
    &sysctl__debug_ninpia_disp_surf_gpu_on,
    &sysctl__debug_ninpia_disp_vsync,
    &sysctl__debug_ninpia_hevc_boardid,
    &sysctl__debug_ninpia_av1_cap,
    &sysctl__debug_ninpia_disp_resume,
};

} /* namespace */

/* ---- NinpiaEventMachine ---- */
IOReturn NinpiaEventMachine::writeStamp(int idx, vendevtCommandRec*, unsigned int val) {
    if (fStampBase && idx >= 0 && static_cast<uint32_t>(idx) < fStampCount) {
        fStampBase[idx] = val;
        __asm__ __volatile__("sfence" ::: "memory");
    }
    signalStamp(idx, val);
    return kIOReturnSuccess;
}
IOReturn NinpiaEventMachine::prepareBarrier(vendevtBarrierRec*) { return kIOReturnSuccess; }
IOReturn NinpiaEventMachine::completeBarrier(vendevtBarrierRec*) { return kIOReturnSuccess; }
IOReturn NinpiaEventMachine::writeBarrierElement(vendevtBarrierRec*, int, unsigned int) { return kIOReturnSuccess; }

static void recordDisplaySwapchainSid(uint32_t sid) {
    if (!gSurfLock || sid == 0u)
        return;
    IOLockLock(gSurfLock);
    gDisplaySwapRing.record(sid);
    IOLockUnlock(gSurfLock);
}

static void clearDisplaySwapchainRing() {
    if (!gSurfLock)
        return;
    IOLockLock(gSurfLock);
    gDisplaySwapRing.clear();
    IOLockUnlock(gSurfLock);
}

static bool isSurfacePendingLocked(uint32_t sid) {
    if (gSurfActiveCount == 0u || sid == 0u)
        return false;
    const uint32_t base = ninpia::display::surfTableBucket(sid, kSurfTableCap);
    for (uint32_t n = 0; n < kSurfTableCap; n++) {
        const uint32_t idx = (base + n) & (kSurfTableCap - 1u);
        if (gSurfTable[idx].surfaceId == sid && gSurfTable[idx].pending != 0u)
            return true;
    }
    return false;
}

static bool waitSurfaceGpuReady(uint32_t sid) {
    if (!gSurfGpuSync || !gSurfLock || sid == 0u)
        return true;
    if (__atomic_load_n(&gSurfActiveCount, __ATOMIC_ACQUIRE) == 0u)
        return true;
    uint64_t deadline = 0;
    clock_interval_to_deadline(ninpia::display::kSurfGpuWaitTimeoutMs, kMillisecondScale, &deadline);
    IOLockLock(gSurfLock);
    bool waited = false;
    bool timedOut = false;
    while (isSurfacePendingLocked(sid)) {
        waited = true;
        if (mach_absolute_time() >= deadline) {
            timedOut = true;
            break;
        }
        IOLockSleepDeadline(gSurfLock, &gSurfTable, deadline, THREAD_UNINT);
    }
    IOLockUnlock(gSurfLock);
    if (waited)   OSAddAtomic64(1, &gSurfWaitHits);
    if (timedOut) OSAddAtomic64(1, &gSurfWaitTimeouts);
    return !timedOut;
}

static bool shouldSkipPresentAfterWait(uint32_t headIdx, NinpiaAMDFramebuffer *fb, bool gpuReady) {
    if (headIdx >= NinpiaAMDFramebuffer::kMaxHeads)
        return false;
    if (gpuReady) {
        __atomic_store_n(&gHeadConsecSurfTmo[headIdx], 0u, __ATOMIC_RELEASE);
        return false;
    }
    const uint32_t consec = __atomic_load_n(&gHeadConsecSurfTmo[headIdx], __ATOMIC_ACQUIRE);
    if (ninpia::display::shouldSkipPresentOnSurfTimeout(false, fb && fb->hasLiveScanout(), consec)) {
        __atomic_store_n(&gHeadConsecSurfTmo[headIdx], consec + 1u, __ATOMIC_RELEASE);
        OSAddAtomic64(1, &gSurfWaitSkips);
        return true;
    }
    __atomic_store_n(&gHeadConsecSurfTmo[headIdx], 0u, __ATOMIC_RELEASE);
    return false;
}

/* ---- NinpiaDisplayPipe ---- */
extern "C" void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *pipe, void *arg);

static volatile uint32_t gLoggedNonBgraFmt = 0u;

static void presentSurfaceSync(NinpiaAMDFramebuffer *fb, IOSurface *surf) {
    if (!fb || !surf) return;
    IOMemoryDescriptor *md = surf->getMemoryDescriptor();
    if (!md) return;
    const uint32_t fmt  = surf->getPixelFormat();
    if (!ninpia::display::isPresentablePixelFormat(fmt)) {
        if (__atomic_exchange_n(&gLoggedNonBgraFmt, fmt, __ATOMIC_RELAXED) != fmt) {
            IOLog("NinpiaDisplay: skipping unsupported IOSurface pixel format 0x%08x\n", fmt);
        }
        return;
    }
    const bool isL10r   = (fmt == ninpia::display::kPixelFormatL10R);
    const uint32_t sid  = surf->getSurfaceID();
    const uint32_t sw   = static_cast<uint32_t>(surf->getWidth());
    const uint32_t sh   = static_cast<uint32_t>(surf->getHeight());
    const uint32_t sbpr = static_cast<uint32_t>(surf->getBytesPerRow());
    /* Fast Path: DCN 3.1.4 VMID15 hardware zero-copy (8-bit 'BGRA' & native 10-bit 'l10r') */
    const bool zcOk = NinpiaAMDFramebuffer::isZcFormatEnabled(fmt) &&
                      fb->tryPresentSurfaceZeroCopy(md, sid, sw, sh, sbpr, fmt);
    if (zcOk) {
        if (isL10r && __atomic_exchange_n(&gLoggedNonBgraFmt, fmt, __ATOMIC_RELAXED) != fmt) {
            IOLog("NinpiaDisplay: WindowServer 10-bit 'l10r' (0x%08x) active on native DCN 3.1.4 hardware zero-copy\n",
                  fmt);
        }
        return;
    }
    if (isL10r && __atomic_exchange_n(&gLoggedNonBgraFmt, fmt | 0x80000000u, __ATOMIC_RELAXED) != (fmt | 0x80000000u)) {
        IOLog("NinpiaDisplay: 10-bit 'l10r' (0x%08x) fallback narrowing to 8-bit XRGB8888 via WC BAR0\n",
              fmt);
    }
    {
        bool preparedHere = false;
        IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (!map) {
            if (md->prepare(kIODirectionOut) == kIOReturnSuccess) {
                preparedHere = true;
                map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
            }
        }
        if (map) {
            const uint64_t need = static_cast<uint64_t>(sh) * sbpr;
            if (sw > 0 && sh > 0 && sbpr >= sw * 4u && need <= map->getLength()) {
                const void *px = reinterpret_cast<const void *>(map->getVirtualAddress());
                fb->presentBacking(px, sw, sh, sbpr, 0ull, isL10r);
            }
            map->release();
        }
        if (preparedHere)
            md->complete(kIODirectionOut);
    }
}

bool NinpiaDisplayPipe::init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *dm,
                             IOFramebuffer *fb, unsigned int idx) {
    /* Store accel/fb before base init() because IOAccelDisplayPipe::init() may call
     * displayModeDidChange() -> initFramebufferResource() immediately. */
    fAccel = accel;
    fFb = fb;
    fHeadIndex = idx;
    fAsyncLock = IOLockAlloc();
    if (fAsyncLock) {
        fAsyncCall = thread_call_allocate(asyncFlipThunk, this);
        fLatchCall = thread_call_allocate(latchRecheckThunk, this);
    }
    return IOAccelDisplayPipe::init(accel, dm, fb, idx);
}

void NinpiaDisplayPipe::scheduleLatchRecheck() {
    if (!fLatchCall || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE))
        return;
    if (__atomic_exchange_n(&fLatchArmed, true, __ATOMIC_ACQ_REL))
        return;
    this->retain();
    uint64_t dl = 0;
    clock_interval_to_deadline(1500u, kMicrosecondScale, &dl);
    if (thread_call_enter_delayed(fLatchCall, dl) == TRUE)
        this->release();
}

void NinpiaDisplayPipe::latchRecheckThunk(thread_call_param_t p0, thread_call_param_t) {
    NinpiaDisplayPipe *me = static_cast<NinpiaDisplayPipe *>(p0);
    if (!me)
        return;
    __atomic_store_n(&me->fLatchArmed, false, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE))
        _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(me, nullptr);
    me->release();
}

void NinpiaDisplayPipe::stopAsyncFlip() {
    __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
    if (fLatchCall && thread_call_cancel(fLatchCall) == TRUE) {
        if (__atomic_exchange_n(&fLatchArmed, false, __ATOMIC_ACQ_REL))
            this->release();
    }
    boolean_t cancelled = FALSE;
    if (fAsyncCall)
        cancelled = thread_call_cancel(fAsyncCall);
    IOSurface *leftover = nullptr;
    bool releaseSelf = false;
    if (fAsyncLock) {
        IOLockLock(fAsyncLock);
        if (cancelled == TRUE) {
            /* Dequeued before runAsyncFlip() could start: drop its queued surface & self-retain immediately. */
            leftover = fAsyncSurf;
            fAsyncSurf = nullptr;
            if (__atomic_exchange_n(&fAsyncBusy, false, __ATOMIC_ACQ_REL)) {
                if (fHeadIndex < NinpiaAMDFramebuffer::kMaxHeads)
                    __atomic_store_n(&gHeadAsyncBusy[fHeadIndex], 0, __ATOMIC_RELEASE);
                releaseSelf = true;
            }
            IOLockWakeup(fAsyncLock, const_cast<bool *>(&fAsyncBusy), false);
        } else {
            for (int w = 0; w < 200 && __atomic_load_n(&fAsyncBusy, __ATOMIC_ACQUIRE); w++) {
                uint64_t dl = 0;
                clock_interval_to_deadline(5u, kMillisecondScale, &dl);
                IOLockSleepDeadline(fAsyncLock, const_cast<bool *>(&fAsyncBusy), dl, THREAD_UNINT);
            }
            leftover = fAsyncSurf;
            fAsyncSurf = nullptr;
            __atomic_store_n(&fAsyncBusy, false, __ATOMIC_RELEASE);
            if (fHeadIndex < NinpiaAMDFramebuffer::kMaxHeads)
                __atomic_store_n(&gHeadAsyncBusy[fHeadIndex], 0, __ATOMIC_RELEASE);
            IOLockWakeup(fAsyncLock, const_cast<bool *>(&fAsyncBusy), false);
        }
        IOLockUnlock(fAsyncLock);
    }
    if (leftover)
        leftover->release();
    if (releaseSelf)
        this->release();
}

IOReturn NinpiaDisplayPipe::framebufferTerminated() {
    stopAsyncFlip();
    return IOAccelDisplayPipe::framebufferTerminated();
}

void NinpiaDisplayPipe::free() {
    stopAsyncFlip();
    if (fLatchCall) {
        while (!thread_call_free(fLatchCall)) {
            if (thread_call_cancel(fLatchCall) == TRUE) {
                if (__atomic_exchange_n(&fLatchArmed, false, __ATOMIC_ACQ_REL))
                    this->release();
            }
            IOSleep(5);
        }
        fLatchCall = nullptr;
    }
    if (fAsyncCall) {
        while (!thread_call_free(fAsyncCall)) {
            thread_call_cancel(fAsyncCall);
            IOSleep(5);
        }
        fAsyncCall = nullptr;
    }
    if (fAsyncLock) {
        IOLockFree(fAsyncLock);
        fAsyncLock = nullptr;
    }
    IOAccelDisplayPipe::free();
}

void NinpiaDisplayPipe::asyncFlipThunk(thread_call_param_t p0, thread_call_param_t) {
    NinpiaDisplayPipe *me = static_cast<NinpiaDisplayPipe *>(p0);
    if (me)
        me->runAsyncFlip();
}

void NinpiaDisplayPipe::runAsyncFlip() {
    IOSurface *surf = nullptr;
    if (fAsyncLock) {
        IOLockLock(fAsyncLock);
        surf = fAsyncSurf;
        fAsyncSurf = nullptr;
        IOLockUnlock(fAsyncLock);
    }
    bool didPresent = false;
    uint64_t targetVa = 0ull;
    uint32_t preFc = 0u;
    if (surf && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
        const uint32_t sid = surf->getSurfaceID();
        const bool gpuReady = (sid != 0u) ? waitSurfaceGpuReady(sid) : true;
        NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(fHeadIndex);
        if (fb && !fb->isDarkPower() && !fb->isModeSwitching() &&
            !(fHeadIndex == 0u && NinpiaAMDFramebuffer::isWakeCurtainActive()) &&
            !shouldSkipPresentAfterWait(fHeadIndex, fb, gpuReady)) {
            preFc = fb->readOtgFrameCount();
            presentSurfaceSync(fb, surf);
            targetVa = fb->lastZcVa();
            didPresent = true;
        }
    }
    if (surf)
        surf->release();

    const uint64_t vblNow = NinpiaAMDFramebuffer::vblSeqForHead(fHeadIndex);
    __atomic_store_n(&fFlipTargetVa, targetVa, __ATOMIC_RELEASE);
    __atomic_store_n(&fFlipOtgFc, preFc, __ATOMIC_RELEASE);
    __atomic_store_n(&fFlipCheckHw, didPresent, __ATOMIC_RELEASE);
    __atomic_store_n(&fFlipAbs, mach_absolute_time(), __ATOMIC_RELEASE);
    __atomic_store_n(&fFlipVblSeq, vblNow, __ATOMIC_RELEASE);

    if (fAsyncLock) {
        IOLockLock(fAsyncLock);
        __atomic_store_n(&fAsyncBusy, false, __ATOMIC_RELEASE);
        if (fHeadIndex < NinpiaAMDFramebuffer::kMaxHeads)
            __atomic_store_n(&gHeadAsyncBusy[fHeadIndex], 0, __ATOMIC_RELEASE);
        IOLockWakeup(fAsyncLock, const_cast<bool *>(&fAsyncBusy), false);
        IOLockUnlock(fAsyncLock);
    }
    if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE))
        _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(this, nullptr);
    this->release();
}

IOAccelMemory *NinpiaDisplayPipe::initFramebufferResource(unsigned int idx, IOAccelResource2 *) {
    if (idx != 0u || !fAccel || !fFb)
        return nullptr;
    IODeviceMemory *ap = fFb->getApertureRange(kIOFBSystemAperture);
    if (!ap)
        return nullptr;
    const uint64_t phys = ap->getPhysicalAddress();
    const uint64_t len  = ap->getLength();
    ap->release();
    if (phys == 0ull || len == 0ull)
        return nullptr;
    IOAccelVidMemory *mem = IOAccelVidMemory::withPhysicalAddress(fAccel, phys, len);
    if (mem) {
        IOLog("NinpiaDisplay: DisplayPipe head %u FB resource active (phys=0x%llx, len=0x%llx)\n",
              fHeadIndex, static_cast<unsigned long long>(phys),
              static_cast<unsigned long long>(len));
    }
    return mem;
}
IOReturn NinpiaDisplayPipe::validateTransaction(IOAccelDisplayPipeTransaction2*) { return kIOReturnSuccess; }
IOReturn NinpiaDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *tx) {
    bool dispatchedAsync = false;
    bool didPresent = false;
    if (tx) {
        IOSurface *surf = tx->getPlaneIOSurface(0u, 0u);
        if (!surf)
            surf = tx->getPlaneIOSurface(0u, 1u);
        NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(fHeadIndex);
        if (surf && fb) {
            if (fb->isModeSwitching()) {
                clearDisplaySwapchainRing();
            }
            if (fb->isDarkPower() || fb->isModeSwitching() ||
                (fHeadIndex == 0u && NinpiaAMDFramebuffer::isWakeCurtainActive())) {
                __atomic_store_n(&fFlipCheckHw, false, __ATOMIC_RELEASE);
                __atomic_store_n(&fFlipVblSeq, 0ull, __ATOMIC_RELEASE);
                return kIOReturnSuccess;
            }
            recordDisplaySwapchainSid(surf->getSurfaceID());
            IOMemoryDescriptor *md = surf->getMemoryDescriptor();
            const uint32_t fmt  = surf->getPixelFormat();
            const uint32_t sw   = static_cast<uint32_t>(surf->getWidth());
            const uint32_t sh   = static_cast<uint32_t>(surf->getHeight());
            const uint32_t sbpr = static_cast<uint32_t>(surf->getBytesPerRow());
            /* Fast non-blocking path across all 4 heads: run GPU fence wait + DCN VMID15 zero-copy flip off
             * WindowServer's DisplayPipe thread so WindowServer never stalls on built-in eDP or external 4K heads. */
            if (fHeadIndex < NinpiaAMDFramebuffer::kMaxHeads &&
                gSurfGpuSync && NinpiaAMDFramebuffer::isAsyncFlipEnabled() &&
                fAsyncLock && fAsyncCall && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
                !(fHeadIndex == 0u && NinpiaAMDFramebuffer::isWakeCurtainActive()) &&
                NinpiaAMDFramebuffer::isZcFormatEnabled(fmt) &&
                fb->isSurfaceZcEligible(md, sw, sh, sbpr)) {
                bool canLaunch = false;
                IOLockLock(fAsyncLock);
                if (!__atomic_load_n(&fAsyncBusy, __ATOMIC_ACQUIRE) && !fAsyncSurf) {
                    surf->retain();
                    this->retain();
                    fAsyncSurf = surf;
                    __atomic_store_n(&fAsyncBusy, true, __ATOMIC_RELEASE);
                    if (fHeadIndex < NinpiaAMDFramebuffer::kMaxHeads)
                        __atomic_store_n(&gHeadAsyncBusy[fHeadIndex], 1, __ATOMIC_RELEASE);
                    canLaunch = true;
                }
                IOLockUnlock(fAsyncLock);
                if (canLaunch) {
                    __atomic_store_n(&fFlipAbs, mach_absolute_time(), __ATOMIC_RELEASE);
                    __atomic_store_n(&fFlipVblSeq, NinpiaAMDFramebuffer::vblSeqForHead(fHeadIndex), __ATOMIC_RELEASE);
                    if (thread_call_enter(fAsyncCall) == TRUE) {
                        /* Existing call already pending: reclaim only our new surface & self-retain
                         * without clearing fAsyncBusy (the pending worker owns its own completion). */
                        IOSurface *drop = nullptr;
                        IOLockLock(fAsyncLock);
                        if (fAsyncSurf == surf) {
                            drop = fAsyncSurf;
                            fAsyncSurf = nullptr;
                        }
                        IOLockUnlock(fAsyncLock);
                        if (drop) drop->release();
                        this->release();
                    } else {
                        dispatchedAsync = true;
                        didPresent = true;
                        OSAddAtomic64(1, &gAsyncFlips);
                    }
                }
            }
            if (!dispatchedAsync) {
                /* Wait for any in-flight async flip to land first so an older async frame
                 * can never overwrite this newer synchronous frame. */
                if (fAsyncLock && __atomic_load_n(&fAsyncBusy, __ATOMIC_ACQUIRE)) {
                    IOLockLock(fAsyncLock);
                    for (int w = 0; w < 52 && __atomic_load_n(&fAsyncBusy, __ATOMIC_ACQUIRE); w++) {
                        uint64_t dl = 0;
                        clock_interval_to_deadline(5u, kMillisecondScale, &dl);
                        IOLockSleepDeadline(fAsyncLock, const_cast<bool *>(&fAsyncBusy), dl, THREAD_UNINT);
                    }
                    IOLockUnlock(fAsyncLock);
                }
                const uint32_t sid = surf->getSurfaceID();
                const bool gpuReady = (sid != 0u) ? waitSurfaceGpuReady(sid) : true;
                uint64_t targetVa = 0ull;
                uint32_t preFc = 0u;
                if (!shouldSkipPresentAfterWait(fHeadIndex, fb, gpuReady)) {
                    preFc = fb->readOtgFrameCount();
                    presentSurfaceSync(fb, surf);
                    targetVa = fb->lastZcVa();
                    didPresent = true;
                }
                __atomic_store_n(&fFlipTargetVa, targetVa, __ATOMIC_RELEASE);
                __atomic_store_n(&fFlipOtgFc, preFc, __ATOMIC_RELEASE);
                __atomic_store_n(&fFlipCheckHw, didPresent, __ATOMIC_RELEASE);
                __atomic_store_n(&fFlipAbs, mach_absolute_time(), __ATOMIC_RELEASE);
                __atomic_store_n(&fFlipVblSeq, NinpiaAMDFramebuffer::vblSeqForHead(fHeadIndex), __ATOMIC_RELEASE);
            }
        }
    }
    const SInt64 prevAll = OSAddAtomic64(1, &gIopOkAll);
    if (prevAll == 0) {
        IOLog("NinpiaDisplay: DisplayPipe head %u first WindowServer transaction completed!\n", fHeadIndex);
    }
    if (fHeadIndex == 0) {
        OSAddAtomic64(1, &gIopOkH0);
        if (!didPresent) {
            if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
                h0->notifyFlipActivity();
        }
    }
    return kIOReturnSuccess;
}
bool NinpiaDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2*) {
    NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(fHeadIndex);
    const bool dark = fb ? fb->isDarkPower() : false;
    const bool busy = __atomic_load_n(&fAsyncBusy, __ATOMIC_ACQUIRE);
    const uint64_t flipSeq = __atomic_load_n(&fFlipVblSeq, __ATOMIC_ACQUIRE);
    const uint64_t liveSeq = NinpiaAMDFramebuffer::vblSeqForHead(fHeadIndex);
    const uint64_t flipAbs = __atomic_load_n(&fFlipAbs, __ATOMIC_ACQUIRE);
    const uint64_t nowAbs  = mach_absolute_time();
    const uint64_t elapsed = (nowAbs > flipAbs && flipAbs > 0ull) ? (nowAbs - flipAbs) : 0ull;
    const uint64_t frameAbs = fb ? fb->frameAbsTicks() : 0ull;

    bool hwLatched = true;
    if (!dark && !busy && gDispVsync != 0 && flipSeq != 0ull && liveSeq != 0ull && liveSeq != flipSeq &&
        __atomic_load_n(&fFlipCheckHw, __ATOMIC_ACQUIRE) && fb) {
        const uint64_t targetVa = __atomic_load_n(&fFlipTargetVa, __ATOMIC_ACQUIRE);
        const uint32_t flipFc   = __atomic_load_n(&fFlipOtgFc, __ATOMIC_ACQUIRE);
        hwLatched = fb->isHwFlipLatched(targetVa, flipFc);
    }

    const auto st = ninpia::display::evalDisplayTxComplete(
        dark, busy, gDispVsync != 0, flipSeq, liveSeq, elapsed, frameAbs, hwLatched);
    switch (st) {
        case ninpia::display::kTxWaitAsync:
            return false;
        case ninpia::display::kTxWaitVsync:
            OSAddAtomic64(1, &gVsyncWaits);
            return false;
        case ninpia::display::kTxWaitHwLatch:
            OSAddAtomic64(1, &gHwLatchWaits);
            scheduleLatchRecheck();
            return false;
        case ninpia::display::kTxDoneLate:
            OSAddAtomic64(1, &gVsyncLate);
            __atomic_store_n(&fFlipCheckHw, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fFlipVblSeq, 0ull, __ATOMIC_RELEASE);
            return true;
        case ninpia::display::kTxDoneVsync:
        case ninpia::display::kTxDoneImmediate:
        default:
            __atomic_store_n(&fFlipCheckHw, false, __ATOMIC_RELEASE);
            __atomic_store_n(&fFlipVblSeq, 0ull, __ATOMIC_RELEASE);
            return true;
    }
}

/* ---- NinpiaDisplayMachine ---- */
static NinpiaDisplayMachine *gDisplayMachine = nullptr;

void NinpiaDisplayMachine::free() {
    if (gDisplayMachine == this)
        gDisplayMachine = nullptr;
    IOAccelDisplayMachine::free();
}
bool NinpiaDisplayMachine::displayModeWillChange() { return true; }
bool NinpiaDisplayMachine::displayModeDidChange() { return true; }
IOReturn NinpiaDisplayMachine::display_mode_will_change(unsigned int flags) {
    __atomic_fetch_add(&fModeChangeNest, 1, __ATOMIC_ACQ_REL);
    return IOAccelDisplayMachine::display_mode_will_change(flags);
}
IOReturn NinpiaDisplayMachine::display_mode_did_change(unsigned int flags) {
    IOReturn r = IOAccelDisplayMachine::display_mode_did_change(flags);
    int32_t cur = __atomic_load_n(&fModeChangeNest, __ATOMIC_ACQUIRE);
    while (cur > 0 && !__atomic_compare_exchange_n(&fModeChangeNest, &cur, cur - 1, false,
                                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    return r;
}
void NinpiaDisplayMachine::unwindModeChangeNest() {
    for (int i = 0; i < 16 && __atomic_load_n(&fModeChangeNest, __ATOMIC_ACQUIRE) > 0; i++) {
        IOLog("NinpiaDisplay: closing stale display_mode_will_change nest (%d) on wake\n",
              __atomic_load_n(&fModeChangeNest, __ATOMIC_ACQUIRE));
        (void)display_mode_did_change(0u);
    }
}

/* ---- NinpiaSurface ---- */
bool NinpiaSurface::isSurfaceSizeSupported(short w, short h) {
    return w > 0 && h > 0 && w <= 16384 && h <= 16384;
}
IOReturn NinpiaSurface::copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent*,
                                       IOAccelResource2*, IOAccelSysMemory*, unsigned int,
                                       unsigned long long, unsigned int) { return kIOReturnSuccess; }
IOReturn NinpiaSurface::copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent*,
                                     IOAccelResource2*, IOAccelSysMemory*, unsigned int,
                                     unsigned long long, unsigned int) { return kIOReturnSuccess; }
IOReturn NinpiaSurface::submitSwapCopy(IOAccelEvent*, IOAccelResource2*, IOAccelResource2*) {
    if (NinpiaAMDFramebuffer *h0 = NinpiaAMDFramebuffer::head(0))
        h0->notifyFlipActivity();
    return kIOReturnSuccess;
}
IOReturn NinpiaSurface::shapeSurface(unsigned int, unsigned short, unsigned short) { return kIOReturnSuccess; }
IOReturn NinpiaSurface::getDirtyBufferBitsFromPrivateModeBits(unsigned long long) { return 0; }

/* ---- IOAccelNinpiaProxy (Seatbelt-compliant IOAccelerator UserClient bridge) ---- */
bool IOAccelNinpiaProxy::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                      OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    fSecId = securityID;
    fLock = IOLockAlloc();
    return fLock != nullptr;
}

void IOAccelNinpiaProxy::setBackendKmd(IOService *kmdSvc) {
    if (kmdSvc) kmdSvc->retain();
    OSSafeReleaseNULL(fKmdSvc);
    fKmdSvc = kmdSvc;
}

bool IOAccelNinpiaProxy::start(IOService *provider) {
    if (!IOUserClient::start(provider))
        return false;
    if (!fKmdSvc)
        return false;
    IOUserClient *inner = nullptr;
    IOReturn r = kIOReturnNotReady;
    if (OSNumber *fnNum = OSDynamicCast(OSNumber, fKmdSvc->getProperty(NINPIA_PROP_PROXY_OPEN_CB))) {
        auto openFn = reinterpret_cast<NinpiaProxyOpenFn>(static_cast<uintptr_t>(fnNum->unsigned64BitValue()));
        void *rawUc = nullptr;
        if (openFn) {
            r = static_cast<IOReturn>(openFn(fTask, &rawUc));
            if (r == kIOReturnSuccess && rawUc)
                inner = static_cast<IOUserClient *>(rawUc);
        }
    }
    if (!inner) {
        r = fKmdSvc->newUserClient(fTask, fSecId, NINPIA_UC_TYPE, nullptr, &inner);
    }
    if (r != kIOReturnSuccess || !inner)
        return false;
    fInner = inner;
    return true;
}

IOReturn IOAccelNinpiaProxy::clientClose() {
    IOUserClient *inner = nullptr;
    if (fLock) IOLockLock(fLock);
    inner = fInner;
    fInner = nullptr;
    if (fLock) IOLockUnlock(fLock);
    if (inner) {
        inner->clientClose();
        inner->release();
    }
    terminate();
    return kIOReturnSuccess;
}

void IOAccelNinpiaProxy::stop(IOService *provider) {
    IOUserClient *inner = nullptr;
    if (fLock) IOLockLock(fLock);
    inner = fInner;
    fInner = nullptr;
    if (fLock) IOLockUnlock(fLock);
    if (inner) {
        inner->clientClose();
        inner->release();
    }
    IOUserClient::stop(provider);
}

void IOAccelNinpiaProxy::free() {
    OSSafeReleaseNULL(fInner);
    OSSafeReleaseNULL(fKmdSvc);
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOUserClient::free();
}

IOReturn IOAccelNinpiaProxy::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *) {
    /* Strictly allow only unprivileged Metal/VCN user selectors; block READ_REGS & all >=100.
     * Map Seatbelt-silent proxy aliases 15/16 -> internal KMD selectors 3/9 so sandboxed
     * WebKit.GPU never triggers Seatbelt's (with report) audit rule on IOAccel selector 3. */
    uint32_t fwdSel = selector;
    switch (selector) {
        case NINPIA_SEL_PROXY_BO_ALLOC:
            fwdSel = NINPIA_SEL_BO_ALLOC;
            break;
        case NINPIA_SEL_PROXY_BO_IMPORT:
            fwdSel = NINPIA_SEL_BO_IMPORT_HOST;
            break;
        case NINPIA_SEL_HANDSHAKE:
        case NINPIA_SEL_DEVICE_INFO:
        case NINPIA_SEL_BO_ALLOC:
        case NINPIA_SEL_BO_FREE:
        case NINPIA_SEL_VM_MAP:
        case NINPIA_SEL_VM_MAP_BATCH:
        case NINPIA_SEL_CTX_CTL:
        case NINPIA_SEL_SUBMIT:
        case NINPIA_SEL_WAIT_SEQ:
        case NINPIA_SEL_BO_IMPORT_HOST:
        case NINPIA_SEL_SURF_MARK:
        case NINPIA_SEL_TOPOLOGY:
            break;
        default:
            return kIOReturnNotPrivileged;
    }
    if (!fLock) return kIOReturnNotReady;
    IOLockLock(fLock);
    IOUserClient *inner = fInner;
    if (inner) inner->retain();
    IOLockUnlock(fLock);
    if (!inner) return kIOReturnNotOpen;
    IOReturn r = inner->externalMethod(fwdSel, args, nullptr, nullptr, nullptr);
    inner->release();
    return r;
}

IOReturn IOAccelNinpiaProxy::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                 IOMemoryDescriptor **memory) {
    if (!fLock) return kIOReturnNotReady;
    IOLockLock(fLock);
    IOUserClient *inner = fInner;
    if (inner) inner->retain();
    IOLockUnlock(fLock);
    if (!inner) return kIOReturnNotOpen;
    IOReturn r = inner->clientMemoryForType(type, options, memory);
    inner->release();
    return r;
}

/* ---- Memory & Resource classes ---- */
extern "C" uint64_t _ZN16IOAccelVidMemory18getPhysicalSegmentEyPy(
    IOAccelVidMemory *self, unsigned long long off, unsigned long long *len);

uint64_t NinpiaVidMemory::getPhysicalSegment(unsigned long long off, unsigned long long *len) {
    /* Call Apple's exported IOAccelVidMemory::getPhysicalSegment directly so -fapple-kext
     * does not dispatch through IOAccelVidMemory's pure virtual vtable slot 43. */
    return _ZN16IOAccelVidMemory18getPhysicalSegmentEyPy(this, off, len);
}
bool NinpiaVidMemory::allocPhysical() { return true; }
IOReturn NinpiaVidMemory::deallocPhysical() { return kIOReturnSuccess; }
bool NinpiaMemoryMap::commitIntoGPUPageTable() { return true; }
IOReturn NinpiaMemoryMap::releaseFromGPUPageTable() { return kIOReturnSuccess; }
IOReturn NinpiaMemoryMap::updateGPUPageTable() { return kIOReturnSuccess; }

IOReturn NinpiaResource::rebuildPagingBuffer() { return kIOReturnSuccess; }
IOReturn NinpiaResource::getLevelOffset(unsigned char, unsigned char, int *off) {
    if (off) *off = 0;
    return kIOReturnSuccess;
}
IOReturn NinpiaResource::getBackingLevelOffset(unsigned char, unsigned char, int *off) {
    if (off) *off = 0;
    return kIOReturnSuccess;
}
IOReturn NinpiaResource::calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *vramBytes,
                                                                unsigned long long *rowBytes) {
    /* Verified Tahoe IOAccelResource2/IOSurfaceDeviceCache layout (local SysKC):
     *   IOAccelResource2 + 0xe0 = IOSurfaceDeviceCache*
     *   IOSurfaceDeviceCache + 0x10 = IOSurface*
     * Return real alloc size & bytesPerRow (never 0) so IOAccelTask::allocate never
     * fails GART allocation with "Needed 0 bytes" on any 0xc0 resource path. */
    const uint8_t *selfBytes = reinterpret_cast<const uint8_t *>(this);
    const uint8_t *cache = *reinterpret_cast<const uint8_t *const *>(selfBytes + 0xe0);
    const IOSurface *surf = cache ? *reinterpret_cast<const IOSurface *const *>(cache + 0x10) : nullptr;
    const uint64_t allocSz = surf ? static_cast<uint64_t>(surf->getAllocSize()) : 4096ull;
    const uint64_t bpr     = surf ? static_cast<uint64_t>(surf->getBytesPerRow()) : 64ull;
    if (vramBytes) *vramBytes = (allocSz > 0ull) ? allocSz : 4096ull;
    if (rowBytes)  *rowBytes  = (bpr > 0ull) ? bpr : 64ull;
    return kIOReturnSuccess;
}
bool NinpiaResource::addToAperture() { return true; }
IOReturn NinpiaResource::removeFromAperture() { return kIOReturnSuccess; }
IOMemoryDescriptor *NinpiaResource::getApertureMemoryDescriptor(unsigned long long *off) {
    if (off) *off = 0;
    return nullptr;
}

/* ---- Contexts ---- */
IOReturn Ninpia2DContext::blitCopy(IOAccelEvent*, IOAccelResource2*, IOAccelResource2*,
                                   IOAccel2DBlitRectStruc*, unsigned int) { return kIOReturnSuccess; }
IOReturn Ninpia2DContext::blitFill(IOAccelEvent*, unsigned int, IOAccelResource2*,
                                   IOAccel2DBlitRectStruc*, unsigned int) { return kIOReturnSuccess; }
IOReturn NinpiaGLContext::addDrawableToChannel(IOAccelDrawable2*) { return kIOReturnSuccess; }
IOReturn NinpiaGLContext::removeDrawableFromChannel(IOAccelDrawable2*) { return kIOReturnSuccess; }
IOReturn NinpiaGLContext::setCompatibleSurfaceMode(unsigned long long*, unsigned long long, int) {
    return kIOReturnSuccess;
}
IOReturn NinpiaGLContext::get_temp_allocation_info(IOAccelDrawable2*, unsigned int *a, unsigned int *b) {
    if (a) *a = 0;
    if (b) *b = 0;
    return kIOReturnSuccess;
}

/* ---- NinpiaAGDC (clean-room AppleGraphicsDeviceControl for GPUWrangler + IOPresentment) ---- */
IOReturn NinpiaAGDC::handleDeviceAttribute(unsigned int attr,
                                           unsigned long *inBuf, unsigned long inBytes,
                                           unsigned long *outBuf, unsigned long *outBytes) {
    const unsigned long reqOut = outBytes ? *outBytes : 0ul;
    uint8_t *out = reinterpret_cast<uint8_t *>(outBuf);

    switch (attr) {
        case 0x0001u: { /* kAGDCVendorInfo (44 bytes) */
            if (!out || reqOut != 0x2cul)
                return kIOReturnUnsupported;
            bzero(out, 0x2cu);
            uint32_t pciId = 0x15BF1002u;
            if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, getProvider()))
                pciId = pci->configRead32(0x00u);
            *reinterpret_cast<uint32_t *>(out + 0x00) = 0x00010000u; /* API version 1.0 */
            strlcpy(reinterpret_cast<char *>(out + 0x04), "NinpiaGPU", 32u);
            *reinterpret_cast<uint32_t *>(out + 0x24) = pciId;
            *reinterpret_cast<uint32_t *>(out + 0x28) = 2u; /* Vendor API class 2 (enables 0x980 registration) */
            return kIOReturnSuccess;
        }
        case 0x0003u: { /* kAGDCGetConfig / kAGDCSetConfig (4 bytes) */
            if (out && reqOut == 4ul) {
                *reinterpret_cast<uint32_t *>(out) = 0x3u;
                return kIOReturnSuccess;
            }
            if (inBuf && inBytes == 4ul)
                return kIOReturnSuccess;
            return kIOReturnUnsupported;
        }
        case 0x0711u: { /* kAGDCFBGetExtendedCapability (6508 bytes = 0x196c) */
            if (!inBuf || inBytes != 0x196cul || !out || reqOut != 0x196cul)
                return kIOReturnUnsupported;
            const uint8_t *in = reinterpret_cast<const uint8_t *>(inBuf);
            const uint32_t fbIdx   = *reinterpret_cast<const uint32_t *>(in + 0x00);
            const uint32_t capMask = *reinterpret_cast<const uint32_t *>(in + 0x04);
            if (capMask == 0x10u) {
                /* DisplayPipe plane capability array (1 primary BGRA/BGRX 8&10-bit plane) */
                bzero(out, 0x196cu);
                *reinterpret_cast<uint32_t *>(out + 0x00) = fbIdx;
                *reinterpret_cast<uint32_t *>(out + 0x04) = 0x10u;
                *reinterpret_cast<uint32_t *>(out + 0x08) = 1u; /* 1 plane */
                uint8_t *plane0 = out + 0x0c;
                *reinterpret_cast<uint32_t *>(plane0 + 0x00) = 0x00000001u; /* plane valid/active flags */
                *reinterpret_cast<uint32_t *>(plane0 + 0x04) = 0x00000001u; /* blend type */
                *reinterpret_cast<uint64_t *>(plane0 + 0x1c) = 1ull;        /* 1 format block */
                *reinterpret_cast<uint32_t *>(plane0 + 0x34) = 0x00030003u; /* BGRX8/10 + BGRA8/10 */
                return kIOReturnSuccess;
            }
            return kIOReturnUnsupported;
        }
        case 0x0921u: { /* kAGDCGPUCapability (176 bytes = 0xb0) */
            if (!out || reqOut != 0xb0ul)
                return kIOReturnUnsupported;
            uint32_t fbIdx = 0u;
            if (inBuf && inBytes >= 4ul)
                fbIdx = *reinterpret_cast<const uint32_t *>(inBuf);
            NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(fbIdx);
            if (!fb) fb = NinpiaAMDFramebuffer::head(0u);
            const uint32_t hAct = fb ? fb->width()  : 2880u;
            const uint32_t vAct = fb ? fb->height() : 1800u;
            const uint32_t hTot = (fb && fb->hTotal() > hAct) ? fb->hTotal() : (hAct + 160u);
            const uint32_t vTot = (fb && fb->vTotal() > vAct) ? fb->vTotal() : (vAct + 89u);
            const uint32_t mhz  = fb ? fb->refreshMilliHz() : 120000u;
            const uint64_t pclk = (static_cast<uint64_t>(hTot) * vTot * mhz) / 1000ull;

            bzero(out, 0xb0u);
            *reinterpret_cast<uint32_t *>(out + 0x00) = fbIdx;
            *reinterpret_cast<uint64_t *>(out + 0x08) = 0ull; /* no optional 0x925 link-cap query needed */
            *reinterpret_cast<uint32_t *>(out + 0x1c) = hAct;
            *reinterpret_cast<uint32_t *>(out + 0x20) = vAct;
            *reinterpret_cast<uint64_t *>(out + 0x2c) = pclk;
            *reinterpret_cast<uint32_t *>(out + 0x44) = hAct;
            *reinterpret_cast<uint32_t *>(out + 0x48) = hTot - hAct;
            *reinterpret_cast<uint32_t *>(out + 0x54) = vAct;
            *reinterpret_cast<uint32_t *>(out + 0x58) = vTot - vAct;
            *reinterpret_cast<uint64_t *>(out + 0x84) = 1ull;
            return kIOReturnSuccess;
        }
        case 0x0980u: { /* kAGDCRegisterInfo (220 bytes: framebuffer topology for GPUWrangler/IOPresentment) */
            if (!out || reqOut != 0xdcul)
                return kIOReturnUnsupported;
            bzero(out, 0xdcu);
            IOService *fbs[NinpiaAMDFramebuffer::kMaxHeads] = {};
            uint32_t numFb = 0u;
            for (uint32_t i = 0; i < NinpiaAMDFramebuffer::kMaxHeads; i++) {
                if (NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(i))
                    fbs[numFb++] = fb;
            }
            const uint64_t mask = (numFb > 0u) ? (((1ull << numFb) - 1ull) << 1) : 0ull;
            *reinterpret_cast<uint64_t *>(out + 0x00) = mask;
            *reinterpret_cast<uint64_t *>(out + 0x08) = mask;
            *reinterpret_cast<uint64_t *>(out + 0x10) = mask;
            *reinterpret_cast<uint64_t *>(out + 0x18) = mask;
            *reinterpret_cast<uint32_t *>(out + 0x20) = numFb;
            *reinterpret_cast<uint32_t *>(out + 0x24) = numFb;
            *reinterpret_cast<uint32_t *>(out + 0x28) = numFb;
            *reinterpret_cast<uint32_t *>(out + 0x2c) = numFb;
            *reinterpret_cast<uint32_t *>(out + 0x30) = numFb;
            *reinterpret_cast<uint64_t *>(out + 0x34) = reinterpret_cast<uintptr_t>(getProvider());
            for (uint32_t i = 0; i < numFb && i < 20u; i++) {
                *reinterpret_cast<uint64_t *>(out + 0x3c + i * 8u) = reinterpret_cast<uintptr_t>(fbs[i]);
            }
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
    }
}

IOReturn NinpiaAGDC::vendor_doDeviceAttribute(unsigned int attr, unsigned long *inBuf, unsigned long inBytes,
                                              unsigned long *outBuf, unsigned long *outBytes,
                                              IOExternalMethodArguments*) {
    return handleDeviceAttribute(attr, inBuf, inBytes, outBuf, outBytes);
}
IOReturn NinpiaAGDC::vendor_doDeviceAttribute(unsigned int attr, unsigned long *inBuf, unsigned long inBytes,
                                              unsigned long *outBuf, unsigned long *outBytes,
                                              AGDCClientState_t*) {
    return handleDeviceAttribute(attr, inBuf, inBytes, outBuf, outBytes);
}

/* ---- NinpiaAccelerator ---- */
bool NinpiaAccelerator::start(IOService *provider) {
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci)
        return false;
    fPci->retain();

    if (!gSurfLock)
        gSurfLock = IOLockAlloc();
    fKmdLock = IOLockAlloc();
    if (!fKmdLock) {
        OSSafeReleaseNULL(fPci);
        return false;
    }

    fStampBuf = IOBufferMemoryDescriptor::withOptions(
        kIODirectionInOut | kIOMemoryKernelUserShared, 16384u, 4096u);
    if (fStampBuf)
        bzero(fStampBuf->getBytesNoCopy(), 16384u);

    /* Match AppleGVA's expected AMD VCN accelerator node name prefix so VP9 8/10-bit
     * hardware VideoToolbox decode is auto-enabled (IOClass stays NinpiaAccelerator). */
    uint32_t noGvaName = 0;
    if (!PE_parse_boot_argn("-ninpia_no_gva_name", &noGvaName, sizeof(noGvaName)))
        setName("AMDRadeonX6000_AMDNavi23GraphicsAccelerator");

    uint32_t noGl = 0;
    if (PE_parse_boot_argn("-ninpia_no_gl", &noGl, sizeof(noGl)))
        removeProperty("IOGLBundleName");

    /* Compute reported VRAM (>= 2048 MiB floor, honoring real 2G/4G/8G BIOS UMA and
     * optional ninpia_vram_mb= boot-arg) BEFORE IOGraphicsAccelerator2::start() invokes
     * populateAccelConfig() so IOAccelConfig.vramBytes and IORegistry stay 100% in sync. */
    uint64_t hwFbBytes = 0ull;
    if (IOService *kmd = retainKmdService()) {
        if (OSNumber *sz = OSDynamicCast(OSNumber, kmd->getProperty(NINPIA_PROP_FB_SIZE)))
            hwFbBytes = sz->unsigned64BitValue();
        kmd->release();
    }
    if (hwFbBytes == 0ull) {
        if (IOMemoryMap *mm = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5)) {
            if (mm->getLength() > static_cast<uint64_t>(ninpia::regs::kMmMcVmFbLocTop + 1u) * 4ull) {
                const volatile uint32_t *r = reinterpret_cast<const volatile uint32_t *>(mm->getVirtualAddress());
                const uint32_t base = r[ninpia::regs::kMmMcVmFbLocBase] & 0xFFFFFFu;
                const uint32_t top  = r[ninpia::regs::kMmMcVmFbLocTop]  & 0xFFFFFFu;
                if (base != 0u && top >= base && top != 0xFFFFFFu)
                    hwFbBytes = static_cast<uint64_t>(top - base + 1u) << 24;
            }
            mm->release();
        }
    }
    int vramOverrideMb = 0;
    (void)PE_parse_boot_argn("ninpia_vram_mb", &vramOverrideMb, sizeof(vramOverrideMb));
    const uint32_t reportedVramMb = ninpia::display::computeReportedVramMb(hwFbBytes, vramOverrideMb);
    fReportedVramBytes = static_cast<uint64_t>(reportedVramMb) << 20;

    if (!IOGraphicsAccelerator2::start(provider)) {
        stop(provider);
        return false;
    }

    gAccel = this;
    uint32_t noAv1Cap = 0;
    if (PE_parse_boot_argn("-ninpia_no_av1_cap", &noAv1Cap, sizeof(noAv1Cap)))
        gAv1Cap = 0;
    syncAv1Capabilities(gAv1Cap != 0);

    uint32_t noHevcBid = 0;
    if (PE_parse_boot_argn("-ninpia_no_hevc_boardid", &noHevcBid, sizeof(noHevcBid)))
        gHevcBoardId = 0;
    (void)applyRootHevcBoardId(gHevcBoardId != 0);

    /* Auto-detect AMD Phoenix / Hawk Point GPU model from PCI DeviceID + RevID + real
     * hardware-probed active CU count (published by NinpiaKMD via NINPIA_PROP_CU_ACTIVE
     * before ninpia-gpu-ready) so 12-CU 780M laptops with rev 0xC2/C6/C8/D2/D6/D8 are
     * never misidentified as 760M, while real 8-CU 760M / 4-CU 740M still report accurately. */
    const uint16_t pciDevId = fPci->configRead16(kIOPCIConfigDeviceID);
    const uint8_t  pciRevId = fPci->configRead8(kIOPCIConfigRevisionID);
    uint32_t hwActiveCu = 0u;
    if (OSNumber *cuNum = OSDynamicCast(OSNumber, fPci->getProperty(NINPIA_PROP_CU_ACTIVE))) {
        hwActiveCu = cuNum->unsigned32BitValue();
    }
    const ninpia::AmdGpuProfile gpuProf = ninpia::detectAmdGpuProfile(pciDevId, pciRevId, hwActiveCu);
    const char *gpuModel = gpuProf.modelName;
    const size_t gpuModelLen = strlen(gpuModel) + 1u;
    IOLog("NinpiaAccelerator: GPU profile %s (PCI 1002:%04x rev 0x%02x, activeCU=%u)\n",
          gpuModel, pciDevId, pciRevId, hwActiveCu);
    setProperty("model", const_cast<char *>(gpuModel), static_cast<unsigned int>(gpuModelLen));
    setProperty("VRAM,totalMB", reportedVramMb, 32);
    fPci->setProperty("model", const_cast<char *>(gpuModel), static_cast<unsigned int>(gpuModelLen));
    fPci->setProperty("VRAM,totalMB", reportedVramMb, 32);
    if (reportedVramMb < 4096u) {
        const uint32_t vramBytes32 = static_cast<uint32_t>(fReportedVramBytes);
        setProperty("VRAM,totalsize", const_cast<uint32_t *>(&vramBytes32), sizeof(vramBytes32));
        fPci->setProperty("VRAM,totalsize", const_cast<uint32_t *>(&vramBytes32), sizeof(vramBytes32));
    } else {
        setProperty("VRAM,totalsize", const_cast<uint64_t *>(&fReportedVramBytes), sizeof(fReportedVramBytes));
        fPci->setProperty("VRAM,totalsize", const_cast<uint64_t *>(&fReportedVramBytes), sizeof(fReportedVramBytes));
    }

    /* Publish clean-room kernel callback pointers for NinpiaKMD without Mach-O symbol coupling */
    setProperty(NINPIA_PROP_SURF_MARK_CB,
                reinterpret_cast<uint64_t>(&NinpiaAccelerator::markSurfaceGpuPending), 64);
    setProperty(NINPIA_PROP_RESUME_DISP_CB,
                reinterpret_cast<uint64_t>(&NinpiaAccelerator::resumeDisplayPipes), 64);

    if (!fSysctlsRegistered) {
        for (struct sysctl_oid *o : kAccelOids)
            sysctl_register_oid(o);
        fSysctlsRegistered = true;
    }

    /* Attach NinpiaAGDC directly to IOPCIDevice (fPci) so GPUWrangler & IOPresentment
     * discover agdc as a sibling of NinpiaAccelerator and NinpiaAMDFramebuffer on VGA@0. */
    fAgdc = OSTypeAlloc(NinpiaAGDC);
    if (fAgdc) {
        if (!fAgdc->init() || !fAgdc->attach(fPci) || !fAgdc->start(fPci)) {
            if (fAgdc->getProvider() == fPci)
                fAgdc->detach(fPci);
            OSSafeReleaseNULL(fAgdc);
        } else {
            fAgdc->registerService();
        }
    }

    registerService();
    IOLog("NinpiaDisplay: NinpiaAccelerator started (Metal=NinpiaMTLDriver, VCN=NinpiaVADriver)\n");
    return true;
}

void NinpiaAccelerator::stop(IOService *provider) {
    if (gAccel == this)
        gAccel = nullptr;
    (void)applyRootHevcBoardId(false);
    if (fSysctlsRegistered) {
        for (struct sysctl_oid *o : kAccelOids)
            sysctl_unregister_oid(o);
        fSysctlsRegistered = false;
    }
    if (fKmdLock) {
        IOLockLock(fKmdLock);
        IOService *kmd = fKmdSvc;
        fKmdSvc = nullptr;
        IOLockUnlock(fKmdLock);
        OSSafeReleaseNULL(kmd);
    }
    if (fAgdc) {
        if (fPci) {
            fAgdc->stop(fPci);
            fAgdc->detach(fPci);
        }
        OSSafeReleaseNULL(fAgdc);
    }
    IOGraphicsAccelerator2::stop(provider);
}

void NinpiaAccelerator::free() {
    OSSafeReleaseNULL(fKmdSvc);
    if (fKmdLock) {
        IOLockFree(fKmdLock);
        fKmdLock = nullptr;
    }
    OSSafeReleaseNULL(fStampBuf);
    OSSafeReleaseNULL(fPci);
    IOGraphicsAccelerator2::free();
}

IOService *NinpiaAccelerator::retainKmdService() {
    if (!fPci || !fKmdLock) return nullptr;
    IOLockLock(fKmdLock);
    if (fKmdSvc && !fKmdSvc->isInactive()) {
        IOService *ret = fKmdSvc;
        ret->retain();
        IOLockUnlock(fKmdLock);
        return ret;
    }
    IOService *stale = fKmdSvc;
    fKmdSvc = nullptr;
    IOLockUnlock(fKmdLock);
    OSSafeReleaseNULL(stale);

    IOService *found = nullptr;
    for (int pass = 0; pass < 2 && !found; pass++) {
        OSIterator *it = (pass == 0) ? fPci->getClientIterator()
                                     : fPci->getChildIterator(gIOServicePlane);
        if (!it) continue;
        for (int tries = 0; tries < 4 && !found; tries++) {
            while (OSObject *obj = it->getNextObject()) {
                if (IOService *svc = OSDynamicCast(IOService, obj)) {
                    if (svc->metaCast(NINPIA_SERVICE_NAME) != nullptr && !svc->isInactive()) {
                        found = svc;
                        found->retain();
                        break;
                    }
                }
            }
            if (!found && !it->isValid()) {
                it->reset();
                continue;
            }
            break;
        }
        it->release();
    }
    if (found) {
        IOLockLock(fKmdLock);
        if (!fKmdSvc) {
            found->retain();
            fKmdSvc = found;
        }
        IOLockUnlock(fKmdLock);
    }
    return found;
}

IOReturn NinpiaAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                          OSDictionary *properties, IOUserClient **handler) {
    /* Seatbelt-compliant sandbox bridge: return IOAccelNinpiaProxy (class prefix "IOAccel",
     * provider = NinpiaAccelerator : IOAccelerator) which forwards user selectors 0..11 and
     * BO memory maps to sibling NinpiaKMD in-kernel without triggering MACF denials. */
    if (type == NINPIA_UC_TYPE && fPci) {
        if (!handler) return kIOReturnBadArgument;
        IOService *kmdSvc = retainKmdService();
        if (!kmdSvc)
            return kIOReturnNotReady;
        IOAccelNinpiaProxy *proxy = OSTypeAlloc(IOAccelNinpiaProxy);
        if (!proxy) {
            kmdSvc->release();
            return kIOReturnNoMemory;
        }
        if (!proxy->initWithTask(owningTask, securityID, type, properties)) {
            proxy->release();
            kmdSvc->release();
            return kIOReturnError;
        }
        proxy->setBackendKmd(kmdSvc);
        kmdSvc->release();
        if (!proxy->attach(this) || !proxy->start(this)) {
            proxy->detach(this);
            proxy->release();
            return kIOReturnNotReady;
        }
        *handler = proxy;
        return kIOReturnSuccess;
    }
    return IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, properties, handler);
}

void NinpiaAccelerator::syncAv1Capabilities(bool enable) {
    if (!enable) {
        removeProperty("IOAVDAV1DecodeCapabilities");
        return;
    }
    OSDictionary *caps = OSDictionary::withCapacity(4);
    OSArray *profiles = OSArray::withCapacity(2);
    if (caps && profiles) {
        OSNumber *p0 = OSNumber::withNumber(0ull, 32);
        OSNumber *p1 = OSNumber::withNumber(1ull, 32);
        OSNumber *maxW = OSNumber::withNumber(7680ull, 32);
        OSNumber *maxH = OSNumber::withNumber(4320ull, 32);
        if (p0 && p1) {
            profiles->setObject(p0);
            profiles->setObject(p1);
        }
        caps->setObject("VTSupportedProfileArray", profiles);
        if (maxW) caps->setObject("VTMaxDecodeWidth", maxW);
        if (maxH) caps->setObject("VTMaxDecodeHeight", maxH);
        setProperty("IOAVDAV1DecodeCapabilities", caps);
        OSSafeReleaseNULL(p0);
        OSSafeReleaseNULL(p1);
        OSSafeReleaseNULL(maxW);
        OSSafeReleaseNULL(maxH);
    }
    OSSafeReleaseNULL(profiles);
    OSSafeReleaseNULL(caps);
}

int NinpiaAccelerator::markSurfaceGpuPending(uint32_t iosurfaceId, uint32_t pending) {
    if (iosurfaceId == 0u)
        return ninpia::display::classifySurfaceMarkStatus(gSurfGpuSync != 0, 0u, pending, false);
    if (!gSurfLock || !gSurfGpuSync)
        return ninpia::display::kSurfMarkOk;
    IOLockLock(gSurfLock);
    const uint32_t base = ninpia::display::surfTableBucket(iosurfaceId, kSurfTableCap);
    int slot = -1;
    for (uint32_t n = 0; n < kSurfTableCap; n++) {
        const uint32_t idx = (base + n) & (kSurfTableCap - 1u);
        if (gSurfTable[idx].surfaceId == iosurfaceId) {
            slot = static_cast<int>(idx);
            break;
        }
        if (slot < 0 && gSurfTable[idx].surfaceId == 0u)
            slot = static_cast<int>(idx);
    }
    if (slot >= 0) {
        const bool wasPending = (gSurfTable[slot].surfaceId != 0u && gSurfTable[slot].pending != 0u);
        const bool nowPending = (pending != 0u);
        gSurfTable[slot].surfaceId = nowPending ? iosurfaceId : 0u;
        gSurfTable[slot].pending = pending;
        if (!wasPending && nowPending)
            __atomic_add_fetch(&gSurfActiveCount, 1u, __ATOMIC_RELEASE);
        else if (wasPending && !nowPending && gSurfActiveCount > 0u)
            __atomic_sub_fetch(&gSurfActiveCount, 1u, __ATOMIC_RELEASE);
    }
    const bool isDisplaySwap = (pending != 0u) && gDisplaySwapRing.contains(iosurfaceId);
    if (pending == 0u)
        IOLockWakeup(gSurfLock, &gSurfTable, false);
    IOLockUnlock(gSurfLock);
    if (pending != 0u) {
        if (isDisplaySwap) OSAddAtomic64(1, &gSurfSwapHits);
        else               OSAddAtomic64(1, &gSurfNonDispSyncs);
    }
    return ninpia::display::classifySurfaceMarkStatus(true, iosurfaceId, pending, isDisplaySwap);
}

int NinpiaAccelerator::resumeDisplayPipes() {
    /* Purge any stale pre-sleep GPU-pending surface entries so post-wake flips never hit surf_tmo */
    if (gSurfLock) {
        IOLockLock(gSurfLock);
        bzero(gSurfTable, sizeof(gSurfTable));
        gDisplaySwapRing.clear();
        __atomic_store_n(&gSurfActiveCount, 0u, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < NinpiaAMDFramebuffer::kMaxHeads; i++)
            __atomic_store_n(&gHeadConsecSurfTmo[i], 0u, __ATOMIC_RELEASE);
        IOLockWakeup(gSurfLock, &gSurfTable, false);
        IOLockUnlock(gSurfLock);
    }
    if (gDisplayMachine)
        gDisplayMachine->unwindModeChangeNest();
    for (uint32_t i = 0; i < NinpiaAMDFramebuffer::kMaxHeads; i++) {
        if (NinpiaAMDFramebuffer *fb = NinpiaAMDFramebuffer::head(i))
            fb->forceWakeDisplay();
    }
    return 0;
}

bool NinpiaAccelerator::isHeadAsyncBusy(uint32_t head) {
    if (head >= NinpiaAMDFramebuffer::kMaxHeads)
        return false;
    return __atomic_load_n(&gHeadAsyncBusy[head], __ATOMIC_ACQUIRE) != 0;
}

IOReturn NinpiaAccelerator::resourceTypeForIOSurface(IOSurface *) {
    /* Unified-memory APU (matches Apple IOGPU): bind IOSurface directly as SysMem (0x80)
     * without duplicating every composited surface into a separate fake VRAM shadow buffer. */
    return 0x80;
}

IOMemoryDescriptor *NinpiaAccelerator::getStampMemory(unsigned int *outOffset) {
    if (outOffset) *outOffset = 0u;
    return fStampBuf;
}
IOAccelEventMachine2 *NinpiaAccelerator::createEventMachine() {
    IOAccelEventMachine2 *em = IOGraphicsAccelerator2::createEventMachine();
    if (em && fStampBuf) {
        auto *base = reinterpret_cast<volatile unsigned int *>(fStampBuf->getBytesNoCopy());
        em->setStampBaseAddress(base);
        if (auto *nem = OSDynamicCast(NinpiaEventMachine, em))
            nem->setLocalStampBase(base, 16384u / sizeof(unsigned int));
    }
    return em;
}
IOAccelEventMachine2 *NinpiaAccelerator::newEventMachine() { return OSTypeAlloc(NinpiaEventMachine); }
IOAccelTask *NinpiaAccelerator::makeInitializedGpuTask() {
    /* Provide a thread-safe 4 GiB IORangeAllocator across all 16 IOAccelTask range slots,
     * reserving [0..1 MiB) so IOAccelMemoryMap::allocGPUVirtualAddress() never gets VA 0. */
    IORangeAllocator *ra = IORangeAllocator::withRange(
        0xFFFFFFFFull, 4096u, 0u, IORangeAllocator::kLocking);
    if (!ra)
        return nullptr;
    (void)ra->allocateRange(0ull, 0x100000ull);
    IORangeAllocator *ranges[16];
    for (uint32_t i = 0; i < 16u; i++)
        ranges[i] = ra;
    NinpiaTask *t = OSTypeAlloc(NinpiaTask);
    if (!t || !t->init(this, 16u, ranges)) {
        OSSafeReleaseNULL(t);
        ra->release();
        return nullptr;
    }
    ra->release(); /* IOAccelTask::init retained all 16 slots */
    return t;
}
IOAccelTask *NinpiaAccelerator::createUserGPUTask() { return makeInitializedGpuTask(); }
void NinpiaAccelerator::populateAccelConfig(IOAccelConfig *cfg) {
    if (!cfg) return;
    /* Verified Tahoe IOAcceleratorFamily2 IOAccelConfig fields (local SysKC):
     *   +0x00: const char *name
     *   +0x0c: uint32_t accelCaps (published as "AccelCaps")
     *   +0x20: uint64_t vramBytes
     *   +0x28: uint32_t maxFramebuffers (default 1 -> raise to 4 for 4-head NinpiaAMDFramebuffer0..3)
     *   +0x30: uint16_t maxSurfaceWidth  (default 4096 -> raise to 16384 for 4K/8K surfaces)
     *   +0x32: uint16_t maxSurfaceHeight (default 4096 -> raise to 16384)
     *   +0x47: uint8_t  supportsDisplayPipe (set to 1 in AMDRadeonX6000 & AppleParavirt)
     * Preserve IOGraphicsAccelerator2 defaults for +0x08 configFlags & +0x18 numStamps. */
    static const char kName[] = "NinpiaGPU";
    uint8_t *p = reinterpret_cast<uint8_t *>(cfg);
    *reinterpret_cast<const char **>(p + 0x00) = kName;
    *reinterpret_cast<uint32_t *>(p + 0x0c) = 0x00000007u;
    *reinterpret_cast<uint64_t *>(p + 0x20) = fReportedVramBytes ? fReportedVramBytes : (2048ull << 20);
    *reinterpret_cast<uint32_t *>(p + 0x28) = NinpiaAMDFramebuffer::kMaxHeads;
    *reinterpret_cast<uint16_t *>(p + 0x30) = 16384u;
    *reinterpret_cast<uint16_t *>(p + 0x32) = 16384u;
    *reinterpret_cast<uint8_t  *>(p + 0x47) = 1u;
}
bool NinpiaAccelerator::configureDevice(IOPCIDevice*) { return true; }
void NinpiaAccelerator::teardownDevice(IOPCIDevice*) {}
IOAccelTask *NinpiaAccelerator::createKernelGPUTask() { return makeInitializedGpuTask(); }
IOAccelDisplayMachine *NinpiaAccelerator::newDisplayMachine() {
    NinpiaDisplayMachine *dm = OSTypeAlloc(NinpiaDisplayMachine);
    if (dm) {
        fDisplayMachine = dm;
        gDisplayMachine = dm;
    }
    return dm;
}
IOAccelDisplayPipe *NinpiaAccelerator::newDisplayPipe() { return OSTypeAlloc(NinpiaDisplayPipe); }
void *NinpiaAccelerator::newGLContext() { return OSTypeAlloc(NinpiaGLContext); }
void *NinpiaAccelerator::newCLContext() { return OSTypeAlloc(NinpiaCLContext); }
void *NinpiaAccelerator::newSurface() { return OSTypeAlloc(NinpiaSurface); }
void *NinpiaAccelerator::new2DContext() { return OSTypeAlloc(Ninpia2DContext); }
void *NinpiaAccelerator::newVideoContext() { return OSTypeAlloc(NinpiaVideoContext); }
IOAccelSysMemory *NinpiaAccelerator::newSysMemory() { return OSTypeAlloc(NinpiaSysMemory); }
IOAccelVidMemory *NinpiaAccelerator::newVidMemory() { return OSTypeAlloc(NinpiaVidMemory); }
IOAccelResource2 *NinpiaAccelerator::newResource() { return OSTypeAlloc(NinpiaResource); }
IOAccelMemoryMap *NinpiaAccelerator::newMemoryMap() { return OSTypeAlloc(NinpiaMemoryMap); }
